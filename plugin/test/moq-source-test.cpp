// SPDX-License-Identifier: GPL-2.0-or-later
//
// Drives the real moq_source, reached through the obs_source_info it registers,
// against stubbed libobs and the real moq-ffi, which decodes the video and audio,
// over a relay in the same process. What the consume path can get wrong is mostly an ordering: an
// announcement that arrives after the session connects, a result belonging to a
// connection that settings or teardown have already replaced, a destroy while a
// connect or a wait for the broadcast is still pending. The relay publishes real
// media (moq-video's committed libx264 streams for video), so each scenario runs
// the whole chain from connect to decoded picture.
//
// Every scenario ends by checking that destroy released the connection and closed
// the worker, and that nothing the source allocated outlived it.
//
// Run with `just plugin test` (ThreadSanitizer) or `just plugin unit` (plain). This is
// not part of the plugin build.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <obs.h>
#include <obs-module.h>

// Include the implementation so catalog-shape tests need no production test hooks.
#include "../src/moq-source.cpp"
#include "obs-stub.h"
#include "moq-test-group.h"
#include "moq-test-relay.h"

namespace {
int g_failures = 0;
} // namespace

#define CHECK(cond)                                                             \
	do {                                                                    \
		if (!(cond)) {                                                  \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
			g_failures++;                                           \
		}                                                               \
	} while (0)

// ------------------------------------------------------------------ libobs stubs

struct obs_properties {
	void *param;
	void (*destroy)(void *);
	obs_property_clicked_t reconnect;
	void *data;
};

namespace {
obs_data g_settings;

// OBS copies the registration struct, which is a stack local in
// register_moq_source, so keeping the pointer would dangle.
struct obs_source_info g_info = {};
bool g_registered = false;

// Written from the source's worker (the decode path outputs frames) and read from
// the test thread.
std::atomic<int> g_output_frames{0};
std::atomic<int> g_blank_calls{0};
std::atomic<uint64_t> g_last_timestamp{0};
std::atomic<moq_source *> g_reenter{nullptr};
// Every video timestamp OBS was handed, in output order, and the last picture's layout and
// first pixel.
struct VideoOut {
	enum video_format format = VIDEO_FORMAT_NONE;
	uint32_t width = 0;
	uint32_t height = 0;
	uint32_t linesize = 0;
	uint8_t first[4] = {};
};
std::mutex g_video_mutex;
std::vector<uint64_t> g_video_timestamps;
VideoOut g_last_video;

VideoOut lastVideo()
{
	std::lock_guard<std::mutex> lock(g_video_mutex);
	return g_last_video;
}

std::vector<uint64_t> videoTimestamps()
{
	std::lock_guard<std::mutex> lock(g_video_mutex);
	return g_video_timestamps;
}
// PCM buffers the audio decode path handed to OBS.
std::atomic<int> g_output_audio{0};
std::atomic<uint64_t> g_last_audio_timestamp{0};
// Where the audio handed to OBS so far ends, and whether a buffer ever started more than a
// sample before it, overlapping audio OBS already holds.
std::atomic<uint64_t> g_audio_end{0};
std::atomic<bool> g_audio_rewound{false};

// The last buffer OBS was handed, copied out: its shape, the first sample of each
// plane, and the loudest sample in it.
struct AudioOut {
	uint32_t frames = 0;
	enum speaker_layout speakers = SPEAKERS_UNKNOWN;
	enum audio_format format = AUDIO_FORMAT_UNKNOWN;
	uint32_t samples_per_sec = 0;
	uint64_t timestamp = 0;
	float first[MAX_AV_PLANES] = {};
	float peak = 0;
};
std::mutex g_audio_mutex;
AudioOut g_last_audio;

AudioOut lastAudio()
{
	std::lock_guard<std::mutex> lock(g_audio_mutex);
	return g_last_audio;
}

// The mixer rate obs_get_audio_info reports.
std::atomic<uint32_t> g_obs_sample_rate{48000};
std::atomic<int> g_refreshes{0};
std::string g_status;
void *g_source_ctx = nullptr;
int g_weak_refs = 0, g_strong_refs = 0;
// Only intercept the blank on the calling thread, never an unrelated worker output.
thread_local std::function<void()> g_on_blank;

// Watch one attempt, not whichever replacement a later catalog snapshot may start.
// The logger runs under the source lock, before the failed attempt is released.
struct CandidateFailure {
	std::weak_ptr<Track> track;
	bool failed = false;
};
std::mutex g_candidate_mutex;
CandidateFailure g_candidate;

// Match the watched role while its attempt is alive. Playback identity checks
// distinguish an active-track error from the candidate's failure.
void recordFailure(const char *format, va_list args)
{
	const char *kind = nullptr;
	if (strstr(format, "Audio track error") || strstr(format, "Failed to subscribe to Audio track")) {
		kind = "Audio";
	} else if (strstr(format, "Failed to subscribe to %s track") || strstr(format, "%s track error")) {
		kind = va_arg(args, const char *);
	}
	if (!kind)
		return;
	std::lock_guard<std::mutex> lock(g_candidate_mutex);
	auto candidate = g_candidate.track.lock();
	if (!candidate || strcmp(candidate->kind, kind) != 0)
		return;
	g_candidate.failed = true;
}

} // namespace

extern "C" {

void obs_source_update_properties(obs_source_t *)
{
	g_refreshes++;
}

obs_properties_t *obs_properties_create_param(void *param, void (*destroy)(void *))
{
	return new obs_properties{param, destroy, nullptr, nullptr};
}

void obs_properties_destroy(obs_properties_t *props)
{
	props->destroy(props->param);
	delete props;
}

obs_property_t *obs_properties_add_button2(obs_properties_t *props, const char *, const char *,
					   obs_property_clicked_t clicked, void *data)
{
	props->reconnect = clicked;
	props->data = data;
	return reinterpret_cast<obs_property_t *>(0x14);
}

obs_weak_source_t *obs_source_get_weak_source(obs_source_t *source)
{
	++g_weak_refs;
	return reinterpret_cast<obs_weak_source_t *>(source);
}

obs_source_t *obs_weak_source_get_source(obs_weak_source_t *weak)
{
	if (!g_source_ctx)
		return nullptr;
	++g_strong_refs;
	return reinterpret_cast<obs_source_t *>(weak);
}

void obs_weak_source_release(obs_weak_source_t *weak)
{
	if (weak)
		--g_weak_refs;
}

void obs_source_release(obs_source_t *source)
{
	if (source)
		--g_strong_refs;
}

void *obs_obj_get_data(void *)
{
	return g_source_ctx;
}

void obs_source_output_video(obs_source_t *, const struct obs_source_frame *frame)
{
	if (!frame) {
		g_blank_calls++;
		if (auto callback = std::exchange(g_on_blank, {}))
			callback();
		return;
	}
	if (auto *ctx = g_reenter.exchange(nullptr)) {
		std::lock_guard<std::mutex> lock(ctx->mutex);
		moq_source_disconnect_locked(ctx);
	}
	g_last_timestamp = frame->timestamp;
	{
		std::lock_guard<std::mutex> lock(g_video_mutex);
		g_video_timestamps.push_back(frame->timestamp);
		g_last_video.format = frame->format;
		g_last_video.width = frame->width;
		g_last_video.height = frame->height;
		g_last_video.linesize = frame->linesize[0];
		// Reading the whole picture lets ASan and TSan see a buffer that is short or freed.
		uint8_t sum = 0;
		for (size_t i = 0; i < size_t(frame->linesize[0]) * frame->height; i++)
			sum ^= frame->data[0][i];
		(void)sum;
		memcpy(g_last_video.first, frame->data[0], sizeof(g_last_video.first));
	}
	g_output_frames++;
}

void obs_source_output_audio(obs_source_t *, const struct obs_source_audio *audio)
{
	if (!audio)
		return;
	AudioOut out;
	out.frames = audio->frames;
	out.speakers = audio->speakers;
	out.format = audio->format;
	out.samples_per_sec = audio->samples_per_sec;
	out.timestamp = audio->timestamp;
	// Every plane of the layout must be there; reading each one whole lets ASan and
	// TSan see a buffer that is short or already freed.
	for (uint32_t i = 0; i < get_audio_planes(audio->format, audio->speakers); i++) {
		const auto *plane = reinterpret_cast<const float *>(audio->data[i]);
		out.first[i] = plane[0];
		for (uint32_t j = 0; j < audio->frames; j++)
			out.peak = std::max(out.peak, std::fabs(plane[j]));
	}
	{
		std::lock_guard<std::mutex> lock(g_audio_mutex);
		g_last_audio = out;
	}
	g_last_audio_timestamp = audio->timestamp;
	const uint64_t sample = 1'000'000'000 / audio->samples_per_sec;
	if (audio->timestamp + sample < g_audio_end)
		g_audio_rewound = true;
	g_audio_end = audio->timestamp + uint64_t(audio->frames) * 1'000'000'000 / audio->samples_per_sec;
	g_output_audio++;
}

bool obs_get_audio_info(struct obs_audio_info *oai)
{
	oai->samples_per_sec = g_obs_sample_rate.load();
	oai->speakers = SPEAKERS_STEREO;
	return true;
}

void obs_register_source_s(const struct obs_source_info *info, size_t size)
{
	memcpy(&g_info, info, size < sizeof(g_info) ? size : sizeof(g_info));
	g_registered = true;
}

} // extern "C"

// ---------------------------------------------------------------- video fixtures

namespace {
// moq-video's committed libx264 conformance streams (rs/moq-video/src/decode/conformance.rs
// says how each was made). unit.sh runs the tests from cpp/obs.
const std::string FIXTURES = "test/data/";

uint8_t NalType(const std::vector<uint8_t> &data, size_t start_code)
{
	const size_t header = start_code + (data[start_code + 2] == 1 ? 3 : 4);
	return data[header] & 0x1f;
}

// An Annex-B stream split into one access unit per coded picture: a slice opens a picture,
// and so does a parameter set, SEI, or delimiter that follows one. Every fixture codes one
// slice per picture.
std::vector<std::vector<uint8_t>> AccessUnits(const std::string &name)
{
	std::ifstream file(FIXTURES + name, std::ios::binary);
	const std::vector<uint8_t> data((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
	if (data.size() < 4) {
		fprintf(stderr, "FAIL: missing video fixture %s%s\n", FIXTURES.c_str(), name.c_str());
		std::abort();
	}
	std::vector<size_t> starts;
	for (size_t i = 0; i + 3 < data.size(); i++) {
		if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
			starts.push_back(i > 0 && data[i - 1] == 0 ? i - 1 : i);
			i += 2;
		}
	}
	std::vector<std::vector<uint8_t>> units;
	size_t begin = 0;
	bool slice = false;
	for (const size_t start : starts) {
		const uint8_t type = NalType(data, start);
		const bool is_slice = type == 1 || type == 5;
		if (slice && (is_slice || (type >= 6 && type <= 9))) {
			units.emplace_back(data.begin() + begin, data.begin() + start);
			begin = start;
			slice = false;
		}
		slice = slice || is_slice;
	}
	units.emplace_back(data.begin() + begin, data.end());
	return units;
}

// The SPS and PPS a stream's first picture carries, which is what a video track's init holds.
std::vector<uint8_t> ParameterSets(const std::vector<uint8_t> &unit)
{
	std::vector<size_t> starts;
	for (size_t i = 0; i + 3 < unit.size(); i++) {
		if (unit[i] == 0 && unit[i + 1] == 0 && unit[i + 2] == 1) {
			starts.push_back(i > 0 && unit[i - 1] == 0 ? i - 1 : i);
			i += 2;
		}
	}
	std::vector<uint8_t> sets;
	for (size_t i = 0; i < starts.size(); i++) {
		const uint8_t type = NalType(unit, starts[i]);
		if (type == 7 || type == 8)
			sets.insert(sets.end(), unit.begin() + starts[i],
				    i + 1 < starts.size() ? unit.begin() + starts[i + 1] : unit.end());
	}
	return sets;
}

// Two 64x64 IDR pictures of BT.601 limited-range blue (Y 41, U 240, V 110): every write is
// a keyframe any decoder opens on, and the picture has a known color.
const std::vector<std::vector<uint8_t>> BLUE = AccessUnits("idr_64x64_blue_2f.h264");
const std::vector<uint8_t> BLUE_INIT = ParameterSets(BLUE[0]);

// 30 64x64 High pictures with three B-frames and a keyframe every 15, in decode order.
const std::vector<std::vector<uint8_t>> BFRAMES = AccessUnits("bframes_64x64_pattern_30f.h264");
const std::vector<uint8_t> BFRAMES_INIT = ParameterSets(BFRAMES[0]);
// Each picture's place in presentation order, read from its slice header's
// pic_order_cnt_lsb (half of it, counted from the group's IDR).
const int BFRAMES_DISPLAY[] = {0,  4,  2,  1,  3,  6,  5,  9,  7,  8,  12, 10, 11, 14, 13,
			       15, 19, 17, 16, 18, 23, 21, 20, 22, 24, 26, 25, 28, 27, 29};
// The first group's pictures: the IDR and everything up to the next one.
const int BFRAMES_GROUP = 15;
} // namespace

// ---------------------------------------------------------------- test harness

namespace {
obs_source_t *fakeSource()
{
	return reinterpret_cast<obs_source_t *>(0x9);
}

void reset(std::string url, std::string broadcast = "obs/test")
{
	ObsStub::source_showing = true;
	g_settings = {};
	g_settings.values = {{"url", std::move(url)}, {"broadcast", std::move(broadcast)}};
	g_output_frames = 0;
	g_output_audio = 0;
	g_last_timestamp = 0;
	{
		std::lock_guard<std::mutex> lock(g_video_mutex);
		g_video_timestamps.clear();
		g_last_video = VideoOut{};
	}
	g_last_audio_timestamp = 0;
	g_audio_end = 0;
	g_audio_rewound = false;
	{
		std::lock_guard<std::mutex> lock(g_audio_mutex);
		g_last_audio = AudioOut{};
	}
	g_obs_sample_rate = 48000;
	g_blank_calls = 0;
	g_refreshes = 0;
}

void *createSource()
{
	g_source_ctx = g_info.create(&g_settings, fakeSource());
	return g_source_ctx;
}

// Destroy, then check the invariants every scenario shares: the connection is gone,
// the worker refuses further output, and nothing was left allocated.
void destroySource(void *source)
{
	auto *ctx = static_cast<moq_source *>(source);
	std::weak_ptr<Connection> connection;
	{
		std::lock_guard<std::mutex> lock(ctx->mutex);
		connection = ctx->connection;
	}
	auto executor = ctx->worker.Executor();
	g_info.destroy(source);
	g_source_ctx = nullptr;

	CHECK(connection.expired());
	CHECK(!executor([] { std::abort(); }));
	CHECK(ObsStub::live_allocs == 0);
}

// Close out a scenario, naming it and saying whether any of its assertions
// failed. The individual FAIL lines carry the line numbers; this is the index
// that says which scenario they belong to.
int g_reported = 0;

void report(const char *name)
{
	printf("%s: %s\n", name, g_failures == g_reported ? "ok" : "FAILED");
	g_reported = g_failures;
}

void CheckVideoTimestamps(const std::vector<uint64_t> &expected)
{
	std::lock_guard<std::mutex> lock(g_video_mutex);
	if (g_video_timestamps == expected)
		return;

	auto print = [](const char *label, const std::vector<uint64_t> &timestamps) {
		std::fprintf(stderr, "%s [", label);
		for (size_t i = 0; i < timestamps.size(); i++)
			std::fprintf(stderr, "%s%llu", i ? ", " : "", (unsigned long long)timestamps[i]);
		std::fprintf(stderr, "]\n");
	};
	std::fprintf(stderr, "FAIL %s:%d: video timestamps differ\n", __FILE__, __LINE__);
	print("  observed", g_video_timestamps);
	print("  expected", expected);
	g_failures++;
}

// A timestamp in microseconds, the scale most scenarios write at.
moq::Timestamp Micros(uint64_t us)
{
	return moq::Timestamp{us, 1'000'000};
}

// A broadcast published on the relay, the way the MoQ output would publish it.
class Publisher {
public:
	// Frames start after `start_us`, so a scenario can tell two publishers' frames apart. The
	// video track opens with `video_init`, the parameter sets of the stream it will carry.
	Publisher(TestRelay &relay, const std::string &path, bool video = true, bool audio = true,
		  uint64_t start_us = 1'000'000, const std::vector<uint8_t> &video_init = BLUE_INIT)
		: timestamp_us(start_us)
	{
		moq::RouteOptions hidden;
		hidden.hidden = true;
		route = TestOk(relay.origin->route(path, hidden), "route");
		broadcast = route->broadcast();
		if (video)
			this->video = VideoTrack(broadcast, std::nullopt, video_init);
		if (audio) {
			moq::AudioInit init{};
			init.format = moq::AudioFormat::opus();
			init.data = TestOpusHead();
			this->audio =
				TestOk(moq::MediaTrackProducer::audio(broadcast, moq::MediaTarget::kNamed{}, init),
				       "audio producer");
		}
		TestOk(route->announce(), "announce");
	}

