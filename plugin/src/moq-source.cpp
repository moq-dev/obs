// SPDX-License-Identifier: GPL-2.0-or-later
#include <obs-module.h>
#include <util/threading.h>
#include <util/platform.h>
#include <util/darray.h>
#include <util/dstr.h>

#include <moq/moq.hpp>

#include <algorithm>
#include <climits>
#include <chrono>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <random>
#include <optional>
#include <string>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#ifdef _WIN32
#define strncasecmp _strnicmp
#endif
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>
}

#include "moq-dial.h"
#include "moq-implementation.h"
#include "moq-source.h"
#include "moq-url.h"
#include "moq-worker.h"
#include "logger.h"

// moq-mux's DELAY_MAX, in nanoseconds: the cap on a playout delay and on a catalog warmup.
static constexpr uint64_t kDelayMax = 10'000'000'000;
// The furthest any Latest join reaches back: the longest playout delay plus the longest warmup.
static constexpr uint64_t kResumeReach = 2 * kDelayMax;
// Match libobs's strict MAX_TS_VAR check for out-of-bounds timestamps (nanoseconds).
// https://github.com/obsproject/obs-studio/blob/32.2.2/libobs/obs-internal.h#L1059-L1067
static constexpr uint64_t kObsTimestampVariance = 2'000'000'000;

// Map a catalog video codec string to an FFmpeg codec ID
static AVCodecID codec_string_to_id(const char *codec, size_t len)
{
	if (!codec || len == 0) {
		return AV_CODEC_ID_NONE;
	}

	// H.264/AVC
	if ((len >= 4 && strncasecmp(codec, "h264", 4) == 0) || (len >= 3 && strncasecmp(codec, "avc", 3) == 0)) {
		return AV_CODEC_ID_H264;
	}

	// HEVC/H.265
	if ((len >= 4 && strncasecmp(codec, "hevc", 4) == 0) || (len >= 4 && strncasecmp(codec, "h265", 4) == 0) ||
	    (len >= 4 && strncasecmp(codec, "hev1", 4) == 0) || (len >= 4 && strncasecmp(codec, "hvc1", 4) == 0)) {
		return AV_CODEC_ID_HEVC;
	}

	// VP9
	if ((len >= 3 && strncasecmp(codec, "vp9", 3) == 0) || (len >= 4 && strncasecmp(codec, "vp09", 4) == 0)) {
		return AV_CODEC_ID_VP9;
	}

	// AV1
	if ((len >= 3 && strncasecmp(codec, "av1", 3) == 0) || (len >= 4 && strncasecmp(codec, "av01", 4) == 0)) {
		return AV_CODEC_ID_AV1;
	}

	// VP8
	if (len >= 3 && strncasecmp(codec, "vp8", 3) == 0) {
		return AV_CODEC_ID_VP8;
	}

	return AV_CODEC_ID_NONE;
}

namespace {

struct moq_source;

// Floor to OBS nanoseconds, which must also fit a signed FFmpeg PTS. Unscaled
// group keys have no media time. Avoid even intermediate overflow on every ABI.
static std::optional<uint64_t> moq_source_nanoseconds(const moq::Timestamp &timestamp)
{
	constexpr uint64_t ns = 1'000'000'000;
	if (!timestamp.scale || !*timestamp.scale)
		return std::nullopt;
	const uint64_t scale = *timestamp.scale;
	const uint64_t whole = timestamp.value / scale;
	if (whole > INT64_MAX / ns)
		return std::nullopt;
	const uint64_t rem = timestamp.value % scale;
	uint64_t fraction = 0;
	if (rem <= UINT64_MAX / ns) {
		fraction = rem * ns / scale;
	} else {
		// Long multiplication of rem * ns, keeping the quotient and the
		// remainder separately. Both addends are below scale, so at most
		// one carry is needed, even when scale itself is UINT64_MAX.
		uint64_t rest = 0;
		auto add = [&](uint64_t value) {
			if (rest >= scale - value) {
				rest -= scale - value;
				++fraction;
			} else {
				rest += value;
			}
		};
		for (uint64_t bit = 1ULL << 29; bit; bit >>= 1) {
			fraction *= 2;
			add(rest);
			if (ns & bit)
				add(rem);
		}
	}
	const uint64_t result = whole * ns + fraction;
	if (result > INT64_MAX)
		return std::nullopt;
	return result;
}

enum class Decoded { Pending, Ready, Failed };
// Full: the decoder refused the packet until its pending pictures are taken.
enum class Sent { Accepted, Full, Failed };

// A track owns its codec and converted output, including while it is only a candidate.
struct VideoDecoder {
	AVCodecContext *codec_ctx = nullptr;
	AVPixelFormat current_pix_fmt = AV_PIX_FMT_NONE;
	SwsContext *sws_ctx = nullptr;
	bool got_keyframe = false;
	// End can precede the old encoder's final packets, whose timestamps are below it.
	std::optional<uint64_t> end_ns;
	uint32_t frames_waiting_for_keyframe = 0;
	uint32_t consecutive_decode_errors = 0;
	obs_source_frame frame = {};
	uint8_t *frame_buffer = nullptr;
	std::vector<uint8_t> packet_buffer;

	~VideoDecoder()
	{
		if (sws_ctx)
			sws_freeContext(sws_ctx);
		if (codec_ctx)
			avcodec_free_context(&codec_ctx);
		bfree(frame_buffer);
	}
};

// How a decoded audio rendition reaches OBS: the channel count moq-audio remixes to, the
// OBS layout that places those channels, and the rate moq-audio resamples to.
struct AudioLayout {
	uint32_t channels = 0;
	enum speaker_layout speakers = SPEAKERS_UNKNOWN;
	uint32_t sample_rate = 0;
};

// Own the ranked snapshot while setup asynchronously tries each rendition once.
struct AudioSelection {
	std::vector<std::pair<std::string, moq::Audio>> candidates;
	size_t next = 0;
};

// Both tracks of a publisher share an origin, even while the previous
// publisher is draining. Overlap trimming stays in the media clock.
struct Timeline {
	std::optional<uint64_t> origin;
	uint64_t base = 0;
	std::optional<uint64_t> video, audio;
	uint64_t audio_floor = 0, video_floor = 0;
};

// One subscribed track: what it is, the consumer once subscribed, and the pending
// call that subscribes or reads its next frame. Dropping it cancels that call.
struct Track {
	Track(const char *kind, std::string id) : kind(kind), id(std::move(id)) {}

	// "Video" or "Audio", for the log.
	const char *kind;
	// The rendition's catalog ID.
	std::string id;
	// The publisher identity the track reads, so a newer one resubscribes even an unchanged rendition.
	uint64_t identity = 0;
	std::shared_ptr<Timeline> timeline;
	// The rendition the decoder was built from.
	std::optional<moq::Video> video_config;
	std::optional<moq::Audio> audio_config;
	std::unique_ptr<VideoDecoder> video_decoder;
	AudioLayout audio_layout;
	uint64_t audio_frames = 0;
	// A candidate that decoded a frame, which the audio it replaces holds its output for.
	bool decoding = false;
	// Where the audio the rendition this one replaces output ends, in OBS nanoseconds, until a
	// frame passes it.
	std::optional<uint64_t> resume;
	// Where the newest frame this track read starts, in OBS nanoseconds.
	uint64_t latest = 0;
	// For a decoding candidate, how far the audio it replaces may read on without it decoding
	// another frame before it counts as stalled, in OBS nanoseconds.
	uint64_t deadline = 0;

	// Video reads encoded frames to decode here; audio reads PCM moq-audio decoded.
	std::shared_ptr<moq::MediaTrackConsumer> consumer;
	std::shared_ptr<moq::AudioConsumer> audio_consumer;
	std::shared_ptr<AudioSelection> audio_selection;
	std::optional<moq::Continuation> call;
};

using Clock = std::chrono::steady_clock;

struct Backoff {
	Clock::time_point due = Clock::time_point::max();
	int delay_ms = 1000;

	void schedule()
	{
		static thread_local std::mt19937 rng(std::random_device{}());
		const int jitter = delay_ms * 15 / 100;
		const int ms = std::uniform_int_distribution<int>(delay_ms - jitter, delay_ms + jitter)(rng);
		due = Clock::now() + std::chrono::milliseconds(std::min(ms, 15000));
		delay_ms = std::min(delay_ms * 2, 15000);
	}

	bool take(Clock::time_point now)
	{
		if (due > now)
			return false;
		due = Clock::time_point::max();
		return true;
	}
};

// Everything one connect owns, from the client to the tracks. A reconnect, a
// settings change, a terminal failure, or destroy drops it whole, which cancels
// every pending call it holds.
struct Connection {
	uint64_t revision = 0;
	std::string url;
	std::string broadcast;

	std::shared_ptr<moq::Client> client;
	std::shared_ptr<moq::Session> session;
	std::shared_ptr<moq::Following> announced;

	// How many publisher identities `announced` has handed out; the newest is the one read.
	uint64_t identity = 0;
	std::shared_ptr<Timeline> timeline;
	std::shared_ptr<moq::BroadcastConsumer> consumer;
	std::shared_ptr<moq::MediaCatalogConsumer> catalog;
	std::optional<moq::Catalog> catalog_snapshot;
	std::shared_ptr<moq::Viewer> viewer;
	Backoff retry_catalog, retry_video, retry_audio;

	// The connect, then the session's lifecycle revisions.
	std::optional<moq::Continuation> session_call;
	// Waiting for the next publisher identity.
	std::optional<moq::Continuation> available_call;
	// Subscribing to the identity's catalog, then its next update.
	std::optional<moq::Continuation> catalog_call;

	std::shared_ptr<Track> video;
	std::shared_ptr<Track> audio;
	std::shared_ptr<Track> pending_video;
	std::shared_ptr<Track> pending_audio;
	// Where the audio output so far ends, which a replacement on the same timeline resumes at,
	// even once the track that output it has failed. Set only by a rendition on the catalog's
	// own broadcast: a sibling's publisher can restart unseen while the catalog stays online.
	struct AudioEnd {
		// In OBS nanoseconds.
		uint64_t at;
		// The publisher identity that output it.
		uint64_t identity;
	};
	std::optional<AudioEnd> audio_end;
};

struct moq_source {
	obs_source_t *source = nullptr;

