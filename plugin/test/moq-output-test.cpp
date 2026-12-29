// SPDX-License-Identifier: GPL-2.0-or-later
//
// Drives the real MoQOutput against stubbed libobs and the real moq-ffi, over a
// relay in the same process. Everything here is timing-sensitive in production:
// a connect or status result lands on the output's worker at a moment OBS does
// not choose, possibly during Start(), during a restart, during destruction, or
// racing a Stop(). The stubs record what OBS was told and when, and can hold an
// OBS call open so a test can drive the other side into it.
//
// Run with `just plugin test` (ThreadSanitizer) or `just plugin unit` (plain). This is not
// part of the plugin build.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <climits>
#include <cstdio>
#include <cstring>
#include <functional>
#include <future>
#include <stdexcept>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <obs.h>
#include <obs-module.h>

#include "moq-output.h"
#include "obs-stub.h"
#include "moq-test-group.h"
#include "moq-test-relay.h"
#include "moq-url.h"

// ------------------------------------------------------------- libobs stubs

namespace {
struct RecordedSignal {
	int code;
	std::string last_error;
	// Number of attempts to begin capture before OBS received the stop.
	int begin_capture_at;
};

// The plugin serializes its own signalling, but the tests read these from a
// different thread than the worker writes them, so the stubs carry their own
// lock. Always go through the helpers below.
std::mutex g_signals_mutex;
std::vector<RecordedSignal> g_signals;
std::string g_last_error;
std::atomic<int> g_begin_capture{0};
bool g_capture_ok = true;
bool g_missing_codec = false;
int g_initialize = 0;
std::atomic<int> g_output_refs{0};
std::atomic<bool> g_output_active{false};
// Signals that reached OBS after the output was destroyed, which is a use after free.
std::atomic<int> g_signals_after_destroy{0};
std::atomic<bool> g_destroyed{false};
signal_callback_t g_stop_callback = nullptr;
void *g_stop_data = nullptr;

std::string g_url;
std::string g_token;
std::string g_path;
obs_output_info g_info{};
const obs_encoder_t *g_unsupported = nullptr;
std::string g_rate_control = "CBR";
long long g_video_kbps = 8000, g_low_kbps = 2000, g_mid_kbps = 4000;
uint32_t g_encoder_caps = OBS_ENCODER_CAP_DYN_BITRATE;
// Every obs_encoder_update, as the encoder, the setting, and the kbps it was told.
using Update = std::tuple<obs_encoder_t *, std::string, long long>;
std::mutex g_updates_mutex;
std::vector<Update> g_updates;
// How many times Start() or a retune rewrote an encoder's settings.
std::atomic<int> g_update_calls{0};
obs_data::Values g_service_settings;
// Lets a test run something inside obs_output_signal_stop, standing in for a
// frontend that stops the output straight from the signal handler.
std::function<void()> g_on_signal;
std::function<void()> g_on_start;
// obs_output_set_last_error sits between deciding to report a failure and
// reporting it, so the stub announces that it is in that window and then holds
// it open. A test drives a concurrent Stop() into the gap: with signal_mutex held
// across the whole report the Stop() blocks, and without it the stale report
// lands after the stop, which is the bug.
std::atomic<bool> g_stall_last_error{false};
std::atomic<bool> g_in_report_window{false};

const std::vector<uint8_t> g_h264_init = TestH264Init();
const std::vector<uint8_t> g_opus_head = TestOpusHead();

obs_encoder_t *const VIDEO_ENCODER = reinterpret_cast<obs_encoder_t *>(0x2);
obs_encoder_t *const AUDIO_ENCODER = reinterpret_cast<obs_encoder_t *>(0x3);
// A second, 2 Mbps video encoder below VIDEO_ENCODER's 8 Mbps, while g_ladder is set.
obs_encoder_t *const LOW_ENCODER = reinterpret_cast<obs_encoder_t *>(0x5);
std::atomic<bool> g_ladder{false};
// A third, 4 Mbps video encoder between the two, while g_ladder and g_mid are set.
obs_encoder_t *const MID_ENCODER = reinterpret_cast<obs_encoder_t *>(0x6);
std::atomic<bool> g_mid{false};
// LOW_ENCODER has no headers yet, as an encoder that only has them after its first frame.
std::atomic<bool> g_low_headers_pending{false};
} // namespace

extern "C" {

obs_output_t *obs_output_get_ref(obs_output_t *output)
{
	if (output)
		g_output_refs++;
	return output;
}

void obs_output_release(obs_output_t *output)
{
	if (output)
		g_output_refs--;
}

obs_service_t *obs_output_get_service(const obs_output_t *)
{
	return reinterpret_cast<obs_service_t *>(0x1);
}

bool obs_output_can_begin_data_capture(const obs_output_t *, uint32_t)
{
	return true;
}

bool obs_output_active(const obs_output_t *)
{
	return g_output_active;
}

signal_handler_t *obs_output_get_signal_handler(const obs_output_t *)
{
	return reinterpret_cast<signal_handler_t *>(0x4);
}

void signal_handler_connect(signal_handler_t *, const char *signal, signal_callback_t callback, void *data)
{
	if (strcmp(signal, "stop") == 0) {
		g_stop_callback = callback;
		g_stop_data = data;
	}
}

void signal_handler_connect_ref(signal_handler_t *handler, const char *signal, signal_callback_t callback, void *data)
{
	signal_handler_connect(handler, signal, callback, data);
}

void signal_handler_disconnect(signal_handler_t *, const char *signal, signal_callback_t callback, void *data)
{
	if (strcmp(signal, "stop") == 0 && g_stop_callback == callback && g_stop_data == data) {
		g_stop_callback = nullptr;
		g_stop_data = nullptr;
	}
}

bool obs_output_initialize_encoders(obs_output_t *, uint32_t)
{
	g_initialize++;
	return true;
}

const char *obs_service_get_connect_info(const obs_service_t *, uint32_t type)
{
	return type == OBS_SERVICE_CONNECT_INFO_SERVER_URL     ? g_url.c_str()
	       : type == OBS_SERVICE_CONNECT_INFO_BEARER_TOKEN ? g_token.c_str()
							       : g_path.c_str();
}

obs_data_t *obs_service_get_settings(const obs_service_t *)
{
	auto *settings = obs_data_create();
	settings->values = g_service_settings;
	return settings;
}

obs_encoder_t *obs_output_get_video_encoder2(const obs_output_t *, size_t idx)
{
	if (idx == 0)
		return VIDEO_ENCODER;
	if (idx == 1 && g_ladder)
		return LOW_ENCODER;
	return idx == 2 && g_ladder && g_mid ? MID_ENCODER : nullptr;
}

bool obs_output_begin_data_capture(obs_output_t *, uint32_t)
{
	g_begin_capture++;
	if (auto on_start = std::exchange(g_on_start, nullptr))
		on_start();
	return g_capture_ok;
}

void obs_output_set_last_error(obs_output_t *, const char *message)
{
	{
		std::lock_guard<std::mutex> lock(g_signals_mutex);
		g_last_error = message ? message : "";
	}
	if (g_stall_last_error) {
		g_in_report_window.store(true);
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
	}
}

void obs_output_signal_stop(obs_output_t *, int code)
{
	if (g_destroyed)
		g_signals_after_destroy++;
	{
		std::lock_guard<std::mutex> lock(g_signals_mutex);
		g_signals.push_back({code, g_last_error, g_begin_capture});
	}
	if (auto on_signal = std::exchange(g_on_signal, nullptr))
		on_signal();
	if (g_stop_callback)
		g_stop_callback(g_stop_data, nullptr);
}

void obs_register_output_s(const struct obs_output_info *info, size_t)
{
	g_info = *info;
}

bool obs_encoder_get_extra_data(const obs_encoder_t *encoder, uint8_t **data, size_t *size)
{
	if (encoder == LOW_ENCODER && g_low_headers_pending) {
		*data = nullptr;
		*size = 0;
		return false;
	}
	const auto &extra = encoder == AUDIO_ENCODER ? g_opus_head : g_h264_init;
	*data = const_cast<uint8_t *>(extra.data());
	*size = extra.size();
	return true;
}

const char *obs_encoder_get_codec(const obs_encoder_t *encoder)
{
	if (encoder == g_unsupported)
		return "unsupported";
	if (g_missing_codec)
		return nullptr;
	return encoder == AUDIO_ENCODER ? "opus" : "h264";
}

// OBSDataAutoRelease owns each snapshot, including patches passed to obs_encoder_update.
obs_data_t *obs_encoder_get_settings(const obs_encoder_t *encoder)
{
	auto *settings = obs_data_create();
	const auto kbps = encoder == LOW_ENCODER ? g_low_kbps : encoder == MID_ENCODER ? g_mid_kbps : g_video_kbps;
	settings->values = {{"rate_control", g_rate_control}, {"bitrate", encoder == AUDIO_ENCODER ? 128LL : kbps}};
	return settings;
}

uint32_t obs_encoder_get_width(const obs_encoder_t *encoder)
{
	return encoder == LOW_ENCODER ? 640 : encoder == MID_ENCODER ? 1280 : 1920;
}

uint32_t obs_encoder_get_height(const obs_encoder_t *encoder)
{
	return encoder == LOW_ENCODER ? 360 : encoder == MID_ENCODER ? 720 : 1080;
}

uint32_t obs_encoder_get_caps(const obs_encoder_t *)
{
	return g_encoder_caps;
}

void obs_encoder_update(obs_encoder_t *encoder, obs_data_t *settings)
{
	g_update_calls++;
	std::lock_guard<std::mutex> lock(g_updates_mutex);
	for (const auto &[key, kbps] : settings->int_writes)
		g_updates.emplace_back(encoder, key, kbps);
}

// Encoders outlive every test, so a weak ref is the encoder itself.
obs_weak_encoder_t *obs_encoder_get_weak_encoder(obs_encoder_t *encoder)
{
	return reinterpret_cast<obs_weak_encoder_t *>(encoder);
}

obs_encoder_t *obs_weak_encoder_get_encoder(obs_weak_encoder_t *weak)
{
	return reinterpret_cast<obs_encoder_t *>(weak);
}

obs_encoder_t *obs_encoder_get_ref(obs_encoder_t *encoder)
{
	return encoder;
}

void obs_weak_encoder_addref(obs_weak_encoder_t *) {}
void obs_weak_encoder_release(obs_weak_encoder_t *) {}
void obs_encoder_release(obs_encoder_t *) {}

} // extern "C"

// -------------------------------------------------------------------- tests