	~Publisher() { (void)broadcast->close(); }

	// An H.264 video track named `name`, or the default name when unset.
	static std::shared_ptr<moq::MediaTrackProducer>
	VideoTrack(const std::shared_ptr<moq::BroadcastProducer> &broadcast, std::optional<std::string> name,
		   const std::vector<uint8_t> &init_data = BLUE_INIT)
	{
		moq::VideoInit init{};
		init.format = moq::VideoFormat::h264();
		init.data = init_data;
		return TestOk(moq::MediaTrackProducer::video(broadcast, moq::MediaTarget::kNamed{std::move(name)},
							     init),
			      "video producer");
	}

	// Write one blue keyframe and one audio frame, each a group of its own.
	void Write()
	{
		timestamp_us += 20'000;
		if (video)
			TestOk(video->write_frame(moq::Frame{BLUE[writes++ % BLUE.size()], Micros(timestamp_us)}),
			       "write video");
		if (audio) {
			TestOk(audio->write_frame(moq::Frame{{0xfc, 0xff, 0xfe}, Micros(timestamp_us)}), "write audio");
			TestOk(audio->cut(), "cut audio");
		}
	}

	// The timestamp of the last frames written.
	uint64_t Last() const { return timestamp_us; }

	// Keep writing until `done`, since a subscriber only sees what arrives after it subscribes.
	bool WriteUntil(const std::function<bool()> &done, std::chrono::milliseconds timeout = std::chrono::seconds(10))
	{
		return WaitFor(
			[&] {
				Write();
				std::this_thread::sleep_for(std::chrono::milliseconds(10));
				return done();
			},
			timeout);
	}