	// Guards everything below. Every continuation takes it, so it also serializes
	// them against update and destroy on the OBS threads.
	std::mutex mutex;

	// Settings - current active connection settings
	std::string url;
	std::string broadcast;
	std::string token;
	bool keylog = false;
	std::string status = "Disconnected";
	Backoff reconnect;
	// End of the last output of each kind and when the newest one was sent.
	uint64_t next_audio = 0, next_video = 0;
	std::optional<Clock::time_point> last_output;

	// The current connection, or null while disconnected. A continuation for any
	// other connection is stale and returns without touching anything.
	std::shared_ptr<Connection> connection;

	// Runs every continuation; destroy stops it before freeing the source.
	MoQWorker worker;
};

} // namespace

// Forward declarations
static void moq_source_update(void *data, obs_data_t *settings);
static void moq_source_destroy(void *data);
static obs_properties_t *moq_source_properties(void *data);
static void moq_source_get_defaults(obs_data_t *settings);

// Helper functions
static void moq_source_reconnect(struct moq_source *ctx);
static void moq_source_disconnect_locked(struct moq_source *ctx);
static void moq_source_blank_video(struct moq_source *ctx);
static void moq_source_on_connect(struct moq_source *ctx, const std::shared_ptr<Connection> &conn,
				  moq::expected<std::shared_ptr<moq::Session>> result);
static void moq_source_next_broadcast(struct moq_source *ctx, const std::shared_ptr<Connection> &conn);
static void moq_source_on_broadcast(struct moq_source *ctx, const std::shared_ptr<Connection> &conn,
				    moq::expected<std::shared_ptr<moq::BroadcastConsumer>> result);
static void moq_source_on_catalogs(struct moq_source *ctx, const std::shared_ptr<Connection> &conn,
				   moq::expected<std::shared_ptr<moq::MediaCatalogConsumer>> result);
static void moq_source_watch_state(struct moq_source *ctx, const std::shared_ptr<Connection> &conn);
static void moq_source_on_state(struct moq_source *ctx, const std::shared_ptr<Connection> &conn,
				moq::expected<moq::ConnectionState> result);
static void moq_source_on_catalog(struct moq_source *ctx, const std::shared_ptr<Connection> &conn,
				  moq::expected<std::optional<moq::Catalog>> result);
static void moq_source_next_catalog(struct moq_source *ctx, const std::shared_ptr<Connection> &conn);
static std::unique_ptr<VideoDecoder> moq_source_prepare_decoder(const moq::Video &config);
static void moq_source_clear_video_locked(struct moq_source *ctx);
static void moq_source_subscribe_video(struct moq_source *ctx, const std::shared_ptr<Connection> &conn,
				       const moq::Catalog &catalog);
static void moq_source_clear_audio_locked(struct moq_source *ctx);
static void moq_source_subscribe_audio(struct moq_source *ctx, const std::shared_ptr<Connection> &conn,
				       const moq::Catalog &catalog);
static void moq_source_try_audio(struct moq_source *ctx, const std::shared_ptr<Connection> &conn,
				 const std::shared_ptr<AudioSelection> &selection);
static Sent moq_source_send_packet(VideoDecoder &decoder, const moq::MediaFrame &frame_data, uint64_t pts);
static Decoded moq_source_receive_frame(VideoDecoder &decoder);

// Wraps a continuation so it runs under ctx->mutex, and only while `conn` is still
// the source's connection. Dropping a connection cancels its calls, but a result
// that already completed may be queued on the worker by then.
template<typename Output, typename Callback>
static std::function<void(Output)> moq_source_current(struct moq_source *ctx, const std::shared_ptr<Connection> &conn,
						      Callback callback)
{
	return [ctx, weak = std::weak_ptr<Connection>(conn), callback = std::move(callback)](Output output) {
		std::lock_guard<std::mutex> lock(ctx->mutex);
		auto current = weak.lock();
		if (!current || current != ctx->connection)
			return;
		callback(ctx, current, std::move(output));
	};
}

// Wraps a continuation so it also runs only while `conn` reads the publisher identity it
// was issued for. Replacing the identity cancels its calls, but a result may be queued.
template<typename Output>
static std::function<void(Output)>
moq_source_identity_current(struct moq_source *ctx, const std::shared_ptr<Connection> &conn,
			    void (*callback)(struct moq_source *, const std::shared_ptr<Connection> &, Output))
{
	return moq_source_current<Output>(ctx, conn,
					  [identity = conn->identity, callback](struct moq_source *ctx,
										const std::shared_ptr<Connection> &conn,
										Output output) {
						  if (conn->consumer && conn->identity == identity)
							  callback(ctx, conn, std::move(output));
					  });
}

static void *moq_source_create(obs_data_t *settings, obs_source_t *source)
{
	if (!source)
		return nullptr;
	auto ctx = std::make_unique<moq_source>();
	ctx->source = source;
	// Load settings from OBS - this will auto-connect if settings are valid
	// (moq_source_update detects settings changed from empty and reconnects)
	moq_source_update(ctx.get(), settings);

	return ctx.release();
}

static void moq_source_destroy(void *data)
{
	auto *ctx = static_cast<struct moq_source *>(data);

	{
		// Dropping the connection cancels every call it had pending.
		std::lock_guard<std::mutex> lock(ctx->mutex);
		moq_source_disconnect_locked(ctx);
	}
	// Drops whatever is still queued and waits out a continuation in flight, which
	// may be parked on ctx->mutex; so this must not hold it. Nothing touches ctx
	// once it returns.
	ctx->worker.Stop();

	delete ctx;
}

// Relay URLs can embed credentials (userinfo) or a query/path token; MoQRedactUrl
// strips those for logging (see moq-url.h).

static void moq_source_update(void *data, obs_data_t *settings)
{
	auto *ctx = static_cast<struct moq_source *>(data);

	if (!settings)
		return;
	const char *url_value = obs_data_get_string(settings, "url");
	const char *broadcast_value = obs_data_get_string(settings, "broadcast");
	const std::string url = url_value ? url_value : "";
	const std::string broadcast = broadcast_value ? broadcast_value : "";
	const char *token_value = obs_data_get_string(settings, "bearer_token");
	// Trimmed like the publish dock's token, since a pasted token often carries a stray newline.
	std::string token = token_value ? token_value : "";
	const auto token_start = token.find_first_not_of(" \t\r\n");
	token = token_start == std::string::npos
			? std::string()
			: token.substr(token_start, token.find_last_not_of(" \t\r\n") - token_start + 1);
	const bool keylog = obs_data_get_bool(settings, "quic_keylog");

	std::lock_guard<std::mutex> lock(ctx->mutex);
	if (url == ctx->url && broadcast == ctx->broadcast && token == ctx->token && keylog == ctx->keylog)
		return;
	ctx->url = url;
	ctx->broadcast = broadcast;
	ctx->token = token;
	ctx->keylog = keylog;
	moq_source_reconnect(ctx);
}

static void moq_source_get_defaults(obs_data_t *settings)
{
	obs_data_set_default_string(settings, "url", "");
	obs_data_set_default_string(settings, "bearer_token", "");
	obs_data_set_default_string(settings, "broadcast", "obs/test");
	obs_data_set_default_bool(settings, "quic_keylog", false);
}

static obs_properties_t *moq_source_properties(void *data)
{
	obs_properties_t *props = obs_properties_create();

	auto *url = obs_properties_add_text(props, "url", "URL", OBS_TEXT_DEFAULT);
	obs_property_set_long_description(url, "Relay URL. Leave empty to keep this source disconnected.");
	auto *token = obs_properties_add_text(props, "bearer_token", "Bearer token", OBS_TEXT_PASSWORD);
	obs_property_set_long_description(token,
					  "Bearer token. Use HTTPS or another secure relay URL when a token is set.");
	auto *broadcast = obs_properties_add_text(props, "broadcast", "Broadcast name (optional)", OBS_TEXT_DEFAULT);
	obs_property_set_long_description(broadcast,
					  "Broadcast to follow. Empty follows the unnamed broadcast at the URL path.");
	// Writes TLS session secrets to the file SSLKEYLOGFILE names, to decrypt a packet
	// capture; without SSLKEYLOGFILE the dial fails.
	auto *keylog = obs_properties_add_bool(props, "quic_keylog", "TLS key log");
	obs_property_set_long_description(
		keylog, "Writes TLS secrets to SSLKEYLOGFILE. Enabling this fails unless OBS has SSLKEYLOGFILE set.");
	auto *ctx = static_cast<moq_source *>(data);
	std::string label = "Status: ";
	if (ctx) {
		std::lock_guard<std::mutex> lock(ctx->mutex);
		label += ctx->status;
	} else {
		label += "Disconnected";
	}
	auto *status = obs_properties_add_text(props, "status", label.c_str(), OBS_TEXT_INFO);
	obs_property_set_enabled(status, false);
	auto *button = obs_properties_add_button2(
		props, "reconnect", "Reconnect",
		[](obs_properties_t *, obs_property_t *, void *data) {
			if (auto *ctx = static_cast<moq_source *>(data)) {
				std::lock_guard<std::mutex> lock(ctx->mutex);
				moq_source_reconnect(ctx);
			}
			return false;
		},
		ctx);
	obs_property_set_enabled(button, ctx != nullptr);

	return props;
}

// Called under the source lock. OBS may synchronously ask for properties again.
static void moq_source_status(moq_source *ctx, const std::string &status)
{
	if (ctx->status == status)
		return;
	ctx->status = status;
	ctx->worker.Executor()([ctx] { obs_source_update_properties(ctx->source); });
}

static void moq_source_dial(moq_source *ctx);
static void moq_source_subscribe_catalog(moq_source *ctx, const std::shared_ptr<Connection> &conn);

