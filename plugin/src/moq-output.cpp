// SPDX-License-Identifier: GPL-2.0-or-later
#include <obs.hpp>

#include "moq-output.h"

#include "moq-guard.h"
#include "moq-implementation.h"
#include "moq-url.h"
#include "logger.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <string>
#include <type_traits>
#include <variant>
#include <vector>

namespace {

// Bounds the media replayed after an outage, across every rendition.
constexpr uint64_t kCacheCapacity = 64 * 1024 * 1024;
// moq-net's cache::DEFAULT_EXPIRY, which moq::OriginConfig neither exposes nor overrides.
constexpr std::chrono::seconds kCacheExpiry{30};

// The failure a connection phase carries, or null when it carries none.
const moq::Error *PhaseFailure(const moq::ConnectionPhase &phase)
{
	return std::visit(
		[](const auto &data) -> const moq::Error * {
			using Phase = std::decay_t<decltype(data)>;
			if constexpr (std::is_same_v<Phase, moq::ConnectionPhase::kConnected> ||
				      std::is_same_v<Phase, moq::ConnectionPhase::kUnknown>)
				return nullptr;
			else
				return data.failure ? &*data.failure : nullptr;
		},
		phase.get_variant());
}

// As in OBS's RTMP output, update only the streaming bitrate.
void SetBitrate(obs_encoder_t *encoder, uint64_t bitrate_bps)
{
	OBSDataAutoRelease settings = obs_data_create();
	obs_data_set_int(settings, "bitrate", bitrate_bps / 1000);
	obs_encoder_update(encoder, settings);
}

// Rank once, before any grant changes the configured bitrate. A missing or nonpositive
// rate falls back to coded area for that rung, while configured rates keep their ordering.
std::vector<obs_encoder_t *> VideoLadder(obs_output_t *output)
{
	std::vector<obs_encoder_t *> ladder;
	std::map<obs_encoder_t *, uint64_t> ranks;
	for (uint32_t slot = 0; slot < MAX_OUTPUT_VIDEO_ENCODERS; ++slot) {
		auto encoder = obs_output_get_video_encoder2(output, slot);
		if (!encoder || ranks.count(encoder))
			continue;
		OBSDataAutoRelease settings = obs_encoder_get_settings(encoder);
		const auto kbps = settings ? obs_data_get_int(settings, "bitrate") : 0;
		ranks[encoder] = kbps > 0 ? static_cast<uint64_t>(kbps)
					  : uint64_t{obs_encoder_get_width(encoder)} * obs_encoder_get_height(encoder);
		ladder.push_back(encoder);
	}
	// Stable sorting preserves output slot order for ties.
	std::stable_sort(ladder.begin(), ladder.end(), [&](auto a, auto b) { return ranks.at(a) < ranks.at(b); });
	return ladder;
}

} // namespace

MoQOutput::MoQOutput(obs_data_t *, obs_output_t *output)
	: output(output),
	  stop_signal(obs_output_get_signal_handler(output), "stop", OnStopSignal, this),
	  total_bytes_sent(0)
{
}

MoQOutput::~MoQOutput()
{
	// Retires the attempt, so a continuation that is already queued won't signal a
	// stop on an output that is going away.
	MoQGuard([&] { Stop(false); });

	// Allow twice moq-ffi's usual one-second drain for all sessions together.
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
	for (auto &drain : draining) {
		const auto now = std::chrono::steady_clock::now();
		if (now >= deadline || drain.closed.wait_for(deadline - now) != std::future_status::ready)
			MoQGuard([&] { drain.session->cancel(0); });
	}

	// Drops whatever is still queued and waits out a continuation in flight, which
	// may be parked on signal_mutex; so this must not hold it. Nothing touches this
	// object once it returns.
	worker.Stop();
}

void MoQOutput::OnStopSignal(void *data, calldata_t *)
{
	MoQOutput *output = static_cast<MoQOutput *>(data);
	MoQGuard([&] {
		std::lock_guard<std::recursive_mutex> signal_lock(output->signal_mutex);
		if (output->attempt && !output->attempt->capture_started)
			output->Reset();
	});
}

template<typename Callback> auto MoQOutput::Current(std::weak_ptr<Attempt> weak, Callback callback)
{
	return [this, weak, callback = std::move(callback)](auto... args) {
		// OBS can drop its last frontend reference in an inline start or stop
		// handler. Pin only for the callback and release after unlocking.
		OBSOutput keep_alive;
		auto current = weak.lock();
		std::lock_guard<std::recursive_mutex> signal_lock(signal_mutex);
		if (!current || current != attempt)
			return;
		keep_alive = output;
		if (!keep_alive)
			return;
		callback(current, std::move(args)...);
	};
}