	// Keeps the broadcast announced for the publisher's lifetime.
	std::shared_ptr<moq::Route> route;
	std::shared_ptr<moq::BroadcastProducer> broadcast;
	std::shared_ptr<moq::MediaTrackProducer> video;
	std::shared_ptr<moq::MediaTrackProducer> audio;

private:
	uint64_t timestamp_us;
	size_t writes = 0;
};

// The B-frame fixture's pictures `first` up to `last` in decode order, each stamped with its
// presentation time on a 30 fps grid from `start_us`, as an encoder hands them out.
void WriteBframes(const std::shared_ptr<moq::MediaTrackProducer> &video, uint64_t start_us, int first, int last)
{
	for (int i = first; i < last; i++)
		TestOk(video->write_frame(
			       moq::Frame{BFRAMES[i], Micros(start_us + uint64_t(BFRAMES_DISPLAY[i]) * 33'333)}),
		       "write video");
}

// The nanosecond timestamps OBS should see for B-frame pictures `first` up to `last`, in
// presentation order.
std::vector<uint64_t> BframeTimestamps(uint64_t start_us, int first, int last)
{
	std::vector<uint64_t> expected;
	for (int picture = first; picture < last; picture++)
		expected.push_back((start_us + uint64_t(picture) * 33'333) * 1000);
	return expected;
}

// Whether the source has subscribed its video candidate and is reading decoded pictures.
bool ReadsVideo(moq_source *ctx)
{
	std::lock_guard lock(ctx->mutex);
	const auto &conn = ctx->connection;
	return conn && conn->pending_video && conn->pending_video->video_consumer;
}

// Whether the two tracks that committed came from a publisher whose media clock started at
// `start_us`. OBS rebases output timestamps to preserve continuity, so the mapped clock is the
// observable assertion here rather than the raw timestamp handed to the async sink.
bool PlaysFrom(void *source, uint64_t start_us)
{
	auto *ctx = static_cast<moq_source *>(source);
	std::lock_guard lock(ctx->mutex);
	const auto &conn = ctx->connection;
	return conn && conn->video && conn->audio && conn->video->timeline == conn->audio->timeline &&
	       conn->video->timeline->video && conn->video->timeline->audio &&
	       *conn->video->timeline->video > start_us * 1000 && *conn->video->timeline->audio > start_us * 1000;
}

// A URL moq-ffi rejects as soon as the connect runs, for a failure with no network in it.
const char *const BAD_URL = "https://";

// An Opus packet libopus refuses (OPUS_INVALID_PACKET). The importer passes it through.
const std::vector<uint8_t> BAD_OPUS = {0xff, 0xff, 0xff};

// Three AAC-LC frames of a 440 Hz full-scale sine, mono at 44.1 kHz, and the
// AudioSpecificConfig that opens them; the same fixture rs/moq-audio decodes.
const std::vector<uint8_t> AAC_CONFIG = {0x12, 0x08};
const std::vector<std::vector<uint8_t>> AAC_FRAMES = {
	{0x01, 0x52, 0xf2, 0x8b, 0x1a, 0xd7, 0x8e, 0x7b, 0xfd, 0xa7, 0xef, 0xe7, 0xe3, 0x55, 0xd3,
	 0x4d, 0x2f, 0x55, 0x2e, 0x47, 0x1c, 0x92, 0x49, 0x11, 0x20, 0x77, 0x3f, 0xbe, 0x74, 0xdd,
	 0x99, 0xb3, 0x7b, 0xfb, 0x90, 0xc9, 0xf0, 0x61, 0x9f, 0xdc, 0x0c, 0x9f, 0x06, 0x19, 0xfd,
	 0xe1, 0x1f, 0x1f, 0x00, 0x67, 0xf7, 0x03, 0x87, 0xc0, 0x19, 0xfd, 0xc0, 0xc9, 0xf0, 0x07},
	{0x01, 0x1e, 0x32, 0x89, 0xe2, 0x9d, 0x6b, 0x33, 0xe7, 0xff, 0xe2, 0xfe, 0xbf, 0xfa, 0xff, 0xe7,
	 0x2f, 0x8b, 0xd5, 0xd5, 0xe7, 0x5f, 0x3f, 0x59, 0xeb, 0xf1, 0xcb, 0xba, 0xa5, 0x5e, 0x52, 0x4a,
	 0xbd, 0x8d, 0x74, 0x50, 0x8c, 0x08, 0xa8, 0xa0, 0xd4, 0x51, 0x40, 0xa1, 0x86, 0x5d, 0x06, 0xb4,
	 0x6c, 0x32, 0xe6, 0x25, 0x9a, 0x66, 0x75, 0xcd, 0xf9, 0xbf, 0x6f, 0x83, 0xb7, 0x53, 0x80},
	{0x01, 0x1e, 0x32, 0x8a, 0x22, 0x7d, 0x40, 0x87, 0x48, 0xdb, 0xdf, 0xff, 0xf9, 0x4f, 0xff, 0x87, 0xde,
	 0xef, 0x8b, 0xeb, 0x1e, 0x77, 0x5d, 0xfc, 0x67, 0x8f, 0x8c, 0x77, 0x8a, 0xd6, 0x29, 0x96, 0x1f, 0x29,
	 0xe7, 0x39, 0xd4, 0x53, 0xcf, 0x3c, 0xf3, 0xce, 0x79, 0xd4, 0x27, 0x9c, 0xf5, 0x65, 0x2a, 0x9b, 0xe9,
	 0x80, 0xb7, 0xba, 0xa9, 0xf9, 0x58, 0xc7, 0x3c, 0x58, 0x27, 0x8a, 0x60, 0xa1, 0x57},
};

// A legacy-container PCM frame: the QUIC varint timestamp, then 20 ms of interleaved
// little-endian f32 at 48 kHz, every sample of channel `c` holding (c + 1) / 10.
std::vector<uint8_t> PcmFrame(uint64_t timestamp_us, uint32_t channels)
{
	std::vector<uint8_t> frame;
	for (int shift = 24; shift >= 0; shift -= 8)
		frame.push_back(static_cast<uint8_t>((shift == 24 ? 0x80 : 0) | (timestamp_us >> shift)));
	for (int sample = 0; sample < 960; sample++) {
		for (uint32_t c = 0; c < channels; c++) {
			const float value = static_cast<float>(c + 1) / 10;
			uint8_t bytes[sizeof(float)];
			memcpy(bytes, &value, sizeof(float));
			frame.insert(frame.end(), bytes, bytes + sizeof(float));
		}
	}
	return frame;
}

// The catalog the source is reading, fetched over a local consumer so a scenario can
// edit it and deliver it as if the publisher had.
moq::Catalog CatalogSnapshot(Publisher &publisher)
{
	auto consumer = TestOk(publisher.broadcast->consume(), "local broadcast consumer");
	auto catalogs = TestOk(moq::MediaCatalogConsumer::subscribe(consumer, {}).get(), "local catalog");
	auto snapshot = TestOk(catalogs->next().get(), "catalog snapshot");
	CHECK(snapshot.has_value());
	return *snapshot;
}

// The publisher's catalog with `id` ranked first in its section: the preferred video, or the
// highest audio bitrate. Neither is part of a rendition's identity.
moq::Catalog CatalogPreferring(Publisher &publisher, const std::string &id)
{
	auto catalog = CatalogSnapshot(publisher);
	auto video = catalog.video.find(id);
	auto audio = catalog.audio.find(id);
	CHECK(video != catalog.video.end() || audio != catalog.audio.end());
	if (video != catalog.video.end())
		video->second.preference = 1;
	if (audio != catalog.audio.end())
		audio->second.bitrate = UINT64_MAX;
	return catalog;
}

// Stops the source reading the publisher's catalog, so a scenario delivers its own. The
// publisher measures a track's bitrate once it has written a second of media, which
// would otherwise re-rank renditions partway through a scenario.
void FreezeCatalog(moq_source *ctx, Publisher &publisher)
{
	for (;;) {
		{
			// Cancelling stops a catalog not yet completed, but one already completed is
			// queued on the worker, and running it reads the next. Stop that one in turn.
			std::lock_guard<std::mutex> lock(ctx->mutex);
			auto &call = ctx->connection->catalog_call;
			if (!call)
				return;
			call.reset();
		}
		// The worker runs in order, so once more media is out, a catalog it had queued has run.
		const int outputs = g_output_frames + g_output_audio;
		CHECK(publisher.WriteUntil([&] { return g_output_frames + g_output_audio >= outputs + 3; }));
	}
}

// Delivers a catalog as the source's catalog reader would.
void DeliverCatalog(moq_source *ctx, const moq::Catalog &catalog)
{
	std::lock_guard<std::mutex> lock(ctx->mutex);
	moq_source_subscribe_video(ctx, ctx->connection, catalog);
	moq_source_subscribe_audio(ctx, ctx->connection, catalog);
}
} // namespace

namespace {
void TestSettings()
{
	CHECK(!moq_source_nanoseconds({1, 0}));
	CHECK(!moq_source_nanoseconds({1, std::nullopt}));
	CHECK(!moq_source_nanoseconds({UINT64_MAX, 1}));
	CHECK(moq_source_nanoseconds({INT64_MAX, 1'000'000'000}) == INT64_MAX);
	CHECK(!moq_source_nanoseconds({uint64_t(INT64_MAX) + 1, 1'000'000'000}));
	CHECK(moq_source_nanoseconds({UINT64_MAX - 1, UINT64_MAX}) == 999'999'999);
	report("media timestamps fit signed nanoseconds");

	{
		moq_source source;
		Timeline clock;
		const auto now = Clock::now();
		const auto later = now + std::chrono::seconds(10);
		CHECK(moq_source_pts(&source, clock, 100'000'000'000, 0, now) == 100'000'000'000);
		CHECK(moq_source_pts(&source, clock, 100'000'000'000, 20'000'000, now) == 100'000'000'000);
		source.last_output = now;
		CHECK(moq_source_pts(&source, clock, 2'000'000'000, 20'000'000, later) == 110'020'000'000);
		CHECK(moq_source_pts(&source, clock, 0, 0, later) >= 100'000'000'001);
	}
	report("timestamps account for downtime and a media clock reset");

	{
		moq_source source;
		Timeline first, restarted;
		const auto now = Clock::now();
		const auto later = now + std::chrono::seconds(10);
		CHECK(moq_source_pts(&source, first, 100'000'000'000, 0, now) == 100'000'000'000);
		CHECK(moq_source_pts(&source, first, 100'000'000'000, 20'000'000, now) == 100'000'000'000);
		CHECK(moq_source_pts(&source, restarted, 2'000'000'000, 20'000'000, later) == 110'020'000'000);
		CHECK(moq_source_pts(&source, restarted, 0, 0, later) >= 100'000'000'001);
		CHECK(moq_source_pts(&source, restarted, 2'020'000'000, 20'000'000, later) == 110'040'000'000);
		CHECK(moq_source_pts(&source, restarted, 40'000'000'000, 0, later) == 148'020'000'000);
		CHECK(moq_source_pts(&source, restarted, 0, 0, later) > 148'020'000'000);
	}
	report("timestamps account for downtime, staggered starts and a media clock reset");

	for (uint64_t duration : {0, 20'000'000}) {
		moq_source source;
		Timeline clock;
		const auto now = Clock::now();
		CHECK(moq_source_pts(&source, clock, 10'000'000'000, duration, now) == 10'000'000'000);
		CHECK(moq_source_pts(&source, clock, 8'000'000'000, duration, now) == 8'000'000'000);
		const uint64_t rebased = duration ? 8'020'000'000 : 8'000'000'001;
		CHECK(moq_source_pts(&source, clock, 5'999'999'999, duration, now) == rebased);
	}
	report("OBS timestamp variance rebases only beyond its strict two-second threshold");

	{
		TestRelay relay;
		reset("moqz://localhost");
		auto *ctx = static_cast<moq_source *>(createSource());
		Drain(ctx->worker);
		CHECK(g_refreshes == 0);
		obs_properties_destroy(g_info.get_properties(ctx));
		CHECK(g_status.find("Unsupported") != std::string::npos && !ctx->connection);
		obs_data_set_string(&g_settings, "url", relay.Url().c_str());
		obs_data_set_string(&g_settings, "broadcast", "room//cam");
		g_info.update(ctx, &g_settings);
		CHECK(WaitFor([&] {
			std::lock_guard lock(ctx->mutex);
			return !ctx->connection && ctx->reconnect.due == Clock::time_point::max();
		}));
		destroySource(ctx);
	}
	report("unsupported schemes and invalid broadcast names stop retrying");

	{
		reset("old", "other");
		g_info.get_defaults(&g_settings);
		CHECK(g_settings.get<std::string>("url") == "old" &&
		      g_settings.get<std::string>("broadcast") == "other");
		g_settings.values.clear();
		CHECK(g_settings.get<std::string>("url").empty() && g_settings.get<std::string>("broadcast").empty());
		auto *ctx = static_cast<moq_source *>(createSource());
		obs_properties_destroy(g_info.get_properties(ctx));
		CHECK(g_status == "Status: Disconnected");
		CHECK(!ctx->connection);
		obs_data_set_string(&g_settings, "url", "http://localhost");
		obs_data_set_string(&g_settings, "bearer_token", "secret");
		g_info.update(ctx, &g_settings);
		obs_properties_destroy(g_info.get_properties(ctx));
		CHECK(g_status.find("secure relay URL") != std::string::npos);
		obs_data_set_string(&g_settings, "url", "https://localhost/?jwt=other");
		g_info.update(ctx, &g_settings);
		Drain(ctx->worker);
		obs_properties_destroy(g_info.get_properties(ctx));
		CHECK(g_refreshes >= 2 && g_status.find("jwt") != std::string::npos);
		CHECK(!ctx->connection && ctx->reconnect.due == Clock::time_point::max());
		destroySource(ctx);
	}
	report("empty URL and token validation in properties");

	for (auto url : {"not a url", "rtmp://relay", "quic://relay", "WS://relay", "tcp://relay",
			 "https://relay/?%6awt=old", "UNIX:///relay?path=%2F%3Fjwt%3Dold"}) {
		reset(url);
		obs_data_set_string(&g_settings, "bearer_token", "secret");
		auto *ctx = static_cast<moq_source *>(createSource());
		obs_properties_destroy(g_info.get_properties(ctx));
		const auto reason = MoQValidateRelayUrl(url, "secret");
		CHECK(!reason.empty() && g_status == "Status: " + reason);
		CHECK(!ctx->connection && ctx->reconnect.due == Clock::time_point::max());
		destroySource(ctx);
	}
	report("refused relay URLs name the reason and never dial");

	for (auto url :
	     {"http://relay/live?jwt=old", "https://relay/live?jwt=one&jwt=two", "https://relay/live?jwt=%00secret"}) {
		reset(url);
		auto *ctx = static_cast<moq_source *>(createSource());
		obs_properties_destroy(g_info.get_properties(ctx));
		const auto reason = MoQValidateRelayUrl(url, "");
		CHECK(!reason.empty() && g_status == "Status: " + reason);
		CHECK(!ctx->connection && ctx->reconnect.due == Clock::time_point::max());
		destroySource(ctx);
	}
	report("source URL jwt parameters fail closed without a bearer token");

	{
		reset("https://a/live?jwt=A");
		auto *ctx = static_cast<moq_source *>(createSource());
		CHECK(ctx->token.empty() && std::string(obs_data_get_string(&g_settings, "bearer_token")).empty());
		obs_data_set_string(&g_settings, "url", "https://a/live?jwt=B");
		g_info.update(ctx, &g_settings);
		CHECK(ctx->token.empty() && std::string(obs_data_get_string(&g_settings, "bearer_token")).empty());
		obs_data_set_string(&g_settings, "url", "https://b/room");
		g_info.update(ctx, &g_settings);
		CHECK(ctx->token.empty() && std::string(obs_data_get_string(&g_settings, "bearer_token")).empty());
		destroySource(ctx);
	}
	report("source URL jwt renewal never persists a bearer token");

	{
		TestRelay relay(true, {}, false);
		reset(relay.Url());
		auto *ctx = static_cast<moq_source *>(createSource());
		CHECK(WaitFor([&] {
			std::lock_guard lock(ctx->mutex);
			return ctx->reconnect.due != Clock::time_point::max();
		}));
		relay.ServeFingerprint();
		Publisher publisher(relay, "obs/test");
		CHECK(publisher.WriteUntil([] { return g_output_audio && g_output_frames; }));
		auto *props = g_info.get_properties(ctx);
		CHECK(g_status.find("Status: Playing") == 0);
		g_on_blank = [] {
			CHECK(g_strong_refs == 1);
		};
		CHECK(!props->reconnect(props, nullptr, props->data));
		CHECK(!g_on_blank && g_strong_refs == 0);
		CHECK(WaitFor([&] { return relay.Accepted() == 2; }));
		{
			std::lock_guard lock(ctx->mutex);
			auto conn = ctx->connection;
			moq_source_on_state(ctx, conn, moq::unexpected(moq::Error(moq::Error::kForbidden{})));
			CHECK(!ctx->connection && ctx->reconnect.due == Clock::time_point::max());
		}
		obs_properties_destroy(g_info.get_properties(ctx));
		CHECK(g_status == "Status: " + moq::Error(moq::Error::kForbidden{}).to_string());
		destroySource(ctx);
		const int blanks = g_blank_calls;
		CHECK(!props->reconnect(props, nullptr, props->data));
		CHECK(g_blank_calls == blanks && g_strong_refs == 0);
		obs_properties_destroy(props);
		CHECK(g_weak_refs == 0);
	}
	report("late relay, manual reconnect and terminal auth refusal");

	// OBS can apply new settings synchronously while the failed connection blanks its frame.
	// The replacement may be a live dial or a deliberate disconnect.
	{
		TestRelay relay;
		reset("");
		auto *ctx = static_cast<moq_source *>(createSource());
		const auto error = moq::Error(moq::Error::kTransport{"offline"});
		{
			std::lock_guard lock(ctx->mutex);
			obs_data_set_string(&g_settings, "url", relay.Url().c_str());
			g_on_blank = [&] {
				g_info.update(ctx, &g_settings);
			};
			moq_source_fail_locked(ctx, error);
			auto conn = ctx->connection;
			CHECK(conn && conn->url == relay.Url());
			CHECK(ctx->status == "Connecting…" && ctx->reconnect.due == Clock::time_point::max());
			moq_source_dial(ctx);
			CHECK(ctx->connection == conn);

			obs_data_set_string(&g_settings, "url", "");
			g_on_blank = [&] {
				g_info.update(ctx, &g_settings);
			};
			moq_source_on_catalog(ctx, conn, moq::unexpected(error));
			CHECK(!ctx->connection && ctx->status == "Disconnected");
			CHECK(conn->retry_catalog.due == Clock::time_point::max());
			moq_source_dial(ctx);
			CHECK(!ctx->connection);
		}
		destroySource(ctx);
	}
	report("settings applied during blanking supersede connection and catalog errors");

	{
		// The preceding test exercises the real late relay. Inject a transport
		// failure here so teardown starts with a scheduled wake, independent of
		// how the OS handles a connection to a bound but non-listening port.
		TestRelay relay(false);
		reset(relay.Url());
		auto *ctx = static_cast<moq_source *>(createSource());
		{
			std::lock_guard lock(ctx->mutex);
			moq_source_fail_locked(ctx, moq::Error::kTransport{"offline"});
			CHECK(!ctx->connection && ctx->reconnect.due != Clock::time_point::max());
		}
		destroySource(ctx);
	}
	report("destroy while backing off");
}

void TestPlayback()
{
	{
		TestRelay relay;
		reset(relay.Url());
		Publisher publisher(relay, "obs/test");
		auto *ctx = static_cast<moq_source *>(createSource());
		CHECK(publisher.WriteUntil([] { return g_output_frames && g_output_audio; }));
		g_obs_sample_rate = 44100;
		CHECK(publisher.WriteUntil([] { return lastAudio().samples_per_sec == 44100; }));
		auto error = moq::Error(moq::Error::kTransport{"interrupted"});
		const int blanks = g_blank_calls;
		{
			std::lock_guard lock(ctx->mutex);
			auto conn = ctx->connection;
			moq_source_fail_video(ctx, conn, conn->video);
			CHECK(!conn->video && conn->audio && g_blank_calls == blanks);
			obs_source_audio audio{};
			CHECK(!moq_source_on_audio_read(ctx, conn, conn->audio, moq::unexpected(error), audio));
			CHECK(!conn->audio);
		}
		g_obs_sample_rate = 48000;
		const int frames = g_output_frames;
		CHECK(publisher.WriteUntil(
			[&] { return g_output_frames > frames && lastAudio().samples_per_sec == 48000; }));
		{
			std::lock_guard lock(ctx->mutex);
			auto conn = ctx->connection;
			moq_source_on_catalog(ctx, conn, std::optional<moq::Catalog>{});
			CHECK(conn->video && conn->audio && conn->catalog_snapshot && !conn->catalog);
			moq_source_on_catalog(ctx, conn, moq::unexpected(error));
			CHECK(!conn->video && !conn->audio && !conn->pending_audio && !conn->pending_video);
			CHECK(!conn->catalog_snapshot && !conn->catalog && !conn->viewer);
		}
		const int after = g_output_frames;
		const int audio = g_output_audio;
		CHECK(publisher.WriteUntil([&] { return g_output_frames > after && g_output_audio > audio; }));
		CHECK(relay.Accepted() == 1);
		destroySource(ctx);
	}
	report("active tracks recover at the new mixer rate and catalog resubscribes");

	{
		TestRelay relay;
		reset(relay.Url());
		void *source = createSource();
		{
			Publisher first(relay, "obs/test", true, true, 100'000'000);
			CHECK(first.WriteUntil([] { return g_output_frames && g_output_audio; }));
		}
		const uint64_t video = g_last_timestamp;
		const uint64_t audio = g_audio_end;
		const int frames = g_output_frames;
		const int buffers = g_output_audio;
		Publisher restarted(relay, "obs/test");
		CHECK(restarted.WriteUntil(
			[&] { return g_output_frames > frames + 10 && g_output_audio > buffers + 10; }));
		destroySource(source);
		CHECK(g_last_timestamp > video && g_last_audio_timestamp >= audio);
		CHECK(!g_audio_rewound && std::is_sorted(g_video_timestamps.begin(), g_video_timestamps.end()));
	}
	report("publisher restarting its clock keeps OBS output monotonic");

	// The TLS key log is off unless the toggle asks for it, and reaches the dial's QUIC config.
	{
		reset("");
		void *source = createSource();
		auto *ctx = static_cast<struct moq_source *>(source);
		CHECK(!ctx->keylog);
		CHECK(moq_source_client_config(*ctx).quic.keylog != true);

		CHECK(moq_source_client_config(*ctx).tokens.empty());
		obs_data_set_string(&g_settings, "bearer_token", " source-token\n");
		obs_data_set_bool(&g_settings, "quic_keylog", true);
		g_info.update(source, &g_settings);
		CHECK(!ctx->keylog);
		obs_data_set_bool(&g_settings, "keylog", true);
		g_info.update(source, &g_settings);
		CHECK(ctx->keylog);
		CHECK(moq_source_client_config(*ctx).tokens == std::vector<std::string>{"source-token"});
		CHECK(moq_source_client_config(*ctx).quic.keylog == true);
		destroySource(source);
	}
	report("key log is opt-in");

	// OBS may re-enter the source while it copies an asynchronous frame. A disconnect from
	// that callback must blank and retire the connection without letting the worker report a
	// stale track failure afterward.
	{
		TestRelay relay;
		reset(relay.Url());
		Publisher publisher(relay, "obs/test");
		void *source = createSource();
		auto *ctx = static_cast<moq_source *>(source);
		const int blanks = g_blank_calls;
		g_reenter = ctx;
		CHECK(publisher.WriteUntil([] { return g_output_frames > 0; }));
		Drain(ctx->worker);
		CHECK(g_blank_calls > blanks);
		{
			std::lock_guard<std::mutex> lock(ctx->mutex);
			CHECK(!ctx->connection);
		}
		destroySource(source);
	}
	report("re-entrant video output disconnects cleanly");

	// Connect, wait for the announcement, read the catalog, and decode video and
	// audio from the tracks it names. moq-audio decodes the Opus to planar float at
	// the OBS rate, stamped on the same broadcast timeline as the video.
	{
		TestRelay relay(true, {"moq-transport-18"});
		reset(relay.Url());
		Publisher publisher(relay, "obs/test");
		void *source = createSource();
		CHECK(publisher.WriteUntil([] { return g_output_frames > 0 && g_output_audio > 0; }));
		// moq-video decoded the blue picture and converted it to tightly packed RGBA.
		const auto video = lastVideo();
		CHECK(video.format == VIDEO_FORMAT_RGBA);
		CHECK(video.width == 64 && video.height == 64);
		CHECK(video.linesize == 64 * 4);
		CHECK(video.first[0] <= 4 && video.first[1] <= 4 && video.first[2] >= 250 && video.first[3] == 255);
		const auto audio = lastAudio();
		CHECK(audio.format == AUDIO_FORMAT_FLOAT_PLANAR);
		CHECK(audio.speakers == SPEAKERS_STEREO);
		CHECK(audio.samples_per_sec == 48000);
		CHECK(audio.frames == 960);
		// Both land on the publisher's 20 ms grid, unshifted: the shared timebase.
		const auto on_grid = [](uint64_t ns) {
			return ns % 1000 == 0 && ns / 1000 > 1'000'000 && (ns / 1000 - 1'000'000) % 20'000 == 0;
		};
		CHECK(on_grid(g_last_timestamp));
		CHECK(on_grid(audio.timestamp));
		// The plugin names itself ahead of the C++ package, so a relay can tell it apart.
		CHECK(relay.Advertised("moq-obs/dev moq-cpp/"));
		destroySource(source);
	}
	report("plays video and audio");

	// moq-video drains the decoder ahead of a gap or an encoder end (its own tests cover the
	// pictures held at the break), so a break leaves the source only to keep reading the same
	// track. The break arrives while the read is provably idle, before anything is written, so
	// the read it replaces cannot have completed. The group is then written whole and the
	// track ends, so the pictures the decoder holds back to reorder come out at that end, each
	// with its own timestamp. A second group would supersede this one, which the default
	// delay skips at once.
	for (bool gap : {true, false}) {
		TestRelay relay;
		reset(relay.Url());
		Publisher publisher(relay, "obs/test", true, false, 1'000'000, BFRAMES_INIT);
		void *source = createSource();
		auto *ctx = static_cast<moq_source *>(source);
		CHECK(WaitFor([&] { return ReadsVideo(ctx); }));
		std::weak_ptr<Track> held;
		{
			std::lock_guard<std::mutex> lock(ctx->mutex);
			auto conn = ctx->connection;
			auto track = conn->pending_video;
			CHECK(track != nullptr);
			held = track;
			// A read kind this build cannot name carries no media, so it is read past.
			moq_source_on_video_read(
				ctx, conn, track,
				std::optional<moq::VideoRead>{moq::VideoRead{moq::VideoRead::kUnknown{}}});
			CHECK(conn->pending_video == track && track->call.has_value());
			const auto read = gap ? moq::VideoRead{moq::VideoRead::kGap{Micros(123456),
										    std::chrono::microseconds(78901)}}
					      : moq::VideoRead{moq::VideoRead::kEnd{Micros(2'500'000)}};
			moq_source_on_video_read(ctx, conn, track, std::optional<moq::VideoRead>{read});
			CHECK(conn->pending_video == track && track->call.has_value());
		}
		const uint64_t start_us = 2'000'000;
		WriteBframes(publisher.video, start_us, 0, BFRAMES_GROUP);
		TestOk(publisher.video->finish(), "finish video");
		CHECK(WaitFor([] { return g_output_frames >= BFRAMES_GROUP; }));
		CheckVideoTimestamps(BframeTimestamps(start_us, 0, BFRAMES_GROUP));
		{
			std::lock_guard<std::mutex> lock(ctx->mutex);
			CHECK(!held.expired() && ctx->connection->video == held.lock());
		}
		destroySource(source);
		report(gap ? "a gap keeps the decoder tail and the subscription"
			   : "an encoder end keeps the decoder tail and the subscription");
	}

	// H.264 with B-frames arrives in decode order. Each picture reaches OBS in presentation
	// order with its own timestamp, and the pictures the decoder still holds when the track
	// ends cleanly are drained rather than dropped.
	{
		TestRelay relay;
		reset(relay.Url());
		Publisher publisher(relay, "obs/test", true, false, 1'000'000, BFRAMES_INIT);
		void *source = createSource();
		auto *ctx = static_cast<moq_source *>(source);
		CHECK(WaitFor([&] { return ReadsVideo(ctx); }));
		WriteBframes(publisher.video, 2'000'000, 0, BFRAMES_GROUP);
		TestOk(publisher.video->finish(), "finish video");
		CHECK(WaitFor([] { return g_output_frames >= BFRAMES_GROUP; }));
		destroySource(source);
		CheckVideoTimestamps(BframeTimestamps(2'000'000, 0, BFRAMES_GROUP));
	}
	report("reordered video keeps decoded timestamps and drains at eof");

	// A catalog update after both tracks reach clean EOF must keep the finished tracks in
	// place. Re-subscribing the cached rendition would replay its frames from the beginning.
	{
		TestRelay relay;
		reset(relay.Url());
		Publisher publisher(relay, "obs/test");
		void *source = createSource();
		auto *ctx = static_cast<moq_source *>(source);
		CHECK(publisher.WriteUntil([] { return g_output_frames > 0 && g_output_audio > 0; }));

		TestOk(publisher.video->finish(), "finish video after catalog update");
		TestOk(publisher.audio->finish(), "finish audio after catalog update");
		CHECK(WaitFor([&] {
			std::lock_guard lock(ctx->mutex);
			const auto &conn = ctx->connection;
			return conn && conn->video && conn->audio && !conn->video->call && !conn->audio->call;
		}));

		const int video_frames = g_output_frames;
		const int audio_buffers = g_output_audio;
		const auto catalog = CatalogSnapshot(publisher);
		std::shared_ptr<Track> video;
		std::shared_ptr<Track> audio;
		{
			std::lock_guard lock(ctx->mutex);
			video = ctx->connection->video;
			audio = ctx->connection->audio;
		}
		DeliverCatalog(ctx, catalog);
		{
			std::lock_guard lock(ctx->mutex);
			CHECK(ctx->connection->video == video);
			CHECK(ctx->connection->audio == audio);
			CHECK(!ctx->connection->pending_video);
			CHECK(!ctx->connection->pending_audio);
			CHECK(ctx->connection->retry_video.due == Clock::time_point::max());
			CHECK(ctx->connection->retry_audio.due == Clock::time_point::max());
		}
		Drain(ctx->worker);
		CHECK(g_output_frames == video_frames);
		CHECK(g_output_audio == audio_buffers);
		video.reset();
		audio.reset();
		destroySource(source);
	}
	report("catalog updates after clean EOF keep finished tracks");

	// A replacement that ends without decoding a picture is dropped, and the video that is
	// still playing keeps playing.
	{
		TestRelay relay;
		reset(relay.Url());
		Publisher publisher(relay, "obs/test", true, false);
		void *source = createSource();
		auto *ctx = static_cast<moq_source *>(source);
		CHECK(publisher.WriteUntil([] { return g_output_frames > 0; }));
		FreezeCatalog(ctx, publisher);
		auto replacement = Publisher::VideoTrack(publisher.broadcast, "!replacement");
		DeliverCatalog(ctx, CatalogPreferring(publisher, "!replacement"));
		CHECK(publisher.WriteUntil([&] { return ReadsVideo(ctx); }));
		TestOk(replacement->finish(), "finish replacement");
		CHECK(publisher.WriteUntil([&] { return !ReadsVideo(ctx); }));
		const int frames = g_output_frames;
		CHECK(publisher.WriteUntil([&] { return g_output_frames >= frames + 3; }));
		{
			std::lock_guard<std::mutex> lock(ctx->mutex);
			CHECK(ctx->connection->video && ctx->connection->video->id != "!replacement");
		}
		destroySource(source);
	}
	report("ended replacement leaves playback");
}

void TestAudio()
{
	TestRelay relay;
	// AAC-LC from an ingest decodes through moq-audio, resampled from 44.1 kHz to the
	// OBS rate and placed on the mono speaker.
	{
		reset(relay.Url());
		Publisher publisher(relay, "obs/test", false, false);
		moq::AudioInit init{};
		init.format = moq::AudioFormat::aac();
		init.data = AAC_CONFIG;
		auto aac = TestOk(moq::MediaTrackProducer::audio(publisher.broadcast, moq::MediaTarget::kNamed{}, init),
				  "aac producer");
		void *source = createSource();
		uint64_t samples = 0;
		CHECK(WaitFor([&] {
			for (const auto &frame : AAC_FRAMES) {
				TestOk(aac->write_frame(moq::Frame{frame, moq::Timestamp{44'100 + samples, 44'100}}),
				       "write aac");
				samples += 1024;
			}
			TestOk(aac->cut(), "cut aac");
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
			return lastAudio().peak > 0.5f;
		}));
		const auto audio = lastAudio();
		CHECK(audio.speakers == SPEAKERS_MONO);
		CHECK(audio.samples_per_sec == 48000);
		CHECK(g_output_frames == 0);
		destroySource(source);
	}
	report("aac resampled to the obs rate");

	// PCM is placed by its WAVE-convention layout: 5.1 straight onto the OBS 5.1
	// speakers, quad upmixed onto the 5.1 surround pair, and nine channels refused
	// while the current audio keeps playing.
	for (uint32_t channels : {6u, 4u, 9u}) {
		reset(relay.Url());
		Publisher publisher(relay, "obs/test");
		void *source = createSource();
		CHECK(publisher.WriteUntil([] { return g_output_frames > 0 && g_output_audio > 0; }));
		auto *ctx = static_cast<moq_source *>(source);
		FreezeCatalog(ctx, publisher);
		auto pcm = TestOk(publisher.broadcast->publish_track("pcm", std::nullopt), "pcm track");
		auto snapshot = CatalogSnapshot(publisher);
		auto rendition = snapshot.audio.begin()->second;
		rendition.codec = "pcm";
		rendition.track = "pcm";
		rendition.description.reset();
		rendition.bitrate.reset();
		rendition.sample_rate = 48000;
		rendition.channel_count = channels;
		snapshot.audio.clear();
		snapshot.audio.emplace("pcm", rendition);
		{
			std::lock_guard<std::mutex> lock(ctx->mutex);
			ctx->connection->retry_audio = {};
			for (auto &rendition : ctx->connection->audio_renditions)
				rendition.failed = false;
			moq_source_subscribe_audio(ctx, ctx->connection, snapshot);
			CHECK((ctx->connection->pending_audio != nullptr) == (channels != 9));
		}
		if (channels == 9) {
			const int audio = g_output_audio;
			CHECK(publisher.WriteUntil([&] { return g_output_audio >= audio + 3; }));
		} else {
			uint64_t timestamp_us = 2'000'000;
			// The scale-less track carries the time in its payload, so each frame's timestamp
			// is the unscaled key of the group it opens.
			uint64_t key = 0;
			CHECK(WaitFor([&] {
				TestOk(pcm->write_frame(moq::Frame{PcmFrame(timestamp_us, channels),
								   moq::Timestamp{key++, std::nullopt}}),
				       "write pcm");
				timestamp_us += 20'000;
				std::this_thread::sleep_for(std::chrono::milliseconds(10));
				return lastAudio().speakers == SPEAKERS_5POINT1;
			}));
			const auto audio = lastAudio();
			CHECK(audio.samples_per_sec == 48000);
			CHECK(audio.frames == 960);
			// PCM has no codec delay, so each frame keeps its packet's timestamp.
			CHECK(audio.timestamp % 20'000'000 == 0 && audio.timestamp >= 2'000'000'000);
			const float six[] = {0.1f, 0.2f, 0.3f, 0.4f, 0.5f, 0.6f};
			const float quad[] = {0.1f, 0.2f, 0, 0, 0.3f, 0.4f};
			const float *expected = channels == 6 ? six : quad;
			for (int i = 0; i < 6; i++)
				CHECK(std::fabs(audio.first[i] - expected[i]) < 1e-6f);
		}
		destroySource(source);
		report(channels == 6   ? "pcm 5.1 placed on obs 5.1"
		       : channels == 4 ? "pcm quad upmixed to obs 5.1"
				       : "pcm with no obs layout refused");
	}

	// A replacement audio rendition's live join reaches back over audio the one it replaces
	// already handed OBS, so it resumes where that ended instead of rewinding, whether its live
	// edge leads the old one's or trails it.
	for (int64_t lead_us : {20'000, -100'000}) {
		reset(relay.Url());
		Publisher publisher(relay, "obs/test", false);
		void *source = createSource();
		CHECK(publisher.WriteUntil([] { return g_output_audio > 0; }));
		auto *ctx = static_cast<moq_source *>(source);
		FreezeCatalog(ctx, publisher);
		moq::TrackInfo timed{};
		timed.timescale = 1'000'000;
		auto pcm = TestOk(publisher.broadcast->publish_track("pcm", timed), "pcm track");
		auto snapshot = CatalogSnapshot(publisher);
		auto rendition = snapshot.audio.begin()->second;
		rendition.codec = "pcm";
		rendition.track = "pcm";
		rendition.description.reset();
		rendition.bitrate.reset();
		rendition.sample_rate = 48000;
		rendition.channel_count = 6;
		snapshot.audio.clear();
		snapshot.audio.emplace("pcm", rendition);
		// The replacement holds the old rendition's timeline from half a second back, one
		// timed group a frame, and keeps pace with it.
		uint64_t timestamp_us = g_audio_end / 1000 - 500'000;
		auto write = [&] {
			TestOk(pcm->write_frame(moq::Frame{PcmFrame(timestamp_us, 6), Micros(timestamp_us)}),
			       "write pcm");
			timestamp_us += 20'000;
		};
		while (int64_t(timestamp_us) < int64_t(g_audio_end / 1000) + lead_us)
			write();
		{
			std::lock_guard<std::mutex> lock(ctx->mutex);
			moq_source_subscribe_audio(ctx, ctx->connection, snapshot);
			CHECK(ctx->connection->pending_audio != nullptr);
		}
		CHECK(publisher.WriteUntil([&] {
			write();
			return lastAudio().speakers == SPEAKERS_5POINT1;
		}));
		destroySource(source);
		// Read once the worker is done, since the sink sets it after publishing the buffer.
		CHECK(!g_audio_rewound);
		report(lead_us > 0 ? "replacement audio resumes where the old ended"
				   : "trailing replacement audio takes over where the old ended");
	}

	// A replacement that decoded only audio the old rendition already output, then failed,
	// leaves the old one playing.
	{
		reset(relay.Url());
		Publisher publisher(relay, "obs/test", false);
		void *source = createSource();
		CHECK(publisher.WriteUntil([] { return g_output_audio > 0; }));
		auto *ctx = static_cast<moq_source *>(source);
		FreezeCatalog(ctx, publisher);
		moq::TrackInfo timed{};
		timed.timescale = 1'000'000;
		auto pcm = TestOk(publisher.broadcast->publish_track("pcm", timed), "pcm track");
		auto snapshot = CatalogSnapshot(publisher);
		auto rendition = snapshot.audio.begin()->second;
		rendition.codec = "pcm";
		rendition.track = "pcm";
		rendition.description.reset();
		rendition.bitrate.reset();
		rendition.sample_rate = 48000;
		rendition.channel_count = 6;
		snapshot.audio.clear();
		snapshot.audio.emplace("pcm", rendition);
		// A live edge for the join to wait on, wholly behind what OBS already holds.
		const uint64_t old_end_us = g_audio_end / 1000;
		uint64_t timestamp_us = old_end_us - 300'000;
		auto write = [&] {
			TestOk(pcm->write_frame(moq::Frame{PcmFrame(timestamp_us, 6), Micros(timestamp_us)}),
			       "write pcm");
			timestamp_us += 20'000;
		};
		while (timestamp_us < old_end_us - 200'000)
			write();
		std::shared_ptr<Track> old;
		{
			std::lock_guard<std::mutex> lock(ctx->mutex);
			old = ctx->connection->audio;
			moq_source_subscribe_audio(ctx, ctx->connection, snapshot);
		}
		// The replacement decodes the trailing frames, all of them audio OBS already holds.
		std::shared_ptr<Track> pending;
		const bool decoded = publisher.WriteUntil([&] {
			if (timestamp_us < old_end_us)
				write();
			std::lock_guard<std::mutex> lock(ctx->mutex);
			pending = ctx->connection->pending_audio;
			return pending && pending->decoding;
		});
		if (!decoded) {
			std::lock_guard<std::mutex> lock(ctx->mutex);
			auto candidate = ctx->connection->pending_audio;
			fprintf(stderr,
				"failed replacement audio warmup: pending=%d audio_consumer=%d decoding=%d "
				"old_latest=%llu pending_deadline=%llu\n",
				candidate != nullptr, candidate && candidate->audio_consumer != nullptr,
				candidate && candidate->decoding, static_cast<unsigned long long>(old->latest),
				static_cast<unsigned long long>(candidate ? candidate->deadline : 0));
		}
		CHECK(decoded);
		{
			std::lock_guard<std::mutex> lock(ctx->mutex);
			auto conn = ctx->connection;
			CHECK(conn->audio == old);
			obs_source_audio audio = {};
			moq::expected<std::optional<moq::AudioRead>> misaligned(
				moq::AudioRead::kFrame{moq::AudioFrame{Micros(1), {0, 0, 0}}});
			CHECK(!moq_source_on_audio_read(ctx, conn, pending, misaligned, audio));
			CHECK(conn->audio == old);
			CHECK(!conn->pending_audio);
		}
		const int output = g_output_audio;
		CHECK(publisher.WriteUntil([&] { return g_output_audio >= output + 3; }));
		destroySource(source);
	}
	report("failed replacement audio leaves the old playing");

	// A replacement that decoded only audio the old rendition already output, then stalled while
	// still subscribed, leaves the old one playing once the old reads on past both playout delays
	// and the replacement's warmup without it decoding again.
	{
		reset(relay.Url());
		Publisher publisher(relay, "obs/test", false);
		void *source = createSource();
		CHECK(publisher.WriteUntil([] { return g_output_audio > 0; }));
		moq::TrackInfo timed{};
		timed.timescale = 1'000'000;
		auto pcm = TestOk(publisher.broadcast->publish_track("pcm", timed), "pcm track");
		auto snapshot = CatalogSnapshot(publisher);
		auto rendition = snapshot.audio.begin()->second;
		rendition.codec = "pcm";
		rendition.track = "pcm";
		rendition.description.reset();
		rendition.bitrate.reset();
		rendition.sample_rate = 48000;
		rendition.channel_count = 6;
		snapshot.audio.clear();
		snapshot.audio.emplace("pcm", rendition);
		// No catalog update, such as the new track's or a bitrate re-rank, drops the replacement.
		auto *ctx = static_cast<moq_source *>(source);
		FreezeCatalog(ctx, publisher);
		const uint64_t old_end_us = g_audio_end / 1000;
		uint64_t timestamp_us = old_end_us - 300'000;
		auto write = [&] {
			TestOk(pcm->write_frame(moq::Frame{PcmFrame(timestamp_us, 6), Micros(timestamp_us)}),
			       "write pcm");
			timestamp_us += 20'000;
		};
		while (timestamp_us < old_end_us - 200'000)
			write();
		std::shared_ptr<Track> old;
		{
			std::lock_guard<std::mutex> lock(ctx->mutex);
			old = ctx->connection->audio;
			moq_source_subscribe_audio(ctx, ctx->connection, snapshot);
		}
		const bool decoded = publisher.WriteUntil([&] {
			if (timestamp_us < old_end_us)
				write();
			std::lock_guard<std::mutex> lock(ctx->mutex);
			auto pending = ctx->connection->pending_audio;
			return pending && pending->decoding;
		});
		if (!decoded) {
			std::lock_guard<std::mutex> lock(ctx->mutex);
			auto candidate = ctx->connection->pending_audio;
			fprintf(stderr,
				"stalled replacement audio warmup: pending=%d audio_consumer=%d decoding=%d "
				"old_latest=%llu pending_deadline=%llu\n",
				candidate != nullptr, candidate && candidate->audio_consumer != nullptr,
				candidate && candidate->decoding, static_cast<unsigned long long>(old->latest),
				static_cast<unsigned long long>(candidate ? candidate->deadline : 0));
		}
		CHECK(decoded);
		// The replacement gets nothing more while the old rendition runs on. The old one holds
		// its output meanwhile, so the end of what OBS holds jumps by the wait once it hands back:
		// the two playout delays a cold estimate starts at, far under the 20 s any join reaches.
		const int output = g_output_audio;
		const uint64_t held = g_audio_end;
		CHECK(publisher.WriteUntil([&] { return g_output_audio >= output + 3; }));
		CHECK(g_audio_end - held < 2'000'000'000);
		{
			std::lock_guard<std::mutex> lock(ctx->mutex);
			CHECK(ctx->connection->audio == old);
			CHECK(!ctx->connection->pending_audio);
		}
		destroySource(source);
	}
	report("stalled replacement audio leaves the old playing");

	// A replacement whose old rendition failed before the replacement decoded still resumes
	// where the old one's output ended.
	{
		reset(relay.Url());
		Publisher publisher(relay, "obs/test", false);
		void *source = createSource();
		CHECK(publisher.WriteUntil([] { return g_output_audio > 0; }));
		moq::TrackInfo timed{};
		timed.timescale = 1'000'000;
		auto pcm = TestOk(publisher.broadcast->publish_track("pcm", timed), "pcm track");
		auto snapshot = CatalogSnapshot(publisher);
		auto rendition = snapshot.audio.begin()->second;
		rendition.codec = "pcm";
		rendition.track = "pcm";
		rendition.description.reset();
		rendition.bitrate.reset();
		rendition.sample_rate = 48000;
		rendition.channel_count = 6;
		snapshot.audio.clear();
		snapshot.audio.emplace("pcm", rendition);
		auto *ctx = static_cast<moq_source *>(source);
		FreezeCatalog(ctx, publisher);
		uint64_t timestamp_us = 0;
		{
			std::lock_guard<std::mutex> lock(ctx->mutex);
			auto conn = ctx->connection;
			timestamp_us = conn->audio_end->at / 1000 - 300'000;
			moq_source_subscribe_audio(ctx, conn, snapshot);
			obs_source_audio audio = {};
			moq::expected<std::optional<moq::AudioRead>> misaligned(
				moq::AudioRead::kFrame{moq::AudioFrame{Micros(1), {0, 0, 0}}});
			CHECK(!moq_source_on_audio_read(ctx, conn, conn->audio, misaligned, audio));
			CHECK(!conn->audio);
		}
		CHECK(WaitFor([&] {
			TestOk(pcm->write_frame(moq::Frame{PcmFrame(timestamp_us, 6), Micros(timestamp_us)}),
			       "write pcm");
			timestamp_us += 20'000;
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
			return lastAudio().speakers == SPEAKERS_5POINT1;
		}));
		destroySource(source);
		CHECK(!g_audio_rewound);
	}
	report("replacement audio resumes where a failed old one ended");

	// A rendition served by a sibling broadcast plays whole after the sibling's publisher restarts
	// while the catalog stays online: OBS cannot see that publisher, so the restarted one's fresh
	// audio, stamped behind what OBS already holds, is never trimmed as a replay.
	{
		reset(relay.Url());
		Publisher publisher(relay, "obs/test", false);
		void *source = createSource();
		CHECK(publisher.WriteUntil([] { return g_output_audio > 0; }));
		auto *ctx = static_cast<moq_source *>(source);
		FreezeCatalog(ctx, publisher);
		auto snapshot = CatalogSnapshot(publisher);
		auto rendition = snapshot.audio.begin()->second;
		rendition.codec = "pcm";
		rendition.track = "pcm";
		rendition.broadcast = "./sibling";
		rendition.description.reset();
		rendition.bitrate.reset();
		rendition.sample_rate = 48000;
		rendition.channel_count = 6;
		snapshot.audio.clear();
		snapshot.audio.emplace("pcm", rendition);
		moq::TrackInfo timed{};
		timed.timescale = 1'000'000;
		std::shared_ptr<moq::Following> announced;
		auto sibling = std::make_unique<Publisher>(relay, "obs/sibling", false, false);
		auto pcm = TestOk(sibling->broadcast->publish_track("pcm", timed), "pcm track");
		uint64_t timestamp_us = g_audio_end / 1000;
		auto write = [&] {
			TestOk(pcm->write_frame(moq::Frame{PcmFrame(timestamp_us, 6), Micros(timestamp_us)}),
			       "write pcm");
			timestamp_us += 20'000;
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		};
		{
			std::lock_guard<std::mutex> lock(ctx->mutex);
			announced = TestOk(ctx->connection->session->consume()->follow("obs/sibling", nullptr),
					   "follow sibling");
			moq_source_subscribe_audio(ctx, ctx->connection, snapshot);
		}
		CHECK(WaitFor([&] {
			write();
			return lastAudio().speakers == SPEAKERS_5POINT1;
		}));
		auto online = announced->available();
		CHECK(online.wait_for(std::chrono::seconds(10)) == std::future_status::ready &&
		      TestOk(online.get(), "sibling online"));
		const int output = g_output_audio;
		CHECK(WaitFor([&] {
			write();
			return g_output_audio >= output + 3;
		}));
		// The sibling's publisher finishes, then restarts on its own timeline, half a second
		// behind what OBS holds. A catalog update must resubscribe the finished sibling track.
		TestOk(pcm->finish(), "finish sibling audio");
		CHECK(WaitFor([&] {
			std::lock_guard<std::mutex> lock(ctx->mutex);
			return ctx->connection->audio && !ctx->connection->audio->call;
		}));
		g_audio_rewound = false;
		pcm.reset();
		sibling.reset();
		// Closing the relay's publisher doesn't synchronously withdraw its route at the source.
		// Rejoining too early can replay cached audio from the old sibling or hit its track error.
		auto offline = announced->available();
		CHECK(offline.wait_for(std::chrono::seconds(10)) == std::future_status::ready &&
		      !TestOk(offline.get(), "sibling offline"));
		sibling = std::make_unique<Publisher>(relay, "obs/sibling", false, false);
		pcm = TestOk(sibling->broadcast->publish_track("pcm", timed), "restarted pcm track");
		timestamp_us = g_audio_end / 1000 - 500'000;
		{
			std::lock_guard<std::mutex> lock(ctx->mutex);
			moq_source_subscribe_audio(ctx, ctx->connection, snapshot);
		}
		// Its audio plays from its first frame, behind the end of what OBS held.
		CHECK(WaitFor([&] {
			write();
			return g_audio_rewound.load();
		}));
		destroySource(source);
		CHECK(lastAudio().frames == 960);
	}
	report("restarted sibling rendition plays its audio whole");
}

void TestRenditions()
{
	TestRelay relay;
	// A metadata-only snapshot leaves the same rendition and decoder running.
	{
		reset(relay.Url());
		Publisher publisher(relay, "obs/test");
		void *source = createSource();
		CHECK(publisher.WriteUntil([] { return g_output_frames > 0 && g_output_audio > 0; }));
		auto *ctx = static_cast<moq_source *>(source);
		std::weak_ptr<Track> playing;
		{
			std::lock_guard<std::mutex> lock(ctx->mutex);
			playing = ctx->connection->video;
		}
		const int frames = g_output_frames;
		auto catalog = TestOk(moq::MediaCatalogProducer::init(publisher.broadcast), "catalog");
		moq::VideoProperties properties{};
		properties.rotation = 90;
		TestOk(catalog->set_video_properties(properties), "catalog properties");
		CHECK(publisher.WriteUntil([&] { return g_output_frames >= frames + 10; }));
		{
			std::lock_guard<std::mutex> lock(ctx->mutex);
			CHECK(!playing.expired() && ctx->connection->video == playing.lock());
			CHECK(!ctx->connection->pending_video);
		}
		destroySource(source);
	}
	report("unchanged rendition keeps decoder");

	// The same track name with a new decoder configuration is a replacement; metadata alone is not.
	{
		reset(relay.Url());
		Publisher publisher(relay, "obs/test");
		void *source = createSource();
		CHECK(publisher.WriteUntil([] { return g_output_frames > 0 && g_output_audio > 0; }));
		auto consumer = TestOk(publisher.broadcast->consume(), "local broadcast consumer");
		auto catalogs = TestOk(moq::MediaCatalogConsumer::subscribe(consumer, {}).get(), "local catalog");
		auto snapshot = TestOk(catalogs->next().get(), "catalog snapshot");
		CHECK(snapshot.has_value());
		auto &video = snapshot->video.begin()->second;
		auto &audio = snapshot->audio.begin()->second;
		auto *ctx = static_cast<moq_source *>(source);
		{
			std::lock_guard<std::mutex> lock(ctx->mutex);
			const auto &conn = ctx->connection;
			// The catalog consumer exposes the default, and preference-only metadata keeps the decoder.
			CHECK(video.preference == 0);
			video.label = "relabeled";
			video.bitrate = 1;
			video.preference = -1;
			audio.label = "relabeled";
			audio.bitrate = 1;
			moq_source_subscribe_video(ctx, conn, *snapshot);
			moq_source_subscribe_audio(ctx, conn, *snapshot);
			CHECK(!conn->pending_video && !conn->pending_audio);
			// Keyed apart from its track, the rendition still names the track already playing.
			auto rekeyed = *snapshot;
			auto entry = rekeyed.video.extract(rekeyed.video.begin());
			entry.mapped().track = entry.key();
			entry.key() = "main";
			rekeyed.video.insert(std::move(entry));
			moq_source_subscribe_video(ctx, conn, rekeyed);
			CHECK(!conn->pending_video);
			video.coded = moq::Dimensions{(video.coded ? video.coded->width : 0) + 16, 16};
			audio.sample_rate += 1;
			moq_source_subscribe_video(ctx, conn, *snapshot);
			moq_source_subscribe_audio(ctx, conn, *snapshot);
			CHECK(conn->pending_video && conn->pending_audio);
		}
		destroySource(source);
	}
	report("reshaped rendition replaces decoder");

	// Renditions rank the way hang's `ranked()` does, whatever their names: video by enabled,
	// preference, coded area, then bitrate; audio by enabled, bitrate, sample rate, then channel
	// count. An unknown bitrate ranks below a known one, and exact ties keep name order.
	{
		Publisher publisher(relay, "obs/test");
		const auto snapshot = CatalogSnapshot(publisher);
		const auto base_video = snapshot.video.begin()->second;
		const auto base_audio = snapshot.audio.begin()->second;
		const auto names = [](const auto &ranked) {
			std::vector<std::string> out;
			for (const auto *entry : ranked)
				out.push_back(entry->first);
			return out;
		};
		const auto video = [&](bool enabled, int32_t preference, uint32_t width, uint32_t height,
				       std::optional<uint64_t> bitrate) {
			auto config = base_video;
			config.codec = "avc1.42c01e";
			config.enabled = enabled;
			config.preference = preference;
			config.coded = moq::Dimensions{width, height};
			config.bitrate = bitrate;
			return config;
		};
		std::unordered_map<std::string, moq::Video> videos = {
			{"a-disabled", video(false, 5, 1920, 1080, 9000000)},
			{"b-low", video(true, 0, 640, 360, 500000)},
			{"c-unknown-bitrate", video(true, 0, 1280, 720, std::nullopt)},
			{"d-tie", video(true, 0, 1280, 720, 2000000)},
			{"e-tie", video(true, 0, 1280, 720, 2000000)},
			// 65536x65536 wraps to 0 as a 32-bit area.
			{"f-huge", video(true, 0, 65536, 65536, 1)},
			{"g-preferred", video(true, 1, 320, 240, 100000)},
		};
		CHECK((names(moq_source_ranked_video(videos)) ==
		       std::vector<std::string>{"g-preferred", "f-huge", "d-tie", "e-tie", "c-unknown-bitrate", "b-low",
						"a-disabled"}));

		const auto audio = [&](bool enabled, std::optional<uint64_t> bitrate, uint32_t sample_rate,
				       uint32_t channel_count) {
			auto config = base_audio;
			config.codec = "opus";
			config.enabled = enabled;
			config.bitrate = bitrate;
			config.sample_rate = sample_rate;
			config.channel_count = channel_count;
			return config;
		};
		std::unordered_map<std::string, moq::Audio> audios = {
			{"a-disabled", audio(false, 512000, 48000, 2)},
			{"b-unknown-bitrate", audio(true, std::nullopt, 48000, 2)},
			{"c-low", audio(true, 64000, 48000, 2)},
			{"d-mono", audio(true, 128000, 48000, 1)},
			{"e-slow", audio(true, 128000, 44100, 2)},
			{"f-stereo", audio(true, 128000, 48000, 2)},
		};
		CHECK((names(moq_source_ranked_audio(audios)) ==
		       std::vector<std::string>{"f-stereo", "d-mono", "e-slow", "c-low", "b-unknown-bitrate",
						"a-disabled"}));

		// Only enabled renditions are candidates.
		CHECK((names(moq_source_candidates(moq_source_ranked_audio(audios))) ==
		       std::vector<std::string>{"f-stereo", "d-mono", "e-slow", "c-low", "b-unknown-bitrate"}));
		for (auto &entry : audios)
			entry.second.enabled = false;
		CHECK(moq_source_candidates(moq_source_ranked_audio(audios)).empty());
	}
	report("renditions rank like hang");

	// A disabled rendition is never chosen while an enabled one is available, and an
	// undecodable top rendition (a codec nothing decodes, a profile or layout this platform's
	// moq-audio does not decode, or a channel count OBS has no layout for) falls through to
	// the next playable one.
	{
		reset(relay.Url());
		Publisher publisher(relay, "obs/test");
		void *source = createSource();
		CHECK(publisher.WriteUntil([] { return g_output_frames > 0 && g_output_audio > 0; }));
		auto *ctx = static_cast<moq_source *>(source);
		FreezeCatalog(ctx, publisher);
		auto snapshot = CatalogSnapshot(publisher);
		const auto video_id = snapshot.video.begin()->first;
		const auto audio_id = snapshot.audio.begin()->first;
		auto video = snapshot.video.begin()->second;
		auto audio = snapshot.audio.begin()->second;
		video.track = video_id;
		audio.track = audio_id;

		moq::Catalog catalog = snapshot;
		catalog.video.clear();
		catalog.audio.clear();
		// Disabled, yet it sorts first by name and outranks everything else.
		auto disabled_video = video;
		disabled_video.enabled = false;
		disabled_video.preference = 10;
		catalog.video.emplace("a", disabled_video);
		auto vp9_video = video;
		vp9_video.codec = "vp09.00.10.08";
		vp9_video.preference = 6;
		catalog.video.emplace("vp9", vp9_video);
		auto bogus_video = video;
		bogus_video.codec = "bogus";
		bogus_video.preference = 5;
		catalog.video.emplace("b", bogus_video);
		// A new shape, so choosing it starts a replacement rather than keeping the playing track.
		auto playable_video = video;
		playable_video.coded = moq::Dimensions{(video.coded ? video.coded->width : 0) + 16, 16};
		catalog.video.emplace("c", playable_video);

		auto disabled_audio = audio;
		disabled_audio.enabled = false;
		disabled_audio.bitrate = 10000000;
		catalog.audio.emplace("a", disabled_audio);
		// FLAC: off Apple platforms nothing decodes it, and AudioToolbox refuses it without the
		// STREAMINFO description this rendition lacks.
		auto flac_audio = audio;
		flac_audio.codec = "flac";
		flac_audio.bitrate = 6000000;
		catalog.audio.emplace("flac", flac_audio);
#if !defined(__APPLE__)
		// HE-AAC by name with no AudioSpecificConfig: AudioToolbox synthesizes one on Apple
		// platforms, and elsewhere no decoder opens it.
		auto he_aac_audio = audio;
		he_aac_audio.codec = "mp4a.40.5";
		he_aac_audio.description.reset();
		he_aac_audio.bitrate = 5500000;
		catalog.audio.emplace("he-aac", he_aac_audio);
#endif
		// A recognized codec with a malformed description is also a setup refusal.
		auto malformed_audio = audio;
		malformed_audio.description = std::vector<uint8_t>{};
		malformed_audio.bitrate = 5600000;
		catalog.audio.emplace("malformed", malformed_audio);
		// AAC-LC by name, but its description declares AAC Main, which moq-audio refuses.
		auto main_aac_audio = audio;
		main_aac_audio.codec = "mp4a.40.2";
		main_aac_audio.description = std::vector<uint8_t>{0x09, 0x90};
		main_aac_audio.bitrate = 5400000;
		catalog.audio.emplace("main-aac", main_aac_audio);
		// Two bytes can still be malformed: this ASC promises a missing explicit sample rate.
		auto truncated_aac_audio = audio;
		truncated_aac_audio.codec = "mp4a.40.2";
		truncated_aac_audio.description = std::vector<uint8_t>{0x17, 0x90};
		truncated_aac_audio.bitrate = 5450000;
		catalog.audio.emplace("truncated-aac", truncated_aac_audio);
		// Seven-channel AAC-LC: OBS places it on 7.1, but with no description and no
		// channelConfiguration for seven channels, no decoder opens it.
		auto surround_aac_audio = audio;
		surround_aac_audio.codec = "mp4a.40.2";
		surround_aac_audio.description.reset();
		surround_aac_audio.channel_count = 7;
		surround_aac_audio.bitrate = 5200000;
		catalog.audio.emplace("surround-aac", surround_aac_audio);
		auto unplaceable_audio = audio;
		unplaceable_audio.channel_count = 9;
		unplaceable_audio.bitrate = 5000000;
		catalog.audio.emplace("b", unplaceable_audio);
		auto playable_audio = audio;
		playable_audio.sample_rate += 1;
		catalog.audio.emplace("c", playable_audio);

		{
			std::lock_guard<std::mutex> lock(ctx->mutex);
			const auto &conn = ctx->connection;
			moq_source_subscribe_video(ctx, conn, catalog);
			moq_source_subscribe_audio(ctx, conn, catalog);
			CHECK(conn->pending_video && conn->pending_video->id == "vp9");
			// Selection continues asynchronously when setup refuses a rendition.
			// The playing tracks stay until the replacement delivers.
			CHECK(conn->video && conn->video->id == video_id);
			CHECK(conn->audio && conn->audio->id == audio_id);
		}
		CHECK(publisher.WriteUntil([&] {
			std::lock_guard<std::mutex> lock(ctx->mutex);
			const auto &conn = ctx->connection;
			return conn->video && conn->video->id == "c" && conn->audio && conn->audio->id == "c";
		}));
		destroySource(source);
	}
	report("disabled and undecodable renditions fall through");

	// With every rendition disabled, the section is handled like an absent one, even the
	// rendition the source plays.
	{
		reset(relay.Url());
		Publisher publisher(relay, "obs/test");
		void *source = createSource();
		CHECK(publisher.WriteUntil([] { return g_output_frames > 0 && g_output_audio > 0; }));
		auto snapshot = CatalogSnapshot(publisher);
		auto *ctx = static_cast<moq_source *>(source);
		for (auto &entry : snapshot.video)
			entry.second.enabled = false;
		for (auto &entry : snapshot.audio)
			entry.second.enabled = false;
		const int blanks = g_blank_calls;
		{
			std::lock_guard<std::mutex> lock(ctx->mutex);
			const auto &conn = ctx->connection;
			moq_source_subscribe_video(ctx, conn, snapshot);
			moq_source_subscribe_audio(ctx, conn, snapshot);
			CHECK(!conn->video && !conn->pending_video);
			CHECK(!conn->audio && !conn->pending_audio);
		}
		CHECK(g_blank_calls > blanks);
		destroySource(source);
	}
	report("an all-disabled section clears the playing rendition");

	// A new rendition that has not delivered a picture cannot stop the old track, a
	// metadata-only update keeps it waiting, and its first decoded picture takes over.
	{
		reset(relay.Url());
		Publisher publisher(relay, "obs/test");
		void *source = createSource();
		auto *ctx = static_cast<moq_source *>(source);
		CHECK(publisher.WriteUntil([] { return g_output_frames > 0; }));
		FreezeCatalog(ctx, publisher);
		auto replacement = Publisher::VideoTrack(publisher.broadcast, "!replacement");
		const auto preferring = CatalogPreferring(publisher, "!replacement");
		DeliverCatalog(ctx, preferring);
		CHECK(publisher.WriteUntil([&] { return ReadsVideo(ctx); }));
		const int frames = g_output_frames;
		CHECK(publisher.WriteUntil([&] { return g_output_frames >= frames + 10; }));
		{
			std::lock_guard lock(ctx->mutex);
			auto pending = ctx->connection->pending_video;
			CHECK(pending != nullptr);
			auto snapshot = preferring;
			snapshot.video.at("!replacement").label = "relabeled";
			moq_source_subscribe_video(ctx, ctx->connection, snapshot);
			CHECK(ctx->connection->pending_video == pending);
		}
		uint64_t replacement_us = 1'000'000'000;
		CHECK(publisher.WriteUntil([&] {
			replacement_us += 20'000;
			TestOk(replacement->write_frame(moq::Frame{BLUE[0], Micros(replacement_us)}),
			       "replacement frame");
			return g_last_timestamp >= 1'000'000'000'000;
		}));
		{
			std::lock_guard lock(ctx->mutex);
			CHECK(ctx->connection->video && ctx->connection->video->id == "!replacement");
		}
		destroySource(source);
	}
	report("replacement waits for first picture");

	// A same-publisher rendition can join with media that overlaps the old video by more than
	// OBS's resync threshold, including after a failed track. Keep the shared publisher clock.
	for (bool failed : {false, true}) {
		reset(relay.Url());
		Publisher publisher(relay, "obs/test", true, true, 6'000'000);
		auto *ctx = static_cast<moq_source *>(createSource());
		CHECK(publisher.WriteUntil([] { return g_output_frames && g_output_audio; }));
		FreezeCatalog(ctx, publisher);
		moq::VideoInit init{};
		init.format = moq::VideoFormat::h264();
		init.data = BLUE_INIT;
		auto replacement =
			TestOk(moq::MediaTrackProducer::video(publisher.broadcast,
							      moq::MediaTarget::kNamed{std::string("!overlap")}, init),
			       "overlap replacement");
		if (failed) {
			std::lock_guard lock(ctx->mutex);
			auto conn = ctx->connection;
			moq_source_fail_video(ctx, conn, conn->video);
			CHECK(!conn->video && conn->audio);
		}
		DeliverCatalog(ctx, CatalogPreferring(publisher, "!overlap"));
		CHECK(WaitFor([&] {
			std::lock_guard lock(ctx->mutex);
			const auto &pending = ctx->connection->pending_video;
			return pending && pending->video_consumer;
		}));
		const uint64_t before = g_last_timestamp;
		const uint64_t live = before / 1000 + 1'000'000;
		TestOk(replacement->write_frame(moq::Frame{BLUE[0], Micros(live - 4'000'000)}),
		       "overlap replacement frame");
		CHECK(WaitFor([&] {
			std::lock_guard lock(ctx->mutex);
			return ctx->connection->video && ctx->connection->video->id == "!overlap";
		}));
		CHECK(g_last_timestamp > before);
		TestOk(replacement->write_frame(moq::Frame{BLUE[0], Micros(live)}), "live replacement frame");
		CHECK(WaitFor([&] { return g_last_timestamp == live * 1000; }));
		destroySource(ctx);
	}
	report("same-publisher video overlap keeps the shared clock through replacement and recovery");

	// A keyframe that does not decode is no proof the replacement plays: the old track keeps
	// playing, and no picture of the replacement's reaches OBS.
	{
		reset(relay.Url());
		Publisher publisher(relay, "obs/test");
		void *source = createSource();
		auto *ctx = static_cast<moq_source *>(source);
		CHECK(publisher.WriteUntil([] { return g_output_frames > 0 && g_output_audio > 0; }));
		std::weak_ptr<Track> playing;
		{
			std::lock_guard<std::mutex> lock(ctx->mutex);
			playing = ctx->connection->video;
		}
		FreezeCatalog(ctx, publisher);
		auto replacement = Publisher::VideoTrack(publisher.broadcast, "!replacement", TestH264Init());
		DeliverCatalog(ctx, CatalogPreferring(publisher, "!replacement"));
		CHECK(publisher.WriteUntil([&] { return ReadsVideo(ctx); }));
		// Parameter sets the importer accepts as a keyframe, then a slice no decoder can read.
		uint64_t replacement_us = 1'000'000'000;
		const int frames = g_output_frames;
		CHECK(publisher.WriteUntil([&] {
			replacement_us += 20'000;
			TestOk(replacement->write_frame(moq::Frame{TestH264Keyframe(), Micros(replacement_us)}),
			       "replacement frame");
			return g_output_frames >= frames + 10;
		}));
		{
			std::lock_guard<std::mutex> lock(ctx->mutex);
			CHECK(!playing.expired() && ctx->connection->video == playing.lock());
		}
		const auto timestamps = videoTimestamps();
		CHECK(std::none_of(timestamps.begin(), timestamps.end(),
				   [](uint64_t ns) { return ns >= 1'000'000'000'000; }));
		destroySource(source);
	}
	report("undecodable replacement preserves playback");

	// Any setup failure tries the next ranked rendition, not only a decoder's refusal: here
	// the preferred rendition names a track the publisher never made.
	{
		reset(relay.Url());
		Publisher publisher(relay, "obs/test");
		void *source = createSource();
		auto *ctx = static_cast<moq_source *>(source);
		CHECK(publisher.WriteUntil([] { return g_output_frames > 0; }));
		FreezeCatalog(ctx, publisher);
		auto catalog = CatalogSnapshot(publisher);
		const auto video_id = catalog.video.begin()->first;
		const auto video = catalog.video.begin()->second;
		catalog.video.clear();
		auto missing = video;
		missing.preference = 2;
		catalog.video.emplace("!unavailable", missing);
		// A new shape, so choosing it starts a replacement rather than keeping the playing track.
		auto playable = video;
		playable.track = video_id;
		playable.preference = 1;
		playable.coded = moq::Dimensions{(video.coded ? video.coded->width : 0) + 16, 16};
		catalog.video.emplace("c", playable);
		DeliverCatalog(ctx, catalog);
		CHECK(publisher.WriteUntil([&] {
			std::lock_guard<std::mutex> lock(ctx->mutex);
			return ctx->connection->video && ctx->connection->video->id == "c";
		}));
		destroySource(source);
	}
	report("a refused subscription falls through to the next rendition");

	// A candidate whose decoder opened but whose stream then fails before a picture (as NVDEC
	// refuses a 10-bit stream at its first sequence header) gives way to the next ranked
	// rendition, as a setup failure does. The failure is delivered while the candidate's read
	// is idle, since backends differ in which bad streams they refuse.
	{
		reset(relay.Url());
		Publisher publisher(relay, "obs/test");
		void *source = createSource();
		auto *ctx = static_cast<moq_source *>(source);
		CHECK(publisher.WriteUntil([] { return g_output_frames > 0; }));
		FreezeCatalog(ctx, publisher);
		auto bad = Publisher::VideoTrack(publisher.broadcast, "!bad");
		auto good = Publisher::VideoTrack(publisher.broadcast, "!good");
		auto catalog = CatalogSnapshot(publisher);
		catalog.video.at("!bad").preference = 2;
		catalog.video.at("!good").preference = 1;
		DeliverCatalog(ctx, catalog);
		CHECK(publisher.WriteUntil([&] {
			std::lock_guard<std::mutex> lock(ctx->mutex);
			const auto &pending = ctx->connection->pending_video;
			return pending && pending->id == "!bad" && pending->video_consumer;
		}));
		{
			std::lock_guard<std::mutex> lock(ctx->mutex);
			auto conn = ctx->connection;
			auto candidate = conn->pending_video;
			moq_source_on_video_read(ctx, conn, candidate,
						 moq::unexpected(moq::Error(moq::Error::kVideo{"refused stream"})));
			CHECK(conn->pending_video && conn->pending_video->id == "!good");
		}
		uint64_t candidate_us = 1'000'000'000;
		CHECK(publisher.WriteUntil([&] {
			candidate_us += 20'000;
			TestOk(good->write_frame(moq::Frame{BLUE[0], Micros(candidate_us)}), "good frame");
			std::lock_guard<std::mutex> lock(ctx->mutex);
			return ctx->connection->video && ctx->connection->video->id == "!good";
		}));
		{
			std::lock_guard lock(ctx->mutex);
			auto conn = ctx->connection;
			CHECK(conn->retry_video.due != Clock::time_point::max());
			conn->catalog_snapshot = catalog;
			conn->retry_video.due = Clock::now();
			moq_source_arm(ctx);
		}
		CHECK(WaitFor([&] {
			std::lock_guard lock(ctx->mutex);
			auto conn = ctx->connection;
			return conn->video && conn->video->id == "!good" && conn->pending_video &&
			       conn->pending_video->id == "!bad" && conn->pending_video->video_consumer;
		}));
		TestOk(bad->write_frame(moq::Frame{BLUE[0], Micros(candidate_us + 20'000)}), "recovered frame");
		CHECK(WaitFor([&] {
			std::lock_guard lock(ctx->mutex);
			auto conn = ctx->connection;
			return conn->video && conn->video->id == "!bad" &&
			       conn->retry_video.due == Clock::time_point::max();
		}));
		destroySource(source);
	}
	report("a candidate failing after setup falls through to the next rendition");

	// Real catalog callbacks during backoff must still apply new tracks and removals.
	// Keep both failures in the snapshot so a refresh cannot silently retry either.
	{
		reset(relay.Url());
		Publisher publisher(relay, "obs/test");
		auto *ctx = static_cast<moq_source *>(createSource());
		CHECK(publisher.WriteUntil([] { return g_output_frames && g_output_audio; }));
		FreezeCatalog(ctx, publisher);
		auto catalog = CatalogSnapshot(publisher);
		const int blanks = g_blank_calls;
		{
			std::lock_guard lock(ctx->mutex);
			auto conn = ctx->connection;
			moq_source_fail_video(ctx, conn, conn->video);
			moq_source_fail_audio(ctx, conn, conn->audio);
			const auto video_due = conn->retry_video.due;
			const auto audio_due = conn->retry_audio.due;
			CHECK(video_due != Clock::time_point::max() && audio_due != Clock::time_point::max());
			auto deliver = [&] {
				moq_source_on_catalog(ctx, conn, std::optional<moq::Catalog>{catalog});
				conn->catalog_call.reset();
			};
			catalog.video.begin()->second.label = "renamed";
			deliver();
			CHECK(!conn->pending_video && !conn->pending_audio);
			CHECK(conn->retry_video.due == video_due && conn->retry_audio.due == audio_due);
			catalog.video.emplace("new-video", catalog.video.begin()->second);
			catalog.audio.emplace("new-audio", catalog.audio.begin()->second);
			deliver();
			CHECK(conn->pending_video && conn->pending_video->id == "new-video");
			CHECK(conn->pending_audio && conn->pending_audio->id == "new-audio");
			CHECK(conn->retry_video.due == video_due && conn->retry_audio.due == audio_due);
			CHECK(g_blank_calls == blanks);
			catalog.video.clear();
			catalog.audio.clear();
			deliver();
			CHECK(!conn->pending_video && !conn->pending_audio);
			CHECK(conn->retry_video.due == Clock::time_point::max());
			CHECK(conn->retry_audio.due == Clock::time_point::max());
			CHECK(g_blank_calls == blanks + 1);
		}
		destroySource(ctx);
	}
	report("catalog changes apply during backoff without retrying unchanged failures");

	// Once a rendition has failed, a metadata-only catalog update keeps the fallback that is
	// waiting for its first picture instead of starting over at the failed one.
	{
		reset(relay.Url());
		Publisher publisher(relay, "obs/test");
		void *source = createSource();
		auto *ctx = static_cast<moq_source *>(source);
		CHECK(publisher.WriteUntil([] { return g_output_frames > 0; }));
		FreezeCatalog(ctx, publisher);
		auto replacement = Publisher::VideoTrack(publisher.broadcast, "!replacement");
		auto catalog = CatalogPreferring(publisher, "!replacement");
		auto vp9 = catalog.video.at("!replacement");
		vp9.codec = "vp09.00.10.08";
		vp9.preference = 2;
		catalog.video.emplace("vp9", vp9);
		DeliverCatalog(ctx, catalog);
		CHECK(publisher.WriteUntil([&] {
			std::lock_guard<std::mutex> lock(ctx->mutex);
			const auto &pending = ctx->connection->pending_video;
			return pending && pending->id == "!replacement" && pending->video_consumer;
		}));
		{
			std::lock_guard<std::mutex> lock(ctx->mutex);
			const auto waiting = ctx->connection->pending_video;
			auto relabeled = catalog;
			relabeled.video.at("!replacement").label = "relabeled";
			relabeled.video.at("vp9").label = "relabeled";
			moq_source_subscribe_video(ctx, ctx->connection, relabeled);
			CHECK(ctx->connection->pending_video == waiting);
		}
		uint64_t replacement_us = 1'000'000'000;
		CHECK(publisher.WriteUntil([&] {
			replacement_us += 20'000;
			TestOk(replacement->write_frame(moq::Frame{BLUE[0], Micros(replacement_us)}),
			       "replacement frame");
			return g_last_timestamp >= 1'000'000'000'000;
		}));
		{
			std::lock_guard<std::mutex> lock(ctx->mutex);
			CHECK(ctx->connection->video && ctx->connection->video->id == "!replacement");
		}
		destroySource(source);
	}
	report("a metadata-only update keeps the pending fallback");
}

void TestRecovery()
{
	TestRelay relay;
	// A picture the decoder refuses on the playing track costs only that picture: moq-video
	// reads on past it, and so does the source. The failure is delivered in place of the read
	// in flight, since backends differ in which bad streams they refuse.
	{
		reset(relay.Url());
		Publisher publisher(relay, "obs/test");
		void *source = createSource();
		auto *ctx = static_cast<moq_source *>(source);
		CHECK(publisher.WriteUntil([] { return g_output_frames > 0; }));
		std::weak_ptr<Track> playing;
		{
			std::lock_guard<std::mutex> lock(ctx->mutex);
			auto conn = ctx->connection;
			auto active = conn->video;
			CHECK(active != nullptr);
			playing = active;
			// Cancel the read in flight, so only the source's own next read can deliver.
			active->call.reset();
			moq_source_on_video_read(
				ctx, conn, active,
				moq::unexpected(moq::Error(moq::Error::kVideo{"refused access unit"})));
			CHECK(conn->video == active && active->refused && active->call.has_value());
		}
		const int frames = g_output_frames;
		CHECK(publisher.WriteUntil([&] {
			std::lock_guard<std::mutex> lock(ctx->mutex);
			auto active = playing.lock();
			return g_output_frames > frames && active && !active->refused;
		}));
		{
			std::lock_guard<std::mutex> lock(ctx->mutex);
			CHECK(!playing.expired() && ctx->connection->video == playing.lock());
		}
		destroySource(source);
	}
	report("a refused picture keeps the playing track");

	// A playing track that fails again before its next picture, as when the GPU loses the
	// decoder session, or that ends after a failure, as moq-mux reports a subscription's own
	// error once and then reads as ended, is released, its last picture staying on screen, and
	// its rendition subscribes afresh, so the fault does not freeze the source.
	for (bool ends : {false, true}) {
		reset(relay.Url());
		Publisher publisher(relay, "obs/test");
		void *source = createSource();
		auto *ctx = static_cast<moq_source *>(source);
		CHECK(publisher.WriteUntil([] { return g_output_frames > 0; }));
		std::weak_ptr<Track> failed;
		std::string id;
		const int blanks = g_blank_calls;
		// Real reads run on the source worker. Injecting from this thread could
		// retire the track while OBS copies a picture with the source lock released,
		// which correctly blanks that stale picture on return.
		CHECK(ctx->worker.Executor()([&] {
			std::lock_guard<std::mutex> lock(ctx->mutex);
			auto conn = ctx->connection;
			auto active = conn->video;
			CHECK(active != nullptr);
			failed = active;
			id = active->id;
			moq_source_on_video_read(ctx, conn, active,
						 moq::unexpected(moq::Error(moq::Error::kVideo{"track failed"})));
			CHECK(conn->video == active);
			if (ends)
				moq_source_on_video_read(ctx, conn, active, std::optional<moq::VideoRead>{});
			else
				moq_source_on_video_read(
					ctx, conn, active,
					moq::unexpected(moq::Error(moq::Error::kVideo{"decoder session lost"})));
			CHECK(!conn->video);
			CHECK(!conn->pending_video && conn->retry_video.due != Clock::time_point::max());
			conn->retry_video = {};
			for (auto &rendition : conn->video_renditions)
				rendition.failed = false;
			moq_source_select_video(ctx, conn);
			CHECK(conn->pending_video && conn->pending_video != active && conn->pending_video->id == id);
		}));
		Drain(ctx->worker);
		const int frames = g_output_frames;
		CHECK(publisher.WriteUntil([&] {
			std::lock_guard<std::mutex> lock(ctx->mutex);
			return g_output_frames > frames && ctx->connection->video && ctx->connection->video->id == id;
		}));
		CHECK(failed.expired());
		CHECK(g_blank_calls == blanks);
		destroySource(source);
		report(ends ? "a playing track that ends after a failure resubscribes its rendition"
			    : "a playing track that keeps failing resubscribes its rendition");
	}

	// A failure lasts only while the catalog lists the rendition unchanged, so the list stays
	// the catalog's size: one the publisher disables and enables again gets another try.
	{
		reset(relay.Url());
		Publisher publisher(relay, "obs/test");
		void *source = createSource();
		auto *ctx = static_cast<moq_source *>(source);
		CHECK(publisher.WriteUntil([] { return g_output_frames > 0; }));
		FreezeCatalog(ctx, publisher);
		auto catalog = CatalogSnapshot(publisher);
		auto late = catalog.video.begin()->second;
		late.preference = 2;
		catalog.video.emplace("!late", late);
		// The publisher has no such track yet, so the relay refuses it.
		DeliverCatalog(ctx, catalog);
		CHECK(WaitFor([&] {
			std::lock_guard<std::mutex> lock(ctx->mutex);
			const auto &renditions = ctx->connection->video_renditions;
			return !ctx->connection->pending_video && renditions.front().id == "!late" &&
			       renditions.front().failed;
		}));
		{
			std::lock_guard<std::mutex> lock(ctx->mutex);
			moq_source_subscribe_video(ctx, ctx->connection, catalog);
			CHECK(!ctx->connection->pending_video);
		}
		auto track = Publisher::VideoTrack(publisher.broadcast, "!late");
		auto disabled = catalog;
		disabled.video.at("!late").enabled = false;
		DeliverCatalog(ctx, disabled);
		{
			std::lock_guard<std::mutex> lock(ctx->mutex);
			CHECK(ctx->connection->video_renditions.size() == catalog.video.size() - 1);
		}
		DeliverCatalog(ctx, catalog);
		uint64_t late_us = 1'000'000'000;
		CHECK(publisher.WriteUntil([&] {
			late_us += 20'000;
			TestOk(track->write_frame(moq::Frame{BLUE[0], Micros(late_us)}), "late frame");
			std::lock_guard<std::mutex> lock(ctx->mutex);
			return ctx->connection->video && ctx->connection->video->id == "!late";
		}));
		destroySource(source);
	}
	report("a rendition disabled and enabled again gets another try");

	// A failed audio rendition gets another try once its bitrate changes, which PCM's decoder
	// checks, and stays skipped while listed unchanged.
	{
		reset(relay.Url());
		Publisher publisher(relay, "obs/test");
		void *source = createSource();
		auto *ctx = static_cast<moq_source *>(source);
		CHECK(publisher.WriteUntil([] { return g_output_audio > 0; }));
		FreezeCatalog(ctx, publisher);
		auto catalog = CatalogSnapshot(publisher);
		auto missing = catalog.audio.begin()->second;
		missing.bitrate = UINT64_MAX - 1;
		catalog.audio.emplace("!missing", missing);
		DeliverCatalog(ctx, catalog);
		CHECK(WaitFor([&] {
			std::lock_guard<std::mutex> lock(ctx->mutex);
			const auto &renditions = ctx->connection->audio_renditions;
			return !ctx->connection->pending_audio && renditions.front().id == "!missing" &&
			       renditions.front().failed;
		}));
		{
			std::lock_guard<std::mutex> lock(ctx->mutex);
			moq_source_subscribe_audio(ctx, ctx->connection, catalog);
			CHECK(!ctx->connection->pending_audio);
			auto corrected = catalog;
			corrected.audio.at("!missing").bitrate = UINT64_MAX;
			moq_source_subscribe_audio(ctx, ctx->connection, corrected);
			CHECK(ctx->connection->pending_audio && ctx->connection->pending_audio->id == "!missing");
		}
		destroySource(source);
	}
	report("a failed audio rendition gets another try when its bitrate changes");

	// An audio replacement whose packets moq-audio refuses never takes over, and one that
	// fails is dropped; the current audio keeps playing through both.
	{
		reset(relay.Url());
		Publisher publisher(relay, "obs/test");
		void *source = createSource();
		CHECK(publisher.WriteUntil([] { return g_output_audio > 0; }));
		auto *ctx = static_cast<moq_source *>(source);
		std::weak_ptr<Track> active;
		{
			std::lock_guard<std::mutex> lock(ctx->mutex);
			active = ctx->connection->audio;
		}
		FreezeCatalog(ctx, publisher);
		moq::AudioInit init{};
		init.format = moq::AudioFormat::opus();
		init.data = TestOpusHead();
		auto replacement = TestOk(
			moq::MediaTrackProducer::audio(publisher.broadcast,
						       moq::MediaTarget::kNamed{std::string("!replacement")}, init),
			"replacement audio");
		DeliverCatalog(ctx, CatalogPreferring(publisher, "!replacement"));
		std::weak_ptr<Track> candidate;
		CHECK(publisher.WriteUntil([&] {
			std::lock_guard<std::mutex> lock(ctx->mutex);
			const auto &pending = ctx->connection->pending_audio;
			if (!pending)
				return false;
			candidate = pending;
			std::lock_guard<std::mutex> failure_lock(g_candidate_mutex);
			g_candidate = {candidate, false};
			return true;
		}));
		// Each cut opens a group, so each retry starts later than the last. The decoder
		// reports the track error when the producer is released after the malformed groups.
		const int before_bad = g_output_audio;
		uint64_t bad_us = 1'000'000'000;
		CHECK(publisher.WriteUntil([&] {
			TestOk(replacement->write_frame(moq::Frame{BAD_OPUS, Micros(bad_us)}), "replacement frame");
			TestOk(replacement->cut(), "replacement audio cut");
			bad_us += 20'000;
			return g_output_audio >= before_bad + 3;
		}));
		replacement.reset();
		CHECK(publisher.WriteUntil([&] {
			std::lock_guard<std::mutex> lock(g_candidate_mutex);
			return g_candidate.failed && candidate.expired();
		}));
		{
			std::lock_guard<std::mutex> lock(ctx->mutex);
			auto playing = active.lock();
			CHECK(playing && ctx->connection->audio == playing);
		}
		const int audio = g_output_audio;
		CHECK(publisher.WriteUntil([&] { return g_output_audio >= audio + 3; }));
		CHECK(g_last_audio_timestamp < 1'000'000'000'000);
		destroySource(source);
	}
	report("failed audio candidate preserves playback");

	// A packet moq-audio refuses on the active audio track is dropped, and the track plays
	// on. A failure of the active track stops only that track; the pending replacement still
	// takes over without another catalog update.
	{
		reset(relay.Url());
		Publisher publisher(relay, "obs/test");
		void *source = createSource();
		auto *ctx = static_cast<moq_source *>(source);
		CHECK(publisher.WriteUntil([] { return g_output_audio > 0; }));
		FreezeCatalog(ctx, publisher);
		moq::AudioInit init{};
		init.format = moq::AudioFormat::opus();
		init.data = TestOpusHead();
		auto replacement = TestOk(
			moq::MediaTrackProducer::audio(publisher.broadcast,
						       moq::MediaTarget::kNamed{std::string("!replacement")}, init),
			"replacement audio");
		DeliverCatalog(ctx, CatalogPreferring(publisher, "!replacement"));
		std::shared_ptr<Track> pending;
		CHECK(WaitFor([&] {
			std::lock_guard<std::mutex> lock(ctx->mutex);
			pending = ctx->connection->pending_audio;
			return pending != nullptr;
		}));
		// Right after the last good packet, so moq-audio has no hole to conceal between the two.
		TestOk(publisher.audio->write_frame(moq::Frame{BAD_OPUS, Micros(publisher.Last() + 20'000)}),
		       "malformed frame");
		TestOk(publisher.audio->write_frame(moq::Frame{BAD_OPUS, Micros(publisher.Last() + 40'000)}),
		       "malformed frame");
		TestOk(publisher.audio->cut(), "malformed cut");
		const int audio = g_output_audio;
		TestOk(publisher.audio->write_frame(moq::Frame{{0xfc, 0xff, 0xfe}, Micros(publisher.Last() + 20'000)}),
		       "good frame");
		TestOk(publisher.audio->cut(), "good cut");
		CHECK(WaitFor([&] { return g_output_audio > audio; }));
		publisher.audio.reset();
		CHECK(WaitFor([&] {
			std::lock_guard<std::mutex> lock(ctx->mutex);
			return !ctx->connection->audio;
		}));
		{
			std::lock_guard<std::mutex> lock(ctx->mutex);
			CHECK(ctx->connection->pending_audio == pending);
		}
		pending.reset();
		uint64_t timestamp_us = 1'000'000'000;
		CHECK(WaitFor([&] {
			TestOk(replacement->write_frame(moq::Frame{{0xfc, 0xff, 0xfe}, Micros(timestamp_us)}),
			       "replacement frame");
			TestOk(replacement->cut(), "replacement audio cut");
			timestamp_us += 20'000;
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
			return g_last_audio_timestamp >= 1'000'000'000'000;
		}));
		destroySource(source);
	}
	report("failed active audio keeps pending replacement");

	// A decoded frame that is not whole samples of the track's layout fails the track rather
	// than reaching OBS.
	{
		reset(relay.Url());
		Publisher publisher(relay, "obs/test");
		void *source = createSource();
		CHECK(publisher.WriteUntil([] { return g_output_audio > 0; }));
		auto *ctx = static_cast<moq_source *>(source);
		{
			std::lock_guard<std::mutex> lock(ctx->mutex);
			auto conn = ctx->connection;
			auto active = conn->audio;
			CHECK(active != nullptr);
			obs_source_audio audio = {};
			moq::expected<std::optional<moq::AudioRead>> misaligned(
				moq::AudioRead::kFrame{moq::AudioFrame{Micros(1), {0, 0, 0}}});
			CHECK(!moq_source_on_audio_read(ctx, conn, active, misaligned, audio));
			CHECK(!conn->audio);
		}
		destroySource(source);
	}
	report("misaligned audio frame stops the track");

	// The public publishing wrapper cannot author a sibling-reference catalog, so deliver
	// that snapshot directly; resolution and subscription still cross the real relay.
	for (bool sibling : {false, true}) {
		reset(relay.Url());
		Publisher publisher(relay, "obs/test");
		void *source = createSource();
		CHECK(publisher.WriteUntil([] { return g_output_frames > 0; }));
		auto consumer = TestOk(publisher.broadcast->consume(), "local broadcast consumer");
		auto catalogs = TestOk(moq::MediaCatalogConsumer::subscribe(consumer, {}).get(), "local catalog");
		auto snapshot = TestOk(catalogs->next().get(), "catalog snapshot");
		CHECK(snapshot.has_value());
		auto config = snapshot->video.begin()->second;
		std::shared_ptr<moq::Route> hidden;
		if (sibling) {
			// A sibling without the rendition's track, hidden until announced.
			moq::RouteOptions options;
			options.hidden = true;
			hidden = TestOk(relay.origin->route("obs/hidden", options), "unannounced sibling");
			config.broadcast = "./hidden";
		}
		snapshot->video.clear();
		snapshot->video.emplace("!unavailable", config);
		auto *ctx = static_cast<moq_source *>(source);
		std::weak_ptr<Track> candidate;
		std::weak_ptr<Track> active;
		{
			std::lock_guard<std::mutex> lock(ctx->mutex);
			active = ctx->connection->video;
			moq_source_subscribe_video(ctx, ctx->connection, *snapshot);
			CHECK(ctx->connection->pending_video != nullptr);
			candidate = ctx->connection->pending_video;
			std::lock_guard<std::mutex> failure_lock(g_candidate_mutex);
			g_candidate = {candidate, false};
		}
		if (hidden) {
			// An unannounced sibling stays pending, without interrupting current playback.
			const int frames = g_output_frames;
			CHECK(publisher.WriteUntil([&] { return g_output_frames >= frames + 3; }));
			// A sibling without the track is a real subscription failure.
			TestOk(hidden->announce(), "announce the sibling");
		}
		CHECK(WaitFor([] {
			std::lock_guard<std::mutex> lock(g_candidate_mutex);
			return g_candidate.failed;
		}));
		{
			std::lock_guard<std::mutex> lock(ctx->mutex);
			auto playing = active.lock();
			CHECK(ctx->connection && playing && ctx->connection->video == playing);
			CHECK(candidate.expired());
		}
		const int frames = g_output_frames;
		CHECK(publisher.WriteUntil([&] { return g_output_frames >= frames + 3; }));
		destroySource(source);
		report(sibling ? "failed sibling subscription preserves playback"
			       : "rejected subscription preserves playback");
	}

	// A broadcast with no video rendition plays its audio and blanks the video.
	{
		reset(relay.Url());
		Publisher publisher(relay, "obs/test", false, true);
		// Before createSource, since the catalog may blank before it returns.
		const int blanks = g_blank_calls;
		void *source = createSource();
		CHECK(publisher.WriteUntil([] { return g_output_audio > 0; }));
		// One blank for dialing, at least one for the missing video.
		CHECK(g_blank_calls >= blanks + 2);
		CHECK(g_output_frames == 0);
		destroySource(source);
	}
	report("audio only");

	// A video track no picture of which decodes leaves the video blank, not half installed,
	// and the audio still plays.
	{
		reset(relay.Url());
		Publisher publisher(relay, "obs/test", false, true);
		auto video = Publisher::VideoTrack(publisher.broadcast, std::nullopt, TestH264Init());
		void *source = createSource();
		uint64_t video_us = 1'000'000;
		CHECK(publisher.WriteUntil([&] {
			video_us += 20'000;
			TestOk(video->write_frame(moq::Frame{TestH264Keyframe(), Micros(video_us)}), "write video");
			return g_output_audio > 10;
		}));
		CHECK(g_output_frames == 0);
		destroySource(source);
	}
	report("undecodable rendition");
}

void TestLifecycle()
{
	// Visibility is opt-in. A hidden source with the default setting still pulls so
	// scene cuts remain gap-free.
	{
		TestRelay relay;
		reset(relay.Url());
		ObsStub::source_showing = false;
		Publisher publisher(relay, "obs/test");
		void *source = createSource();
		CHECK(publisher.WriteUntil([] { return g_output_frames > 0 && g_output_audio > 0; }));
		const int frames = g_output_frames;
		g_info.hide(source);
		CHECK(publisher.WriteUntil([&] { return g_output_frames > frames; }));
		destroySource(source);
	}
	report("hidden source keeps pulling by default");

	// An opted-in source created hidden does not dial until OBS shows it.
	{
		TestRelay relay;
		reset(relay.Url());
		ObsStub::source_showing = false;
		obs_data_set_bool(&g_settings, "pause_when_hidden", true);
		Publisher publisher(relay, "obs/test");
		void *source = createSource();
		CHECK(relay.Accepted() == 0);
		{
			auto *ctx = static_cast<moq_source *>(source);
			std::lock_guard<std::mutex> lock(ctx->mutex);
			CHECK(!ctx->connection);
		}
		g_output_frames = 0;
		g_info.show(source);
		CHECK(publisher.WriteUntil([] { return g_output_frames > 0 && g_output_audio > 0; }));
		destroySource(source);
	}
	report("opt-in hidden source resumes on show");

	// Hiding a playing source drops media demand while keeping the session and catalog warm.
	{
		TestRelay relay;
		reset(relay.Url());
		obs_data_set_bool(&g_settings, "pause_when_hidden", true);
		Publisher publisher(relay, "obs/test");
		void *source = createSource();
		CHECK(publisher.WriteUntil([] { return g_output_frames > 0 && g_output_audio > 0; }));
		auto *ctx = static_cast<moq_source *>(source);
		std::shared_ptr<moq::Session> session;
		int accepted = relay.Accepted();
		const int blanks = g_blank_calls;
		{
			std::lock_guard<std::mutex> lock(ctx->mutex);
			session = ctx->connection->session;
		}
		g_info.hide(source);
		const int hidden_frames = g_output_frames;
		const int hidden_audio = g_output_audio;
		{
			std::lock_guard<std::mutex> lock(ctx->mutex);
			CHECK(ctx->connection && ctx->connection->session == session);
			CHECK(!ctx->connection->video && !ctx->connection->audio && !ctx->connection->viewer);
		}
		CHECK(g_blank_calls > blanks);
		g_info.show(source);
		CHECK(publisher.WriteUntil([&] {
			std::lock_guard<std::mutex> lock(ctx->mutex);
			return g_output_frames > hidden_frames && g_output_audio > hidden_audio &&
			       ctx->connection->viewer && ctx->connection->video && ctx->connection->audio &&
			       relay.Accepted() == accepted;
		}));
		destroySource(source);
	}
	report("hide keeps warm session and show resumes");

	// Toggling the setting while hidden resumes the same warm connection.
	{
		TestRelay relay;
		reset(relay.Url());
		obs_data_set_bool(&g_settings, "pause_when_hidden", true);
		Publisher publisher(relay, "obs/test");
		void *source = createSource();
		CHECK(publisher.WriteUntil([] { return g_output_frames > 0; }));
		auto *ctx = static_cast<moq_source *>(source);
		std::shared_ptr<moq::Session> session;
		{
			std::lock_guard<std::mutex> lock(ctx->mutex);
			session = ctx->connection->session;
		}
		g_info.hide(source);
		obs_data_set_bool(&g_settings, "pause_when_hidden", false);
		g_info.update(source, &g_settings);
		CHECK(publisher.WriteUntil([&] {
			std::lock_guard<std::mutex> lock(ctx->mutex);
			return ctx->connection && ctx->connection->session == session && ctx->connection->video &&
			       ctx->connection->audio;
		}));
		g_info.hide(source);
		obs_data_set_bool(&g_settings, "pause_when_hidden", true);
		g_info.update(source, &g_settings);
		{
			std::lock_guard<std::mutex> lock(ctx->mutex);
			CHECK(ctx->connection && !ctx->connection->video && !ctx->connection->audio &&
			      !ctx->connection->viewer);
		}
		g_info.show(source);
		destroySource(source);
	}
	report("hidden setting toggle resumes warm session");

	// Visibility can re-enter while the pause blank has released the source lock. The
	// resume must supersede the outer pause before it writes a stale hidden status.
	{
		TestRelay relay;
		reset(relay.Url());
		obs_data_set_bool(&g_settings, "pause_when_hidden", true);
		Publisher publisher(relay, "obs/test");
		void *source = createSource();
		CHECK(publisher.WriteUntil([] { return g_output_frames > 0; }));
		auto *ctx = static_cast<moq_source *>(source);
		const int frames = g_output_frames;
		g_on_blank = [&] {
			g_info.show(source);
		};
		g_info.hide(source);
		{
			std::lock_guard<std::mutex> lock(ctx->mutex);
			CHECK(ctx->status != "Paused (hidden)");
			CHECK(moq_source_should_pull(*ctx));
		}
		CHECK(publisher.WriteUntil([&] {
			std::lock_guard<std::mutex> lock(ctx->mutex);
			return g_output_frames > frames && ctx->connection && ctx->connection->video &&
			       ctx->connection->audio;
		}));
		CHECK(!g_on_blank);
		destroySource(source);
	}
	report("show during pause blank supersedes hidden status");

	// A failure's blank can likewise be re-entered by hide. The hide wins and must
	// prevent the failed connection from arming a reconnect timer or retry label.
	{
		TestRelay relay;
		reset(relay.Url());
		obs_data_set_bool(&g_settings, "pause_when_hidden", true);
		Publisher publisher(relay, "obs/test");
		void *source = createSource();
		CHECK(publisher.WriteUntil([] { return g_output_frames > 0; }));
		auto *ctx = static_cast<moq_source *>(source);
		const auto error = moq::Error::kTransport{"paused failure"};
		g_on_blank = [&] {
			g_info.hide(source);
		};
		{
			std::lock_guard<std::mutex> lock(ctx->mutex);
			moq_source_fail_locked(ctx, error);
			CHECK(ctx->status == "Paused (hidden)");
			CHECK(ctx->reconnect.due == Clock::time_point::max());
		}
		CHECK(!g_on_blank);
		destroySource(source);
	}
	report("hide during failure blank suppresses reconnect");

	// Catalog errors retain their warm-session retry while a re-entrant hide wins the
	// status update. This keeps the catalog current for the next show without claiming
	// that hidden media is being pulled.
	{
		TestRelay relay;
		reset(relay.Url());
		obs_data_set_bool(&g_settings, "pause_when_hidden", true);
		Publisher publisher(relay, "obs/test");
		void *source = createSource();
		CHECK(publisher.WriteUntil([] { return g_output_frames > 0; }));
		auto *ctx = static_cast<moq_source *>(source);
		std::shared_ptr<Connection> conn;
		{
			std::lock_guard<std::mutex> lock(ctx->mutex);
			conn = ctx->connection;
		}
		const auto error = moq::Error::kTransport{"catalog paused"};
		g_on_blank = [&] {
			g_info.hide(source);
		};
		{
			std::lock_guard<std::mutex> lock(ctx->mutex);
			moq_source_on_catalog(ctx, conn, moq::unexpected(error));
			CHECK(ctx->status == "Paused (hidden)");
			CHECK(conn->retry_catalog.due != Clock::time_point::max());
		}
		CHECK(!g_on_blank);
		conn.reset();
		destroySource(source);
	}
	report("hide during catalog blank preserves warm retry");

	// Showing while an explicit reconnect blanks a hidden source whose URL was cleared
	// must leave the visible source disconnected, rather than restoring the hidden label.
	{
		TestRelay relay;
		reset(relay.Url());
		obs_data_set_bool(&g_settings, "pause_when_hidden", true);
		Publisher publisher(relay, "obs/test");
		void *source = createSource();
		CHECK(publisher.WriteUntil([] { return g_output_frames > 0; }));
		auto *ctx = static_cast<moq_source *>(source);
		g_info.hide(source);
		{
			std::lock_guard<std::mutex> lock(ctx->mutex);
			ctx->url.clear();
			g_on_blank = [&] {
				g_info.show(source);
			};
			moq_source_reconnect(ctx);
			CHECK(ctx->status == "Disconnected");
			CHECK(!ctx->connection);
		}
		CHECK(!g_on_blank);
		destroySource(source);
	}
	report("show during cleared reconnect reports disconnected");

	// A session failure while paused does not redial until the next show.
	{
		TestRelay relay;
		reset(relay.Url());
		obs_data_set_bool(&g_settings, "pause_when_hidden", true);
		Publisher publisher(relay, "obs/test");
		void *source = createSource();
		CHECK(publisher.WriteUntil([] { return g_output_frames > 0; }));
		auto *ctx = static_cast<moq_source *>(source);
		g_info.hide(source);
		const int accepted = relay.Accepted();
		{
			std::lock_guard<std::mutex> lock(ctx->mutex);
			moq_source_fail_locked(ctx, moq::Error::kInternal{"paused failure"});
			CHECK(!ctx->connection);
			CHECK(ctx->status == "Paused (hidden)");
		}
		CHECK(relay.Accepted() == accepted);
		g_output_frames = 0;
		g_info.show(source);
		CHECK(publisher.WriteUntil([&] { return g_output_frames > 0; }));
		CHECK(relay.Accepted() > accepted);
		destroySource(source);
	}
	report("paused session failure reconnects on show");

	// Updating connection settings while paused discards the warm session and uses the
	// replacement settings on resume.
	{
		TestRelay relay;
		TestRelay replacement;
		reset(relay.Url());
		obs_data_set_bool(&g_settings, "pause_when_hidden", true);
		Publisher first(relay, "obs/test");
		Publisher second(replacement, "obs/other");
		void *source = createSource();
		CHECK(first.WriteUntil([] { return g_output_frames > 0; }));
		auto *ctx = static_cast<moq_source *>(source);
		g_info.hide(source);
		obs_data_set_string(&g_settings, "url", replacement.Url().c_str());
		obs_data_set_string(&g_settings, "broadcast", "obs/other");
		g_info.update(source, &g_settings);
		{
			std::lock_guard<std::mutex> lock(ctx->mutex);
			CHECK(!ctx->connection);
		}
		g_output_frames = 0;
		g_info.show(source);
		CHECK(second.WriteUntil([&] { return g_output_frames > 0; }));
		CHECK(relay.Accepted() == 1);
		destroySource(source);
	}
	report("paused settings update uses replacement on resume");

	// Another publisher identity taking over the path while the source plays, as a GOAWAY
	// drain's replacement session does, plays without a blank. The old identity keeps playing
	// until the new one delivers, and the new one keeps playing once the old one ends.
	{
		TestRelay relay;
		reset(relay.Url());
		auto first = std::make_unique<Publisher>(relay, "obs/test");
		void *source = createSource();
		CHECK(first->WriteUntil([] { return g_output_frames > 0 && g_output_audio > 0; }));
		const int blanks = g_blank_calls;
		auto *ctx = static_cast<moq_source *>(source);
		Publisher second(relay, "obs/test", true, true, 1'000'000'000);
		// The new identity's video candidate opens its own decoder while the old one still plays.
		CHECK(first->WriteUntil([&] {
			std::lock_guard<std::mutex> lock(ctx->mutex);
			const auto &pending = ctx->connection->pending_video;
			return pending && pending->identity == 2 && pending->video_consumer;
		}));
		int frames = g_output_frames;
		int audio = g_output_audio;
		CHECK(first->WriteUntil(
			[&] { return g_output_frames >= frames + 10 && g_output_audio >= audio + 10; }));
		CHECK(!PlaysFrom(source, 1'000'000'000));
		CHECK(second.WriteUntil([&] { return PlaysFrom(source, 1'000'000'000); }));
		first.reset();
		frames = g_output_frames;
		audio = g_output_audio;
		CHECK(second.WriteUntil(
			[&] { return g_output_frames >= frames + 10 && g_output_audio >= audio + 10; }));
		CHECK(g_blank_calls == blanks);
		{
			std::lock_guard<std::mutex> lock(ctx->mutex);
			const auto &conn = ctx->connection;
			CHECK(conn->video && conn->video->identity == 2 && !conn->pending_video);
		}
		destroySource(source);
	}
	report("follows a replacement identity");

	// A replacement identity whose catalog subscribe fails stops the old identity too, blanks,
	// and waits for the next identity.
	{
		TestRelay relay;
		reset(relay.Url());
		Publisher first(relay, "obs/test");
		void *source = createSource();
		CHECK(first.WriteUntil([] { return g_output_frames > 0 && g_output_audio > 0; }));
		const int blanks = g_blank_calls;
		// The relay cannot refuse a catalog, so deliver the failure once the replacement is
		// handed out; its own catalog never arrives, since it publishes no tracks.
		auto *ctx = static_cast<moq_source *>(source);
		Publisher broken(relay, "obs/test", false, false);
		CHECK(first.WriteUntil([&] {
			std::lock_guard<std::mutex> lock(ctx->mutex);
			return ctx->connection->identity == 2;
		}));
		{
			std::lock_guard<std::mutex> lock(ctx->mutex);
			CHECK(ctx->connection->video && ctx->connection->audio);
			moq_source_on_catalogs(ctx, ctx->connection,
					       moq::unexpected(moq::Error(moq::Error::kInternal{"catalog refused"})));
			CHECK(!ctx->connection->video && !ctx->connection->audio);
		}
		CHECK(g_blank_calls > blanks);
		Publisher third(relay, "obs/test", true, true, 1'000'000'000);
		CHECK(third.WriteUntil([&] { return PlaysFrom(source, 1'000'000'000); }));
		destroySource(source);
	}
	report("failed replacement catalog waits for the next identity");

	// A publisher that restarts, ending its broadcast before the new identity announces, plays
	// again once it returns.
	{
		TestRelay relay;
		reset(relay.Url());
		void *source = createSource();
		{
			Publisher first(relay, "obs/test");
			CHECK(first.WriteUntil([] { return g_output_frames > 0 && g_output_audio > 0; }));
		}
		Publisher second(relay, "obs/test", true, true, 1'000'000'000);
		CHECK(second.WriteUntil([&] { return PlaysFrom(source, 1'000'000'000); }));
		destroySource(source);
	}
	report("follows a publisher restart");

	// The relay dropping the session: the client reconnects, and the broadcast announced over
	// the new connect is another identity to play.
	{
		TestRelay relay;
		reset(relay.Url());
		Publisher publisher(relay, "obs/test");
		void *source = createSource();
		CHECK(publisher.WriteUntil([] { return g_output_frames > 0 && g_output_audio > 0; }));
		relay.DropSessions();
		CHECK(WaitFor([&] { return relay.Accepted() == 2; }));
		const int frames = g_output_frames;
		const int audio = g_output_audio;
		CHECK(publisher.WriteUntil(
			[&] { return g_output_frames >= frames + 10 && g_output_audio >= audio + 10; }));
		destroySource(source);
	}
	report("follows a session reconnect");

	// Changing the broadcast drops the old connection and plays the new one.
	{
		TestRelay relay;
		reset(relay.Url());
		Publisher first(relay, "obs/test");
		Publisher second(relay, "obs/other");
		void *source = createSource();
		CHECK(first.WriteUntil([] { return g_output_frames > 0; }));

		obs_data_set_string(&g_settings, "broadcast", "obs/other");
		const int blanks = g_blank_calls;
		g_info.update(source, &g_settings);
		CHECK(g_blank_calls > blanks);
		g_output_frames = 0;
		CHECK(second.WriteUntil([] { return g_output_frames > 0; }));
		destroySource(source);
	}
	report("settings change reconnects");

	// An empty broadcast name follows the unnamed broadcast, which a relay scopes to the URL's path.
	{
		TestRelay relay;
		reset(relay.Url(), "");
		Publisher publisher(relay, "");
		void *source = createSource();
		CHECK(publisher.WriteUntil([] { return g_output_frames > 0 && g_output_audio > 0; }));
		destroySource(source);
	}
	report("empty broadcast name plays the URL path");

	// Invalid settings disconnect and blank without dialing.
	{
		TestRelay relay;
		reset(relay.Url());
		Publisher publisher(relay, "obs/test");
		void *source = createSource();
		CHECK(publisher.WriteUntil([] { return g_output_frames > 0; }));
		obs_data_set_string(&g_settings, "url", "");
		const int blanks = g_blank_calls;
		g_info.update(source, &g_settings);
		CHECK(g_blank_calls == blanks + 1);
		auto *ctx = static_cast<moq_source *>(source);
		{
			// No connection is left to subscribe with, so later frames have nowhere to land.
			std::lock_guard<std::mutex> lock(ctx->mutex);
			CHECK(!ctx->connection);
		}
		// A frame the dropped connection already queued finds it gone and outputs nothing.
		const int frames = g_output_frames;
		Drain(ctx->worker);
		CHECK(g_output_frames == frames);
		destroySource(source);
	}
	report("invalid settings disconnect");

	// A connect that fails blanks the source and leaves nothing pending.
	{
		reset(BAD_URL);
		const int blanks = g_blank_calls;
		void *source = createSource();
		auto *ctx = static_cast<moq_source *>(source);
		// The failure may land before createSource returns, so wait on its effect: it
		// drops the connection and blanks under the same lock.
		CHECK(WaitFor([&] {
			std::lock_guard<std::mutex> lock(ctx->mutex);
			return !ctx->connection;
		}));
		// One blank for dialing, one for the failure.
		CHECK(g_blank_calls == blanks + 2);
		destroySource(source);
	}
	report("connect failure");

	// Park the worker before dialing so it cannot process the connect result. Only
	// cancellation releases it: destroy must cancel before joining, then wait for
	// the running task to finish before returning.
	{
		TestRelay relay(false);
		reset("");
		void *source = createSource();
		auto *ctx = static_cast<moq_source *>(source);
		std::promise<void> started;
		std::promise<void> cancelled;
		auto cancellation = cancelled.get_future();
		std::atomic<bool> finished{false};
		// Bounded like WaitFor, so joining before cancelling fails instead of hanging.
		CHECK(ctx->worker.Executor()([&] {
			started.set_value();
			finished = cancellation.wait_for(std::chrono::seconds(10)) == std::future_status::ready;
		}));
		started.get_future().wait();

		obs_data_set_string(&g_settings, "url", relay.Url().c_str());
		g_info.update(source, &g_settings);
		{
			std::lock_guard<std::mutex> lock(ctx->mutex);
			auto &call = ctx->connection->session_call;
			CHECK(call.has_value());
			// Keep the real cancellation, observing when it returns without retaining
			// the Connection whose destruction must invoke it.
			auto pending = std::make_shared<moq::Continuation>(std::move(*call));
			call.emplace([pending, &cancelled] {
				pending->cancel();
				cancelled.set_value();
			});
		}
		destroySource(source);
		CHECK(finished);
	}
	report("destroy during connect");

	// Destroy while waiting for a broadcast that is never announced.
	{
		TestRelay relay;
		reset(relay.Url(), "obs/missing");
		void *source = createSource();
		auto *ctx = static_cast<moq_source *>(source);
		CHECK(WaitFor([&] {
			std::lock_guard<std::mutex> lock(ctx->mutex);
			return ctx->connection && ctx->connection->available_call.has_value();
		}));
		destroySource(source);
	}
	report("destroy waiting for the broadcast");

	// Destroy mid-stream, repeatedly, so frames are being decoded on the worker
	// while the source goes away.
	{
		TestRelay relay;
		Publisher publisher(relay, "obs/test");
		std::atomic<bool> writing{true};
		std::thread writer([&] {
			while (writing) {
				publisher.Write();
				std::this_thread::sleep_for(std::chrono::milliseconds(2));
			}
		});
		for (int round = 0; round < 10; round++) {
			reset(relay.Url());
			void *source = createSource();
			CHECK(WaitFor([] { return g_output_frames > 0; }));
			destroySource(source);
		}
		writing = false;
		writer.join();
	}
	report("destroy mid-stream");

	// The publisher ends the broadcast; the source keeps its last state and
	// tears down cleanly afterwards.
	{
		TestRelay relay;
		reset(relay.Url());
		void *source = createSource();
		auto *ctx = static_cast<moq_source *>(source);
		std::promise<void> offline;
		{
			Publisher publisher(relay, "obs/test");
			CHECK(publisher.WriteUntil([] { return g_output_frames > 0; }));
			// The source waits for the next identity, and re-arms that wait once it sees
			// this one go offline, replacing the call it holds now. Observe the replacement,
			// keeping the real cancellation.
			std::lock_guard<std::mutex> lock(ctx->mutex);
			auto &call = ctx->connection->available_call;
			CHECK(call.has_value());
			auto pending = std::make_shared<moq::Continuation>(std::move(*call));
			call.emplace([pending, &offline] {
				pending->cancel();
				offline.set_value();
			});
		}
		CHECK(offline.get_future().wait_for(std::chrono::seconds(10)) == std::future_status::ready);
		// On a lost re-arm, the destroy runs the replacement, so `offline` outlives it.
		destroySource(source);
	}
	report("broadcast ends");
}

} // namespace

int main(int argc, char **argv)
{
	ObsStub::on_log = recordFailure;
	ObsStub::on_text = [](const char *name, const char *label, obs_text_type type) {
		if (strcmp(name, "status") == 0 && type == OBS_TEXT_INFO)
			g_status = label;
	};
	register_moq_source();
	CHECK(g_registered);

	const int result = RunTestGroups(argc, argv,
					 {
						 {"settings", TestSettings},
						 {"playback", TestPlayback},
						 {"audio", TestAudio},
						 {"renditions", TestRenditions},
						 {"recovery", TestRecovery},
						 {"lifecycle", TestLifecycle},
					 });

	// Join moq-ffi's runtime threads as obs_module_unload does, or one that exited idle is
	// still unjoined at exit, which ThreadSanitizer reports as a leak.
	moq::shutdown();

	if (g_failures) {
		fprintf(stderr, "%d failure(s)\n", g_failures);
		return 1;
	}
	if (argc == 1)
		printf("all moq_source tests passed\n");
	return result;
}