// Recheck deadlines under the lock. A wake racing a settings or identity
// change can never run an old request or retain a stale connection.
static void moq_source_arm(moq_source *ctx)
{
	auto due = ctx->reconnect.due;
	if (auto conn = ctx->connection)
		due = std::min({due, conn->retry_catalog.due, conn->retry_video.due, conn->retry_audio.due});
	if (due == Clock::time_point::max()) {
		ctx->worker.WakeAt(due, {});
		return;
	}
	ctx->worker.WakeAt(due, [ctx] {
		std::lock_guard<std::mutex> lock(ctx->mutex);
		const auto now = Clock::now();
		if (ctx->reconnect.take(now))
			moq_source_dial(ctx);
		if (auto conn = ctx->connection) {
			if (conn->retry_catalog.take(now))
				moq_source_subscribe_catalog(ctx, conn);
			if (conn->catalog_snapshot) {
				if (conn->retry_video.take(now)) {
					conn->pending_video.reset();
					moq_source_subscribe_video(ctx, conn, *conn->catalog_snapshot);
				}
				if (conn->retry_audio.take(now)) {
					conn->pending_audio.reset();
					moq_source_subscribe_audio(ctx, conn, *conn->catalog_snapshot);
				}
			}
		}
		moq_source_arm(ctx);
	});
}

static void moq_source_fail_locked(moq_source *ctx, const moq::Error &error, bool local = false)
{
	const auto &kind = error.get_variant();
	const bool retry = !local && !moq::error_is_auth(error) && !std::holds_alternative<moq::Error::kUrl>(kind) &&
			   !std::holds_alternative<moq::Error::kConfig>(kind) &&
			   !std::holds_alternative<moq::Error::kInvalidPrefix>(kind) &&
			   !std::holds_alternative<moq::Error::kInvalidIdentity>(kind);
	moq_source_disconnect_locked(ctx);
	moq_source_blank_video(ctx);
	moq_source_status(ctx, error.to_string() + (retry ? " (retrying…)" : ""));
	if (retry) {
		ctx->reconnect.schedule();
		moq_source_arm(ctx);
	}
}

static moq::ClientConfig moq_source_client_config(const moq_source &ctx)
{
	moq::ClientConfig config;
	config.quic.keylog = ctx.keylog;
	if (!ctx.token.empty())
		config.tokens = {ctx.token};
	config.implementation = MoQImplementation();
	return config;
}

// An explicit reconnect starts a new retry sequence under the source lock.
static void moq_source_reconnect(struct moq_source *ctx)
{
	moq_source_disconnect_locked(ctx);
	ctx->reconnect = {};
	moq_source_blank_video(ctx);
	if (ctx->connection)
		return; // An update re-entered while blanking.
	if (ctx->url.empty()) {
		moq_source_status(ctx, "Disconnected");
		return;
	}
	moq_source_dial(ctx);
}

static void moq_source_dial(moq_source *ctx)
{
	// moq-tokio Client::supports. Unsupported schemes surface as Connect,
	// indistinguishable from transient dial failures once handed to the FFI.
	auto scheme = ctx->url.substr(0, ctx->url.find(':'));
	for (auto &c : scheme)
		if (c >= 'A' && c <= 'Z')
			c += 'a' - 'A';
	if (ctx->url.find(':') != std::string::npos && scheme != "http" && scheme != "https" && scheme != "ws" &&
	    scheme != "wss" && scheme != "moqt" && scheme != "moql" && scheme != "tcp" && scheme != "tls" &&
	    scheme != "unix") {
		moq_source_status(ctx, "Unsupported relay URL scheme");
		return;
	}
	if (!ctx->token.empty()) {
		if (scheme.empty() ||
		    scheme.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ") !=
			    std::string::npos ||
		    MoQDial::IsCleartext(scheme)) {
			moq_source_status(ctx, "Bearer token requires a secure relay URL");
			LOG_ERROR("%s", ctx->status.c_str());
			return;
		}
		// Unix dials carry the request target in the URL's path query parameter.
		const bool unix_socket = strncasecmp(scheme.c_str(), "unix", 5) == 0;
		auto target = ctx->url.substr(0, ctx->url.find('#'));
		if (unix_socket)
			target = MoQQueryValue(target, "path").value_or("");
		if (MoQQueryValue(target, "jwt")) {
			moq_source_status(ctx, "Remove the URL's jwt parameter before setting a bearer token");
			LOG_ERROR("%s", ctx->status.c_str());
			return;
		}
	}

	auto conn = std::make_shared<Connection>();
	conn->url = ctx->url;
	conn->broadcast = ctx->broadcast;
	// Neither origin side is wired, so the session's consume side carries the
	// remote's announcements.
	auto client = moq::Client::init(moq_source_client_config(*ctx));
	if (!client) {
		moq_source_status(ctx, client.error().to_string());
		LOG_ERROR("Failed to create MoQ client: %s", client.error().to_string().c_str());
		return;
	}
	conn->client = *client;
	ctx->connection = conn;
	if (ctx->reconnect.delay_ms == 1000)
		moq_source_status(ctx, "Connecting…");

	LOG_INFO("Connecting to MoQ server: %s", MoQRedactUrl(conn->url).c_str());

	conn->session_call = conn->client->connect(conn->url).then(
		ctx->worker.Executor(),
		moq_source_current<moq::expected<std::shared_ptr<moq::Session>>>(ctx, conn, moq_source_on_connect));
}

static void moq_source_on_connect(struct moq_source *ctx, const std::shared_ptr<Connection> &conn,
				  moq::expected<std::shared_ptr<moq::Session>> result)
{
	if (!result) {
		LOG_ERROR("MoQ session error: %s", result.error().to_string().c_str());
		moq_source_fail_locked(ctx, result.error());
		return;
	}

	conn->session = *result;
	moq_source_on_state(ctx, conn, conn->session->state());
	if (ctx->connection != conn)
		return;

	// Wait for the broadcast to be announced. Announcements arrive over the session
	// after it connects, so resolving against only what is announced *now* would race
	// them and blank the source for a broadcast that is live.
	auto announced = conn->session->consume()->follow(conn->broadcast, nullptr);
	if (!announced) {
		LOG_ERROR("Failed to request broadcast '%s': %s", conn->broadcast.c_str(),
			  announced.error().to_string().c_str());
		moq_source_fail_locked(ctx, announced.error(), true);
		return;
	}
	conn->announced = *announced;
	LOG_INFO("Requesting broadcast: %s", conn->broadcast.c_str());

	moq_source_next_broadcast(ctx, conn);
}

// Waits for the next publisher identity: the first one announced, then each that takes over
// or returns after the broadcast went offline.
static void moq_source_next_broadcast(struct moq_source *ctx, const std::shared_ptr<Connection> &conn)
{
	conn->available_call = conn->announced->available().then(
		ctx->worker.Executor(), moq_source_current<moq::expected<std::shared_ptr<moq::BroadcastConsumer>>>(
						ctx, conn, moq_source_on_broadcast));
}

static void moq_source_on_broadcast(struct moq_source *ctx, const std::shared_ptr<Connection> &conn,
				    moq::expected<std::shared_ptr<moq::BroadcastConsumer>> result)
{
	if (!result) {
		LOG_ERROR("Failed to resolve broadcast '%s': %s", conn->broadcast.c_str(),
			  result.error().to_string().c_str());
		moq_source_fail_locked(ctx, result.error());
		return;
	}

	// A new announcement supersedes catalog work, including retries. Keep
	// playing the old tracks until the replacements commit.
	conn->catalog_call.reset();
	conn->catalog.reset();
	conn->catalog_snapshot.reset();
	conn->viewer.reset();
	conn->pending_video.reset();
	conn->pending_audio.reset();
	conn->retry_catalog = {};
	conn->retry_video = {};
	conn->retry_audio = {};
	moq_source_arm(ctx);
	conn->consumer = *result;
	if (!conn->consumer) {
		LOG_INFO("Broadcast went offline: %s", conn->broadcast.c_str());
		moq_source_status(ctx, "Connected (waiting for broadcast)");
	} else {
		if (conn->identity++ > 0)
			LOG_INFO("Following a new publisher identity of broadcast: %s", conn->broadcast.c_str());
		conn->timeline = std::make_shared<Timeline>();
		moq_source_subscribe_catalog(ctx, conn);
	}
	moq_source_next_broadcast(ctx, conn);
}

static void moq_source_subscribe_catalog(moq_source *ctx, const std::shared_ptr<Connection> &conn)
{
	conn->catalog_call =
		moq::MediaCatalogConsumer::subscribe(conn->consumer, {})
			.then(ctx->worker.Executor(),
			      moq_source_identity_current<moq::expected<std::shared_ptr<moq::MediaCatalogConsumer>>>(
				      ctx, conn, moq_source_on_catalogs));
}

static void moq_source_on_catalogs(struct moq_source *ctx, const std::shared_ptr<Connection> &conn,
				   moq::expected<std::shared_ptr<moq::MediaCatalogConsumer>> result)
{
	if (!result) {
		moq_source_on_catalog(ctx, conn, moq::unexpected(result.error()));
		return;
	}

	conn->catalog = *result;
	LOG_INFO("Consuming broadcast: %s", conn->broadcast.c_str());
	moq_source_next_catalog(ctx, conn);
}

// Follows the session's connect and reconnect transitions until it gives up.
static void moq_source_watch_state(struct moq_source *ctx, const std::shared_ptr<Connection> &conn)
{
	conn->session_call =
		conn->session->state_changed(conn->revision)
			.then(ctx->worker.Executor(),
			      moq_source_current<moq::expected<moq::ConnectionState>>(ctx, conn, moq_source_on_state));
}

static void moq_source_on_state(struct moq_source *ctx, const std::shared_ptr<Connection> &conn,
				moq::expected<moq::ConnectionState> result)
{
	if (!result) {
		// Reconnecting gave up (or the relay refused us). Tear down every
		// subscription, not just the session, and blank to show the error.
		LOG_ERROR("MoQ session error: %s", result.error().to_string().c_str());
		moq_source_fail_locked(ctx, result.error());
		return;
	}

	conn->revision = result->revision;
	const auto &phase = result->phase.get_variant();
	std::visit(
		[](const auto &data) {
			using Phase = std::decay_t<decltype(data)>;
			if constexpr (!std::is_same_v<Phase, moq::ConnectionPhase::kConnected> &&
				      !std::is_same_v<Phase, moq::ConnectionPhase::kUnknown>) {
				if (data.failure)
					LOG_WARNING("MoQ connection attempt failed: %s",
						    data.failure->to_string().c_str());
			}
		},
		phase);
	if (const auto *closed = std::get_if<moq::ConnectionPhase::kClosed>(&phase)) {
		moq_source_fail_locked(ctx, closed->failure.value_or(moq::Error::kClosed{}));
		return;
	}
	if (std::holds_alternative<moq::ConnectionPhase::kConnected>(phase)) {
		LOG_INFO("MoQ session connected (connect %llu)", (unsigned long long)result->connects);
		ctx->reconnect = {};
		moq_source_status(ctx, conn->consumer && (conn->audio || conn->video)
					       ? "Playing"
					       : "Connected (waiting for broadcast)");
	} else if (std::holds_alternative<moq::ConnectionPhase::kDisconnected>(phase) ||
		   std::holds_alternative<moq::ConnectionPhase::kConnecting>(phase)) {
		moq_source_status(ctx, "Connecting…");
	}

	moq_source_watch_state(ctx, conn);
}