namespace {
int g_failures = 0;

#define CHECK(cond)                                                                 \
	do {                                                                        \
		if (!(cond)) {                                                      \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
			g_failures++;                                               \
		}                                                                   \
	} while (0)

obs_output_t *const OUTPUT = reinterpret_cast<obs_output_t *>(0x9);

// A URL moq-ffi rejects as soon as the connect runs, for a failure with no network in it.
const char *const BAD_URL = "https://";

// Indexing directly turns a missing signal into a segfault, which hides which
// assertion actually regressed.
RecordedSignal signalAt(size_t i)
{
	std::lock_guard<std::mutex> lock(g_signals_mutex);
	return i < g_signals.size() ? g_signals[i] : RecordedSignal{INT_MIN, "<no signal>", -1};
}

size_t signalCount()
{
	std::lock_guard<std::mutex> lock(g_signals_mutex);
	return g_signals.size();
}

void reset(std::string url)
{
	{
		std::lock_guard<std::mutex> lock(g_signals_mutex);
		g_signals.clear();
		g_last_error.clear();
	}
	g_url = std::move(url);
	g_token.clear();
	g_path = "room";
	g_unsupported = nullptr;
	g_on_signal = nullptr;
	g_on_start = nullptr;
	g_begin_capture = 0;
	g_capture_ok = true;
	g_initialize = 0;
	g_output_active = false;
	g_missing_codec = false;
	g_service_settings.clear();
	g_rate_control = "CBR";
	g_video_kbps = 8000;
	g_low_kbps = 2000;
	g_mid_kbps = 4000;
	g_update_calls = 0;
	g_encoder_caps = OBS_ENCODER_CAP_DYN_BITRATE;
	g_ladder = false;
	g_mid = false;
	g_low_headers_pending = false;
	{
		std::lock_guard<std::mutex> lock(g_updates_mutex);
		g_updates.clear();
	}
	g_stall_last_error = false;
	g_in_report_window = false;
	g_destroyed = false;
	g_stop_callback = nullptr;
	g_stop_data = nullptr;
}

void emitStopSignal()
{
	if (g_stop_callback)
		g_stop_callback(g_stop_data, nullptr);
}

// OBS stamps video packets with a timebase of fps_den * divisor / fps_num and a PTS that
// advances by timebase_num per frame, so seconds are pts / timebase_den.
encoder_packet videoPacket(std::vector<uint8_t> &payload, int64_t pts, int32_t timebase_num = 1,
			   int32_t timebase_den = 30)
{
	encoder_packet packet{};
	packet.type = OBS_ENCODER_VIDEO;
	packet.encoder = VIDEO_ENCODER;
	packet.timebase_num = timebase_num;
	packet.timebase_den = timebase_den;
	packet.pts = packet.dts = pts;
	packet.data = payload.data();
	packet.size = payload.size();
	packet.keyframe = true;
	return packet;
}

encoder_packet audioPacket(std::vector<uint8_t> &payload, int64_t pts)
{
	encoder_packet packet{};
	packet.type = OBS_ENCODER_AUDIO;
	packet.encoder = AUDIO_ENCODER;
	packet.timebase_num = 1;
	packet.timebase_den = 48000;
	packet.pts = packet.dts = pts;
	packet.data = payload.data();
	packet.size = payload.size();
	return packet;
}

// The output's broadcast as the relay serves it, or null once the wait times out.
std::shared_ptr<moq::BroadcastConsumer> relayBroadcast(TestRelay &relay)
{
	auto announced = TestOk(relay.origin->consume()->follow("room", nullptr), "follow");
	auto available = announced->available();
	if (available.wait_for(std::chrono::seconds(10)) != std::future_status::ready)
		return nullptr;
	return TestOk(available.get(), "available");
}

// The broadcast's first catalog `ready` accepts, by default one with video and audio.
std::optional<moq::Catalog> relayCatalog(
	const std::shared_ptr<moq::BroadcastConsumer> &broadcast,
	std::function<bool(const moq::Catalog &)> ready = [](const moq::Catalog &catalog) {
		return !catalog.video.empty() && !catalog.audio.empty();
	})
{
	if (!broadcast)
		return std::nullopt;
	auto catalogs = TestOk(moq::MediaCatalogConsumer::subscribe(broadcast, {}).get(), "catalog consumer");
	for (;;) {
		auto next = catalogs->next();
		if (next.wait_for(std::chrono::seconds(10)) != std::future_status::ready)
			return std::nullopt;
		auto catalog = TestOk(next.get(), "catalog next");
		if (!catalog)
			return std::nullopt;
		if (ready(*catalog))
			return catalog;
	}
}
} // namespace

// The production commit boundary lets a real stats call race retirement without
// callbacks or branches in the output's hot path.
struct MoQOutputStatsTest {
	static float Loss(MoQOutput &output, uint64_t sent, uint64_t lost)
	{
		moq::ConnectionStats sample{};
		sample.packets_sent = sent;
		sample.packets_lost = lost;
		return output.SampleLoss(sample);
	}

	static void FinishTracks(MoQOutput &output)
	{
		std::lock_guard<std::mutex> lock(output.media_mutex);
		output.audio_tracks.at(AUDIO_ENCODER).producer->finish();
		output.video_tracks.at(LOW_ENCODER).producer->finish();
	}

	static std::shared_ptr<moq::TrackConsumer> Video(MoQOutput &output)
	{
		std::lock_guard<std::mutex> lock(output.media_mutex);
		auto name = TestOk(output.video_tracks.at(VIDEO_ENCODER).producer->demand(), "demand")->name();
		auto consumer = TestOk(output.broadcast->consume(), "consume");
		return TestOk(consumer->subscribe_track(name, moq::Subscription{}).get(), "subscribe_track");
	}

	static auto Stamp(MoQOutput &output, const encoder_packet &packet) { return output.PacketTimestamp(&packet); }

	static std::optional<std::string> Identity(MoQOutput &output)
	{
		std::shared_ptr<moq::OriginProducer> origin;
		{
			std::lock_guard<std::mutex> lock(output.media_mutex);
			origin = output.origin;
		}
		auto announced = TestOk(origin->consume()->announced(moq::AnnounceConfig{}), "announced");
		auto next = announced->next();
		if (next.wait_for(std::chrono::seconds(10)) != std::future_status::ready)
			return std::nullopt;
		auto event = TestOk(next.get(), "announcement");
		if (!event)
			return std::nullopt;
		const auto *present = std::get_if<moq::AnnounceEvent::kPresent>(&event->get_variant());
		if (!present)
			return std::nullopt;
		return present->announce.route.identity->text();
	}

	static std::shared_ptr<moq::Session> Session(MoQOutput &output)
	{
		std::lock_guard<std::mutex> lock(output.mutex);
		return output.session;
	}
	static bool Commit(MoQOutput &output, const std::shared_ptr<moq::Session> &session,
			   MoQOutput::ConnectionStats *accepted)
	{
		MoQOutput::ConnectionStats stale;
		stale.dial = "retired";
		stale.bytes_sent = 123;
		return output.CommitConnectionStats(session, std::move(stale), accepted);
	}
	// Runs the continuations already queued, the last that can report once the attempt
	// is retired.
	static void Drain(MoQOutput &output) { ::Drain(output.worker); }

	// Hold back queued work while the encoder and Stop run in a known order.
	static void Block(MoQOutput &output, std::promise<void> &resume)
	{
		auto ready = resume.get_future().share();
		CHECK(output.worker.Executor()([ready] { ready.wait(); }));
	}
	static void Disconnect(MoQOutput &output)
	{
		std::lock_guard<std::mutex> lock(output.mutex);
		output.link = MoQOutput::Link::kLost;
	}
	// The link the output counts by, updated with GetReconnectCount.
	static bool Lost(MoQOutput &output) { return output.link == MoQOutput::Link::kLost; }
	static bool Live(MoQOutput &output) { return output.link == MoQOutput::Link::kLive; }
	// Back-dates the media cached since the link was lost.
	static void AgeUnsent(MoQOutput &output, std::chrono::seconds by)
	{
		std::lock_guard<std::mutex> lock(output.media_mutex);
		for (auto &group : output.unsent)
			group.written -= by;
	}

	static bool Reserved(MoQOutput &output, obs_encoder_t *encoder)
	{
		std::lock_guard<std::mutex> lock(output.media_mutex);
		auto &tracks = encoder == AUDIO_ENCODER ? output.audio_tracks : output.video_tracks;
		return tracks.at(encoder).reservation != nullptr;
	}
	// Open `encoder`'s track from its extra data, as its first keyframe does just
	// before the track's rate control is first read.
	static void Init(MoQOutput &output, obs_encoder_t *encoder)
	{
		std::lock_guard<std::mutex> lock(output.media_mutex);
		output.VideoInit(encoder);
	}
	// Apply `target` to `encoder`'s track, as a grant the track's rate control returned.
	static void Retarget(MoQOutput &output, obs_encoder_t *encoder, const moq::RateTarget &target)
	{
		std::lock_guard<std::mutex> lock(output.media_mutex);
		auto it = output.video_tracks.find(encoder);
		if (it != output.video_tracks.end())
			output.Retarget(encoder, it->second, target);
	}
	// The name and publisher priority of `encoder`'s track, or nothing without one.
	static std::optional<std::pair<std::string, int8_t>> Published(MoQOutput &output, obs_encoder_t *encoder)
	{
		std::shared_ptr<moq::BroadcastProducer> broadcast;
		std::shared_ptr<moq::MediaTrackProducer> producer;
		{
			std::lock_guard<std::mutex> lock(output.media_mutex);
			auto it = output.video_tracks.find(encoder);
			if (it == output.video_tracks.end() || !it->second.producer)
				return std::nullopt;
			broadcast = output.broadcast;
			producer = it->second.producer;
		}
		auto name = TestOk(producer->demand(), "demand")->name();
		auto consumer = TestOk(broadcast->consume(), "consume");
		auto track = TestOk(consumer->subscribe_track(name, std::nullopt).get(), "subscribe_track");
		return std::make_pair(name, track->info().priority);
	}
};

std::vector<Update> updates()
{
	std::lock_guard<std::mutex> lock(g_updates_mutex);
	return g_updates;
}

