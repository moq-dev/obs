// SPDX-License-Identifier: GPL-2.0-or-later
#include <obs-module.h>
#include <obs.hpp>
#include <util/util_uint64.h>
#ifdef MOQ_OBS_GRAPHICS
#include <util/platform.h>
#endif

#include <moq/moq.hpp>
#ifdef MOQ_OBS_GRAPHICS
#include "moq-video-mac.h"
#endif

#include <algorithm>
#include <chrono>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <random>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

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
// https://github.com/obsproject/obs-studio/blob/33.0.3/libobs/obs-source.c#L1621-L1635
static constexpr uint64_t kObsTimestampVariance = 2'000'000'000;

namespace {

struct moq_source;

// Floor to OBS nanoseconds, which must also fit a signed native video PTS. Unscaled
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

// How a decoded audio rendition reaches OBS: the channel count moq-audio remixes to, the
// OBS layout that places those channels, and the rate moq-audio resamples to.
struct AudioLayout {
	uint32_t channels = 0;
	enum speaker_layout speakers = SPEAKERS_UNKNOWN;
	uint32_t sample_rate = 0;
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
	std::shared_ptr<moq::VideoConsumer> video_consumer;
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
	bool refused = false;
	std::string fallback;
#ifdef MOQ_OBS_GRAPHICS
	std::shared_ptr<MoQPicture> waiting;
	std::chrono::steady_clock::time_point due;
#endif
	bool native_surface = false;

	// Each consumer owns its decoder and delivers decoded media.
	std::shared_ptr<moq::AudioConsumer> audio_consumer;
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

template<typename Config> struct Rendition {
	std::string id;
	Config config;
	bool failed = false;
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
	std::string catalog_error;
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
	std::vector<Rendition<moq::Video>> video_renditions;
	std::vector<Rendition<moq::Audio>> audio_renditions;
	std::string video_error, audio_error;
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
	bool pause_when_hidden = false;
	bool visible = false;
	std::string status = "Disconnected";
	Backoff reconnect;
	uint64_t generation = 0;
	bool created = false;
	// End of the last output of each kind and when the newest one was sent.
	uint64_t next_audio = 0, next_video = 0;
	std::optional<Clock::time_point> last_output;

	// The current connection, or null while disconnected. A continuation for any
	// other connection is stale and returns without touching anything.
	std::shared_ptr<Connection> connection;

#ifdef MOQ_OBS_GRAPHICS
	// One future picture on the active track and one due picture for the
	// compositor. Neither owns a decoder slot, even while the source is hidden.
	std::shared_ptr<MoQVideoConverter> converter;
	std::shared_ptr<MoQPicture> picture;
	std::weak_ptr<Track> picture_track;
	uint64_t picture_generation = 0;
	MoQVideoTexture texture;
	MoQPlayout playout;
#endif

	// Runs every continuation; destroy stops it before freeing the source.
	MoQWorker worker;
};

struct MoQSourcePropertiesParam {
	OBSWeakSource weak;
	moq_source *ctx;
};

} // namespace

// Forward declarations
static void moq_source_update(void *data, obs_data_t *settings);
static void moq_source_destroy(void *data);
static void moq_source_show(void *data);
static void moq_source_hide(void *data);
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
static void moq_source_clear_video_locked(struct moq_source *ctx);
static void moq_source_subscribe_video(struct moq_source *ctx, const std::shared_ptr<Connection> &conn,
				       const moq::Catalog &catalog);
static void moq_source_clear_audio_locked(struct moq_source *ctx);
static void moq_source_subscribe_audio(struct moq_source *ctx, const std::shared_ptr<Connection> &conn,
				       const moq::Catalog &catalog);

static bool moq_source_should_pull(const moq_source &ctx)
{
	return !ctx.pause_when_hidden || ctx.visible;
}

static void moq_source_pause_locked(moq_source *ctx);
static void moq_source_resume_locked(moq_source *ctx);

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
	ctx->visible = obs_source_showing(source);
	// Load settings from OBS - this will auto-connect if settings are valid
	// (moq_source_update detects settings changed from empty and reconnects)
	moq_source_update(ctx.get(), settings);
	// Initial status is read directly when OBS first asks for properties.
	std::lock_guard<std::mutex> lock(ctx->mutex);
	ctx->created = true;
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
	const bool keylog = obs_data_get_bool(settings, "keylog");
	const bool pause_when_hidden = obs_data_get_bool(settings, "pause_when_hidden");

	std::lock_guard<std::mutex> lock(ctx->mutex);
	const bool connection_changed = url != ctx->url || broadcast != ctx->broadcast || token != ctx->token ||
					keylog != ctx->keylog;
	if (!connection_changed && pause_when_hidden == ctx->pause_when_hidden)
		return;
	ctx->url = url;
	ctx->broadcast = broadcast;
	ctx->token = token;
	ctx->keylog = keylog;
	const bool was_pulling = moq_source_should_pull(*ctx);
	ctx->pause_when_hidden = pause_when_hidden;
	if (connection_changed) {
		++ctx->generation;
		moq_source_reconnect(ctx);
	} else if (was_pulling != moq_source_should_pull(*ctx)) {
		if (moq_source_should_pull(*ctx))
			moq_source_resume_locked(ctx);
		else
			moq_source_pause_locked(ctx);
	}
}

static void moq_source_get_defaults(obs_data_t *settings)
{
	obs_data_set_default_string(settings, "url", "");
	obs_data_set_default_string(settings, "bearer_token", "");
	obs_data_set_default_string(settings, "broadcast", "");
	obs_data_set_default_bool(settings, "keylog", false);
	obs_data_set_default_bool(settings, "pause_when_hidden", false);
}