static void moq_source_next_catalog(struct moq_source *ctx, const std::shared_ptr<Connection> &conn)
{
	conn->catalog_call = conn->catalog->next().then(
		ctx->worker.Executor(), moq_source_identity_current<moq::expected<std::optional<moq::Catalog>>>(
						ctx, conn, moq_source_on_catalog));
}

static void moq_source_on_catalog(struct moq_source *ctx, const std::shared_ptr<Connection> &conn,
				  moq::expected<std::optional<moq::Catalog>> result)
{
	if (result && !*result) {
		// A static catalog may finish while its tracks keep playing.
		conn->catalog_call.reset();
		conn->catalog.reset();
		return;
	}
	if (!result) {
		const auto &error = result.error();
		LOG_ERROR("Catalog subscription error: %s", error.to_string().c_str());
		conn->catalog_call.reset();
		conn->catalog.reset();
		conn->catalog_snapshot.reset();
		conn->viewer.reset();
		conn->retry_audio = {};
		conn->retry_video = {};
		moq_source_clear_video_locked(ctx);
		moq_source_clear_audio_locked(ctx);
		moq_source_blank_video(ctx);
		moq_source_status(ctx, "Catalog: " + error.to_string());
		if (!moq::error_is_auth(error))
			conn->retry_catalog.schedule();
		moq_source_arm(ctx);
		return;
	}

	LOG_INFO("Catalog update received");
	conn->retry_catalog = {};
	conn->catalog_snapshot = std::move(**result);
	const auto &catalog = *conn->catalog_snapshot;

	// The largest enabled rendition of each kind is the ceiling, even when
	// the currently selected rendition uses less. PROBE carries 53 bits.
	const auto ceiling = [](const auto &renditions) {
		uint64_t rate = 0;
		for (const auto &entry : renditions)
			if (entry.second.enabled)
				rate = std::max(rate, entry.second.bitrate.value_or(0));
		return rate;
	};
	constexpr uint64_t max_target = (uint64_t{1} << 53) - 1;
	const auto video = std::min(ceiling(catalog.video), max_target);
	const auto demand = video + std::min(ceiling(catalog.audio), max_target - video);
	if (!demand) {
		conn->viewer.reset();
	} else if (conn->viewer) {
		if (auto updated = conn->viewer->update(demand); !updated)
			LOG_WARNING("Updating viewer demand: %s", updated.error().to_string().c_str());
	} else {
		auto viewer = conn->session->viewers()->watch(demand);
		if (viewer)
			conn->viewer = *viewer;
		else
			LOG_WARNING("Registering viewer demand: %s", viewer.error().to_string().c_str());
	}

	// Catalog refreshes must not bypass the backoff for a failing track.
	if (conn->retry_video.due == Clock::time_point::max())
		moq_source_subscribe_video(ctx, conn, catalog);
	if (conn != ctx->connection)
		return;
	if (conn->retry_audio.due == Clock::time_point::max())
		moq_source_subscribe_audio(ctx, conn, catalog);
	moq_source_next_catalog(ctx, conn);
}

template<typename Rendition> using CatalogEntry = std::pair<const std::string, Rendition>;

// A catalog section's renditions best first, by the key `rank` gives each (highest first),
// with exact ties in name order: the order hang's `ranked()` gives.
template<typename Rendition, typename Rank>
static std::vector<const CatalogEntry<Rendition> *>
moq_source_ranked(const std::unordered_map<std::string, Rendition> &renditions, Rank rank)
{
	std::vector<const CatalogEntry<Rendition> *> ranked;
	ranked.reserve(renditions.size());
	for (const auto &entry : renditions)
		ranked.push_back(&entry);
	std::sort(ranked.begin(), ranked.end(), [&](const auto *a, const auto *b) {
		const auto x = rank(a->second);
		const auto y = rank(b->second);
		return x != y ? x > y : a->first < b->first;
	});
	return ranked;
}

// hang's `Video::ranked`: enabled, then preference, then coded area, then bitrate. An unknown
// size or bitrate ranks below a known one, and the area is 64-bit so a large picture never wraps.
static std::vector<const CatalogEntry<moq::Video> *>
moq_source_ranked_video(const std::unordered_map<std::string, moq::Video> &renditions)
{
	return moq_source_ranked(renditions, [](const moq::Video &config) {
		const uint64_t area = config.coded ? uint64_t{config.coded->width} * config.coded->height : 0;
		return std::make_tuple(config.enabled, config.preference, area, config.bitrate);
	});
}

// hang's `Audio::ranked`: enabled, then bitrate, then sample rate, then channel count.
static std::vector<const CatalogEntry<moq::Audio> *>
moq_source_ranked_audio(const std::unordered_map<std::string, moq::Audio> &renditions)
{
	return moq_source_ranked(renditions, [](const moq::Audio &config) {
		return std::make_tuple(config.enabled, config.bitrate, config.sample_rate, config.channel_count);
	});
}

// The ranked renditions to try in turn: the enabled ones, since a consumer must not select a
// disabled rendition.
template<typename Rendition>
static std::vector<const CatalogEntry<Rendition> *>
moq_source_candidates(std::vector<const CatalogEntry<Rendition> *> ranked)
{
	ranked.erase(std::remove_if(ranked.begin(), ranked.end(),
				    [](const auto *entry) { return !entry->second.enabled; }),
		     ranked.end());
	return ranked;
}

static void moq_source_on_subscribed(struct moq_source *ctx, const std::shared_ptr<Connection> &conn,
				     const std::shared_ptr<Track> &track,
				     moq::expected<std::shared_ptr<moq::MediaTrackConsumer>> result);
static void moq_source_read_track(struct moq_source *ctx, const std::shared_ptr<Connection> &conn,
				  const std::shared_ptr<Track> &track);
static void moq_source_on_frame(struct moq_source *ctx, const std::shared_ptr<Connection> &conn,
				const std::shared_ptr<Track> &track,
				moq::expected<std::optional<moq::MediaRead>> result);

// The track, while it is still the connection's current video or audio track.
static std::shared_ptr<Track> moq_source_track(const Connection &conn, const std::weak_ptr<Track> &weak)
{
	auto track = weak.lock();
	return track && (track == conn.video || track == conn.audio || track == conn.pending_video ||
			 track == conn.pending_audio)
		       ? track
		       : nullptr;
}

// Wraps a track's continuation so it runs only while `track` is still current.
template<typename Output>
static std::function<void(Output)>
moq_source_track_current(struct moq_source *ctx, const std::shared_ptr<Connection> &conn,
			 const std::shared_ptr<Track> &track,
			 void (*callback)(struct moq_source *, const std::shared_ptr<Connection> &,
					  const std::shared_ptr<Track> &, Output))
{
	return moq_source_current<Output>(ctx, conn,
					  [weak = std::weak_ptr<Track>(track),
					   callback](struct moq_source *ctx, const std::shared_ptr<Connection> &conn,
						     Output output) {
						  if (auto track = moq_source_track(*conn, weak))
							  callback(ctx, conn, track, std::move(output));
					  });
}

// A failed candidate owns no active playback state and can be released immediately.
static void moq_source_discard_candidate(const std::shared_ptr<Connection> &conn, const std::shared_ptr<Track> &track)
{
	if (track == conn->pending_video)
		conn->pending_video.reset();
	if (track == conn->pending_audio)
		conn->pending_audio.reset();
}

// A replacement already reading takes precedence over a fresh subscription.
// If that attempt also fails, the same backoff continues until a frame commits.
static void moq_source_track_failed(moq_source *ctx, const std::shared_ptr<Connection> &conn,
				    const std::shared_ptr<Track> &track, const moq::Error &error)
{
	const bool video = track == conn->video || track == conn->pending_video;
	auto &active = video ? conn->video : conn->audio;
	auto &pending = video ? conn->pending_video : conn->pending_audio;
	if (track == active) {
		active.reset();
		if (video)
			moq_source_blank_video(ctx);
	} else {
		pending.reset();
	}
	// A finished track holds the last frame but no longer has a read.
	if (!conn->catalog_snapshot || (active && active->identity == conn->identity && active->call))
		return;
	moq_source_status(ctx, std::string(video ? "Video: " : "Audio: ") + error.to_string());
	if (pending || !moq::error_is_auth(error)) {
		// Give an in-flight replacement the backoff interval to commit.
		// Once it commits it cancels this retry.
		(video ? conn->retry_video : conn->retry_audio).schedule();
		moq_source_arm(ctx);
	}
}

static void moq_source_on_subscribed(struct moq_source *ctx, const std::shared_ptr<Connection> &conn,
				     const std::shared_ptr<Track> &track,
				     moq::expected<std::shared_ptr<moq::MediaTrackConsumer>> result)
{
	if (!result) {
		LOG_ERROR("Failed to subscribe to %s track: %s", track->kind, result.error().to_string().c_str());
		moq_source_track_failed(ctx, conn, track, result.error());
		return;
	}
	track->consumer = *result;
	LOG_INFO("Subscribed to %s track successfully", track->kind);
	moq_source_read_track(ctx, conn, track);
}

// Reads the track one frame at a time into its decoder.
static void moq_source_read_track(struct moq_source *ctx, const std::shared_ptr<Connection> &conn,
				  const std::shared_ptr<Track> &track)
{
	track->call = track->consumer->next().then(
		ctx->worker.Executor(), moq_source_track_current<moq::expected<std::optional<moq::MediaRead>>>(
						ctx, conn, track, moq_source_on_frame));
}