bool MoQOutput::Start()
{
	// OBS restarts a reconnecting output by calling start again with no stop in
	// between, so drop whatever the previous attempt left behind.
	Reset();
	total_bytes_sent = 0;
	dropped_frames = 0;

	auto reject = [this](const std::string &reason, int code = OBS_OUTPUT_SUCCESS) {
		LOG_ERROR("%s", reason.c_str());
		std::lock_guard<std::recursive_mutex> signal_lock(signal_mutex);
		obs_output_set_last_error(output, reason.c_str());
		// Delayed outputs call Start after capture is already active. A false
		// return from that callback does not reach OBS's start-failure path, so
		// explicitly stop the active output and let the dock observe the error.
		if (code == OBS_OUTPUT_SUCCESS && obs_output_active(output))
			code = OBS_OUTPUT_ERROR;
		if (code != OBS_OUTPUT_SUCCESS)
			obs_output_signal_stop(output, code);
		return false;
	};

	obs_service_t *service = obs_output_get_service(output);
	if (!service)
		return reject("Failed to get service from output", OBS_OUTPUT_ERROR);

	if (!obs_output_can_begin_data_capture(output, 0))
		return reject("Cannot begin data capture");

	const char *server_value = obs_service_get_connect_info(service, OBS_SERVICE_CONNECT_INFO_SERVER_URL);
	std::string server = server_value ? server_value : "";
	if (server.empty())
		return reject("Server URL is empty", OBS_OUTPUT_BAD_PATH);

	const char *token_value = obs_service_get_connect_info(service, OBS_SERVICE_CONNECT_INFO_BEARER_TOKEN);
	const std::string token = token_value ? token_value : "";
	const std::string invalid_url = MoQValidateRelayUrl(server, token);
	if (!invalid_url.empty())
		return reject(invalid_url, OBS_OUTPUT_CONNECT_FAILED);
	OBSDataAutoRelease service_settings = obs_service_get_settings(service);
	const std::string insecure_origin_value = MoQString(service_settings, "insecure_tls_origin");
	const auto insecure_origin = insecure_origin_value.empty() ? std::optional<std::string>{}
								   : MoQNormalizeTlsOrigin(insecure_origin_value);
	if (!insecure_origin_value.empty() && !insecure_origin)
		return reject("Invalid insecure_tls_origin: expected a TLS relay origin (scheme://host[:port])",
			      OBS_OUTPUT_CONNECT_FAILED);
	const auto relay_origin = MoQExtractTlsOrigin(server);
	const bool tls_insecure = insecure_origin && relay_origin && *insecure_origin == *relay_origin;

	moq::ClientConfig config;
	if (!token.empty())
		config.tokens = {token};

	// Path (broadcast name) is optional; an empty string publishes to the unnamed broadcast.
	const char *path_value = obs_service_get_connect_info(service, OBS_SERVICE_CONNECT_INFO_STREAM_KEY);
	const std::string path = path_value ? path_value : "";

	auto ladder = VideoLadder(output);
	if (ladder.empty())
		return reject("Failed to get video encoder");

	// Route the broadcast on an origin of our own, visible at once so subscribers can
	// discover it. Stop() closes it, so each Start creates a fresh route, under a fresh
	// identity it mints and keeps across reconnects. The route is held until Reset():
	// releasing it would retract the broadcast.
	LOG_INFO("Publishing broadcast: %s", path.c_str());
	// Bound all renditions together even when the full expiry window is cached.
	moq::OriginConfig cache{};
	cache.cache_capacity_bytes = kCacheCapacity;
	auto next_origin = moq::OriginProducer::init(cache);
	auto next_route = next_origin->route(path, {});
	if (!next_route)
		return reject("Failed to create broadcast: " + next_route.error().to_string());
	auto next_broadcast = (*next_route)->broadcast();

	config.publish = next_origin;
	config.implementation = MoQImplementation();
	config.tls.insecure = tls_insecure;
	if (tls_insecure) {
		LOG_WARNING("insecure_tls_origin matches %s: accepting any relay certificate", relay_origin->c_str());
	} else if (insecure_origin) {
		LOG_INFO(
			"insecure_tls_origin %s does not match relay origin %s: certificate verification remains enabled",
			insecure_origin->c_str(), relay_origin ? relay_origin->c_str() : "(not TLS)");
	}
	config.quic.keylog = obs_data_get_bool(service_settings, "keylog");
	if (const std::string version = MoQString(service_settings, "protocol_version"); !version.empty())
		config.versions = {version};
	auto client = moq::Client::init(config);
	if (!client)
		return reject("Invalid MoQ service settings: " + client.error().to_string(), OBS_OUTPUT_CONNECT_FAILED);

	if (!obs_output_initialize_encoders(output, 0))
		return reject("Failed to initialize encoders");

	auto next = std::make_shared<Attempt>();
	next->client = *client;
	next->url = server;

	LOG_INFO("Connecting to MoQ server: %s", MoQRedactUrl(server).c_str());

	// Hold the lock while publishing the attempt and all state used by callbacks.
	// Every continuation takes the same lock before reporting anything, so a
	// failure cannot signal against an output that is only half started.
	std::lock_guard<std::recursive_mutex> signal_lock(signal_mutex);

	// Finish allocating the connection and its callback before publishing the
	// attempt. A setup exception then leaves only local state to release.
	next->started = std::chrono::steady_clock::now();
	next->pending = next->client->connect(server).then(
		worker.Executor(), Current(next, [this](const std::shared_ptr<Attempt> &current, auto result) {
			OnConnect(current, std::move(result));
		}));

	attempt = next;
	{
		std::lock_guard<std::mutex> lock(mutex);
		url = std::move(server);
		active_tls_insecure = config.tls.insecure;
		active_keylog = config.quic.keylog.value_or(false);
	}
	{
		std::lock_guard<std::mutex> lock(media_mutex);
		video_ladder = std::move(ladder);
		publishing = next;
		encode_error = false;
		origin = next_origin;
		route = *next_route;
		broadcast = next_broadcast;
	}

	return true;
}