namespace {
void TestPackets()
{
	{
		MoQOutput o(nullptr, OUTPUT);
		CHECK(MoQOutputStatsTest::Loss(o, 100, 25) == 0.25f);
		CHECK(MoQOutputStatsTest::Loss(o, 110, 25) == 0);
		CHECK(MoQOutputStatsTest::Loss(o, 111, 28) == 1);
		CHECK(MoQOutputStatsTest::Loss(o, 2, 1) == 0.5f);
		std::vector<uint8_t> payload;
		auto audio = audioPacket(payload, -120000);
		auto video = videoPacket(payload, 0);
		auto a = MoQOutputStatsTest::Stamp(o, audio);
		auto v = MoQOutputStatsTest::Stamp(o, video);
		CHECK(a && v && a->value == 24000 && v->value == 90);
	}
	for (auto url : {"not a url", "rtmp://relay", "quic://relay"}) {
		for (auto token : {"", "secret"}) {
			reset(url);
			g_token = token;
			MoQOutput o(nullptr, OUTPUT);
			CHECK(!o.Start());
			CHECK(g_begin_capture == 0 && g_initialize == 0 && g_update_calls == 0);
			CHECK(signalCount() == 1 && signalAt(0).code == OBS_OUTPUT_CONNECT_FAILED);
			CHECK(signalAt(0).last_error == MoQValidateRelayUrl(url, token));
		}
	}
	for (auto url : {"http://relay", "WS://relay", "tcp://relay", "https://relay/?%6awt=old",
			 "https://relay/?jwt=", "UNIX:///relay?path=%2F%3Fjwt%3Dold"}) {
		reset(url);
		g_token = "secret";
		MoQOutput o(nullptr, OUTPUT);
		CHECK(!o.Start());
		CHECK(g_begin_capture == 0 && g_initialize == 0 && g_update_calls == 0);
		CHECK(signalCount() == 1 && signalAt(0).code == OBS_OUTPUT_CONNECT_FAILED);
		CHECK(signalAt(0).last_error.find(std::strchr(url, '?') ? "jwt" : "secure relay") != std::string::npos);
	}
	{
		reset("https://relay");
		g_path = "room/../invalid";
		MoQOutput o(nullptr, OUTPUT);
		CHECK(!o.Start());
		CHECK(g_begin_capture == 0);
		std::lock_guard<std::mutex> lock(g_signals_mutex);
		CHECK(g_last_error.find("Failed to create broadcast") != std::string::npos);
	}
	for (auto encoder : {AUDIO_ENCODER, VIDEO_ENCODER}) {
		for (bool missing : {false, true}) {
			TestRelay relay;
			reset(relay.Url());
			g_missing_codec = missing;
			g_unsupported = missing ? nullptr : encoder;
			std::atomic<bool> pinned{false};
			g_on_signal = [&] {
				pinned = g_output_refs > 0;
			};
			MoQOutput o(nullptr, OUTPUT);
			CHECK(o.Start());
			CHECK(WaitFor([&] { return o.IsLiveSession(); }));
			auto data = TestH264Keyframe();
			auto packet = encoder == VIDEO_ENCODER ? videoPacket(data, 0) : audioPacket(data, 0);
			o.Data(&packet);
			o.Data(&packet);
			MoQOutputStatsTest::Drain(o);
			CHECK(!o.IsLiveSession());
			CHECK(signalCount() == 1 && signalAt(0).code == OBS_OUTPUT_ENCODE_ERROR);
			CHECK(pinned);
			CHECK(signalAt(0).last_error.find(missing ? "Missing" : "codec: unsupported") !=
			      std::string::npos);
		}
		CHECK(g_output_refs == 0);
	}
	{
		TestRelay relay;
		reset(relay.Url());
		g_ladder = true;
		g_encoder_caps = 0;
		MoQOutput o(nullptr, OUTPUT);
		CHECK(o.Start());
		CHECK(WaitFor([&] { return o.IsLiveSession(); }));
		auto keyframe = TestH264Keyframe();
		std::vector<uint8_t> opus = {0xfc, 0xff, 0xfe};
		auto high = videoPacket(keyframe, 0);
		auto low = high;
		low.encoder = LOW_ENCODER;
		auto audio = audioPacket(opus, -120000);
		o.Data(&audio);
		o.Data(&high);
		o.Data(&low);
		const auto sent = 2 * keyframe.size() + opus.size();
		CHECK(g_info.get_total_bytes(&o) == sent);
		CHECK(g_info.get_congestion(&o) == 0);
		for (auto den : {-1, 0}) {
			auto invalid = videoPacket(keyframe, 1, 1, den);
			o.Data(&invalid);
			invalid.encoder = LOW_ENCODER;
			o.Data(&invalid);
		}
		auto overflow = videoPacket(keyframe, INT64_MAX);
		overflow.encoder = LOW_ENCODER;
		o.Data(&overflow);
		CHECK(g_info.get_dropped_frames(&o) == 3);
		MoQOutputStatsTest::FinishTracks(o);
		o.Data(&audio);
		CHECK(g_info.get_dropped_frames(&o) == 3);
		o.Data(&low);
		CHECK(g_info.get_dropped_frames(&o) == 4);
		MoQOutputStatsTest::Disconnect(o);
		o.Data(&high);
		o.Data(&audio);
		o.Data(&low);
		CHECK(g_info.get_congestion(&o) == 1);
		CHECK(g_info.get_total_bytes(&o) == sent);
		CHECK(g_info.get_dropped_frames(&o) == 5);
		o.Stop();
		CHECK(o.Start());
		CHECK(g_info.get_dropped_frames(&o) == 0);
	}
	// Discarded deltas invalidate the remainder of the GOP. Resume on the
	// first keyframe after a decode rewind.
	{
		TestRelay relay;
		reset(relay.Url());
		MoQOutput o(nullptr, OUTPUT);
		CHECK(o.Start());
		CHECK(WaitFor([&] { return o.IsLiveSession(); }));
		auto key = TestH264Keyframe();
		auto first = videoPacket(key, 0);
		o.Data(&first);
		std::vector<uint8_t> delta = {0x00, 0x00, 0x00, 0x01, 0x41, 0x9a, 0x00, 0x33};
		auto missing = videoPacket(delta, 1);
		missing.keyframe = false;
		missing.dts = -1;
		o.Data(&missing);
		auto dependent = videoPacket(delta, 2);
		dependent.keyframe = false;
		o.Data(&dependent);
		CHECK(o.GetTotalBytes() == key.size());
		CHECK(o.GetDroppedFrames() == 2);
		auto resumed = videoPacket(key, 3);
		o.Data(&resumed);
		CHECK(o.GetTotalBytes() == 2 * key.size());
		CHECK(o.GetDroppedFrames() == 2);
	}
	// Frames written during a short relay outage stay in the bounded origin cache.
	// Reconnecting republishes that backlog, so an ascending history subscription can
	// read the keyframes in order and the output does not call them drops.
	{
		TestRelay relay;
		reset(relay.Url());
		MoQOutput o(nullptr, OUTPUT);
		CHECK(o.Start());
		CHECK(WaitFor([&] { return o.IsLiveSession() && relay.Accepted() == 1; }));
		auto key = TestH264Keyframe();
		auto first = videoPacket(key, 0);
		o.Data(&first);
		std::vector<uint8_t> delta = {0x00, 0x00, 0x00, 0x01, 0x41, 0x9a, 0x00, 0x33};
		relay.DropSessions([&] {
			CHECK(WaitFor([&] { return MoQOutputStatsTest::Lost(o); }));
			CHECK(o.GetCongestion() == 1);
			auto cached = videoPacket(delta, 1);
			cached.keyframe = false;
			o.Data(&cached);
			auto next = videoPacket(key, 2);
			o.Data(&next);
			CHECK(o.GetTotalBytes() == key.size());
			CHECK(o.GetDroppedFrames() == 0);
		});
		CHECK(WaitFor([&] { return relay.Accepted() == 2 && MoQOutputStatsTest::Live(o); }));
		auto resumed = videoPacket(key, 3);
		o.Data(&resumed);
		CHECK(o.GetTotalBytes() == 2 * key.size());
		CHECK(o.GetDroppedFrames() == 0);
		auto broadcast = relayBroadcast(relay);
		auto catalog = relayCatalog(broadcast, [](const moq::Catalog &value) { return !value.video.empty(); });
		CHECK(catalog.has_value());
		if (catalog) {
			const auto &[name, rendition] = *catalog->video.begin();
			moq::Subscription history{};
			history.ranges = std::vector<moq::Range>{
				{moq::Timestamp{0, std::nullopt}, std::nullopt, 0, moq::Order::kAscending}};
			moq::MediaTrackConfig config{moq::Rendition::kVideo{name, rendition}, history};
			auto media = TestOk(moq::MediaTrackConsumer::subscribe(broadcast, config).get(), "history");
			for (int pts = 0; pts <= 3; ++pts) {
				auto next = media->next();
				const auto status = next.wait_for(std::chrono::seconds(10));
				CHECK(status == std::future_status::ready);
				if (status != std::future_status::ready)
					break;
				auto read = TestOk(next.get(), "replayed video");
				const auto *frame = read ? std::get_if<moq::MediaRead::kFrame>(&read->get_variant())
							 : nullptr;
				CHECK(frame);
				if (frame) {
					const auto &stamp = frame->frame.timestamp;
					CHECK(frame->frame.keyframe == (pts != 1));
					CHECK(stamp.scale && stamp.value == (30 + pts) * *stamp.scale / 30);
				}
			}
		}
		o.Stop();
	}
	printf("short outage replays cached frames without drops: ok\n");
}

void TestOutages()
{
	// A long outage outgrows the cache. Every primary frame that falls out of it is a
	// drop, whether the byte cap or the idle expiry evicted its group, and never the
	// other renditions' frames.
	{
		TestRelay relay;
		reset(relay.Url());
		g_ladder = true;
		g_encoder_caps = 0;
		MoQOutput o(nullptr, OUTPUT);
		CHECK(o.Start());
		CHECK(WaitFor([&] { return o.IsLiveSession(); }));
		auto small = TestH264Keyframe();
		auto big = small;
		big.resize(5 * 1024 * 1024, 0x55);
		std::vector<uint8_t> delta = {0x00, 0x00, 0x00, 0x01, 0x41, 0x9a, 0x00, 0x33};
		int64_t pts = 0;
		// One GOP of both renditions: two primary frames.
		auto gop = [&](std::vector<uint8_t> &key) {
			for (auto *payload : {&key, &delta}) {
				auto low = videoPacket(*payload, pts++);
				low.keyframe = payload == &key;
				low.encoder = LOW_ENCODER;
				o.Data(&low);
				auto high = low;
				high.encoder = VIDEO_ENCODER;
				o.Data(&high);
			}
		};
		gop(small);
		MoQOutputStatsTest::Disconnect(o);
		// Six GOPs of 10 MiB fit in 64 MiB, and each one after that evicts one.
		for (int i = 0; i < 6; ++i)
			gop(big);
		CHECK(o.GetDroppedFrames() == 0);
		gop(big);
		CHECK(o.GetDroppedFrames() == 2);
		gop(big);
		CHECK(o.GetDroppedFrames() == 4);
		// Idle for the whole expiry: all but the newest group are gone.
		MoQOutputStatsTest::AgeUnsent(o, std::chrono::seconds(31));
		gop(small);
		CHECK(o.GetDroppedFrames() == 16);
		o.Stop();
	}
	// Reconnecting delivers what is still cached, so a later outage starts over.
	{
		TestRelay relay;
		reset(relay.Url());
		MoQOutput o(nullptr, OUTPUT);
		CHECK(o.Start());
		CHECK(WaitFor([&] { return o.IsLiveSession() && relay.Accepted() == 1; }));
		auto key = TestH264Keyframe();
		int64_t pts = 0;
		auto send = [&] {
			auto packet = videoPacket(key, pts++);
			o.Data(&packet);
		};
		send();
		relay.DropSessions([&] {
			CHECK(WaitFor([&] { return MoQOutputStatsTest::Lost(o); }));
			send();
			send();
		});
		CHECK(WaitFor([&] { return relay.Accepted() == 2 && MoQOutputStatsTest::Live(o); }));
		relay.DropSessions([&] {
			CHECK(WaitFor([&] { return MoQOutputStatsTest::Lost(o); }));
			MoQOutputStatsTest::AgeUnsent(o, std::chrono::seconds(31));
			send();
			CHECK(o.GetDroppedFrames() == 0);
		});
		o.Stop();
	}
	// The count follows the real cache: the first frame a subscriber can still read
	// comes right after the frames counted as dropped, within one GOP.
	{
		TestRelay relay;
		reset(relay.Url());
		MoQOutput o(nullptr, OUTPUT);
		CHECK(o.Start());
		CHECK(WaitFor([&] { return o.IsLiveSession() && relay.Accepted() == 1; }));
		auto big = TestH264Keyframe();
		big.resize(10 * 1024 * 1024, 0x55);
		std::vector<uint8_t> delta = {0x00, 0x00, 0x00, 0x01, 0x41, 0x9a, 0x00, 0x33};
		int64_t pts = 0;
		relay.DropSessions([&] {
			CHECK(WaitFor([&] { return MoQOutputStatsTest::Lost(o); }));
			for (int gop = 0; gop < 14; ++gop) {
				auto key = videoPacket(big, pts++);
				o.Data(&key);
				auto dependent = videoPacket(delta, pts++);
				dependent.keyframe = false;
				o.Data(&dependent);
			}
		});
		CHECK(o.GetDroppedFrames() == 16);
		CHECK(WaitFor([&] { return relay.Accepted() == 2 && MoQOutputStatsTest::Live(o); }));
		auto broadcast = relayBroadcast(relay);
		auto catalog = relayCatalog(broadcast, [](const moq::Catalog &value) { return !value.video.empty(); });
		CHECK(catalog.has_value());
		if (catalog) {
			const auto &[name, rendition] = *catalog->video.begin();
			moq::Subscription history{};
			history.ranges = std::vector<moq::Range>{
				{moq::Timestamp{0, std::nullopt}, std::nullopt, 0, moq::Order::kAscending}};
			moq::MediaTrackConfig config{moq::Rendition::kVideo{name, rendition}, history};
			auto media = TestOk(moq::MediaTrackConsumer::subscribe(broadcast, config).get(), "history");
			auto next = media->next();
			const auto status = next.wait_for(std::chrono::seconds(10));
			CHECK(status == std::future_status::ready);
			if (status == std::future_status::ready) {
				auto read = TestOk(next.get(), "oldest cached video");
				const auto *frame = read ? std::get_if<moq::MediaRead::kFrame>(&read->get_variant())
							 : nullptr;
				CHECK(frame && frame->frame.timestamp.scale);
				if (frame && frame->frame.timestamp.scale) {
					// PacketTimestamp starts the timeline at one second.
					const auto &stamp = frame->frame.timestamp;
					const double oldest = 30.0 * stamp.value / *stamp.scale - 30;
					CHECK(std::abs(oldest - o.GetDroppedFrames()) < 2.5);
				}
			}
		}
		o.Stop();
	}
	printf("long outage counts the frames its cache evicted: ok\n");
}

void TestSessions()
{
	// Read real MoQ groups. Reordered presentation stays in a single GOP,
	// while a decode rewind inserts a marker group before the next keyframe.
	for (bool rewind : {false, true}) {
		TestRelay relay;
		reset(relay.Url());
		MoQOutput o(nullptr, OUTPUT);
		CHECK(o.Start());
		CHECK(WaitFor([&] { return o.IsLiveSession(); }));
		auto key = TestH264Keyframe();
		auto first = videoPacket(key, 0);
		o.Data(&first);
		auto track = MoQOutputStatsTest::Video(o);
		CHECK(TestOk(track->next_group().get(), "first GOP"));
		std::vector<uint8_t> delta = {0x00, 0x00, 0x00, 0x01, 0x41, 0x9a, 0x00, 0x33};
		int dts = 0;
		for (int pts : {3, 1, 2}) {
			auto packet = videoPacket(delta, pts);
			packet.keyframe = false;
			packet.dts = ++dts;
			o.Data(&packet);
		}
		auto last = videoPacket(key, 6);
		last.dts = rewind ? 0 : 4;
		o.Data(&last);
		CHECK(o.GetDroppedFrames() == 0);
		o.Stop();
		int groups = 0;
		while (TestOk(track->next_group().get(), "next GOP"))
			++groups;
		CHECK(groups == (rewind ? 2 : 1));
	}
	{
		TestRelay relay(true, {"moq-transport-18"});
		reset(relay.Url());
		MoQOutput output(nullptr, OUTPUT);
		CHECK(output.Start());
		const auto first = MoQOutputStatsTest::Identity(output);
		CHECK(first.has_value() && !first->empty());
		CHECK(WaitFor([&] { return output.IsLiveSession() && relay.Accepted() == 1; }));
		// The plugin names itself ahead of the C++ package, so a relay can tell it apart.
		CHECK(relay.Advertised("moq-obs/dev moq-cpp/"));
		relay.DropSessions();
		CHECK(WaitFor([&] { return output.GetReconnectCount() == 1 && output.IsLiveSession(); }));
		CHECK(MoQOutputStatsTest::Identity(output) == first);
		output.Stop();
		CHECK(output.Start());
		const auto second = MoQOutputStatsTest::Identity(output);
		CHECK(second.has_value() && !second->empty());
		CHECK(second != first);
		output.Stop();
	}
	printf("each start announces a fresh identity, reconnect preserves it: ok\n");

	// Hold the worker until the client has both published and lost its first
	// connection. A second handshake proves the loss without racing the worker.
	for (bool recover : {false, true}) {
		TestRelay relay;
		reset(relay.Url());
		MoQOutput output(nullptr, OUTPUT);
		std::promise<void> resume;
		MoQOutputStatsTest::Block(output, resume);
		CHECK(output.Start());
		CHECK(relayBroadcast(relay));
		CHECK(WaitFor([&] { return relay.Accepted() == 1; }));
		relay.DropSessions([&] {
			CHECK(WaitFor([&] { return relay.Requests() == 2; }));
			resume.set_value();
			CHECK(WaitFor([&] { return MoQOutputStatsTest::Lost(output); }));
			CHECK(output.GetConnectTime() > 0 && output.GetReconnectCount() == 0);
			CHECK(g_begin_capture == 0 && signalCount() == 0);
			if (!recover) {
				MoQOutputStatsTest::Session(output)->cancel(0);
				CHECK(WaitFor([] { return signalCount() == 1; }));
				CHECK(signalAt(0).code == OBS_OUTPUT_CONNECT_FAILED);
				CHECK(signalAt(0).begin_capture_at == 0);
			}
		});
		if (recover) {
			CHECK(WaitFor([&] { return relay.Accepted() == 2 && g_begin_capture == 1; }));
			CHECK(output.IsLiveSession() && signalCount() == 0);
			output.Stop();
		}
	}
	printf("a first connection lost before capture can fail or recover: ok\n");

	for (int retirement = 0; retirement < 3; ++retirement) {
		TestRelay relay;
		reset(relay.Url());
		MoQOutput output(nullptr, OUTPUT);
		CHECK(output.Start());
		CHECK(WaitFor([&] { return output.IsLiveSession(); }));
		auto sampled = MoQOutputStatsTest::Session(output);
		CHECK(sampled != nullptr);
		if (!sampled)
			continue;
		// Use the generated bindings and real session before crossing the commit boundary.
		const auto raw = sampled->stats();
		(void)raw;
		MoQOutput::ConnectionStats accepted;
		accepted.dial = "accepted";
		accepted.bytes_sent = 456;
		if (retirement == 0) {
			output.Stop();
		} else if (retirement == 1) {
			output.Stop();
			CHECK(output.Start());
			CHECK(WaitFor([&] { return output.IsLiveSession(); }));
		} else {
			MoQOutputStatsTest::Disconnect(output);
		}
		CHECK(!MoQOutputStatsTest::Commit(output, sampled, &accepted));
		CHECK(accepted.dial == "accepted");
		CHECK(accepted.bytes_sent == 456);
		output.Stop();
	}
	printf("retired stats never replace the accepted sample: ok\n");
}

void TestRates()
{
	// Read the initial catalog from the relay, before measured rates arrive.
	// Only CBR (including an unspecified mode) with a positive bitrate reserves
	// video bandwidth. Following additionally requires live bitrate updates.
	struct RateCase {
		const char *mode;
		bool reserves;
		long long kbps = 8000;
		uint32_t caps = OBS_ENCODER_CAP_DYN_BITRATE;
	};
	for (const auto &c :
	     {RateCase{"CBR", true}, RateCase{"cBr", true}, RateCase{"", true}, RateCase{"CBR", true, 8000, 0},
	      RateCase{"CBR", false, 0}, RateCase{"", false, -1}, RateCase{"VBR", false}, RateCase{"ABR", false},
	      RateCase{"CQP", false}, RateCase{"CRF", false}, RateCase{"CQVBR", false}, RateCase{"ICQ", false}}) {
		TestRelay relay;
		reset(relay.Url());
		g_rate_control = c.mode;
		g_video_kbps = c.kbps;
		g_encoder_caps = c.caps;
		{
			MoQOutput o(nullptr, OUTPUT);
			CHECK(o.Start());
			CHECK(g_update_calls == 0);
			CHECK(WaitFor([&] { return o.IsLiveSession(); }));
			CHECK(o.GetConnectTime() > 0);
			CHECK(o.GetReconnectCount() == 0);

			MoQOutput::ConnectionStats stats;
			CHECK(o.TryGetConnectionStats(&stats));
			CHECK(stats.dial == "http");
			CHECK(!stats.protocol.empty());

			auto keyframe = TestH264Keyframe();
			std::vector<uint8_t> opus = {0xfc, 0xff, 0xfe};
			for (int64_t pts = 0; pts < 3; pts++) {
				auto video = videoPacket(keyframe, pts);
				o.Data(&video);
				auto audio = audioPacket(opus, pts * 960);
				o.Data(&audio);
			}
			CHECK(o.GetTotalBytes() == 3 * (keyframe.size() + opus.size()));

			auto catalog = relayCatalog(relayBroadcast(relay));
			CHECK(catalog.has_value());
			if (catalog) {
				CHECK(catalog->video.size() == 1);
				CHECK(catalog->audio.size() == 1);
				for (const auto &[name, video] : catalog->video) {
					CHECK(video.coded.has_value());
					CHECK(video.bitrate.has_value() == c.reserves);
					if (c.reserves)
						CHECK(video.bitrate.value_or(0) == 8'000'000);
				}
			}

			CHECK(MoQOutputStatsTest::Reserved(o, AUDIO_ENCODER));
			CHECK(MoQOutputStatsTest::Reserved(o, VIDEO_ENCODER) == c.reserves);
			MoQOutput::VideoRate rate;
			const bool follows = c.reserves && c.caps != 0;
			CHECK(o.TryGetVideoRate(&rate) == follows);
			if (follows) {
				CHECK(rate.configured_bps == 8'000'000);
				CHECK(rate.target_bps <= rate.configured_bps);
			}

			o.Stop();
			if (!follows)
				CHECK(g_update_calls == 0);
			CHECK(signalCount() == 1);
			CHECK(signalAt(0).code == OBS_OUTPUT_SUCCESS);
			CHECK(!o.IsLiveSession());
			CHECK(o.GetConnectTime() == 0);
		}
		// The destructor does not signal an already stopped output.
		CHECK(signalCount() == 1);
	}
	printf("only positive CBR rates are advertised, reserved and eligible for updates: ok\n");

	// OBS reads the byte total as this stream's, so a stopped output that starts
	// again counts from zero.
	{
		TestRelay relay;
		reset(relay.Url());
		MoQOutput o(nullptr, OUTPUT);
		CHECK(o.Start());
		CHECK(WaitFor([&] { return o.IsLiveSession(); }));
		auto keyframe = TestH264Keyframe();
		auto video = videoPacket(keyframe, 0);
		o.Data(&video);
		CHECK(o.GetTotalBytes() == keyframe.size());
		o.Stop();
		CHECK(o.Start());
		CHECK(o.GetTotalBytes() == 0);
		CHECK(WaitFor([&] { return o.IsLiveSession(); }));
		o.Stop();
	}
	printf("a restart counts bytes from zero: ok\n");

	// OBS counts video PTS in timebase_num steps of 1/timebase_den seconds, so a frame at
	// 30000/1001 fps is 1001/30000 s after the last, not 1001 times that.
	{
		TestRelay relay;
		reset(relay.Url());
		MoQOutput o(nullptr, OUTPUT);
		CHECK(o.Start());
		CHECK(WaitFor([&] { return o.IsLiveSession(); }));

		auto keyframe = TestH264Keyframe();
		auto first = videoPacket(keyframe, 0, 1001, 30000);
		o.Data(&first);
		std::vector<uint8_t> opus = {0xfc, 0xff, 0xfe};
		auto audio = audioPacket(opus, 0);
		o.Data(&audio);
		auto broadcast = relayBroadcast(relay);
		auto catalog = relayCatalog(broadcast);
		CHECK(catalog.has_value());
		if (catalog) {
			const auto &[name, rendition] = *catalog->video.begin();
			moq::MediaTrackConfig config{moq::Rendition::kVideo{name, rendition}, moq::Subscription{}};
			auto media = TestOk(moq::MediaTrackConsumer::subscribe(broadcast, config).get(),
					    "container consumer");
			// Subscribed before the later frames are written, so each arrives live.
			auto next = media->next();
			CHECK(next.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
			auto read = TestOk(next.get(), "first frame");
			const auto *frame = read ? std::get_if<moq::MediaRead::kFrame>(&read->get_variant()) : nullptr;
			CHECK(frame != nullptr);
			if (frame) {
				// A copy: `read` is reused for each later frame.
				const auto t0 = frame->frame.timestamp;
				for (int64_t pts : {1001, 2002}) {
					auto packet = videoPacket(keyframe, pts, 1001, 30000);
					o.Data(&packet);
					next = media->next();
					CHECK(next.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
					read = TestOk(next.get(), "later frame");
					const auto *later =
						read ? std::get_if<moq::MediaRead::kFrame>(&read->get_variant())
						     : nullptr;
					CHECK(later != nullptr);
					if (later) {
						const auto &t = later->frame.timestamp;
						// The track's scale rounds, so allow one tick: (t - t0) / scale == pts / 30000.
						const uint64_t scale = t.scale.value_or(0);
						const uint64_t expected =
							(static_cast<uint64_t>(pts) * scale + 15000) / 30000;
						const uint64_t delta = t.value - t0.value;
						CHECK(scale > 0 && delta + 1 >= expected && delta <= expected + 1);
					}
				}
			}
		}
		o.Stop();
	}
	printf("fractional frame rates keep their video timestamps: ok\n");

	// Stopping hands the configured bitrate back to an encoder the grant lowered,
	// so the next Start() reads the user's rate rather than the last grant.
	{
		TestRelay relay;
		reset(relay.Url());
		MoQOutput o(nullptr, OUTPUT);
		CHECK(o.Start());
		CHECK(WaitFor([&] { return o.IsLiveSession(); }));
		auto keyframe = TestH264Keyframe();
		auto video = videoPacket(keyframe, 0);
		o.Data(&video);
		// The floor a collapsed uplink drives it to.
		MoQOutputStatsTest::Retarget(o, VIDEO_ENCODER, moq::RateTarget::kEnabled{800'000});
		MoQOutput::VideoRate rate;
		CHECK(o.TryGetVideoRate(&rate));
		CHECK(rate.target_bps == 800'000);
		CHECK(g_info.get_congestion(&o) == 0.9f);
		MoQOutputStatsTest::Drain(o);
		CHECK(!updates().empty() && updates().back() == (Update{VIDEO_ENCODER, "bitrate", 800}));
		std::promise<void> resume;
		MoQOutputStatsTest::Block(o, resume);
		MoQOutputStatsTest::Retarget(o, VIDEO_ENCODER, moq::RateTarget::kEnabled{600'000});
		o.Stop();
		CHECK(o.Start());
		resume.set_value();
		MoQOutputStatsTest::Drain(o);
		const auto applied = updates();
		CHECK(!applied.empty());
		CHECK(!applied.empty() && applied.back() == (Update{VIDEO_ENCODER, "bitrate", 8000}));
	}
	printf("stop restores the configured bitrate: ok\n");
}

void TestSimulcast()
{
	// Slots are VIDEO, LOW, MID. A configured rate can reverse the size order.
	// Missing rates use coded area for that rung. Equal rates keep output slot order.
	struct LadderCase {
		long long video, low, mid;
		obs_encoder_t *first, *second, *third;
	};
	for (const auto &c : {LadderCase{4000, 8000, 2000, MID_ENCODER, VIDEO_ENCODER, LOW_ENCODER},
			      LadderCase{0, 0, 0, LOW_ENCODER, MID_ENCODER, VIDEO_ENCODER},
			      LadderCase{8000, 0, 4000, MID_ENCODER, VIDEO_ENCODER, LOW_ENCODER},
			      LadderCase{1000, 0, 2000, VIDEO_ENCODER, MID_ENCODER, LOW_ENCODER},
			      LadderCase{4000, 4000, 4000, VIDEO_ENCODER, LOW_ENCODER, MID_ENCODER}}) {
		TestRelay relay;
		reset(relay.Url());
		g_ladder = g_mid = true;
		g_video_kbps = c.video;
		g_low_kbps = c.low;
		g_mid_kbps = c.mid;
		g_rate_control = "CQP";
		MoQOutput o(nullptr, OUTPUT);
		CHECK(o.Start());
		CHECK(WaitFor([&] { return o.IsLiveSession(); }));

		auto keyframe = TestH264Keyframe();
		auto packet = videoPacket(keyframe, 0);
		packet.keyframe = false;
		for (auto encoder : {c.third, c.second, c.first}) {
			packet.encoder = encoder;
			o.Data(&packet);
			CHECK(o.GetDroppedFrames() == (encoder == c.first ? 1 : 0));
		}
		packet.keyframe = true;
		for (auto encoder : {c.first, c.third, c.second}) {
			packet.encoder = encoder;
			o.Data(&packet);
			CHECK(!MoQOutputStatsTest::Reserved(o, encoder));
		}
		const auto first = MoQOutputStatsTest::Published(o, c.first);
		const auto second = MoQOutputStatsTest::Published(o, c.second);
		const auto third = MoQOutputStatsTest::Published(o, c.third);
		CHECK(first && second && third && first->second == second->second + 1 &&
		      second->second == third->second + 1);
		CHECK(!o.TryGetVideoRate(nullptr));
		o.Stop();
		CHECK(g_update_calls == 0);
	}
	printf("non-CBR simulcast keeps priority and counts only the lowest rendition's drops: ok\n");

	// Two video encoders form a ladder: the higher rung sits one priority below the
	// lower, and a disabled rung leaves the catalog disabled, dropping its packets
	// until a keyframe after the grant funds it again. No encoder follows here, so
	// only the targets the test applies move it.
	{
		TestRelay relay;
		reset(relay.Url());
		g_ladder = true;
		g_encoder_caps = 0;
		MoQOutput o(nullptr, OUTPUT);
		CHECK(o.Start());
		CHECK(WaitFor([&] { return o.IsLiveSession(); }));

		auto keyframe = TestH264Keyframe();
		std::vector<uint8_t> delta = {0x00, 0x00, 0x00, 0x01, 0x41, 0x9a, 0x00, 0x33};
		auto video = videoPacket(keyframe, 0);
		o.Data(&video);
		size_t sent = keyframe.size();
		CHECK(o.GetTotalBytes() == sent);

		const auto high = MoQOutputStatsTest::Published(o, VIDEO_ENCODER);
		const auto low = MoQOutputStatsTest::Published(o, LOW_ENCODER);
		CHECK(high.has_value() && low.has_value());
		if (high && low) {
			CHECK(high->second == low->second - 1);
			auto broadcast = relayBroadcast(relay);
			auto initial = relayCatalog(broadcast, [&](const moq::Catalog &catalog) {
				return catalog.video.find(high->first) != catalog.video.end() &&
				       catalog.video.find(low->first) != catalog.video.end();
			});
			CHECK(initial.has_value());
			if (initial) {
				auto high_entry = initial->video.find(high->first);
				auto low_entry = initial->video.find(low->first);
				CHECK(high_entry != initial->video.end() && high_entry->second.bitrate.has_value());
				CHECK(low_entry != initial->video.end() && low_entry->second.bitrate.has_value());
				if (high_entry != initial->video.end() && low_entry != initial->video.end()) {
					CHECK(high_entry->second.bitrate.value_or(0) == 8'000'000);
					CHECK(low_entry->second.bitrate.value_or(0) == 2'000'000);
				}
			}

			MoQOutputStatsTest::Retarget(o, VIDEO_ENCODER, moq::RateTarget::kDisabled{});
			auto disabled = relayCatalog(broadcast, [&](const moq::Catalog &catalog) {
				auto it = catalog.video.find(high->first);
				return it != catalog.video.end() && !it->second.enabled;
			});
			CHECK(disabled.has_value());
			if (disabled) {
				auto lower = disabled->video.find(low->first);
				CHECK(lower != disabled->video.end() && lower->second.enabled);
			}

			auto dropped = videoPacket(delta, 1);
			dropped.keyframe = false;
			o.Data(&dropped);
			auto skipped = videoPacket(keyframe, 2);
			o.Data(&skipped);
			CHECK(g_info.get_dropped_frames(&o) == 0);
			CHECK(o.GetTotalBytes() == sent);

			// Funded again, it still waits for a keyframe to resume on.
			MoQOutputStatsTest::Retarget(o, VIDEO_ENCODER, moq::RateTarget::kEnabled{4'000'000});
			auto early = videoPacket(delta, 3);
			early.keyframe = false;
			o.Data(&early);
			CHECK(o.GetTotalBytes() == sent);
			auto resumed = videoPacket(keyframe, 4);
			o.Data(&resumed);
			sent += keyframe.size();
			CHECK(o.GetTotalBytes() == sent);
			auto enabled = relayCatalog(broadcast, [&](const moq::Catalog &catalog) {
				auto it = catalog.video.find(high->first);
				return it != catalog.video.end() && it->second.enabled;
			});
			CHECK(enabled.has_value());
		}
		o.Stop();
	}
	printf("a ladder rung disables, drops packets, and resumes on a keyframe: ok\n");

	// A rung disabled before its first frame keeps the extra data's parameter sets,
	// so a keyframe without them still resumes it decodable.
	{
		TestRelay relay;
		reset(relay.Url());
		g_encoder_caps = 0;
		MoQOutput o(nullptr, OUTPUT);
		CHECK(o.Start());
		CHECK(WaitFor([&] { return o.IsLiveSession(); }));

		MoQOutputStatsTest::Init(o, VIDEO_ENCODER);
		MoQOutputStatsTest::Retarget(o, VIDEO_ENCODER, moq::RateTarget::kDisabled{});
		MoQOutputStatsTest::Retarget(o, VIDEO_ENCODER, moq::RateTarget::kEnabled{4'000'000});
		std::vector<uint8_t> idr = {0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x00, 0x33, 0xff};
		auto resumed = videoPacket(idr, 0);
		o.Data(&resumed);
		CHECK(o.GetTotalBytes() == idr.size());

		auto broadcast = relayBroadcast(relay);
		auto catalog =
			relayCatalog(broadcast, [](const moq::Catalog &catalog) { return !catalog.video.empty(); });
		CHECK(catalog.has_value() && catalog->video.size() == 1);
		if (catalog && catalog->video.size() == 1) {
			const auto &[name, rendition] = *catalog->video.begin();
			auto media = TestOk(
				moq::MediaTrackConsumer::subscribe(broadcast, {moq::Rendition::kVideo{name, rendition}})
					.get(),
				"container consumer");
			auto next = media->next();
			CHECK(next.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
			auto first = TestOk(next.get(), "first frame");
			const auto *frame = first ? std::get_if<moq::MediaRead::kFrame>(&first->get_variant())
						  : nullptr;
			CHECK(frame != nullptr);
			if (frame) {
				const auto &payload = frame->frame.payload;
				// The start of the extra data's SPS, past its start code.
				const auto init = TestH264Init();
				CHECK(std::search(payload.begin(), payload.end(), init.begin() + 4,
						  init.begin() + 12) != payload.end());
			}
		}
		o.Stop();
	}
	printf("a rung disabled before its first frame keeps its parameter sets: ok\n");

	// A rung whose lower encoder has no headers yet waits for the lower's first packet
	// rather than start the lower track without them, and so does every rung above it.
	// Each then opens on its next keyframe one priority below its lower.
	{
		TestRelay relay;
		reset(relay.Url());
		g_ladder = true;
		g_mid = true;
		g_encoder_caps = 0;
		g_low_headers_pending = true;
		MoQOutput o(nullptr, OUTPUT);
		CHECK(o.Start());
		CHECK(WaitFor([&] { return o.IsLiveSession(); }));

		auto keyframe = TestH264Keyframe();
		std::vector<uint8_t> delta = {0x00, 0x00, 0x00, 0x01, 0x41, 0x9a, 0x00, 0x33};
		auto early = videoPacket(keyframe, 0);
		o.Data(&early);
		CHECK(o.GetTotalBytes() == 0);
		CHECK(!MoQOutputStatsTest::Published(o, LOW_ENCODER).has_value());
		CHECK(!MoQOutputStatsTest::Published(o, MID_ENCODER).has_value());

		// No out-of-band headers ever arrive. The first packet carries them inline.
		auto first = videoPacket(keyframe, 0);
		first.encoder = LOW_ENCODER;
		o.Data(&first);
		size_t sent = keyframe.size();
		CHECK(o.GetTotalBytes() == sent);

		auto skipped = videoPacket(delta, 1);
		skipped.keyframe = false;
		o.Data(&skipped);
		CHECK(o.GetTotalBytes() == sent);
		auto opened = videoPacket(keyframe, 2);
		o.Data(&opened);
		sent += keyframe.size();
		CHECK(o.GetTotalBytes() == sent);

		const auto high = MoQOutputStatsTest::Published(o, VIDEO_ENCODER);
		const auto mid = MoQOutputStatsTest::Published(o, MID_ENCODER);
		const auto low = MoQOutputStatsTest::Published(o, LOW_ENCODER);
		CHECK(high.has_value() && mid.has_value() && low.has_value());
		CHECK(high && mid && low && high->second == mid->second - 1 && mid->second == low->second - 1);
		o.Stop();
	}
	printf("a ladder rung waits for its lower rung's headers: ok\n");

	// Stop drains the session, even when the output is destroyed straight after: a
	// large frame written just before it still reaches the relay, and the track then
	// ends cleanly instead of being cut off with the session.
	{
		TestRelay relay;
		reset(relay.Url());
		auto o = std::make_unique<MoQOutput>(nullptr, OUTPUT);
		CHECK(o->Start());
		CHECK(WaitFor([&] { return o->IsLiveSession(); }));

		auto keyframe = TestH264Keyframe();
		std::vector<uint8_t> opus = {0xfc, 0xff, 0xfe};
		auto video = videoPacket(keyframe, 0);
		o->Data(&video);
		auto audio = audioPacket(opus, 0);
		o->Data(&audio);

		auto broadcast = relayBroadcast(relay);
		auto catalog = relayCatalog(broadcast);
		CHECK(catalog.has_value());
		if (catalog) {
			const auto &[name, rendition] = *catalog->video.begin();
			// No max delay: the default of zero lets the publisher reset the first
			// group's unsent end (its duration marker and FIN) the moment the large
			// keyframe supersedes it, which reads as a gap. This reader wants every group.
			moq::MediaTrackConfig config{moq::Rendition::kVideo{name, rendition}, moq::Subscription{}};
			auto media = TestOk(moq::MediaTrackConsumer::subscribe(broadcast, config).get(),
					    "container consumer");
			// Read a frame first, so the relay is subscribed before the last one is written.
			auto next = media->next();
			CHECK(next.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
			auto first = TestOk(next.get(), "first frame");
			CHECK(first.has_value());
			const auto *first_frame = first ? std::get_if<moq::MediaRead::kFrame>(&first->get_variant())
							: nullptr;
			CHECK(first_frame != nullptr);

			// Large enough to be in flight when Stop() runs, so a Stop() that cancels
			// rather than drains cuts it off (256 KiB can land first under TSan). Small
			// enough to drain well inside moq-net's one-second drain deadline, which cuts
			// the track off by design, even under TSan on a loaded host.
			auto large = keyframe;
			large.resize(large.size() + 2 * 1024 * 1024, 0xff);
			auto last = videoPacket(large, 1);
			o->Data(&last);
			// OBS may destroy the output right after stopping it.
			o->Stop();
			o.reset();

			// Read once the relay has seen the session end, so it serves only what the
			// session delivered before closing.
			auto closed = relay.Session(0)->closed();
			CHECK(closed.wait_for(std::chrono::seconds(10)) == std::future_status::ready);

			// Everything up to the last frame, then the end of the track.
			bool ended = false;
			// Reads come back at the track's one scale, so values compare directly.
			uint64_t last_timestamp = first_frame ? first_frame->frame.timestamp.value : 0;
			for (;;) {
				next = media->next();
				if (next.wait_for(std::chrono::seconds(10)) != std::future_status::ready)
					break;
				auto result = next.get();
				if (!result)
					break;
				if (!*result) {
					ended = true;
					break;
				}
				CHECK(!std::holds_alternative<moq::MediaRead::kGap>((*result)->get_variant()));
				if (const auto *frame = std::get_if<moq::MediaRead::kFrame>(&(*result)->get_variant()))
					last_timestamp = frame->frame.timestamp.value;
			}
			CHECK(ended);
			CHECK(first_frame && last_timestamp > first_frame->frame.timestamp.value);
		}
	}
	printf("stop drains the session: ok\n");
}

void TestConnection()
{
	// Settings moq-ffi refuses fail the start before any capture begins.
	for (bool keylog : {false, true}) {
		reset(BAD_URL);
		if (keylog)
			g_service_settings["keylog"] = true;
		else
			g_service_settings["protocol_version"] = "moq-bogus-99";
		g_rate_control = "CRF";
		MoQOutput o(nullptr, OUTPUT);
		CHECK(!o.Start());
		CHECK(g_begin_capture == 0);
		CHECK(g_initialize == 0 && g_update_calls == 0);
		CHECK(signalCount() == 1);
		CHECK(signalAt(0).code == OBS_OUTPUT_CONNECT_FAILED);
		CHECK(signalAt(0).last_error.find(keylog ? "SSLKEYLOGFILE" : "moq-bogus-99") != std::string::npos);
	}
	printf("invalid service settings: ok\n");

	// Over https:// nothing vouches for the relay's generated certificate, so only
	// a matching insecure_tls_origin connects.
	{
		TestRelay relay;
		reset(relay.Url("https"));
		g_service_settings["insecure_tls_origin"] = relay.Url("https");
		MoQOutput o(nullptr, OUTPUT);
		CHECK(o.Start());
		CHECK(WaitFor([&] { return o.IsLiveSession(); }));
		MoQOutput::ConnectionStats stats;
		CHECK(o.TryGetConnectionStats(&stats) && stats.tls_insecure);
		CHECK(signalCount() == 0);
		o.Stop();
	}
	// A valid but different origin keeps verification enabled, and malformed input
	// fails before any relay request.
	{
		TestRelay relay;
		reset(relay.Url("https"));
		g_service_settings["insecure_tls_origin"] = "https://other.example";
		{
			MoQOutput o(nullptr, OUTPUT);
			CHECK(o.Start());
			CHECK(WaitFor([] { return signalCount() == 1; }));
			CHECK(signalAt(0).code == OBS_OUTPUT_DISCONNECTED ||
			      signalAt(0).code == OBS_OUTPUT_CONNECT_FAILED);
			CHECK(relay.Accepted() == 0);
		}
		reset(relay.Url("https"));
		g_service_settings["insecure_tls_origin"] = "https://relay/path";
		{
			MoQOutput malformed(nullptr, OUTPUT);
			CHECK(!malformed.Start());
			CHECK(signalCount() == 1 && signalAt(0).code == OBS_OUTPUT_CONNECT_FAILED);
			CHECK(relay.Accepted() == 0);
		}
	}
	// The retired keys do nothing, whatever their old "advanced" gate says: a profile that
	// had them switched off must not lose verification or fail its start on upgrade.
	for (bool advanced : {false, true}) {
		TestRelay relay;
		reset(relay.Url("https"));
		g_service_settings = {{"advanced", advanced},
				      {"tls_disable_verify", true},
				      {"insecure_tls", true},
				      {"quic_keylog", true}};
		g_service_settings["version"] = "moq-bogus-99";
		MoQOutput o(nullptr, OUTPUT);
		CHECK(o.Start());
		CHECK(WaitFor([] { return signalCount() == 1; }));
		CHECK(signalAt(0).code == OBS_OUTPUT_CONNECT_FAILED);
		CHECK(relay.Accepted() == 0);
	}
	printf("origin-scoped TLS verification and legacy settings: ok\n");

	// protocol_version offers only the named version.
	{
		const auto versions = moq::versions();
		CHECK(versions.size() > 1);
		for (const auto &version : {versions.front(), versions.back()}) {
			TestRelay relay(true, {versions.back()});
			reset(relay.Url());
			g_service_settings["protocol_version"] = version;
			MoQOutput o(nullptr, OUTPUT);
			CHECK(o.Start());
			if (version == versions.back()) {
				CHECK(WaitFor([&] { return o.IsLiveSession(); }));
				CHECK(signalCount() == 0);
				o.Stop();
			} else {
				CHECK(WaitFor([] { return signalCount() == 1; }));
				CHECK(signalAt(0).code == OBS_OUTPUT_CONNECT_FAILED);
			}
		}
	}
	printf("protocol_version pins the handshake: ok\n");

	// Invalid URLs fail before capture, with moq-ffi's reason attached.
	{
		reset(BAD_URL);
		MoQOutput o(nullptr, OUTPUT);
		CHECK(o.Start());
		CHECK(WaitFor([] { return signalCount() == 1; }));
		CHECK(signalAt(0).code == OBS_OUTPUT_CONNECT_FAILED);
		CHECK(signalAt(0).begin_capture_at == 0);
		CHECK(signalAt(0).last_error.find("url") != std::string::npos);
		std::string reason;
		o.CopyLastFailure(&reason);
		CHECK(!reason.empty());
		CHECK(!o.IsLiveSession());
		// The failure retired the attempt, so nothing it queued can report again.
		MoQOutputStatsTest::Drain(o);
		CHECK(signalCount() == 1);
	}
	printf("fatal before connect: ok\n");

	// A dropped session reconnects on its own, and the dock sees the count.
	{
		TestRelay relay;
		reset(relay.Url());
		MoQOutput o(nullptr, OUTPUT);
		relay.DropSessions([&] {
			CHECK(o.Start());
			CHECK(WaitFor([&] { return relay.Requests() == 1; }));
			CHECK(g_initialize == 1 && g_begin_capture == 0 && !o.IsLiveSession());
		});
		CHECK(WaitFor([&] { return o.IsLiveSession() && g_begin_capture == 1 && relay.Accepted() == 1; }));
		MoQOutputStatsTest::Drain(o);
		CHECK(g_output_refs == 0);
		relay.DropSessions();
		CHECK(WaitFor([&] { return relay.Accepted() == 2; }));
		CHECK(WaitFor([&] { return o.GetReconnectCount() == 1; }));
		MoQOutput::ConnectionStats stats;
		CHECK(WaitFor([&] { return o.TryGetConnectionStats(&stats); }));
		CHECK(stats.reconnects == 1);
		relay.DropSessions();
		CHECK(WaitFor([&] { return o.GetReconnectCount() == 2; }));
		CHECK(WaitFor([&] { return o.TryGetConnectionStats(&stats) && stats.reconnects == 2; }));
		CHECK(signalCount() == 0);
		CHECK(g_begin_capture == 1);
		// The count belongs to one Start().
		o.Stop();
		CHECK(o.GetReconnectCount() == 0);
		CHECK(o.Start());
		CHECK(WaitFor([&] { return o.TryGetConnectionStats(&stats); }));
		CHECK(stats.reconnects == 0 && o.GetReconnectCount() == 0);
		o.Stop();
		CHECK(g_begin_capture == 2);
	}
	printf("reconnect after a drop: ok\n");

	// While a dropped session redials, the dock names why it dropped instead of a
	// bare "offline". The relay is gone, so nothing answers the redial.
	{
		auto relay = std::make_unique<TestRelay>();
		reset(relay->Url());
		MoQOutput o(nullptr, OUTPUT);
		CHECK(o.Start());
		CHECK(WaitFor([&] { return o.IsLiveSession(); }));
		relay.reset();
		MoQOutput::ConnectionStats stats;
		CHECK(WaitFor([&] { return !o.TryGetConnectionStats(&stats); }));
		// Still reconnecting rather than failed, so this is the reconnect path.
		CHECK(o.IsLiveSession());
		CHECK(signalCount() == 0);
		std::string reason;
		o.CopyLastFailure(&reason);
		CHECK(!reason.empty());
		CHECK(reason != "offline");
		o.Stop();
	}
	printf("names the failure while reconnecting: ok\n");

	// A first dial that reaches no session fails the start for good rather than
	// retrying: nothing has ever connected, so the cause is likely setup. The relay
	// is gone before the start, so nothing answers.
	{
		std::string url;
		{
			TestRelay relay;
			url = relay.Url();
		}
		reset(url);
		MoQOutput o(nullptr, OUTPUT);
		CHECK(o.Start());
		CHECK(WaitFor([] { return signalCount() == 1; }));
		// Never reached the server, so OBS must not retry the endpoint.
		CHECK(signalAt(0).code == OBS_OUTPUT_CONNECT_FAILED);
		CHECK(signalAt(0).begin_capture_at == 0);
		CHECK(!signalAt(0).last_error.empty());
		std::string reason;
		o.CopyLastFailure(&reason);
		CHECK(reason == signalAt(0).last_error);
		CHECK(!o.IsLiveSession());
		// The failure retired the attempt, so nothing it queued can report again.
		MoQOutputStatsTest::Drain(o);
		CHECK(signalCount() == 1);
	}
	printf("a failing first dial fails the start: ok\n");
}

void TestTeardown()
{
	// libobs ignores ordinary stop on an inactive initial dial. Force-stop
	// invokes the plugin's stop callback with timestamp zero.
	{
		TestRelay relay(false);
		reset(relay.Url());
		MoQOutput o(nullptr, OUTPUT);
		CHECK(o.Start());
		CHECK(g_initialize == 1 && g_begin_capture == 0);
		g_info.stop(&o, 0);
		// The stop dropped the connect, so only a result it already queued could still run.
		MoQOutputStatsTest::Drain(o);
		CHECK(signalCount() == 1);
		CHECK(signalAt(0).code == OBS_OUTPUT_SUCCESS);
		CHECK(g_begin_capture == 0 && !o.IsLiveSession());
		CHECK(o.Start());
	}
	CHECK(g_begin_capture == 0 && signalCount() == 1 && g_output_refs == 0);
	printf("force-stop and destruction during connect: ok\n");

	// OBS can emit the output stop signal for a delayed pending dial without
	// invoking info.stop. The signal must still retire the attempt before the
	// relay accepts it.
	{
		TestRelay relay;
		reset(relay.Url());
		MoQOutput o(nullptr, OUTPUT);
		relay.DropSessions([&] {
			CHECK(o.Start());
			CHECK(WaitFor([&] { return relay.Requests() == 1; }));
			emitStopSignal();
			CHECK(g_begin_capture == 0);
		});
		CHECK(WaitFor([&] { return relay.Accepted() == 1; }));
		MoQOutputStatsTest::Drain(o);
		CHECK(g_begin_capture == 0 && signalCount() == 0);
	}
	printf("stop signal cancels a pending delayed dial: ok\n");

	// The start handler can read stats, wait for an encoder and stop the
	// output synchronously. None may block on a lock held by the worker.
	{
		TestRelay relay;
		reset(relay.Url());
		MoQOutput o(nullptr, OUTPUT);
		bool pinned = false;
		g_on_start = [&] {
			pinned = g_output_refs > 0 && o.IsLiveSession();
			std::thread encoder([&] { o.TryGetVideoRate(nullptr); });
			encoder.join();
			o.Stop();
		};
		CHECK(o.Start());
		CHECK(WaitFor([] { return signalCount() == 1; }));
		MoQOutputStatsTest::Drain(o);
		CHECK(pinned && g_output_refs == 0);
		CHECK(signalAt(0).code == OBS_OUTPUT_SUCCESS && signalAt(0).begin_capture_at == 1);
		CHECK(!o.IsLiveSession());
	}
	printf("start pins the output across re-entrant Stop: ok\n");

	// A frontend that stops the output straight from the stop signal re-enters
	// Stop() on the worker. It must not deadlock against the report it is inside.
	{
		reset(BAD_URL);
		MoQOutput o(nullptr, OUTPUT);
		g_on_signal = [&o] {
			o.Stop();
		};
		CHECK(o.Start());
		CHECK(WaitFor([] { return signalCount() == 2; }));
		CHECK(signalAt(0).code == OBS_OUTPUT_CONNECT_FAILED);
		CHECK(signalAt(1).code == OBS_OUTPUT_SUCCESS);
	}
	printf("re-entrant Stop from the signal: ok\n");

	// A failure racing a user-initiated Stop must not report afterwards: OBS turns
	// a late OBS_OUTPUT_DISCONNECTED into a reconnect of a stopped stream, because
	// obs_output_signal_stop never checks whether the output is active. Holding the
	// report open shows the Stop() waits for it rather than slipping in between.
	{
		reset(BAD_URL);
		g_stall_last_error = true;
		MoQOutput o(nullptr, OUTPUT);
		CHECK(o.Start());
		CHECK(WaitFor([] { return g_in_report_window.load(); }));
		o.Stop();
		CHECK(signalCount() == 2);
		CHECK(signalAt(0).code == OBS_OUTPUT_CONNECT_FAILED);
		CHECK(signalAt(1).code == OBS_OUTPUT_SUCCESS);
	}
	printf("failure racing user Stop: ok\n");

	// OBS restarts a reconnecting output by calling start again with no stop in
	// between. Both failed redials leave OBS free to retry without starting capture.
	{
		reset(BAD_URL);
		MoQOutput o(nullptr, OUTPUT);
		CHECK(o.Start());
		CHECK(WaitFor([] { return signalCount() == 1; }));
		CHECK(o.Start());
		CHECK(WaitFor([] { return signalCount() == 2; }));
		CHECK(signalAt(0).begin_capture_at == 0);
		CHECK(signalAt(1).begin_capture_at == 0);
		CHECK(signalAt(0).code == OBS_OUTPUT_CONNECT_FAILED && signalAt(1).code == OBS_OUTPUT_CONNECT_FAILED);
		MoQOutputStatsTest::Drain(o);
		CHECK(signalCount() == 2);
	}
	printf("OBS-driven restart: ok\n");

	// A terminal session loss after capture starts OBS reconnect. A failed
	// redial must leave it reconnecting until a fresh attempt starts capture.
	{
		TestRelay relay;
		reset(relay.Url());
		MoQOutput o(nullptr, OUTPUT);
		CHECK(o.Start());
		CHECK(WaitFor([] { return g_begin_capture == 1; }));
		MoQOutputStatsTest::Session(o)->cancel(0);
		CHECK(WaitFor([] { return signalCount() == 1; }));
		CHECK(signalAt(0).code == OBS_OUTPUT_DISCONNECTED);
		g_url = BAD_URL;
		CHECK(o.Start());
		CHECK(WaitFor([] { return signalCount() == 2; }));
		CHECK(signalAt(1).code == OBS_OUTPUT_CONNECT_FAILED && signalAt(1).begin_capture_at == 1);
		g_url = relay.Url();
		CHECK(o.Start());
		CHECK(WaitFor([] { return g_begin_capture == 2; }));
		CHECK(o.IsLiveSession() && signalCount() == 2);
		o.Stop();
	}
	printf("OBS-driven reconnect survives a failed redial: ok\n");

	// A token edited mid-stream replaces the session's tokens, and presenting a
	// newer one or stopping drops the wait on the relay's answer still in flight.
	{
		TestRelay relay;
		reset(relay.Url());
		MoQOutput o(nullptr, OUTPUT);
		CHECK(!o.PresentToken("early"));
		CHECK(o.Start());
		CHECK(WaitFor([&] { return o.IsLiveSession(); }));
		CHECK(o.PresentToken("fresh"));
		CHECK(o.PresentToken("fresher"));
		// The default protocol carries no in-band AUTH, so the relay's refusal is
		// kept for the dock while the stream stays up.
		CHECK(WaitFor([&] { return o.PollToken().state == MoQTokenPresentation::State::Refused; }));
		CHECK(!o.PollToken().reason.empty());
		CHECK(o.IsLiveSession());
		CHECK(signalCount() == 0);
		o.Stop();
		CHECK(!o.PresentToken("late"));
		CHECK(o.PollToken().state == MoQTokenPresentation::State::Idle);
	}
	printf("present a token mid-stream: ok\n");

	// Restarts and teardown racing failures still in flight, repeatedly. Whatever
	// the order, each Start() reports at most once, and nothing reports once the
	// output is gone.
	{
		const int rounds = 100;
		for (int round = 0; round < rounds; round++) {
			reset(BAD_URL);
			auto *o = new MoQOutput(nullptr, OUTPUT);
			CHECK(o->Start());
			if (round % 2)
				CHECK(o->Start());
			delete o;
			g_destroyed = true;
			// Only the starts may report a failure.
			const size_t starts = round % 2 ? 2 : 1;
			CHECK(signalCount() <= starts);
		}
		// A late report could only come from a continuation, and the destructor joined the
		// worker that runs them.
		CHECK(g_signals_after_destroy == 0);
	}
	printf("failures outliving the output: ok\n");

	{
		TestRelay relay;
		reset(relay.Url());
		g_capture_ok = false;
		MoQOutput o(nullptr, OUTPUT);
		CHECK(o.Start());
		CHECK(WaitFor([] { return signalCount() == 1; }));
		MoQOutputStatsTest::Drain(o);
		CHECK(!o.IsLiveSession());
		CHECK(signalAt(0).code == OBS_OUTPUT_ERROR);
		CHECK(signalAt(0).begin_capture_at == 1);
		CHECK(signalAt(0).last_error == "Failed to begin data capture");
		CHECK(g_output_refs == 0);
	}
	CHECK(signalCount() == 1);
	printf("failed capture rolls back and destroy never signals: ok\n");

	{
		// A delayed output invokes the callback after it is already active. The
		// callback must signal an error instead of leaving that output active.
		TestRelay relay;
		reset(relay.Url());
		g_capture_ok = false;
		g_output_active = true;
		MoQOutput o(nullptr, OUTPUT);
		CHECK(o.Start());
		CHECK(WaitFor([] { return signalCount() == 1; }));
		CHECK(signalAt(0).code == OBS_OUTPUT_ERROR);
	}
	printf("delayed-start rejection stops the active output: ok\n");

	{
		TestRelay relay(false);
		reset(relay.Url());
		MoQOutput o(nullptr, OUTPUT);
		CHECK(o.Start());
		auto bytes = TestH264Keyframe();
		auto video = videoPacket(bytes, 0);
		std::promise<void> resume;
		MoQOutputStatsTest::Block(o, resume);
		o.Data(nullptr);
		o.Data(nullptr);
		o.Data(&video);
		CHECK(o.GetTotalBytes() == 0);
		CHECK(signalCount() == 0);
		resume.set_value();
		MoQOutputStatsTest::Drain(o);
		CHECK(signalCount() == 1);
		CHECK(signalAt(0).code == OBS_OUTPUT_ENCODE_ERROR);
	}
	CHECK(signalCount() == 1);
	printf("asynchronous encode error: ok\n");

	{
		TestRelay relay(false);
		reset(relay.Url());
		MoQOutput o(nullptr, OUTPUT);
		CHECK(o.Start());
		std::promise<void> resume;
		MoQOutputStatsTest::Block(o, resume);
		o.Data(nullptr);
		o.Stop();
		CHECK(o.Start());
		resume.set_value();
		MoQOutputStatsTest::Drain(o);
		CHECK(signalCount() == 1 && signalAt(0).code == OBS_OUTPUT_SUCCESS);
		CHECK(MoQOutputStatsTest::Identity(o).has_value());
	}
	CHECK(signalCount() == 1);
	printf("stop retires queued encode errors before restart: ok\n");

	{
		// OBS full_stop issues both callbacks, in this order.
		TestRelay relay(false);
		reset(relay.Url());
		MoQOutput o(nullptr, OUTPUT);
		CHECK(o.Start());
		o.Stop();
		o.Data(nullptr);
		MoQOutputStatsTest::Drain(o);
		CHECK(signalCount() == 2);
		CHECK(signalAt(0).code == OBS_OUTPUT_SUCCESS);
		CHECK(signalAt(1).code == OBS_OUTPUT_ENCODE_ERROR);
	}
	printf("forced stop preserves the encode error: ok\n");

	{
		reset(BAD_URL);
		MoQOutput o(nullptr, OUTPUT);
		std::atomic<bool> pinned{false};
		g_on_signal = [&] {
			pinned = g_output_refs > 0;
			// A frontend waiting for the encoder thread must not deadlock
			// with that thread reporting an error from encoded_packet.
			std::thread encoder([&] { o.Data(nullptr); });
			encoder.join();
		};
		CHECK(o.Start());
		CHECK(WaitFor([] { return signalCount() == 1; }));
		MoQOutputStatsTest::Drain(o);
		CHECK(pinned);
		CHECK(signalCount() == 1 && signalAt(0).code == OBS_OUTPUT_CONNECT_FAILED);
	}
	CHECK(g_output_refs == 0);
	printf("failure pins the output and excludes a racing encode error: ok\n");

	{
		MoQWorker worker;
		CHECK(worker.Executor()([] { throw std::runtime_error("worker"); }));
		CHECK(worker.Executor()([] { throw 1; }));
		Drain(worker);
	}
	printf("worker survives exceptions: ok\n");
}

} // namespace

int main(int argc, char **argv)
{
	// Before any thread starts: the key log test needs the variable missing.
	unsetenv("SSLKEYLOGFILE");
	register_moq_output();
	CHECK(g_info.get_congestion && g_info.get_dropped_frames);
	CHECK(g_info.get_congestion(nullptr) == 0 && g_info.get_dropped_frames(nullptr) == 0);
	const int result = RunTestGroups(argc, argv,
					 {
						 {"packets", TestPackets},
						 {"outages", TestOutages},
						 {"sessions", TestSessions},
						 {"rates", TestRates},
						 {"simulcast", TestSimulcast},
						 {"connection", TestConnection},
						 {"teardown", TestTeardown},
					 });

	// Join moq-ffi's runtime threads as obs_module_unload does, or one that exited idle is
	// still unjoined at exit, which ThreadSanitizer reports as a leak.
	moq::shutdown();

	if (g_failures) {
		fprintf(stderr, "%d failure(s)\n", g_failures);
		return 1;
	}
	if (argc == 1)
		printf("all MoQOutput tests passed\n");
	return result;
}