// The caller holds the source mutex. OBS can re-enter update while copying
// a picture or clearing the preview. Reacquire even if a callback throws.
static void moq_source_present_locked(moq_source *ctx, const obs_source_frame *frame)
{
	ctx->mutex.unlock();
	MoQGuard([&] { obs_source_output_video(ctx->source, frame); });
	ctx->mutex.lock();
}

static uint64_t moq_source_pts(moq_source *ctx, Timeline &clock, uint64_t pts, uint64_t duration = 0,
			       Clock::time_point now = Clock::now())
{
	const auto add = [](uint64_t a, uint64_t b) {
		return a + std::min(b, UINT64_MAX - a);
	};
	auto &last = duration ? clock.audio : clock.video;
	auto &next = duration ? ctx->next_audio : ctx->next_video;
	auto &floor = duration ? clock.audio_floor : clock.video_floor;
	if (!clock.origin || (last && *last > pts && *last - pts > kObsTimestampVariance)) {
		clock.origin = pts;
		clock.base = pts;
		if (ctx->last_output) {
			// Preserve elapsed silence. Otherwise libobs can place audio in the
			// past with its old timing adjustment and grow global buffering.
			auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(now - *ctx->last_output);
			clock.base = add(std::max(ctx->next_audio, ctx->next_video), elapsed.count());
		}
		clock.video.reset();
		clock.audio.reset();
	}
	// The second track can join earlier in media time, or after more frames
	// of the previous publisher. Keep its entire preroll above the old end.
	if (!last)
		floor = next;
	last = pts;
	const uint64_t origin = *clock.origin;
	const uint64_t mapped = pts >= origin ? add(clock.base, pts - origin)
					      : clock.base - std::min(origin - pts, clock.base);
	const auto output = std::max(floor, mapped);
	next = add(output, std::max<uint64_t>(1, duration));
	if (floor)
		floor = next;
	ctx->last_output = now;
	return output;
}

// Hands OBS every picture the decoder has ready, in presentation order. False when a
// picture failed to decode or convert.
static bool moq_source_output_video(struct moq_source *ctx, const std::shared_ptr<Connection> &conn,
				    const std::shared_ptr<Track> &track)
{
	for (;;) {
		switch (moq_source_receive_frame(*track->video_decoder)) {
		case Decoded::Pending:
			return true;
		case Decoded::Failed:
			return false;
		case Decoded::Ready:
			auto &frame = track->video_decoder->frame;
			// Commit before releasing the lock for OBS. The continuation owns the pixels.
			if (track == conn->pending_video) {
				// A Latest join on this publisher can overlap by more than OBS's tolerance,
				// even after the old video failed. Floor that preroll at the old video end
				// and keep the A/V origin. Each publisher identity owns its own timeline.
				auto &last = track->timeline->video;
				if (last && *last > frame.timestamp && *last - frame.timestamp <= kResumeReach)
					last.reset();
				conn->video = std::move(conn->pending_video);
				conn->retry_video = {};
				moq_source_status(ctx, "Playing");
			}
			frame.timestamp = moq_source_pts(ctx, *track->timeline, frame.timestamp);
			moq_source_present_locked(ctx, &frame);
			if (ctx->connection != conn) {
				// An update could have blanked before OBS copied this last
				// picture. The replacement cannot output until this worker returns.
				moq_source_blank_video(ctx);
				return false;
			}
			if (conn->video != track)
				return false;
			break;
		}
	}
}

// Drain pictures from the old encoder before either kind of boundary.
static void moq_source_drain_video(struct moq_source *ctx, const std::shared_ptr<Connection> &conn,
				   const std::shared_ptr<Track> &track)
{
	AVCodecContext *codec = track->video_decoder->codec_ctx;
	int ended = avcodec_send_packet(codec, nullptr);
	if (ended == AVERROR(EAGAIN)) {
		moq_source_output_video(ctx, conn, track);
		if (ctx->connection != conn)
			return;
		ended = avcodec_send_packet(codec, nullptr);
	}
	if (ended == 0)
		moq_source_output_video(ctx, conn, track);
}

static void moq_source_on_frame(struct moq_source *ctx, const std::shared_ptr<Connection> &conn,
				const std::shared_ptr<Track> &track,
				moq::expected<std::optional<moq::MediaRead>> result)
{
	if (!result) {
		LOG_ERROR("%s track error: %s", track->kind, result.error().to_string().c_str());
		moq_source_track_failed(ctx, conn, track, result.error());
		return;
	}
	if (!*result) {
		LOG_DEBUG("%s track closed cleanly", track->kind);
		// An ended candidate must not replace playback that may still be live.
		if (track == conn->pending_video && conn->video) {
			moq_source_track_failed(ctx, conn, track, moq::Error::kClosed{});
			return;
		}
		// The decoder holds reordered pictures back until it learns the stream ended. Like a
		// packet, the end is refused while pictures are pending, so take them first.
		moq_source_drain_video(ctx, conn, track);
		if (track == conn->pending_video)
			moq_source_track_failed(ctx, conn, track, moq::Error::kClosed{});
		else
			track->call.reset();
		return;
	}
	auto &decoder = *track->video_decoder;
	const auto &variant = (*result)->get_variant();
	// A read kind this build cannot name carries no media, so it breaks nothing.
	if (std::holds_alternative<moq::MediaRead::kUnknown>(variant)) {
		moq_source_read_track(ctx, conn, track);
		return;
	}
	if (const auto *end = std::get_if<moq::MediaRead::kEnd>(&variant)) {
		decoder.end_ns = moq_source_nanoseconds(end->end);
		moq_source_read_track(ctx, conn, track);
		return;
	}
	const auto *read = std::get_if<moq::MediaRead::kFrame>(&variant);
	const auto frame_ns = read ? moq_source_nanoseconds(read->frame.timestamp) : std::nullopt;
	if (read && !frame_ns) {
		LOG_WARNING("Dropping video frame with invalid timestamp");
		moq_source_read_track(ctx, conn, track);
		return;
	}
	if (!read || (decoder.end_ns && *frame_ns >= *decoder.end_ns)) {
		// A gap loses references immediately. An end does so only at the fresh encoder,
		// after all old tail packets below its endpoint have entered the decoder.
		moq_source_drain_video(ctx, conn, track);
		if (ctx->connection != conn)
			return;
		avcodec_flush_buffers(decoder.codec_ctx);
		decoder.got_keyframe = false;
		decoder.end_ns.reset();
	}
	if (!read) {
		moq_source_read_track(ctx, conn, track);
		return;
	}
	Sent sent = moq_source_send_packet(decoder, read->frame, *frame_ns);
	bool drained = true;
	if (sent == Sent::Full) {
		// A drain that failed partway left pictures behind; take them so the packet fits.
		drained = moq_source_output_video(ctx, conn, track);
		if (ctx->connection != conn)
			return;
		sent = moq_source_send_packet(decoder, read->frame, *frame_ns);
	}
	const bool decoded = sent == Sent::Accepted && moq_source_output_video(ctx, conn, track) && drained;
	if (ctx->connection != conn)
		return;
	if (!decoded && track == conn->pending_video) {
		moq_source_track_failed(ctx, conn, track, moq::Error::kInternal{"Video decode failed"});
		return;
	}
	moq_source_read_track(ctx, conn, track);
}

static void moq_source_read_audio(struct moq_source *ctx, const std::shared_ptr<Connection> &conn,
				  const std::shared_ptr<Track> &track);

// An audio track's current playout delay, in OBS nanoseconds.
static uint64_t moq_source_audio_delay(const Track &track)
{
	return std::chrono::duration_cast<std::chrono::nanoseconds>(track.audio_consumer->delay()).count();
}

// Whether an audio track is served by the catalog's own broadcast rather than a sibling.
static bool moq_source_audio_own_broadcast(const Track &track)
{
	return !track.audio_config->broadcast || track.audio_config->broadcast->empty();
}

// An audio track's catalog warmup, capped as moq-audio caps it, in OBS nanoseconds.
static uint64_t moq_source_audio_warmup(const Track &track)
{
	if (!track.audio_config || !track.audio_config->warmup)
		return 0;
	const auto warmup = std::chrono::duration_cast<std::chrono::nanoseconds>(*track.audio_config->warmup);
	return std::min(static_cast<uint64_t>(warmup.count()), kDelayMax);
}