void MoQOutput::OnConnect(const std::shared_ptr<Attempt> &current, moq::expected<std::shared_ptr<moq::Session>> result)
{
	if (!result) {
		Fail(current, result.error());
		return;
	}

	current->session = *result;
	{
		std::lock_guard<std::mutex> lock(media_mutex);
		allocator = current->session->allocator();
	}
	{
		std::lock_guard<std::mutex> lock(mutex);
		session = current->session;
	}
	OnState(current, current->session->state());
}

void MoQOutput::WatchState(const std::shared_ptr<Attempt> &current)
{
	current->pending = current->session->state_changed(current->revision)
				   .then(worker.Executor(),
					 Current(current, [this](const std::shared_ptr<Attempt> &current, auto result) {
						 OnState(current, std::move(result));
					 }));
}

void MoQOutput::OnState(const std::shared_ptr<Attempt> &current, moq::expected<moq::ConnectionState> result)
{
	if (!result) {
		Fail(current, result.error());
		return;
	}
	const auto &state = *result;
	current->revision = state.revision;
	const auto &phase = state.phase.get_variant();
	const bool live = std::holds_alternative<moq::ConnectionPhase::kConnected>(phase) ||
			  std::holds_alternative<moq::ConnectionPhase::kMigrating>(phase);
	{
		std::lock_guard<std::mutex> lock(mutex);
		if (state.connects > 0 && link == Link::kPending) {
			auto elapsed = std::chrono::steady_clock::now() - current->started;
			auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();
			connect_time_ms = ms > 0 ? static_cast<int>(ms) : 1;
		}
		if (link != Link::kLive) {
			packets_sent = packets_lost = 0;
			recent_loss = 0;
		}
		connects = state.connects;
		// `connects` only grows, so a session that reached the server stays past kPending.
		link = live ? Link::kLive : state.connects > 0 ? Link::kLost : Link::kPending;
		if (const auto *failure = PhaseFailure(state.phase)) {
			last_failure_reason = failure->to_string();
		} else if (live) {
			last_failure_reason.clear();
		}
	}
	if (live) {
		std::lock_guard<std::mutex> lock(media_mutex);
		ClearUnsent();
	}
	LOG_INFO("MoQ connection state changed (connect %llu): %s", (unsigned long long)state.connects,
		 MoQRedactUrl(current->url).c_str());
	if (live && !current->capture_started) {
		// OBS starts encoders and signals the frontend inline. Hold neither
		// media_mutex nor mutex, and honor a re-entrant Stop() or restart.
		const bool started = obs_output_begin_data_capture(output, 0);
		if (current != attempt)
			return;
		if (!started) {
			LOG_ERROR("Failed to begin data capture");
			obs_output_set_last_error(output, "Failed to begin data capture");
			Reset();
			obs_output_signal_stop(output, OBS_OUTPUT_ERROR);
			return;
		}
		current->capture_started = true;
	}
	// A second wait at the terminal revision returns its close reason through Fail.
	WatchState(current);
}

void MoQOutput::Fail(const std::shared_ptr<Attempt> &current, const moq::Error &error)
{
	{
		std::lock_guard<std::mutex> lock(media_mutex);
		++encode_generation;
		encode_error = true;
	}
	const std::string reason = error.to_string();

	// Retire the attempt, which also limits the failure signal to one per Start().
	// The broadcast stays until Reset(), as OBS stops or restarts the output next.
	attempt.reset();
	{
		std::lock_guard<std::mutex> lock(mutex);
		session.reset();
		link = Link::kPending;
		connects = 0;
		last_failure_reason = reason;
	}
	connect_time_ms = 0;

	LOG_ERROR("MoQ session failed: %s: %s", MoQRedactUrl(current->url).c_str(), reason.c_str());

	// Reconnection gave up, so nothing is reaching the server any more. Without
	// this OBS keeps encoding and reporting the stream as live forever.
	obs_output_set_last_error(output, reason.c_str());
	// A first-start failure is terminal. Once OBS is reconnecting, its
	// can_reconnect() accepts every non-success code, including CONNECT_FAILED,
	// until a later begin_data_capture clears reconnecting.
	obs_output_signal_stop(output, current->capture_started ? OBS_OUTPUT_DISCONNECTED : OBS_OUTPUT_CONNECT_FAILED);
}

void MoQOutput::Stop(bool signal)
{
	std::lock_guard<std::recursive_mutex> signal_lock(signal_mutex);

	Reset(signal);

	if (signal)
		obs_output_signal_stop(output, OBS_OUTPUT_SUCCESS);
}