static obs_properties_t *moq_source_properties(void *data)
{
	auto *ctx = static_cast<moq_source *>(data);
	auto *param = new MoQSourcePropertiesParam{ctx ? OBSGetWeakRef(ctx->source) : OBSWeakSource{}, ctx};
	obs_properties_t *props = obs_properties_create_param(param, [](void *data) {
		delete static_cast<MoQSourcePropertiesParam *>(data);
	});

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
	auto *keylog = obs_properties_add_bool(props, "keylog", "TLS key log");
	obs_property_set_long_description(
		keylog, "Writes TLS secrets to SSLKEYLOGFILE. Enabling this fails unless OBS has SSLKEYLOGFILE set.");
	auto *pause = obs_properties_add_bool(props, "pause_when_hidden", "Pause when not visible");
	obs_property_set_long_description(
		pause,
		"Stops pulling media while this source is hidden, while keeping its MoQ session warm for fast resume.");
	std::string label = "Status: ";
	if (ctx) {
		std::lock_guard<std::mutex> lock(ctx->mutex);
		label += ctx->status;
		if (const auto &conn = ctx->connection) {
			if (const auto &video = conn->video) {
				label += "\nVideo: " + video->video_config->codec;
				if (video->native_surface)
					label += " (VideoToolbox)";
				label += video->fallback.empty() && video->native_surface ? " · IOSurface" : " · CPU";
				if (!video->fallback.empty())
					label += " · " + video->fallback;
			}
			if (!conn->video && !conn->video_error.empty() &&
			    ctx->status.find(conn->video_error) == std::string::npos)
				label += "\nVideo: " + conn->video_error;
			if (!conn->audio && !conn->audio_error.empty() &&
			    ctx->status.find(conn->audio_error) == std::string::npos)
				label += "\nAudio: " + conn->audio_error;
		}
	} else {
		label += "Disconnected";
	}
	auto *status = obs_properties_add_text(props, "status", label.c_str(), OBS_TEXT_INFO);
	obs_property_set_enabled(status, false);
	auto *button = obs_properties_add_button2(
		props, "reconnect", "Reconnect",
		[](obs_properties_t *, obs_property_t *, void *data) {
			return MoQGuard([&] {
				// Properties can outlive the source. Pin it through the unlocked video output.
				auto *param = static_cast<MoQSourcePropertiesParam *>(data);
				if (!param->weak)
					return false;
				OBSSource strong = OBSGetStrongRef(param->weak);
				if (!strong || obs_obj_get_data(strong) != param->ctx)
					return false;
				std::lock_guard<std::mutex> lock(param->ctx->mutex);
				moq_source_reconnect(param->ctx);
				return false;
			});
		},
		param);
	obs_property_set_enabled(button, ctx != nullptr);

	return props;
}

// Called under the source lock. OBS may synchronously ask for properties again.
static void moq_source_status(moq_source *ctx, const std::string &status)
{
	if (ctx->status == status)
		return;
	ctx->status = status;
	if (!ctx->created)
		return;
	ctx->worker.Executor()([ctx] { obs_source_update_properties(ctx->source); });
}

static void moq_source_dial(moq_source *ctx);
static void moq_source_subscribe_catalog(moq_source *ctx, const std::shared_ptr<Connection> &conn);

static void moq_source_read_video(struct moq_source *ctx, const std::shared_ptr<Connection> &conn,
				  const std::shared_ptr<Track> &track);