// Takes one decoded read under the source lock. A candidate's first frame commits it, and
// any failure stops the track. On a frame `audio` points into it, for output once the lock
// is released. A gap, encoder end, or unknown read needs nothing here: OBS buffers by
// timestamp, so the next frame resumes wherever its timestamp lands.
static bool moq_source_on_audio_read(struct moq_source *ctx, const std::shared_ptr<Connection> &conn,
				     const std::shared_ptr<Track> &track,
				     const moq::expected<std::optional<moq::AudioRead>> &result,
				     obs_source_audio &audio)
{
	if (!result) {
		LOG_ERROR("Audio track error: %s", result.error().to_string().c_str());
		moq_source_track_failed(ctx, conn, track, result.error());
		return false;
	}
	if (!*result) {
		LOG_DEBUG("Audio track closed cleanly");
		if (track == conn->pending_audio)
			moq_source_track_failed(ctx, conn, track, moq::Error::kClosed{});
		else
			track->call.reset();
		return false;
	}

	const auto *read = std::get_if<moq::AudioRead::kFrame>(&(*result)->get_variant());
	if (!read) {
		moq_source_read_audio(ctx, conn, track);
		return false;
	}

	// moq-audio delivers whole planar float samples in the layout the track asked for.
	const auto &frame = read->frame;
	const auto &layout = track->audio_layout;
	// The mixer can change without any catalog traffic. Keep playing into
	// OBS until the new-rate decoder delivers its first buffer.
	if (track == conn->audio && !conn->pending_audio && conn->catalog_snapshot &&
	    conn->retry_audio.due == Clock::time_point::max()) {
		obs_audio_info mixer = {};
		if (!obs_get_audio_info(&mixer) || mixer.samples_per_sec != layout.sample_rate) {
			moq_source_subscribe_audio(ctx, conn, *conn->catalog_snapshot);
			if (!conn->audio)
				return false;
		}
	}
	const size_t plane = frame.data.size() / layout.channels;
	if (plane == 0 || plane % sizeof(float) != 0 || plane * layout.channels != frame.data.size()) {
		LOG_ERROR("Decoded audio frame of %zu bytes is not whole %u-channel samples", frame.data.size(),
			  layout.channels);
		moq_source_track_failed(ctx, conn, track, moq::Error::kInternal{"Misaligned audio frame"});
		return false;
	}
	const uint64_t frames = plane / sizeof(float);
	// The same broadcast timeline video stamps, in the nanoseconds OBS expects.
	const auto ns = moq_source_nanoseconds(frame.timestamp);
	if (!ns) {
		LOG_WARNING("Dropping audio frame with invalid timestamp");
		moq_source_read_audio(ctx, conn, track);
		return false;
	}
	const uint64_t timestamp = *ns;
	// A candidate's Latest join reaches back over audio the rendition it replaces already
	// output, so it resumes where that ended, fixed at its first decoded frame: the old one holds
	// its output from then, or a candidate trailing it would never catch up. Only the same
	// publisher identity's own broadcast provably continues that timeline. A sibling broadcast's
	// publisher can restart without a new identity, so a sibling rendition plays whole and may
	// replay up to its delay plus warmup rather than drop fresh audio.
	const bool own = moq_source_audio_own_broadcast(*track);
	if (track == conn->pending_audio) {
		if (!track->decoding && own && conn->audio_end && conn->audio_end->identity == track->identity)
			track->resume = conn->audio_end->at;
		track->decoding = true;
		// Each frame of a healthy candidate lands within its playout delay of the last, and the
		// old one's within its own, so a candidate silent for both plus its warmup has stalled.
		if (conn->audio)
			track->deadline = conn->audio->latest + moq_source_audio_delay(*track) +
					  moq_source_audio_warmup(*track) + moq_source_audio_delay(*conn->audio);
	}
	track->latest = timestamp;
	// It still reads, so it plays on if the candidate fails or stalls before its first output.
	if (track == conn->audio && conn->pending_audio && conn->pending_audio->decoding) {
		if (timestamp <= conn->pending_audio->deadline) {
			moq_source_read_audio(ctx, conn, track);
			return false;
		}
		LOG_WARNING("Replacement audio track stalled, keeping the current one");
		moq_source_discard_candidate(conn, conn->pending_audio);
	}
	// A frame further back than any join reaches is on a timeline that does not continue the
	// old one, so it plays whole.
	uint64_t skip = 0;
	if (track->resume) {
		const uint64_t at = *track->resume;
		if (timestamp < at && at - timestamp <= kResumeReach) {
			skip = std::min(frames, ((at - timestamp) * layout.sample_rate + 500'000'000) / 1'000'000'000);
			if (skip == frames) {
				moq_source_read_audio(ctx, conn, track);
				return false;
			}
		}
		track->resume.reset();
	}
	for (uint32_t i = 0; i < layout.channels; i++)
		audio.data[i] = frame.data.data() + i * plane + skip * sizeof(float);
	audio.frames = static_cast<uint32_t>(frames - skip);
	audio.speakers = layout.speakers;
	audio.format = AUDIO_FORMAT_FLOAT_PLANAR;
	audio.samples_per_sec = layout.sample_rate;
	audio.timestamp = timestamp + skip * 1'000'000'000 / layout.sample_rate;
	if (own)
		conn->audio_end = Connection::AudioEnd{
			audio.timestamp + uint64_t(audio.frames) * 1'000'000'000 / layout.sample_rate, track->identity};
	else
		conn->audio_end.reset();

	audio.timestamp = moq_source_pts(ctx, *track->timeline, audio.timestamp,
					 uint64_t(audio.frames) * 1'000'000'000 / layout.sample_rate);
	if (track == conn->pending_audio) {
		conn->audio = std::move(conn->pending_audio);
		conn->retry_audio = {};
		moq_source_status(ctx, "Playing");
	}
	if (++track->audio_frames == 1)
		LOG_INFO("First audio frame output: %u samples, %u Hz, %u ch", audio.frames, layout.sample_rate,
			 layout.channels);
	moq_source_read_audio(ctx, conn, track);
	return true;
}

// Reads the audio track one decoded frame at a time. Unlike the other continuations, this
// one hands the frame to OBS after releasing the source lock, so OBS never runs under it.
static void moq_source_read_audio(struct moq_source *ctx, const std::shared_ptr<Connection> &conn,
				  const std::shared_ptr<Track> &track)
{
	track->call = track->audio_consumer->next().then(
		ctx->worker.Executor(),
		[ctx, weak_conn = std::weak_ptr<Connection>(conn),
		 weak_track = std::weak_ptr<Track>(track)](moq::expected<std::optional<moq::AudioRead>> result) {
			obs_source_audio audio = {};
			{
				std::lock_guard<std::mutex> lock(ctx->mutex);
				auto conn = weak_conn.lock();
				if (!conn || conn != ctx->connection)
					return;
				auto track = moq_source_track(*conn, weak_track);
				if (!track || !moq_source_on_audio_read(ctx, conn, track, result, audio))
					return;
			}
			// `result` owns the samples, and OBS copies them before returning. Destroy
			// waits out this continuation, so ctx is still alive.
			obs_source_output_audio(ctx->source, &audio);
		});
}

static void moq_source_on_audio_subscribed(struct moq_source *ctx, const std::shared_ptr<Connection> &conn,
					   const std::shared_ptr<Track> &track,
					   moq::expected<std::shared_ptr<moq::AudioConsumer>> result)
{
	if (!result) {
		LOG_ERROR("Failed to subscribe to Audio track: %s", result.error().to_string().c_str());
		if (std::holds_alternative<moq::Error::kUnsupportedConfig>(result.error().get_variant())) {
			moq_source_discard_candidate(conn, track);
			moq_source_try_audio(ctx, conn, track->audio_selection);
		} else {
			moq_source_track_failed(ctx, conn, track, result.error());
		}
		return;
	}
	track->audio_selection.reset();
	track->audio_consumer = *result;
	LOG_INFO("Subscribed to Audio track successfully");
	moq_source_read_audio(ctx, conn, track);
}

// The channels moq-audio should remix a rendition to, and where OBS puts them. A count
// names moq-audio's default layout by the WAVE convention: 3 is 2.1, 4 quad, 5 5.0, 6 5.1,
// 7 6.1, 8 7.1. OBS has no quad, 5.0, or 6.1 (its 4.0 and 4.1 put a center where quad has
// a back pair), so those are upmixed to the smallest OBS layout holding every speaker.
// Any other count has no speaker positions to place.
static std::optional<AudioLayout> moq_source_audio_layout(uint32_t channels)
{
	switch (channels) {
	case 1:
		return AudioLayout{1, SPEAKERS_MONO};
	case 2:
		return AudioLayout{2, SPEAKERS_STEREO};
	case 3:
		return AudioLayout{3, SPEAKERS_2POINT1};
	case 4:
	case 5:
	case 6:
		return AudioLayout{6, SPEAKERS_5POINT1};
	case 7:
	case 8:
		return AudioLayout{8, SPEAKERS_7POINT1};
	default:
		return std::nullopt;
	}
}

static bool moq_source_same_container(const moq::Container &a, const moq::Container &b)
{
	const auto &x = a.get_variant();
	const auto &y = b.get_variant();
	if (x.index() != y.index())
		return false;
	const auto *cmaf = std::get_if<moq::Container::kCmaf>(&x);
	return !cmaf || cmaf->init == std::get<moq::Container::kCmaf>(y).init;
}

// Whether `track` already plays this rendition. Metadata such as the label or bitrate may
// change; the track, its broadcast and everything its decoder was built from may not.
static bool moq_source_same_video(const Track *track, const std::string &id, const moq::Video &config)
{
	if (!track)
		return false;
	const auto &old = *track->video_config;
	// The same track under a new catalog ID is the same rendition.
	if (old.track.value_or(track->id) != config.track.value_or(id))
		return false;
	const bool same_coded =
		old.coded.has_value() == config.coded.has_value() &&
		(!old.coded || (old.coded->width == config.coded->width && old.coded->height == config.coded->height));
	return old.broadcast == config.broadcast && old.codec == config.codec &&
	       old.description == config.description && same_coded &&
	       moq_source_same_container(old.container, config.container);
}

// A sibling publisher can restart without changing the catalog identity, so a cleanly ended
// sibling track must be allowed to subscribe again on a later catalog update.
static bool moq_source_video_own_broadcast(const Track &track)
{
	return !track.video_config->broadcast || track.video_config->broadcast->empty();
}

static bool moq_source_same_audio(const Track *track, const std::string &id, const moq::Audio &config)
{
	if (!track)
		return false;
	const auto &old = *track->audio_config;
	// The same track under a new catalog ID is the same rendition.
	if (old.track.value_or(track->id) != config.track.value_or(id))
		return false;
	return old.broadcast == config.broadcast && old.codec == config.codec &&
	       old.description == config.description && old.sample_rate == config.sample_rate &&
	       old.channel_count == config.channel_count && moq_source_same_container(old.container, config.container);
}

// Subscribes to the rendition (following its broadcast and track), then reads it, each
// as a call `track` owns, so replacing or dropping the track cancels whichever one is pending.
static void moq_source_subscribe_track(struct moq_source *ctx, const std::shared_ptr<Connection> &conn,
				       const std::shared_ptr<Track> &track, moq::Rendition rendition)
{
	track->call = moq::MediaTrackConsumer::subscribe(conn->consumer, {std::move(rendition)})
			      .then(ctx->worker.Executor(),
				    moq_source_track_current<moq::expected<std::shared_ptr<moq::MediaTrackConsumer>>>(
					    ctx, conn, track, moq_source_on_subscribed));
}

// Subscribe to the best video rendition FFmpeg can decode. The current track keeps
// playing until a replacement delivers, and for good when no rendition can replace it.
static void moq_source_subscribe_video(struct moq_source *ctx, const std::shared_ptr<Connection> &conn,
				       const moq::Catalog &catalog)
{
	const auto candidates = moq_source_candidates(moq_source_ranked_video(catalog.video));
	if (candidates.empty()) {
		LOG_INFO("Catalog has no enabled video rendition; audio only");
		moq_source_clear_video_locked(ctx);
		moq_source_blank_video(ctx);
		return;
	}

	for (const auto *rendition : candidates) {
		const auto &id = rendition->first;
		if (moq_source_same_video(conn->video.get(), id, rendition->second) &&
		    conn->video->identity == conn->identity &&
		    (conn->video->call || moq_source_video_own_broadcast(*conn->video))) {
			conn->pending_video.reset();
			return;
		}
		if (moq_source_same_video(conn->pending_video.get(), id, rendition->second))
			return;

		// An undecodable rendition falls through to the next one.
		auto decoder = moq_source_prepare_decoder(rendition->second);
		if (!decoder) {
			LOG_ERROR("Failed to initialize decoder for video rendition %s", id.c_str());
			continue;
		}

		auto track = std::make_shared<Track>("Video", id);
		track->identity = conn->identity;
		track->timeline = conn->timeline;
		track->video_config = rendition->second;
		track->video_decoder = std::move(decoder);
		conn->pending_video = track;
		moq_source_subscribe_track(ctx, conn, track, moq::Rendition::kVideo{id, rendition->second});
		return;
	}
	conn->pending_video.reset();
}

// Subscribe to the best audio rendition OBS has a speaker layout for, decoded by moq-audio
// to OBS's rate. A broadcast with no audio rendition stays video-only (not an error), and
// the current track keeps playing when no rendition can replace it.
static void moq_source_subscribe_audio(struct moq_source *ctx, const std::shared_ptr<Connection> &conn,
				       const moq::Catalog &catalog)
{
	const auto candidates = moq_source_candidates(moq_source_ranked_audio(catalog.audio));
	if (candidates.empty()) {
		LOG_INFO("Catalog has no enabled audio rendition; video only");
		moq_source_clear_audio_locked(ctx);
		return;
	}

	auto selection = std::make_shared<AudioSelection>();
	selection->candidates.reserve(candidates.size());
	for (const auto *rendition : candidates)
		selection->candidates.emplace_back(rendition->first, rendition->second);
	moq_source_try_audio(ctx, conn, selection);
}

static void moq_source_try_audio(struct moq_source *ctx, const std::shared_ptr<Connection> &conn,
				 const std::shared_ptr<AudioSelection> &selection)
{
	obs_audio_info audio = {};
	if (!obs_get_audio_info(&audio) || !audio.samples_per_sec) {
		moq_source_clear_audio_locked(ctx);
		moq_source_status(ctx, "OBS has no audio output");
		if (conn->catalog_snapshot) {
			conn->retry_audio.schedule();
			moq_source_arm(ctx);
		}
		return;
	}
	while (selection->next < selection->candidates.size()) {
		const auto *rendition = &selection->candidates[selection->next++];
		const auto &id = rendition->first;
		const auto &config = rendition->second;
		if (moq_source_same_audio(conn->audio.get(), id, config) && conn->audio->identity == conn->identity &&
		    (conn->audio->call || moq_source_audio_own_broadcast(*conn->audio)) &&
		    conn->audio->audio_layout.sample_rate == audio.samples_per_sec) {
			conn->pending_audio.reset();
			return;
		}
		if (moq_source_same_audio(conn->pending_audio.get(), id, config) &&
		    conn->pending_audio->audio_layout.sample_rate == audio.samples_per_sec) {
			// Keep the in-flight setup, but fall through against the newest catalog if it refuses.
			if (!conn->pending_audio->audio_consumer)
				conn->pending_audio->audio_selection = selection;
			return;
		}

		// OBS's speaker layout is independent of the decoder's capabilities.
		auto layout = moq_source_audio_layout(config.channel_count);
		if (!layout) {
			LOG_ERROR("Unsupported audio channel count %u in rendition %s: OBS has no layout for it",
				  config.channel_count, id.c_str());
			continue;
		}
		layout->sample_rate = audio.samples_per_sec;

		LOG_INFO("Subscribing to audio track (%s, %u Hz, %u ch)", config.codec.c_str(), config.sample_rate,
			 config.channel_count);
		auto track = std::make_shared<Track>("Audio", id);
		track->identity = conn->identity;
		track->timeline = conn->timeline;
		track->audio_config = config;
		track->audio_layout = *layout;
		track->audio_selection = selection;
		conn->pending_audio = track;

		moq::AudioDecoderOutput output{};
		output.format = moq::AudioSampleFormat::f32_planar();
		output.sample_rate = layout->sample_rate;
		output.channels = layout->channels;
		// A live player joins the playout delay plus the warmup behind the live edge instead of
		// replaying the track's backlog. A switch's replacement reaches back over audio the
		// rendition it replaces already output, which it drops (see moq_source_on_audio_read).
		output.start = moq::DecodeStart::kLatest;
		// Follows the rendition's broadcast and track itself, like moq_source_subscribe_track.
		track->call =
			moq::AudioConsumer::subscribe(conn->consumer, {id, config, std::move(output)})
				.then(ctx->worker.Executor(),
				      moq_source_track_current<moq::expected<std::shared_ptr<moq::AudioConsumer>>>(
					      ctx, conn, track, moq_source_on_audio_subscribed));
		return;
	}
	conn->pending_audio.reset();
}

// NOTE: Caller must hold ctx->mutex.
static void moq_source_clear_video_locked(struct moq_source *ctx)
{
	if (ctx->connection) {
		ctx->connection->pending_video.reset();
		ctx->connection->video.reset();
	}
}

// NOTE: Caller must hold ctx->mutex.
static void moq_source_disconnect_locked(struct moq_source *ctx)
{
	ctx->reconnect.due = Clock::time_point::max();
	ctx->worker.WakeAt({}, {});
	moq_source_clear_video_locked(ctx);
	moq_source_clear_audio_locked(ctx);

	// Dropping the connection cancels whatever it was waiting on, including a wait
	// for a broadcast that is never announced. A subscriber has nothing to drain, so
	// the session closes at once.
	if (ctx->connection && ctx->connection->session)
		ctx->connection->session->cancel(0);
	ctx->connection.reset();
}

// Blanks the video preview by outputting a NULL frame
static void moq_source_blank_video(struct moq_source *ctx)
{
	moq_source_present_locked(ctx, nullptr);
	LOG_DEBUG("Video preview blanked");
}

static std::unique_ptr<VideoDecoder> moq_source_prepare_decoder(const moq::Video &config)
{
	// Map codec string to FFmpeg codec ID dynamically
	AVCodecID codec_id = codec_string_to_id(config.codec.data(), config.codec.size());
	if (codec_id == AV_CODEC_ID_NONE) {
		LOG_ERROR("Unknown or unsupported codec: '%s'", config.codec.c_str());
		return nullptr;
	}

	// Find decoder for the codec
	const AVCodec *codec = avcodec_find_decoder(codec_id);
	if (!codec) {
		LOG_ERROR("Decoder not found for codec ID: %d", codec_id);
		return nullptr;
	}

	auto decoder = std::make_unique<VideoDecoder>();
	decoder->codec_ctx = avcodec_alloc_context3(codec);
	if (!decoder->codec_ctx) {
		LOG_ERROR("Failed to allocate codec context");
		return nullptr;
	}

	// Get dimensions from config - required for buffer allocation. Absent means the
	// catalog didn't declare it; the codec context keeps its own.
	if (config.coded && config.coded->width > 0) {
		decoder->codec_ctx->width = (int)config.coded->width;
	}
	if (config.coded && config.coded->height > 0) {
		decoder->codec_ctx->height = (int)config.coded->height;
	}

	// Use codec description as extradata (contains SPS/PPS for H.264, VPS/SPS/PPS for HEVC, etc.)
	if (config.description && !config.description->empty()) {
		const auto &description = *config.description;
		if (description.size() > static_cast<size_t>(INT_MAX) - AV_INPUT_BUFFER_PADDING_SIZE) {
			LOG_ERROR("Codec description is too large");
			return nullptr;
		}
		decoder->codec_ctx->extradata =
			(uint8_t *)av_mallocz(description.size() + AV_INPUT_BUFFER_PADDING_SIZE);
		if (!decoder->codec_ctx->extradata) {
			LOG_ERROR("Failed to allocate codec description");
			return nullptr;
		}
		memcpy(decoder->codec_ctx->extradata, description.data(), description.size());
		decoder->codec_ctx->extradata_size = static_cast<int>(description.size());
	}

	// Packets carry the frame's timestamp in OBS's nanoseconds, which the decoder hands back
	// on the picture it belongs to.
	decoder->codec_ctx->pkt_timebase = AVRational{1, 1'000'000'000};

	// Open codec
	if (avcodec_open2(decoder->codec_ctx, codec, NULL) < 0) {
		LOG_ERROR("Failed to open codec");
		return nullptr;
	}

	return decoder;
}

// Feeds one frame to the decoder.
//
// NOTE: Caller must hold ctx->mutex when calling this function.
static Sent moq_source_send_packet(VideoDecoder &decoder, const moq::MediaFrame &frame_data, uint64_t pts)
{
	if (!decoder.codec_ctx)
		return Sent::Failed;

	// FFmpeg reads an empty packet as end of stream and would drain the decoder.
	if (frame_data.payload.empty())
		return Sent::Accepted;

	if (frame_data.payload.size() > static_cast<size_t>(INT_MAX) - AV_INPUT_BUFFER_PADDING_SIZE) {
		LOG_ERROR("Dropping oversized video packet: %zu bytes", frame_data.payload.size());
		return Sent::Failed;
	}

	// Skip non-keyframes until we get the first one
	if (!decoder.got_keyframe && !frame_data.keyframe) {
		decoder.frames_waiting_for_keyframe++;
		if (decoder.frames_waiting_for_keyframe == 1 || (decoder.frames_waiting_for_keyframe % 30) == 0) {
			LOG_INFO("Waiting for keyframe... (skipped %u frames so far)",
				 decoder.frames_waiting_for_keyframe);
		}
		return Sent::Accepted;
	}

	// Mark that we've received a keyframe from the stream
	if (frame_data.keyframe) {
		if (!decoder.got_keyframe) {
			LOG_INFO("Got keyframe after waiting for %u frames, payload_size=%zu",
				 decoder.frames_waiting_for_keyframe, frame_data.payload.size());
			// Flush decoder to ensure clean state when starting from keyframe
			avcodec_flush_buffers(decoder.codec_ctx);
		}
		decoder.got_keyframe = true;
		decoder.frames_waiting_for_keyframe = 0;
		decoder.consecutive_decode_errors = 0;
	}

	decoder.packet_buffer.resize(frame_data.payload.size() + AV_INPUT_BUFFER_PADDING_SIZE);
	memcpy(decoder.packet_buffer.data(), frame_data.payload.data(), frame_data.payload.size());
	memset(decoder.packet_buffer.data() + frame_data.payload.size(), 0, AV_INPUT_BUFFER_PADDING_SIZE);

	// Create AVPacket from frame data
	AVPacket *packet = av_packet_alloc();
	if (!packet) {
		return Sent::Failed;
	}

	packet->data = decoder.packet_buffer.data();
	packet->size = static_cast<int>(frame_data.payload.size());
	// The decoder hands this back on the picture it belongs to. Decode order has no
	// timestamp of its own here, so dts stays unset.
	packet->pts = static_cast<int64_t>(pts);

	// Send packet to decoder
	int ret = avcodec_send_packet(decoder.codec_ctx, packet);
	av_packet_free(&packet);

	if (ret < 0) {
		if (ret != AVERROR(EAGAIN)) {
			decoder.consecutive_decode_errors++;
			char errbuf[AV_ERROR_MAX_STRING_SIZE];
			av_strerror(ret, errbuf, sizeof(errbuf));

			// If too many consecutive errors, flush decoder and wait for next keyframe
			if (decoder.consecutive_decode_errors >= 5) {
				LOG_WARNING("Too many send errors (%u), flushing decoder and waiting for keyframe",
					    decoder.consecutive_decode_errors);
				avcodec_flush_buffers(decoder.codec_ctx);
				decoder.got_keyframe = false;
				decoder.consecutive_decode_errors = 0;
			} else if (decoder.consecutive_decode_errors == 1) {
				LOG_ERROR("Error sending packet to decoder: %s", errbuf);
			}
		}
		return ret == AVERROR(EAGAIN) ? Sent::Full : Sent::Failed;
	}
	return Sent::Accepted;
}

// Takes the decoder's next picture into decoder.frame, stamped with that picture's own
// timestamp: with B-frames it belongs to an earlier packet than the one just sent.
// Pending once the decoder needs more input or has drained.
//
// NOTE: Caller must hold ctx->mutex when calling this function.
static Decoded moq_source_receive_frame(VideoDecoder &decoder)
{
	// Receive decoded frames
	AVFrame *frame = av_frame_alloc();
	if (!frame) {
		return Decoded::Failed;
	}

	int ret = avcodec_receive_frame(decoder.codec_ctx, frame);
	if (ret < 0) {
		const bool done = ret == AVERROR(EAGAIN) || ret == AVERROR_EOF;
		if (!done) {
			decoder.consecutive_decode_errors++;
			char errbuf[AV_ERROR_MAX_STRING_SIZE];
			av_strerror(ret, errbuf, sizeof(errbuf));

			// If too many consecutive errors, flush decoder and wait for next keyframe
			if (decoder.consecutive_decode_errors >= 5) {
				LOG_WARNING("Too many decode errors (%u), flushing decoder and waiting for keyframe",
					    decoder.consecutive_decode_errors);
				avcodec_flush_buffers(decoder.codec_ctx);
				decoder.got_keyframe = false;
				decoder.consecutive_decode_errors = 0;
			} else if (decoder.consecutive_decode_errors == 1) {
				// Only log first error in a sequence
				LOG_ERROR("Error receiving frame from decoder: %s", errbuf);
			}
		}
		av_frame_free(&frame);
		return done ? Decoded::Pending : Decoded::Failed;
	}

	// Successfully decoded a frame - reset error counter
	decoder.consecutive_decode_errors = 0;

	if (frame->best_effort_timestamp < 0) {
		LOG_ERROR("Decoded video frame has no timestamp");
		av_frame_free(&frame);
		return Decoded::Failed;
	}

	// Check if we need to (re)initialize the scaler - either first frame, dimension change, or pixel format change
	enum AVPixelFormat decoded_pix_fmt = (enum AVPixelFormat)frame->format;
	bool dimensions_changed =
		(frame->width != (int)decoder.frame.width || frame->height != (int)decoder.frame.height);
	bool pix_fmt_changed = (decoded_pix_fmt != decoder.current_pix_fmt);
	bool need_reinit = (!decoder.sws_ctx || !decoder.frame_buffer || dimensions_changed || pix_fmt_changed);

	if (need_reinit) {
		if (dimensions_changed) {
			LOG_INFO("Decoded frame dimensions changed: %ux%u -> %dx%d", decoder.frame.width,
				 decoder.frame.height, frame->width, frame->height);
		}
		if (pix_fmt_changed) {
			LOG_INFO("Decoded frame pixel format changed: %d -> %d (%s)", decoder.current_pix_fmt,
				 decoded_pix_fmt,
				 av_get_pix_fmt_name(decoded_pix_fmt) ? av_get_pix_fmt_name(decoded_pix_fmt)
								      : "unknown");
		}

		// Validate that dimensions are positive and reasonable
		if (frame->width <= 0 || frame->height <= 0 || frame->width > 16384 || frame->height > 16384) {
			LOG_ERROR("Invalid decoded frame dimensions: %dx%d", frame->width, frame->height);
			av_frame_free(&frame);
			return Decoded::Failed;
		}

		// Validate pixel format is supported by swscale
		if (decoded_pix_fmt == AV_PIX_FMT_NONE) {
			LOG_ERROR("Invalid decoded frame pixel format: %d", decoded_pix_fmt);
			av_frame_free(&frame);
			return Decoded::Failed;
		}

		// Free old sws context
		if (decoder.sws_ctx) {
			sws_freeContext(decoder.sws_ctx);
			decoder.sws_ctx = NULL;
		}

		// Create new scaling context with the actual pixel format from the decoded frame
		struct SwsContext *new_sws_ctx = sws_getContext(frame->width, frame->height, decoded_pix_fmt,
								frame->width, frame->height, AV_PIX_FMT_RGBA,
								SWS_BILINEAR, NULL, NULL, NULL);
		if (!new_sws_ctx) {
			LOG_ERROR("Failed to create scaling context for %dx%d pix_fmt=%d (%s)", frame->width,
				  frame->height, decoded_pix_fmt,
				  av_get_pix_fmt_name(decoded_pix_fmt) ? av_get_pix_fmt_name(decoded_pix_fmt)
								       : "unknown");
			av_frame_free(&frame);
			return Decoded::Failed;
		}

		// Reallocate frame buffer for new dimensions (width * height * 4 for RGBA)
		size_t new_buffer_size = (size_t)frame->width * (size_t)frame->height * 4;
		uint8_t *new_frame_buffer = (uint8_t *)bmalloc(new_buffer_size);
		if (!new_frame_buffer) {
			LOG_ERROR("Failed to allocate frame buffer for %dx%d (%zu bytes)", frame->width, frame->height,
				  new_buffer_size);
			sws_freeContext(new_sws_ctx);
			av_frame_free(&frame);
			return Decoded::Failed;
		}

		// Free old frame buffer
		if (decoder.frame_buffer) {
			bfree(decoder.frame_buffer);
		}

		// Install new state
		decoder.sws_ctx = new_sws_ctx;
		decoder.current_pix_fmt = decoded_pix_fmt;
		decoder.frame_buffer = new_frame_buffer;
		decoder.frame.width = frame->width;
		decoder.frame.height = frame->height;
		decoder.frame.linesize[0] = frame->width * 4;
		decoder.frame.data[0] = new_frame_buffer;

		LOG_INFO("Scaler initialized for %dx%d pix_fmt=%s", frame->width, frame->height,
			 av_get_pix_fmt_name(decoded_pix_fmt) ? av_get_pix_fmt_name(decoded_pix_fmt) : "unknown");
	}

	// Use the decoded matrix and range even when they change without a resize.
	const int *matrix = sws_getCoefficients(frame->colorspace == AVCOL_SPC_BT709 ? SWS_CS_ITU709 : SWS_CS_ITU601);
	if (sws_setColorspaceDetails(decoder.sws_ctx, matrix, frame->color_range == AVCOL_RANGE_JPEG, matrix, 1, 0,
				     1 << 16, 1 << 16) < 0) {
		LOG_ERROR("Failed to set video colorspace");
		av_frame_free(&frame);
		return Decoded::Failed;
	}

	// Convert YUV420P to RGBA
	uint8_t *dst_data[4] = {decoder.frame_buffer, NULL, NULL, NULL};
	int dst_linesize[4] = {static_cast<int>(decoder.frame.width * 4), 0, 0, 0};

	if (sws_scale(decoder.sws_ctx, (const uint8_t *const *)frame->data, frame->linesize, 0, decoder.frame.height,
		      dst_data, dst_linesize) != static_cast<int>(decoder.frame.height)) {
		LOG_ERROR("Failed to convert decoded video frame");
		av_frame_free(&frame);
		return Decoded::Failed;
	}

	// Packets already carry the nanoseconds OBS expects.
	decoder.frame.timestamp = static_cast<uint64_t>(frame->best_effort_timestamp);
	decoder.frame.format = VIDEO_FORMAT_RGBA;
	av_frame_free(&frame);
	return Decoded::Ready;
}

// NOTE: caller holds ctx->mutex.
static void moq_source_clear_audio_locked(struct moq_source *ctx)
{
	if (ctx->connection) {
		ctx->connection->pending_audio.reset();
		ctx->connection->audio.reset();
	}
}

// Registration function
void register_moq_source()
{
	struct obs_source_info info = {};
	info.id = "moq_source";
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = OBS_SOURCE_ASYNC_VIDEO | OBS_SOURCE_AUDIO | OBS_SOURCE_DO_NOT_DUPLICATE;
	info.get_name = [](void *) -> const char * {
		return "MoQ Source";
	};
	info.create = MoQCallback<moq_source_create>;
	info.destroy = MoQCallback<moq_source_destroy>;
	info.update = MoQCallback<moq_source_update>;
	info.get_defaults = MoQCallback<moq_source_get_defaults>;
	info.get_properties = [](void *data) {
		return MoQGuard([&] { return moq_source_properties(data); });
	};

	obs_register_source(&info);
}