void MoQOutput::Reset(bool preserve_encode_error)
{
	// Excludes a continuation's report: retiring the attempt and signalling a
	// failure must not interleave, or a stop that already happened gets followed by
	// a failure OBS turns into a reconnect.
	std::lock_guard<std::recursive_mutex> signal_lock(signal_mutex);

	// Dropping the attempt cancels its pending connect or status call.
	std::shared_ptr<moq::Session> retired = attempt ? attempt->session : nullptr;
	attempt.reset();

	{
		std::lock_guard<std::mutex> lock(mutex);
		session.reset();
		link = Link::kPending;
		connects = 0;
		url.clear();
		last_failure_reason.clear();
		active_tls_insecure = false;
		active_keylog = false;
		presentation.Clear();
	}
	connect_time_ms = 0;

	// Following the grant rewrote the encoder's bitrate, which the next Start()
	// reads back as the configured rate. Restored after media_mutex is released:
	// an idle encoder applies the update inline.
	struct Restore {
		OBSWeakEncoder encoder;
		uint64_t bitrate_bps;
	};
	std::vector<Restore> restore;

	std::unique_lock<std::mutex> lock(media_mutex);
	publishing.reset();
	if (!preserve_encode_error) {
		++encode_generation;
		encode_error = true;
	}
	video_ladder.clear();
	ClearUnsent();
	offset_seconds.reset();
	for (auto &[encoder, track] : video_tracks) {
		if (track.producer)
			track.producer->finish();
		if (track.retuned)
			restore.push_back({track.encoder, track.bitrate_bps});
	}
	video_tracks.clear();
	video_seen.clear();

	for (auto &[encoder, track] : audio_tracks) {
		if (track.producer)
			track.producer->finish();
	}
	audio_tracks.clear();
	allocator.reset();

	// Close the broadcast so the origin retracts it immediately; Start()
	// creates a fresh one on restart.
	if (broadcast)
		broadcast->close();
	broadcast.reset();
	route.reset();
	origin.reset();
	lock.unlock();

	// The session owns the drain after this request, even if the output dies now.
	// Keep a waiter only so the destructor can hold off module unload, which
	// stops the runtime and would cancel the drain.
	if (retired) {
		retired->shutdown();
		draining.erase(std::remove_if(draining.begin(), draining.end(),
					      [](const Drain &drain) {
						      return drain.closed.wait_for(std::chrono::seconds(0)) ==
							     std::future_status::ready;
					      }),
			       draining.end());
		draining.push_back({retired, retired->closed()});
	}

	for (auto &r : restore) {
		if (OBSEncoder strong = OBSGetStrongRef(r.encoder))
			SetBitrate(strong, r.bitrate_bps);
	}
}

bool MoQOutput::TryGetConnectionStats(ConnectionStats *out)
{
	if (!out)
		return false;

	std::shared_ptr<moq::Session> current;
	ConnectionStats snapshot;
	{
		std::lock_guard<std::mutex> lock(mutex);
		if (!session || link != Link::kLive)
			return false;
		current = session;
		snapshot.reconnects = Reconnects();
		snapshot.dial = MoQDialScheme(url);
		snapshot.tls_insecure = active_tls_insecure;
		snapshot.keylog = active_keylog;
	}

	const moq::ConnectionStats raw = current->stats();

	snapshot.rtt_valid = raw.rtt.has_value();
	snapshot.rtt_ms = raw.rtt ? std::chrono::duration<double, std::milli>(*raw.rtt).count() : 0;
	snapshot.estimated_send_rate_valid = raw.estimated_send_rate_bps.has_value();
	snapshot.estimated_send_rate_bps =
		raw.estimated_send_rate_bps ? static_cast<double>(*raw.estimated_send_rate_bps) : 0;
	snapshot.bytes_sent_valid = raw.bytes_sent.has_value();
	snapshot.bytes_sent = raw.bytes_sent.value_or(0);
	if (raw.packets_sent && raw.packets_lost && *raw.packets_sent > 0) {
		snapshot.loss_valid = true;
		snapshot.loss_pct =
			100.0 * static_cast<double>(*raw.packets_lost) / static_cast<double>(*raw.packets_sent);
	}
	snapshot.protocol = raw.version.value_or("");

	return CommitConnectionStats(current, std::move(snapshot), out);
}

bool MoQOutput::CommitConnectionStats(const std::shared_ptr<moq::Session> &current, ConnectionStats snapshot,
				      ConnectionStats *out)
{
	// A Stop(), restart, or disconnect while stats() ran retired this session, so
	// its numbers no longer describe the output.
	std::lock_guard<std::mutex> lock(mutex);
	if (session != current || link != Link::kLive)
		return false;
	*out = std::move(snapshot);
	return true;
}

int MoQOutput::GetReconnectCount()
{
	std::lock_guard<std::mutex> lock(mutex);
	return Reconnects();
}

int MoQOutput::Reconnects() const
{
	// The cumulative count survives a reconnect that finishes between UI reads.
	return connects > 1 ? static_cast<int>(connects - 1) : 0;
}

bool MoQOutput::IsLiveSession()
{
	std::lock_guard<std::mutex> lock(mutex);
	return link != Link::kPending && session != nullptr;
}

void MoQOutput::CopyLastFailure(std::string *reason)
{

	std::lock_guard<std::mutex> lock(mutex);
	if (reason)
		*reason = last_failure_reason;
}

MoQTokenPresentation::Status MoQOutput::PollToken()
{
	std::lock_guard<std::mutex> lock(mutex);
	return presentation.Poll();
}

bool MoQOutput::PresentToken(const std::string &token)
{
	std::lock_guard<std::recursive_mutex> signal_lock(signal_mutex);
	if (!attempt || !attempt->session)
		return false;
	// Only a server-accepted session has no tokens.
	std::shared_ptr<moq::Tokens> tokens = attempt->session->tokens();
	if (!tokens)
		return false;

	uint64_t ticket;
	{
		std::lock_guard<std::mutex> lock(mutex);
		ticket = presentation.Present();
	}
	auto answer = [this, ticket](MoQTokenPresentation::Status status) {
		std::lock_guard<std::mutex> lock(mutex);
		return presentation.Answer(ticket, std::move(status));
	};
	using State = MoQTokenPresentation::State;
	auto refused = [answer](const std::string &reason) {
		if (answer({State::Refused, reason}))
			LOG_WARNING("MoQ relay refused the new publish token: %s", reason.c_str());
	};
	if (auto set = tokens->set({token}); !set) {
		attempt->presenting.reset();
		refused(set.error().to_string());
		return true;
	}

	// Replacing presenting drops the wait on a token this one replaced.
	attempt->presenting = tokens->answered().then(
		worker.Executor(), Current(attempt, [answer, refused](const auto &current, auto result) {
			if (!result)
				refused(result.error().to_string());
			else if (answer({State::Accepted, {}}))
				LOG_INFO("MoQ relay accepted the new publish token: %s",
					 MoQRedactUrl(current->url).c_str());
		}));
	return true;
}