// Recheck deadlines under the lock. A wake racing a settings or identity
// change can never run an old request or retain a stale connection.
static void moq_source_arm(moq_source *ctx)
{
	auto due = ctx->reconnect.due;
	if (auto conn = ctx->connection) {
		due = std::min(due, conn->retry_catalog.due);
		if (moq_source_should_pull(*ctx))
			due = std::min({due, conn->retry_video.due, conn->retry_audio.due});
#ifdef MOQ_OBS_GRAPHICS
		if (conn->video && conn->video->waiting)
			due = std::min(due, conn->video->due);
#endif
	}
	if (due == Clock::time_point::max()) {
		ctx->worker.WakeAt(due, {});
		return;
	}
	ctx->worker.WakeAt(due, [ctx] {
		std::lock_guard<std::mutex> lock(ctx->mutex);
		const auto now = Clock::now();
		if (ctx->reconnect.take(now) && moq_source_should_pull(*ctx))
			moq_source_dial(ctx);
		if (auto conn = ctx->connection) {
#ifdef MOQ_OBS_GRAPHICS
			if (auto track = conn->video; track && track->waiting && track->due <= now) {
				ctx->picture = std::move(track->waiting);
				ctx->picture_track = track;
				moq_source_read_video(ctx, conn, track);
			}
#endif
			if (conn->retry_catalog.take(now))
				moq_source_subscribe_catalog(ctx, conn);
			if (conn->catalog_snapshot && moq_source_should_pull(*ctx)) {
				if (conn->retry_video.take(now)) {
					for (auto &rendition : conn->video_renditions)
						rendition.failed = false;
					moq_source_subscribe_video(ctx, conn, *conn->catalog_snapshot);
					if (ctx->connection != conn)
						return;
				}
				if (conn->retry_audio.take(now)) {
					for (auto &rendition : conn->audio_renditions)
						rendition.failed = false;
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
			   !std::holds_alternative<moq::Error::kInvalidIdentity>(kind) && moq_source_should_pull(*ctx);
	moq_source_disconnect_locked(ctx);
	const auto generation = ctx->generation;
	moq_source_blank_video(ctx);
	if (ctx->generation != generation)
		return;
	moq_source_status(ctx, !moq_source_should_pull(*ctx) ? (ctx->url.empty() ? "Disconnected" : "Paused (hidden)")
							     : error.to_string() + (retry ? " (retrying…)" : ""));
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
	++ctx->generation;
	moq_source_disconnect_locked(ctx);
	ctx->reconnect = {};
	const auto generation = ctx->generation;
	moq_source_blank_video(ctx);
	if (ctx->generation != generation)
		return; // An update re-entered while blanking.
	if (ctx->url.empty()) {
		moq_source_status(ctx, "Disconnected");
		return;
	}
	if (!moq_source_should_pull(*ctx)) {
		moq_source_status(ctx, "Paused (hidden)");
		return;
	}
	moq_source_dial(ctx);
}

static void moq_source_dial(moq_source *ctx)
{
	if (ctx->url.empty() || ctx->connection || !moq_source_should_pull(*ctx))
		return;
	const std::string invalid = MoQValidateRelayUrl(ctx->url, ctx->token);
	if (!invalid.empty()) {
		moq_source_status(ctx, invalid);
		LOG_ERROR("%s", ctx->status.c_str());
		return;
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
	conn->catalog_error.clear();
	conn->viewer.reset();
	conn->pending_video.reset();
	conn->pending_audio.reset();
	conn->retry_catalog = {};
	conn->retry_video = {};
	conn->retry_audio = {};
	conn->video_renditions.clear();
	conn->audio_renditions.clear();
	conn->video_error.clear();
	conn->audio_error.clear();
	moq_source_arm(ctx);
	conn->consumer = *result;
	if (!conn->consumer) {
		LOG_INFO("Broadcast went offline: %s", conn->broadcast.c_str());
		moq_source_status(ctx, moq_source_should_pull(*ctx) ? "Connected (waiting for broadcast)"
								    : "Paused (hidden)");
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
		moq_source_status(ctx, !moq_source_should_pull(*ctx) ? "Paused (hidden)"
				       : conn->consumer && (conn->audio || conn->video)
					       ? "Playing"
					       : "Connected (waiting for broadcast)");
	} else if (std::holds_alternative<moq::ConnectionPhase::kDisconnected>(phase) ||
		   std::holds_alternative<moq::ConnectionPhase::kConnecting>(phase)) {
		moq_source_status(ctx, moq_source_should_pull(*ctx) ? "Connecting…" : "Paused (hidden)");
	}

	moq_source_watch_state(ctx, conn);
}

static void moq_source_next_catalog(struct moq_source *ctx, const std::shared_ptr<Connection> &conn)
{
	conn->catalog_call = conn->catalog->next().then(
		ctx->worker.Executor(), moq_source_identity_current<moq::expected<std::optional<moq::Catalog>>>(
						ctx, conn, moq_source_on_catalog));
}

static void moq_source_update_viewer(moq_source *ctx, const std::shared_ptr<Connection> &conn,
				     const moq::Catalog &catalog)
{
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
	if (!moq_source_should_pull(*ctx) || !demand) {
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
		conn->catalog_error = error.to_string();
		conn->viewer.reset();
		conn->retry_audio = {};
		conn->retry_video = {};
		moq_source_clear_video_locked(ctx);
		moq_source_clear_audio_locked(ctx);
		const auto generation = ctx->generation;
		moq_source_blank_video(ctx);
		if (ctx->connection != conn)
			return;
		if (!moq::error_is_auth(error))
			conn->retry_catalog.schedule();
		moq_source_arm(ctx);
		if (ctx->generation == generation && moq_source_should_pull(*ctx))
			moq_source_status(ctx, "Catalog: " + error.to_string());
		return;
	}

	LOG_INFO("Catalog update received");
	conn->retry_catalog = {};
	conn->catalog_snapshot = std::move(**result);
	conn->catalog_error.clear();
	const auto &catalog = *conn->catalog_snapshot;

	moq_source_update_viewer(ctx, conn, catalog);

	// Renew carries failures across unchanged entries. Only those entries wait
	// for backoff, so a new rendition or an empty section takes effect at once.
	if (!moq_source_should_pull(*ctx)) {
		moq_source_next_catalog(ctx, conn);
		return;
	}
	moq_source_subscribe_video(ctx, conn, catalog);
	if (conn != ctx->connection || !moq_source_should_pull(*ctx) || !conn->catalog_snapshot) {
		if (conn == ctx->connection)
			moq_source_next_catalog(ctx, conn);
		return;
	}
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

static void moq_source_on_video_subscribed(struct moq_source *ctx, const std::shared_ptr<Connection> &conn,
					   const std::shared_ptr<Track> &track,
					   moq::expected<std::shared_ptr<moq::VideoConsumer>> result);
static void moq_source_on_video_read(struct moq_source *ctx, const std::shared_ptr<Connection> &conn,
				     const std::shared_ptr<Track> &track,
				     moq::expected<std::optional<moq::VideoRead>> result);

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

static bool moq_source_same_container(const moq::Container &a, const moq::Container &b);

// Whether two catalog entries are the same rendition. Metadata such as the label or bitrate
// may change, while the track, its broadcast, and everything its decoder was built from stay
// unchanged.
static bool moq_source_same_video(const std::string &old_id, const moq::Video &old, const std::string &id,
				  const moq::Video &config)
{
	if (old.track.value_or(old_id) != config.track.value_or(id))
		return false;
	const bool same_coded =
		old.coded.has_value() == config.coded.has_value() &&
		(!old.coded || (old.coded->width == config.coded->width && old.coded->height == config.coded->height));
	return old.broadcast == config.broadcast && old.codec == config.codec &&
	       old.description == config.description && same_coded &&
	       moq_source_same_container(old.container, config.container);
}

// A sibling may restart without changing the catalog publisher's identity.
static bool moq_source_video_own_broadcast(const Track &track)
{
	return !track.video_config->broadcast || track.video_config->broadcast->empty();
}

static bool moq_source_same_audio(const std::string &old_id, const moq::Audio &old, const std::string &id,
				  const moq::Audio &config)
{
	if (old.track.value_or(old_id) != config.track.value_or(id))
		return false;
	return old.broadcast == config.broadcast && old.codec == config.codec &&
	       old.description == config.description && old.sample_rate == config.sample_rate &&
	       old.channel_count == config.channel_count && moq_source_same_container(old.container, config.container);
}

static bool moq_source_is_video(const Track *track, const std::string &id, const moq::Video &config)
{
	return track && moq_source_same_video(track->id, *track->video_config, id, config);
}

static bool moq_source_is_audio(const Track *track, const std::string &id, const moq::Audio &config)
{
	return track && moq_source_same_audio(track->id, *track->audio_config, id, config);
}

static bool moq_source_video_unchanged(const Rendition<moq::Video> &old, const Rendition<moq::Video> &next)
{
	return moq_source_same_video(old.id, old.config, next.id, next.config);
}

static bool moq_source_audio_unchanged(const Rendition<moq::Audio> &old, const Rendition<moq::Audio> &next)
{
	return old.config.bitrate == next.config.bitrate &&
	       moq_source_same_audio(old.id, old.config, next.id, next.config);
}

template<typename Config>
static void moq_source_renew(std::vector<Rendition<Config>> &renditions,
			     const std::vector<const CatalogEntry<Config> *> &candidates,
			     bool (*unchanged)(const Rendition<Config> &, const Rendition<Config> &))
{
	std::unordered_map<std::string_view, const Rendition<Config> *> failed;
	for (const auto &old : renditions)
		if (old.failed)
			failed.emplace(old.id, &old);
	std::vector<Rendition<Config>> next;
	next.reserve(candidates.size());
	for (const auto *entry : candidates) {
		auto &rendition = next.emplace_back(Rendition<Config>{entry->first, entry->second});
		const auto old = failed.find(rendition.id);
		rendition.failed = old != failed.end() && unchanged(*old->second, rendition);
	}
	renditions = std::move(next);
}

static void moq_source_select_video(struct moq_source *ctx, const std::shared_ptr<Connection> &conn);
static void moq_source_select_audio(struct moq_source *ctx, const std::shared_ptr<Connection> &conn);

template<typename Config>
static void moq_source_fail(moq_source *ctx, const std::shared_ptr<Connection> &conn,
			    const std::shared_ptr<Track> &track, std::shared_ptr<Track> &active,
			    std::shared_ptr<Track> &pending, std::vector<Rendition<Config>> &renditions,
			    const Config &config,
			    bool (*same)(const std::string &, const Config &, const std::string &, const Config &),
			    void (*select)(moq_source *, const std::shared_ptr<Connection> &))
{
	// `track` commonly aliases `active`. Keep the object alive and use the copy after
	// resetting the owning connection pointer, otherwise the alias becomes empty.
	const auto failed = track;
	for (auto &rendition : renditions)
		rendition.failed |= same(rendition.id, rendition.config, failed->id, config);
	// A lower rendition may play while the preferred one recovers. Charge
	// backoff once for the selection pass, not once per failed candidate.
	auto &retry = std::is_same_v<Config, moq::Video> ? conn->retry_video : conn->retry_audio;
	if (conn->catalog_snapshot && retry.due == Clock::time_point::max())
		retry.schedule();
	if (failed == active) {
		active.reset();
	}
	if (failed == pending)
		pending.reset();
	select(ctx, conn);
	moq_source_arm(ctx);
}

static void moq_source_fail_video(moq_source *ctx, const std::shared_ptr<Connection> &conn,
				  const std::shared_ptr<Track> &track)
{
	moq_source_fail(ctx, conn, track, conn->video, conn->pending_video, conn->video_renditions,
			*track->video_config, moq_source_same_video, moq_source_select_video);
}

static void moq_source_fail_audio(moq_source *ctx, const std::shared_ptr<Connection> &conn,
				  const std::shared_ptr<Track> &track)
{
	moq_source_fail(ctx, conn, track, conn->audio, conn->pending_audio, conn->audio_renditions,
			*track->audio_config, moq_source_same_audio, moq_source_select_audio);
}

// moq-video reports a failed access unit and then continues reading. A playing rendition gets
// one read to recover. A second failure, or any failure before its first picture, moves on to
// the next ranked rendition while leaving the old picture visible.
static void moq_source_refused_video(moq_source *ctx, const std::shared_ptr<Connection> &conn,
				     const std::shared_ptr<Track> &track)
{
	if (track == conn->video && !track->refused) {
		track->refused = true;
		moq_source_read_video(ctx, conn, track);
		return;
	}
	moq_source_fail_video(ctx, conn, track);
}

// Give every subscription its own callback identity, including the single
// portable retry when VideoToolbox opens lazily and refuses the first frame.
static void moq_source_open_video(moq_source *ctx, const std::shared_ptr<Connection> &conn, const std::string &id,
				  const moq::Video &config, std::string fallback = {})
{
	auto track = std::make_shared<Track>("Video", id);
	track->identity = conn->identity;
	track->timeline = conn->timeline;
	track->video_config = config;
	track->fallback = std::move(fallback);
#ifdef MOQ_OBS_GRAPHICS
	track->native_surface = track->fallback.empty();
#endif
	moq::VideoDecoderOutput output{};
	output.surface = track->native_surface;
	track->call = moq::VideoConsumer::subscribe(conn->consumer, {id, config, std::move(output)})
			      .then(ctx->worker.Executor(),
				    moq_source_track_current<moq::expected<std::shared_ptr<moq::VideoConsumer>>>(
					    ctx, conn, track, moq_source_on_video_subscribed));
	conn->pending_video = std::move(track);
}

static void moq_source_track_failed(moq_source *ctx, const std::shared_ptr<Connection> &conn,
				    const std::shared_ptr<Track> &track, const moq::Error &error)
{
	const auto &kind = error.get_variant();
	if (track == conn->pending_video && track->native_surface &&
	    (std::holds_alternative<moq::Error::kVideo>(kind) ||
	     std::holds_alternative<moq::Error::kUnsupportedConfig>(kind) ||
	     std::holds_alternative<moq::Error::kUnsupported>(kind))) {
		moq_source_open_video(ctx, conn, track->id, *track->video_config,
				      "VideoToolbox setup failed: " + error.to_string());
		return;
	}
	LOG_ERROR("%s track error: %s", track->kind, error.to_string().c_str());
	if (track->kind[0] == 'V')
		conn->video_error = track->video_config->codec + " · " + error.to_string();
	else
		conn->audio_error = error.to_string();
	if (track->kind[0] == 'V') {
		moq_source_refused_video(ctx, conn, track);
		return;
	}
	moq_source_fail_audio(ctx, conn, track);
}

static void moq_source_on_video_subscribed(struct moq_source *ctx, const std::shared_ptr<Connection> &conn,
					   const std::shared_ptr<Track> &track,
					   moq::expected<std::shared_ptr<moq::VideoConsumer>> result)
{
	if (!result) {
		moq_source_track_failed(ctx, conn, track, result.error());
		return;
	}
	track->video_consumer = *result;
	LOG_INFO("Subscribed to %s track successfully", track->kind);
	moq_source_read_video(ctx, conn, track);
}

#ifndef MOQ_OBS_GRAPHICS
// OBS may re-enter source callbacks while copying a frame. Release the source lock for output.
static void moq_source_present_locked(moq_source *ctx, const obs_source_frame *frame)
{
	ctx->mutex.unlock();
	MoQGuard([&] { obs_source_output_video(ctx->source, frame); });
	ctx->mutex.lock();
}

#else
// OBS calls this with graphics ownership. Never take the graphics lock on the
// worker. Upload outside the source lock, then discard a superseded generation.
static void moq_source_render(void *data, gs_effect_t *)
{
	auto *ctx = static_cast<moq_source *>(data);
	std::shared_ptr<MoQPicture> next;
	std::weak_ptr<Track> track;
	uint64_t generation;
	{
		std::lock_guard lock(ctx->mutex);
		next = ctx->picture;
		track = ctx->picture_track;
		generation = ctx->picture_generation;
	}
	const char *error = ctx->texture.Upload(next, generation);
	{
		std::lock_guard lock(ctx->mutex);
		// A blank or replacement can happen while this upload is outside the source lock.
		// Never draw the old generation after a blank, and attribute import failures to
		// the track whose picture was uploaded rather than the current mailbox track.
		if (!next || !ctx->picture || ctx->picture_generation != generation)
			return;
		if (auto uploaded_track = track.lock(); error && uploaded_track) {
			if (uploaded_track->fallback != error) {
				uploaded_track->fallback = error;
				LOG_WARNING("%s", error);
				ctx->worker.Executor()([ctx] { obs_source_update_properties(ctx->source); });
			}
		}
	}
	ctx->texture.Draw();
}

static uint32_t moq_source_width(void *data)
{
	auto *ctx = static_cast<moq_source *>(data);
	std::lock_guard lock(ctx->mutex);
	return ctx->picture ? ctx->picture->width : 0;
}

static uint32_t moq_source_height(void *data)
{
	auto *ctx = static_cast<moq_source *>(data);
	std::lock_guard lock(ctx->mutex);
	return ctx->picture ? ctx->picture->height : 0;
}
#endif

static uint64_t moq_source_pts(moq_source *ctx, Timeline &clock, uint64_t pts, uint64_t duration = 0,
			       Clock::time_point now = Clock::now())
{
	const auto add = [](uint64_t a, uint64_t b) {
		return a + std::min(b, UINT64_MAX - a);
	};
	auto &last = duration ? clock.audio : clock.video;
	auto &next = duration ? ctx->next_audio : ctx->next_video;
	auto &floor = duration ? clock.audio_floor : clock.video_floor;
	const bool discontinuity = !clock.origin || (last && *last > pts && *last - pts > kObsTimestampVariance);
	if (discontinuity) {
		clock.origin = pts;
		clock.base = pts;
		if (ctx->last_output) {
			auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(now - *ctx->last_output);
			clock.base = add(std::max(ctx->next_audio, ctx->next_video), elapsed.count());
		}
		clock.video.reset();
		clock.audio.reset();
	}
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
#ifdef MOQ_OBS_GRAPHICS
	// Anchor both media kinds together. The macOS renderer schedules pictures
	// itself because the async OBS API only accepts raw CPU frames.
	if (discontinuity || !ctx->playout.anchor)
		ctx->playout.anchor_at(output, now, os_gettime_ns());
#endif
	ctx->last_output = now;
	return output;
}

static bool moq_source_output_video(struct moq_source *ctx, const std::shared_ptr<Connection> &conn,
				    const std::shared_ptr<Track> &track,
				    std::shared_ptr<moq::VideoDecodedFrame> decoded)
{
	const auto timestamp = moq_source_nanoseconds(decoded->timestamp());
	if (!timestamp) {
		conn->video_error = "Invalid decoded video timestamp";
		return false;
	}
	const auto width = decoded->width();
	const auto height = decoded->height();
	if (!width || !height || width > UINT32_MAX / 4) {
		conn->video_error = "Invalid decoded video dimensions";
		return false;
	}

#ifdef MOQ_OBS_GRAPHICS
	auto picture = std::make_shared<MoQPicture>();
	picture->width = width;
	picture->height = height;
	if (track->native_surface && track->fallback.empty()) {
		auto surface = decoded->surface();
		const auto *native = surface && *surface
					     ? std::get_if<moq::VideoSurface::kPixelBuffer>(&(*surface)->get_variant())
					     : nullptr;
		if (native) {
			auto buffer = reinterpret_cast<CVPixelBufferRef>(static_cast<uintptr_t>(native->pointer));
			// Keep decoded alive through the GPU completion fence, without
			// blocking OBS callbacks on the source lock.
			ctx->mutex.unlock();
			auto error = MoQGuard([&] { return MoQConvertVideo(ctx->converter, buffer, *picture); });
			ctx->mutex.lock();
			if (ctx->connection != conn || !moq_source_track(*conn, track))
				return false;
			if (!picture->bgra)
				track->fallback = error ? error : "GPU conversion failed";
		} else {
			track->fallback = surface ? "No VideoToolbox pixel buffer" : surface.error().to_string();
		}
		if (!track->fallback.empty()) {
			LOG_WARNING("Using CPU video delivery: %s", track->fallback.c_str());
			if (track == conn->video)
				ctx->worker.Executor()([ctx] { obs_source_update_properties(ctx->source); });
		}
	}
	auto &rgba = picture->rgba;
	if (!picture->bgra)
#else
	std::vector<uint8_t> rgba;
#endif
	{
		// pixels() may download and convert a full frame. Do not hold the source
		// mutex while the graphics thread is waiting for this CPU fallback.
		ctx->mutex.unlock();
		auto pixels = MoQGuard([&] { return decoded->pixels(moq::VideoPixelFormat::rgba()); });
		ctx->mutex.lock();
		if (ctx->connection != conn || !moq_source_track(*conn, track))
			return false;
		if (!pixels || pixels->size() != uint64_t(width) * 4 * height) {
			conn->video_error = pixels ? "Invalid RGBA buffer size" : pixels.error().to_string();
			LOG_ERROR("Failed to convert decoded video frame: %s", conn->video_error.c_str());
			return false;
		}
		rgba = std::move(*pixels);
	}
	decoded.reset();
	if (track == conn->pending_video && track->timeline->video && *track->timeline->video > *timestamp &&
	    *track->timeline->video - *timestamp <= kResumeReach)
		track->timeline->video.reset();
	const auto pts = moq_source_pts(ctx, *track->timeline, *timestamp);
	if (track == conn->pending_video) {
		conn->video = std::move(conn->pending_video);
		if (std::none_of(conn->video_renditions.begin(), conn->video_renditions.end(),
				 [](const auto &rendition) { return rendition.failed; }))
			conn->retry_video = {};
		conn->video_error.clear();
		moq_source_status(ctx, "Playing");
		ctx->worker.Executor()([ctx] { obs_source_update_properties(ctx->source); });
	}
	track->refused = false;
#ifdef MOQ_OBS_GRAPHICS
	// Backpressure at one future picture. Like libobs, treat an out-of-bounds
	// time as a discontinuity rather than waiting indefinitely on a peer PTS.
	const auto now = Clock::now();
	const auto anchor = ctx->playout.anchor->pts;
	const auto when = ctx->playout.anchor->when;
	const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(now - when).count();
	const auto ahead = pts > anchor ? pts - anchor : 0;
	const auto passed = static_cast<uint64_t>(elapsed);
	if (ahead > passed && ahead - passed <= kObsTimestampVariance) {
		track->waiting = std::move(picture);
		track->due = now + std::chrono::nanoseconds(ahead - passed);
		moq_source_arm(ctx);
	} else {
		if ((ahead > passed ? ahead - passed : passed - ahead) > kObsTimestampVariance)
			ctx->playout.anchor_at(pts, now, os_gettime_ns());
		ctx->picture = std::move(picture);
		ctx->picture_track = track;
	}
#else
	obs_source_frame frame = {};
	frame.width = width;
	frame.height = height;
	frame.timestamp = pts;
	frame.format = VIDEO_FORMAT_RGBA;
	frame.data[0] = rgba.data();
	frame.linesize[0] = width * 4;
	moq_source_present_locked(ctx, &frame);
	if (ctx->connection != conn || conn->video != track) {
		// The connection can be replaced while OBS copies the frame. Remove the stale
		// picture before the worker observes the replacement and returns quietly.
		moq_source_blank_video(ctx);
		return false;
	}
#endif
	return true;
}

// One decoded read: a picture for OBS, or a break moq-video has already drained the decoder
// ahead of, which leaves nothing to do but read on.
static void moq_source_on_video_read(struct moq_source *ctx, const std::shared_ptr<Connection> &conn,
				     const std::shared_ptr<Track> &track,
				     moq::expected<std::optional<moq::VideoRead>> result)
{
	if (!result) {
		moq_source_track_failed(ctx, conn, track, result.error());
		return;
	}
	// The pictures the decoder held back have already been read, so a candidate that ends
	// here never decoded one and leaves playback alone. A playing track that ends holds its
	// last picture, unless a read failed first: then the end may be that failure's, and the
	// rendition subscribes again.
	if (!*result) {
		LOG_DEBUG("%s track closed cleanly", track->kind);
		if (track == conn->pending_video || track->refused)
			moq_source_track_failed(ctx, conn, track, moq::Error::kClosed{});
		else
			track->call.reset();
		return;
	}
	const auto *read = std::get_if<moq::VideoRead::kFrame>(&(*result)->get_variant());
	if (read) {
		auto decoded = read->frame;
		// Only `decoded` may hold the decoder's buffer, so outputting it releases the buffer.
		result = std::optional<moq::VideoRead>{};
		// A picture that cannot convert counts as a failed read.
		if (!moq_source_output_video(ctx, conn, track, std::move(decoded))) {
			if (ctx->connection != conn || moq_source_track(*conn, track) != track)
				return;
			moq_source_refused_video(ctx, conn, track);
			return;
		}
	}
#ifdef MOQ_OBS_GRAPHICS
	if (track->waiting)
		return;
#endif
	moq_source_read_video(ctx, conn, track);
}

// Reads the track one decoded picture at a time.
static void moq_source_read_video(struct moq_source *ctx, const std::shared_ptr<Connection> &conn,
				  const std::shared_ptr<Track> &track)
{
	track->call = track->video_consumer->next().then(
		ctx->worker.Executor(), moq_source_track_current<moq::expected<std::optional<moq::VideoRead>>>(
						ctx, conn, track, moq_source_on_video_read));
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
#ifdef MOQ_OBS_GRAPHICS
	audio.timestamp = ctx->playout.wall_pts(audio.timestamp);
#endif
	if (track == conn->pending_audio) {
		conn->audio = std::move(conn->pending_audio);
		if (std::none_of(conn->audio_renditions.begin(), conn->audio_renditions.end(),
				 [](const auto &rendition) { return rendition.failed; }))
			conn->retry_audio = {};
		conn->audio_error.clear();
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
		moq_source_track_failed(ctx, conn, track, result.error());
		return;
	}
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

// Subscribe to the best enabled rendition moq-video can decode.
static void moq_source_subscribe_video(struct moq_source *ctx, const std::shared_ptr<Connection> &conn,
				       const moq::Catalog &catalog)
{
	const auto candidates = moq_source_candidates(moq_source_ranked_video(catalog.video));
	moq_source_renew(conn->video_renditions, candidates, moq_source_video_unchanged);
	if (candidates.empty()) {
		conn->retry_video = {};
		conn->video_error.clear();
		LOG_INFO("Catalog has no enabled video rendition; audio only");
		moq_source_clear_video_locked(ctx);
		moq_source_blank_video(ctx);
		return;
	}
	moq_source_select_video(ctx, conn);
}

static void moq_source_select_video(struct moq_source *ctx, const std::shared_ptr<Connection> &conn)
{
	// The broadcast may have gone offline while the last track was still draining. Keep
	// the old picture until it fails, but never hand a null consumer to the FFI when that
	// failure arrives. The next publisher identity will subscribe from its catalog.
	if (!conn->consumer) {
		conn->pending_video.reset();
		return;
	}
	for (const auto &[id, config, failed] : conn->video_renditions) {
		if (moq_source_is_video(conn->video.get(), id, config) && conn->video->identity == conn->identity &&
		    (conn->video->call || moq_source_video_own_broadcast(*conn->video))) {
			conn->pending_video.reset();
			return;
		}
		if (moq_source_is_video(conn->pending_video.get(), id, config))
			return;
		if (failed)
			continue;

		LOG_INFO("Subscribing to video track (%s)", config.codec.c_str());
		moq_source_open_video(ctx, conn, id, config);
		return;
	}
	conn->pending_video.reset();
	if (conn->catalog_snapshot && (!conn->video || conn->video->identity != conn->identity || !conn->video->call)) {
		moq_source_status(ctx, conn->video_error.empty() ? "Video: no supported rendition"
								 : "Video: " + conn->video_error);
		if (conn->retry_video.due == Clock::time_point::max())
			conn->retry_video.schedule();
		moq_source_arm(ctx);
	}
}

// Subscribe to the best audio rendition OBS has a speaker layout for, decoded by moq-audio
// to OBS's rate. A broadcast with no audio rendition stays video-only (not an error), and
// the current track keeps playing when no rendition can replace it.
static void moq_source_subscribe_audio(struct moq_source *ctx, const std::shared_ptr<Connection> &conn,
				       const moq::Catalog &catalog)
{
	const auto candidates = moq_source_candidates(moq_source_ranked_audio(catalog.audio));
	moq_source_renew(conn->audio_renditions, candidates, moq_source_audio_unchanged);
	if (candidates.empty()) {
		conn->retry_audio = {};
		conn->audio_error.clear();
		LOG_INFO("Catalog has no enabled audio rendition; video only");
		moq_source_clear_audio_locked(ctx);
		return;
	}

	moq_source_select_audio(ctx, conn);
}

static void moq_source_select_audio(struct moq_source *ctx, const std::shared_ptr<Connection> &conn)
{
	// See the video path above. An offline broadcast has no consumer to subscribe
	// against, even though its previous tracks can still report a delayed failure.
	if (!conn->consumer) {
		conn->pending_audio.reset();
		return;
	}
	for (auto &[id, config, failed] : conn->audio_renditions) {
		obs_audio_info audio = {};
		if (!obs_get_audio_info(&audio) || !audio.samples_per_sec) {
			moq_source_clear_audio_locked(ctx);
			moq_source_status(ctx, "OBS has no audio output");
			if (conn->catalog_snapshot && conn->retry_audio.due == Clock::time_point::max()) {
				conn->retry_audio.schedule();
				moq_source_arm(ctx);
			}
			return;
		}
		if (moq_source_is_audio(conn->audio.get(), id, config) && conn->audio->identity == conn->identity &&
		    (conn->audio->call || moq_source_audio_own_broadcast(*conn->audio)) &&
		    conn->audio->audio_layout.sample_rate == audio.samples_per_sec) {
			conn->pending_audio.reset();
			return;
		}
		if (moq_source_is_audio(conn->pending_audio.get(), id, config) &&
		    conn->pending_audio->audio_layout.sample_rate == audio.samples_per_sec)
			return;
		if (failed)
			continue;

		auto layout = moq_source_audio_layout(config.channel_count);
		if (!layout) {
			LOG_ERROR("Unsupported audio channel count %u in rendition %s: OBS has no layout for it",
				  config.channel_count, id.c_str());
			failed = true;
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
		conn->pending_audio = track;

		moq::AudioDecoderOutput output{};
		output.format = moq::AudioSampleFormat::f32_planar();
		output.sample_rate = layout->sample_rate;
		output.channels = layout->channels;
		output.start = moq::DecodeStart::kLatest;
		track->call =
			moq::AudioConsumer::subscribe(conn->consumer, {id, config, std::move(output)})
				.then(ctx->worker.Executor(),
				      moq_source_track_current<moq::expected<std::shared_ptr<moq::AudioConsumer>>>(
					      ctx, conn, track, moq_source_on_audio_subscribed));
		return;
	}
	conn->pending_audio.reset();
	if (conn->catalog_snapshot && (!conn->audio || conn->audio->identity != conn->identity || !conn->audio->call)) {
		moq_source_status(ctx, conn->audio_error.empty() ? "Audio: no supported rendition"
								 : "Audio: " + conn->audio_error);
		if (conn->retry_audio.due == Clock::time_point::max())
			conn->retry_audio.schedule();
		moq_source_arm(ctx);
	}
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
	// Every settings change and reconnect comes through here, even when already disconnected.
	++ctx->generation;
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
#ifdef MOQ_OBS_GRAPHICS
	ctx->picture_generation++;
	ctx->picture.reset();
	ctx->picture_track.reset();
	ctx->playout.blank_video(ctx->connection && ctx->connection->audio);
#else
	moq_source_present_locked(ctx, nullptr);
#endif
	LOG_DEBUG("Video preview blanked");
}

// NOTE: caller holds ctx->mutex.
static void moq_source_clear_audio_locked(struct moq_source *ctx)
{
	if (ctx->connection) {
		ctx->connection->pending_audio.reset();
		ctx->connection->audio.reset();
	}
}

static void moq_source_pause_locked(moq_source *ctx)
{
	++ctx->generation;
	ctx->reconnect = {};
	if (ctx->connection && !ctx->connection->session) {
		moq_source_disconnect_locked(ctx);
		const auto generation = ctx->generation;
		moq_source_blank_video(ctx);
		if (ctx->generation != generation)
			return;
		moq_source_status(ctx, ctx->url.empty() ? "Disconnected" : "Paused (hidden)");
		return;
	}
	if (auto conn = ctx->connection) {
		conn->pending_video.reset();
		conn->video.reset();
		conn->pending_audio.reset();
		conn->audio.reset();
		conn->viewer.reset();
		conn->retry_video = {};
		conn->retry_audio = {};
		conn->video_error.clear();
		conn->audio_error.clear();
		for (auto &rendition : conn->video_renditions)
			rendition.failed = false;
		for (auto &rendition : conn->audio_renditions)
			rendition.failed = false;
		conn->audio_end.reset();
		conn->timeline = std::make_shared<Timeline>();
	}
	const auto generation = ctx->generation;
	moq_source_arm(ctx);
	moq_source_blank_video(ctx);
	if (ctx->generation != generation)
		return;
	moq_source_status(ctx, ctx->url.empty() ? "Disconnected" : "Paused (hidden)");
}

static void moq_source_resume_locked(moq_source *ctx)
{
	++ctx->generation;
	if (auto conn = ctx->connection) {
		if (conn->catalog_snapshot) {
			moq_source_status(ctx, "Connected (waiting for broadcast)");
			moq_source_update_viewer(ctx, conn, *conn->catalog_snapshot);
			moq_source_subscribe_video(ctx, conn, *conn->catalog_snapshot);
			if (ctx->connection != conn || !moq_source_should_pull(*ctx) || !conn->catalog_snapshot) {
				return;
			}
			moq_source_subscribe_audio(ctx, conn, *conn->catalog_snapshot);
		} else if (!conn->catalog_error.empty()) {
			moq_source_status(ctx, "Catalog: " + conn->catalog_error);
		} else if (conn->session) {
			moq_source_status(ctx, "Connected (waiting for broadcast)");
		} else {
			moq_source_status(ctx, "Connecting…");
		}
	} else if (!ctx->url.empty()) {
		moq_source_reconnect(ctx);
	} else {
		moq_source_status(ctx, "Disconnected");
	}
}

static void moq_source_show(void *data)
{
	auto *ctx = static_cast<moq_source *>(data);
	std::lock_guard<std::mutex> lock(ctx->mutex);
	const bool was_pulling = moq_source_should_pull(*ctx);
	ctx->visible = true;
	if (!was_pulling && moq_source_should_pull(*ctx))
		moq_source_resume_locked(ctx);
}

static void moq_source_hide(void *data)
{
	auto *ctx = static_cast<moq_source *>(data);
	std::lock_guard<std::mutex> lock(ctx->mutex);
	const bool was_pulling = moq_source_should_pull(*ctx);
	ctx->visible = false;
	if (was_pulling && !moq_source_should_pull(*ctx))
		moq_source_pause_locked(ctx);
}

// Registration function
void register_moq_source()
{
	struct obs_source_info info = {};
	info.id = "moq_source";
	info.type = OBS_SOURCE_TYPE_INPUT;
#ifdef MOQ_OBS_GRAPHICS
	info.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_CUSTOM_DRAW | OBS_SOURCE_AUDIO | OBS_SOURCE_DO_NOT_DUPLICATE;
	info.get_width = MoQCallback<moq_source_width>;
	info.get_height = MoQCallback<moq_source_height>;
	info.video_render = MoQCallback<moq_source_render>;
#else
	info.output_flags = OBS_SOURCE_ASYNC_VIDEO | OBS_SOURCE_AUDIO | OBS_SOURCE_DO_NOT_DUPLICATE;
#endif
	info.get_name = [](void *) -> const char * {
		return "MoQ Source";
	};
	info.create = MoQCallback<moq_source_create>;
	info.destroy = MoQCallback<moq_source_destroy>;
	info.show = MoQCallback<moq_source_show>;
	info.hide = MoQCallback<moq_source_hide>;
	info.update = MoQCallback<moq_source_update>;
	info.get_defaults = MoQCallback<moq_source_get_defaults>;
	info.get_properties = [](void *data) {
		return MoQGuard([&] { return moq_source_properties(data); });
	};

	obs_register_source(&info);
}
