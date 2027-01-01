// SPDX-License-Identifier: GPL-2.0-or-later
//
// What the moq_source tests share: libobs stubs, video fixtures, a publisher, and the
// checks every scenario ends with. Include once per test binary. It includes the
// implementation, so MOQ_OBS_GRAPHICS picks which of its video sinks is under test.
#pragma once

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

// The body of each test binary's main().
inline int RunSourceTests(int argc, char **argv, std::initializer_list<TestGroup> groups)
{
	ObsStub::on_log = recordFailure;
	ObsStub::on_text = [](const char *name, const char *label, obs_text_type type) {
		if (strcmp(name, "status") == 0 && type == OBS_TEXT_INFO)
			g_status = label;
	};
	register_moq_source();
	CHECK(g_registered);

	const int result = RunTestGroups(argc, argv, groups);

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