// The transport counters are cumulative per connection. Use deltas so a
// transient loss clears on the next healthy interval, even on a long stream.
float MoQOutput::SampleLoss(const moq::ConnectionStats &stats)
{
	if (!stats.packets_sent || !stats.packets_lost)
		return 0;
	const auto sent = *stats.packets_sent;
	const auto lost = *stats.packets_lost;
	if (sent < packets_sent || lost < packets_lost) {
		packets_sent = packets_lost = 0;
		recent_loss = 0;
	}
	if (sent > packets_sent) {
		recent_loss = std::min(1.0f, float(lost - packets_lost) / float(sent - packets_sent));
		packets_sent = sent;
		packets_lost = lost;
	}
	return recent_loss;
}

float MoQOutput::GetCongestion()
{
	float loss;
	{
		std::lock_guard<std::mutex> lock(mutex);
		if (link == Link::kLost)
			return 1;
		if (!session || link != Link::kLive)
			return 0;
		loss = SampleLoss(session->stats());
	}
	VideoRate rate;
	if (TryGetVideoRate(&rate) && rate.configured_bps)
		return std::max(loss, 1.0f - float(rate.target_bps) / float(rate.configured_bps));
	return loss;
}

bool MoQOutput::TryGetVideoRate(VideoRate *out)
{
	VideoRate rate;
	bool following = false;
	{
		std::lock_guard<std::mutex> lock(media_mutex);
		for (const auto &[encoder, track] : video_tracks) {
			if (!track.rate || !track.reservation)
				continue;
			following = true;
			rate.target_bps += track.enabled ? track.applied_bps : 0;
			rate.configured_bps += track.bitrate_bps;
		}
	}
	if (following && out)
		*out = rate;
	return following;
}

void MoQOutput::Data(struct encoder_packet *packet)
{
	// libobs holds callbacks_mutex. Never wait for the signalling thread or
	// an encoder update here, even on an encode failure.
	if (!packet) {
		std::lock_guard<std::mutex> lock(media_mutex);
		if (encode_error.exchange(true))
			return;
		// OBS 32.2.2 full_stop force-stops before delivering the null packet.
		// Report even after Stop, unless a failure or another Start superseded it.
		worker.Executor()([this, generation = encode_generation] {
			OBSOutput keep_alive;
			std::lock_guard<std::recursive_mutex> signal_lock(signal_mutex);
			if (generation != encode_generation)
				return;
			keep_alive = output;
			if (!keep_alive)
				return;
			Reset();
			obs_output_signal_stop(output, OBS_OUTPUT_ENCODE_ERROR);
		});
		return;
	}
	if (encode_error || !packet->data)
		return;

	if (packet->type == OBS_ENCODER_AUDIO) {
		AudioData(packet);
	} else if (packet->type == OBS_ENCODER_VIDEO) {
		VideoData(packet);
	}
}

// Called under media_mutex. Never signal OBS from an encoder callback, and
// never let a queued failure stop a later Start().
void MoQOutput::InitFailed(std::string reason)
{
	const auto weak = publishing;
	worker.Executor()(Current(weak, [this, reason = std::move(reason)](const auto &) {
		Reset();
		LOG_ERROR("%s", reason.c_str());
		obs_output_set_last_error(output, reason.c_str());
		obs_output_signal_stop(output, OBS_OUTPUT_ENCODE_ERROR);
	}));
	publishing.reset();
}

std::optional<moq::Timestamp> MoQOutput::PacketTimestamp(const encoder_packet *packet)
{
	// OBS already advances PTS by timebase_num ticks per frame. Give priming
	// one second, or enough whole seconds for an earlier initial sync offset.
	if (packet->timebase_den <= 0)
		return std::nullopt;
	const int64_t scale = packet->timebase_den;
	const int64_t pts = packet->pts;
	const uint64_t seconds = offset_seconds.value_or(pts < 0 ? 1 + uint64_t(-(pts + 1)) / scale : 1);
	if (seconds > uint64_t(INT64_MAX / scale))
		return std::nullopt;
	const int64_t offset = int64_t(seconds) * scale;
	if (pts < -offset || pts > INT64_MAX - offset)
		return std::nullopt;
	offset_seconds = seconds;
	return moq::Timestamp{uint64_t(pts + offset), uint64_t(scale)};
}

bool MoQOutput::WriteFrame(Track &track, const encoder_packet *packet)
{
	auto failed = [&](const std::string &reason) {
		const auto now = std::chrono::steady_clock::now();
		++track.failures;
		if (now >= track.next_report) {
			LOG_ERROR("Failed to write %s frame (track %zu, %llu failures): %s",
				  packet->type == OBS_ENCODER_AUDIO ? "audio" : "video", packet->track_idx,
				  (unsigned long long)track.failures, reason.c_str());
			track.failures = 0;
			// At most one summary per OBS stats polling interval.
			track.next_report = now + std::chrono::seconds(1);
		}
		return false;
	};
	auto timestamp = PacketTimestamp(packet);
	if (!timestamp)
		return failed("invalid timestamp");

	if (track.last_dts && packet->dts < *track.last_dts) {
		if (auto result = track.producer->discontinuity(); !result)
			return failed(result.error().to_string());
		track.last_dts.reset();
		if (packet->type == OBS_ENCODER_VIDEO && !packet->keyframe)
			return failed("waiting for a keyframe after a decode timestamp rewind");
	}
	moq::Frame frame{std::vector<uint8_t>(packet->data, packet->data + packet->size), *timestamp};
	if (auto result = track.producer->write_frame(frame); !result)
		return failed(result.error().to_string());
	track.last_dts = packet->dts;
	if (link == Link::kLive)
		total_bytes_sent.fetch_add(packet->size, std::memory_order_relaxed);
	else if (link == Link::kLost)
		RecordUnsent(packet);
	return true;
}

// Frames written while the link is lost replay from the origin's cache after a
// reconnect, unless they fall out of it first.
void MoQOutput::RecordUnsent(const encoder_packet *packet)
{
	const auto now = std::chrono::steady_clock::now();
	const bool video = packet->type == OBS_ENCODER_VIDEO && packet->encoder == video_ladder.front();
	if (unsent.empty() || (video && packet->keyframe))
		unsent.emplace_back();
	auto &latest = unsent.back();
	latest.frames += video;
	latest.bytes += packet->size;
	latest.written = now;
	unsent_bytes += packet->size;

	// The cache never evicts a live track's newest group.
	while (unsent.size() > 1 && (unsent_bytes > kCacheCapacity || now - unsent.front().written > kCacheExpiry)) {
		dropped_frames += unsent.front().frames;
		unsent_bytes -= unsent.front().bytes;
		unsent.pop_front();
	}
}

void MoQOutput::ClearUnsent()
{
	unsent.clear();
	unsent_bytes = 0;
}

void MoQOutput::AudioData(struct encoder_packet *packet)
{
	std::lock_guard<std::mutex> lock(media_mutex);
	if (publishing.expired())
		return;
	obs_encoder_t *encoder = packet->encoder;
	if (!audio_tracks.count(encoder))
		AudioInit(encoder);
	auto it = audio_tracks.find(encoder);
	if (it == audio_tracks.end())
		return;
	auto &track = it->second;
	Reserve(track);
	WriteFrame(track, packet);
}

// A discarded reference frame invalidates the rest of the GOP. Close it
// once, preserving the init parameter sets if no frame has been sent yet.
void MoQOutput::Track::InterruptVideo()
{
	if (!last_dts)
		return;
	if (auto result = producer->discontinuity(); !result)
		LOG_ERROR("Failed to mark a video gap: %s", result.error().to_string().c_str());
	last_dts.reset();
}

void MoQOutput::VideoData(struct encoder_packet *packet)
{
	std::lock_guard<std::mutex> lock(media_mutex);
	if (publishing.expired())
		return;
	obs_encoder_t *encoder = packet->encoder;
	auto it = video_tracks.find(encoder);
	if (it == video_tracks.end()) {
		// Remember the first packet even when this encoder is itself
		// waiting on a lower rendition and never provides extra data.
		video_seen.insert(encoder);
		if (!packet->keyframe) {
			if (encoder == video_ladder.front())
				++dropped_frames;
			return;
		}
		VideoInit(encoder);
		it = video_tracks.find(encoder);
	}
	if (it == video_tracks.end() || !it->second.producer)
		return;
	auto &track = it->second;
	Reserve(track);

	// Apply the sending decision here. The worker retunes the encoder separately.
	if (track.rate && track.reservation) {
		if (auto next = track.rate->update(track.reservation))
			Retarget(encoder, track, *next);
	}

	// OBS can't stop one encoder of a running output, or force it to keyframe, so a
	// disabled rung keeps encoding and its packets are dropped here. It resumes on
	// the encoder's next natural keyframe once the grant funds it again.
	if (!track.enabled || (!packet->keyframe && (!track.sending || !track.last_dts))) {
		if (track.enabled && encoder == video_ladder.front())
			++dropped_frames;
		else
			++track.skipped;
		return;
	}

	// A resume that fails to write its keyframe stays disabled, so it retries on the
	// next keyframe instead of advertising a rung whose deltas have no group to join.
	bool resumed = false;
	if (!track.sending) {
		if (auto result = track.producer->set_enabled(true); !result) {
			LOG_ERROR("Failed to enable video track: %s", result.error().to_string().c_str());
			return;
		}
		track.sending = true;
		resumed = true;
	}

	if (!WriteFrame(track, packet)) {
		track.InterruptVideo();
		if (encoder == video_ladder.front())
			++dropped_frames;
		if (resumed) {
			track.sending = false;
			if (auto disable = track.producer->set_enabled(false); !disable)
				LOG_ERROR("Failed to disable video track: %s", disable.error().to_string().c_str());
		}
	}
}

// NOTE: Caller must hold media_mutex.
void MoQOutput::Retarget(obs_encoder_t *encoder, Track &track, const moq::RateTarget &target)
{
	if (const auto *enabled = std::get_if<moq::RateTarget::kEnabled>(&target.get_variant())) {
		track.applied_bps = enabled->bitrate_bps;
		if (!track.enabled) {
			LOG_INFO("Enabling %llu bps video rendition after %llu skipped packets",
				 (unsigned long long)track.bitrate_bps, (unsigned long long)track.skipped);
			track.skipped = 0;
		}
		track.enabled = true;
		// Coalesce grants while OBS is busy. Current holds signal_mutex from
		// checking the attempt through the update, so Reset always restores last.
		if (track.retune_pending || !track.encoder)
			return;
		track.retune_pending =
			worker.Executor()(Current(publishing, [this, encoder, weak = track.encoder](const auto &) {
				uint64_t bps;
				{
					std::lock_guard<std::mutex> lock(media_mutex);
					auto &track = video_tracks.at(encoder);
					track.retune_pending = false;
					track.retuned = true;
					bps = track.applied_bps;
				}
				if (OBSEncoder strong = OBSGetStrongRef(weak))
					SetBitrate(strong, bps);
			}));
		return;
	}

	if (track.enabled)
		LOG_INFO("Disabling %llu bps video rendition for lack of bandwidth",
			 (unsigned long long)track.bitrate_bps);
	track.enabled = false;
	if (!track.sending)
		return;
	track.sending = false;
	track.InterruptVideo();
	if (auto result = track.producer->set_enabled(false); !result)
		LOG_ERROR("Failed to disable video track: %s", result.error().to_string().c_str());
}

// NOTE: Caller must hold media_mutex.
void MoQOutput::Reserve(Track &track)
{
	if (track.reservation || !allocator || track.bitrate_bps == 0)
		return;
	auto demand = track.producer->demand();
	if (!demand) {
		LOG_ERROR("Failed to reserve bandwidth: %s", demand.error().to_string().c_str());
		track.bitrate_bps = 0;
		return;
	}
	track.reservation = allocator->reserve(*demand, track.bitrate_bps);
}

// NOTE: Caller must hold media_mutex.
void MoQOutput::VideoInit(obs_encoder_t *encoder)
{
	if (!broadcast)
		return;
	if (!encoder)
		return InitFailed("Failed to get video encoder");
	auto failed = [&](const std::string &reason) {
		if (encoder == video_ladder.front())
			return InitFailed(reason);
		LOG_ERROR("Skipping upper video rendition: %s", reason.c_str());
		video_tracks[encoder] = Track{};
	};

	OBSDataAutoRelease settings = obs_encoder_get_settings(encoder);
	const auto video_width = obs_encoder_get_width(encoder);
	const auto video_height = obs_encoder_get_height(encoder);
	uint8_t *extra_data = nullptr;
	size_t extra_size = 0;

	// obs_encoder_get_extra_data may only return data after the first frame has been encoded.
	// For H.264, this returns the SPS/PPS
	if (!obs_encoder_get_extra_data(encoder, &extra_data, &extra_size)) {
		LOG_WARNING("Failed to get extra data");
	}

	const char *codec = obs_encoder_get_codec(encoder);
	if (!codec)
		return failed("Missing video codec");

	// Map the OBS codec name onto a MoQ format. Both H.26x entries are the Annex-B framing
	// with inline parameter sets, which is what OBS hands us.
	moq::VideoInit config{};
	if (strcmp(codec, "h264") == 0) {
		config.format = moq::VideoFormat::h264();
	} else if (strcmp(codec, "hevc") == 0) {
		config.format = moq::VideoFormat::h265();
	} else if (strcmp(codec, "av1") == 0) {
		config.format = moq::VideoFormat::av01();
	} else {
		return failed(std::string("Unsupported video codec: ") + codec);
	}

	if (extra_data && extra_size > 0)
		config.data.assign(extra_data, extra_data + extra_size);

	// A quality target or variable rate can expose a bitrate without holding it.
	// Only a configured CBR rate can price the track and follow a grant.
	moq::VideoHint hint{};
	if (video_width > 0 && video_height > 0)
		hint.coded = moq::Dimensions{video_width, video_height};
	const auto kbps = settings ? obs_data_get_int(settings, "bitrate") : 0;
	std::string mode = MoQString(settings, "rate_control");
	for (char &c : mode)
		c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
	if (kbps > 0 && (mode.empty() || mode == "CBR"))
		hint.bitrate = static_cast<uint64_t>(kbps) * 1000;
	hint.optimize_for_latency = true;
	config.hint = hint;

	// Publish the next lower rendition first for track priority, even when
	// neither encoder follows grants.
	std::optional<uint64_t> lower_bps;
	auto rung = std::find(video_ladder.begin(), video_ladder.end(), encoder);
	if (rung != video_ladder.end() && rung != video_ladder.begin()) {
		auto lower = *(rung - 1);
		if (video_tracks.find(lower) == video_tracks.end()) {
			// The lower track keeps the headers it starts with, and some encoders only have
			// them after their first frame. Wait for its first packet to start it instead;
			// this rendition opens on its next keyframe after that.
			uint8_t *lower_data = nullptr;
			size_t lower_size = 0;
			if (!video_seen.count(lower) &&
			    (!obs_encoder_get_extra_data(lower, &lower_data, &lower_size) || lower_size == 0))
				return;
			VideoInit(lower);
		}
		// The lower rendition waits on one further down, so this one waits with it.
		auto below = video_tracks.find(lower);
		if (below == video_tracks.end())
			return;
		if (below->second.producer) {
			config.lower = moq::MediaProducer(moq::MediaProducer::kTrack{below->second.producer});
			if (hint.bitrate && below->second.bitrate_bps > 0 && below->second.bitrate_bps < *hint.bitrate)
				lower_bps = below->second.bitrate_bps;
		}
	}

	auto track = moq::MediaTrackProducer::video(broadcast, moq::MediaTarget::kNamed{}, config);
	if (!track) {
		return failed("Failed to initialize video track: " + track.error().to_string());
	}

	Track entry;
	entry.producer = *track;
	if (hint.bitrate) {
		entry.bitrate_bps = *hint.bitrate;
		if (obs_encoder_get_caps(encoder) & OBS_ENCODER_CAP_DYN_BITRATE) {
			entry.rate = moq::RateControl::init(moq::RatePolicy{entry.bitrate_bps, lower_bps});
			entry.applied_bps = entry.bitrate_bps;
			entry.encoder = OBSGetWeakRef(encoder);
		} else {
			LOG_INFO("Video bitrate stays at %lld kbps: the encoder cannot follow the bandwidth grant",
				 kbps);
		}
	}
	video_tracks[encoder] = std::move(entry);
	LOG_INFO("Video track initialized (%ux%u)", video_width, video_height);
}

// NOTE: Caller must hold media_mutex.
void MoQOutput::AudioInit(obs_encoder_t *encoder)
{
	if (!encoder)
		return InitFailed("Failed to get audio encoder");
	if (!broadcast)
		return;

	OBSDataAutoRelease settings = obs_encoder_get_settings(encoder);
	const int audio_bitrate_kbps = settings ? (int)obs_data_get_int(settings, "bitrate") : 0;

	uint8_t *extra_data = nullptr;
	size_t extra_size = 0;

	// obs_encoder_get_extra_data may only return data after the first frame has been encoded.
	// For AAC, this returns 2 bytes containing the profile and the sample rate.
	if (!obs_encoder_get_extra_data(encoder, &extra_data, &extra_size)) {
		LOG_WARNING("Failed to get extra data");
	}

	const char *codec = obs_encoder_get_codec(encoder);
	if (!codec)
		return InitFailed("Missing audio codec");

	// Mapping the codec here means OBS says which one it was, rather than the importer
	// failing on it deep inside.
	moq::AudioInit config{};
	if (strcmp(codec, "opus") == 0) {
		config.format = moq::AudioFormat::opus();
	} else if (strcmp(codec, "aac") == 0) {
		config.format = moq::AudioFormat::aac();
	} else if (strcmp(codec, "flac") == 0) {
		config.format = moq::AudioFormat::flac();
	} else {
		return InitFailed(std::string("Unsupported audio codec: ") + codec);
	}

	if (extra_data && extra_size > 0)
		config.data.assign(extra_data, extra_data + extra_size);

	auto track = moq::MediaTrackProducer::audio(broadcast, moq::MediaTarget::kNamed{}, config);
	if (!track) {
		return InitFailed("Failed to initialize audio track: " + track.error().to_string());
	}
	// Audio reserves so video's grant leaves room for it, and never follows.
	Track entry;
	entry.producer = *track;
	if (audio_bitrate_kbps > 0)
		entry.bitrate_bps = (uint64_t)audio_bitrate_kbps * 1000ULL;
	audio_tracks[encoder] = std::move(entry);

	LOG_INFO("Audio track initialized successfully");
}

void register_moq_output()
{
	struct obs_output_info info = {};
	info.id = "moq_output";
	info.flags = OBS_OUTPUT_AV | OBS_OUTPUT_ENCODED | OBS_OUTPUT_SERVICE | OBS_OUTPUT_MULTI_TRACK_VIDEO |
		     OBS_OUTPUT_MULTI_TRACK_AUDIO;
	info.get_name = [](void *) -> const char * {
		return "MoQ Output";
	};
	info.create = [](obs_data_t *settings, obs_output_t *output) -> void * {
		return output ? MoQGuard([&] { return new MoQOutput(settings, output); }) : nullptr;
	};
	info.destroy = [](void *priv_data) {
		MoQGuard([&] { delete static_cast<MoQOutput *>(priv_data); });
	};
	info.start = [](void *priv_data) -> bool {
		return priv_data ? MoQGuard([&] { return static_cast<MoQOutput *>(priv_data)->Start(); }) : false;
	};
	info.stop = [](void *priv_data, uint64_t) {
		if (priv_data)
			MoQGuard([&] { static_cast<MoQOutput *>(priv_data)->Stop(); });
	};
	info.encoded_packet = [](void *priv_data, struct encoder_packet *packet) {
		if (priv_data)
			MoQGuard([&] { static_cast<MoQOutput *>(priv_data)->Data(packet); });
	};
	info.get_total_bytes = [](void *priv_data) -> uint64_t {
		return priv_data ? MoQGuard([&] { return static_cast<MoQOutput *>(priv_data)->GetTotalBytes(); }) : 0;
	};
	info.get_dropped_frames = [](void *priv_data) {
		return priv_data ? MoQGuard([&] { return static_cast<MoQOutput *>(priv_data)->GetDroppedFrames(); })
				 : 0;
	};
	info.get_congestion = [](void *priv_data) {
		return priv_data ? MoQGuard([&] { return static_cast<MoQOutput *>(priv_data)->GetCongestion(); })
				 : 0.0f;
	};
	info.get_connect_time_ms = [](void *priv_data) -> int {
		return priv_data ? MoQGuard([&] { return static_cast<MoQOutput *>(priv_data)->GetConnectTime(); }) : 0;
	};
	info.encoded_video_codecs = "h264;hevc;av1";
	info.encoded_audio_codecs = "aac;opus";
	info.protocols = "MoQ";

	obs_register_output(&info);
}
