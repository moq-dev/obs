// SPDX-License-Identifier: GPL-2.0-or-later
#include <obs.hpp>

#include "moq-output.h"
#include "moq-dial.h"
#include "moq-encoder-rate.h"
#include "moq-error.h"
#include "moq-implementation.h"
#include "moq-settings.h"
#include "moq-url.h"
#include "logger.h"

#include <algorithm>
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

// Dial URL scheme only. https races WebTransport vs WebSocket, and the session
// does not report which won, so do not invent a transport name here.
std::string DialSchemeLabel(const std::string &url)
{
	const auto colon = url.find(':');
	if (colon == std::string::npos || colon == 0)
		return {};
	std::string scheme = url.substr(0, colon);
	for (char &c : scheme) {
		if (c >= 'A' && c <= 'Z')
			c = static_cast<char>(c - 'A' + 'a');
	}
	if (scheme == "moqt" || scheme == "moql" || scheme == "quic")
		return "quic";
	if (scheme == "tcp")
		return "tcp";
	if (scheme == "unix")
		return "unix";
	return scheme;
}

// The failure code the dock classifies a moq::Error by, beside its text.
MoQError::Code FailureCode(const moq::Error &error)
{
	const auto &variant = error.get_variant();
	if (std::holds_alternative<moq::Error::kUnauthorized>(variant) ||
	    std::holds_alternative<moq::Error::kExpired>(variant))
		return MoQError::Code::Unauthorized;
	if (std::holds_alternative<moq::Error::kForbidden>(variant))
		return MoQError::Code::Forbidden;
	if (std::holds_alternative<moq::Error::kConnect>(variant))
		return MoQError::Code::Connect;
	if (const auto *protocol = std::get_if<moq::Error::kProtocol>(&variant)) {
		if (protocol->details.kind == moq::ProtocolKind::kTooManyRequests)
			return MoQError::Code::TooManyRequests;
		if (protocol->details.kind == moq::ProtocolKind::kUnauthorized ||
		    protocol->details.kind == moq::ProtocolKind::kExpired)
			return MoQError::Code::Unauthorized;
	}
	return MoQError::Code::Other;
}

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

// Retune `encoder` to `bitrate_bps` in its `key` setting, the way OBS's own RTMP dynamic
// bitrate does. The key is where the encoder holds its peak: "bitrate" for most, but
// "max_bitrate" for NVENC's constant quality. An encoder that also averages (NVENC's plain
// VBR) keeps that average at `average_kbps`, lowered to the peak so the pair stays valid.
void SetBitrate(obs_encoder_t *encoder, const char *key, uint64_t bitrate_bps, long long average_kbps)
{
	OBSDataAutoRelease settings = obs_data_create();
	const long long peak_kbps = (long long)(bitrate_bps / 1000);
	obs_data_set_int(settings, key, peak_kbps);
	if (average_kbps > 0)
		obs_data_set_int(settings, "bitrate", std::min(average_kbps, peak_kbps));
	obs_encoder_update(encoder, settings);
}

// The kbps this encoder is priced at: its hard peak when it has one, else its bitrate
// setting, which a quality target (CQP, CRF) only reserves.
int EncoderCapKbps(const MoQPeak &peak, obs_data_t *settings)
{
	if (peak.key)
		return (int)peak.kbps;
	return settings ? (int)obs_data_get_int(settings, "bitrate") : 0;
}

// The hard peak `encoder`'s settings configure, if any.
MoQPeak PeakOf(obs_encoder_t *encoder, obs_data_t *settings)
{
	const char *id = obs_encoder_get_id(encoder);
	return settings && id ? EncoderPeak(id, settings) : MoQPeak{};
}

// Makes every video encoder of `output` hold the cap its settings name as a hard peak, before
// OBS initializes it: the cap the catalog advertises is the one set here, whatever else the
// user's rate settings say. An encoder whose settings name no bitrate is left alone.
// An encoder already running (shared with a recording that started first) cannot switch rate
// control, so its settings stay as they are and the catalog advertises the cap it runs with.
// Returns why the output cannot start, or an empty string: one that runs uncapped (CQP, CRF,
// lossless) has no cap to advertise.
std::string CapEncoders(obs_output_t *output)
{
	for (uint32_t idx = 0; idx < MAX_OUTPUT_VIDEO_ENCODERS; idx++) {
		obs_encoder_t *encoder = obs_output_get_video_encoder2(output, idx);
		const char *id = encoder ? obs_encoder_get_id(encoder) : nullptr;
		OBSDataAutoRelease settings = id ? obs_encoder_get_settings(encoder) : nullptr;
		if (!settings)
			continue;
		const long long cap = ConfiguredCapKbps(id, settings);
		if (cap <= 0) {
			LOG_WARNING("Video encoder %s names no bitrate, so it has no cap to advertise", id);
			continue;
		}
		const bool active = obs_encoder_active(encoder);
		if (active) {
			const long long running = RunningCapKbps(id, settings);
			if (running <= 0)
				return std::string("Video encoder ") + id +
				       " is already running without a bitrate cap (rate control " +
				       MoQString(settings, "rate_control") +
				       "). Stop the recording first, or give it its own encoder.";
			for (const std::string &option : RateOptions(id, settings))
				LOG_WARNING("Video encoder %s: %s %s can override its %lld kbps cap", id,
					    EncoderOptionsKey(id), option.c_str(), running);
			LOG_INFO("Video encoder %s already running, advertising its %lld kbps cap", id, running);
			continue;
		}
		OBSDataAutoRelease patch = obs_data_create();
		const MoQCap result = EnforceCap(id, settings, patch, cap);
		for (const std::string &replaced : result.replaced)
			LOG_WARNING("Video encoder %s: replacing %s to hold its %lld kbps cap", id, replaced.c_str(),
				    cap);
		for (const std::string &option : result.overridden)
			LOG_WARNING("Video encoder %s: %s %s can override the %lld kbps cap. Use the MoQ "
				    "dock's Quality or Performance profile, which hold it without it.",
				    id, EncoderOptionsKey(id), option.c_str(), cap);
		if (result.changed)
			obs_encoder_update(encoder, patch);
		LOG_INFO("Video encoder %s capped at %lld kbps", id, cap);
	}
	return "";
}

// Whether `rate_control` lets the "bitrate" setting drive the encoder's output.
// Encoders without the setting are bitrate-driven by construction.
bool BitrateDriven(const std::string &rate_control)
{
	std::string mode = rate_control;
	for (char &c : mode)
		c = static_cast<char>(c >= 'a' && c <= 'z' ? c - 'a' + 'A' : c);
	return mode.empty() || mode == "CBR" || mode == "VBR" || mode == "ABR";
}

} // namespace

MoQOutput::MoQOutput(obs_data_t *, obs_output_t *output) : output(output), total_bytes_sent(0) {}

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

template<typename Callback> auto MoQOutput::Current(std::weak_ptr<Attempt> weak, Callback callback)
{
	return [this, weak, callback = std::move(callback)](auto... args) {
		// A failing callback pins OBS in the retired attempt. Release it after
		// unlocking, so synchronous destruction cannot free a held mutex.
		auto current = weak.lock();
		std::lock_guard<std::recursive_mutex> signal_lock(signal_mutex);
		if (!current || current != attempt)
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

	moq::ClientConfig config;
	if (const char *token = obs_service_get_connect_info(service, OBS_SERVICE_CONNECT_INFO_BEARER_TOKEN);
	    token && *token) {
		const auto scheme = DialSchemeLabel(server);
		if (scheme.empty() || scheme.find_first_not_of("abcdefghijklmnopqrstuvwxyz") != std::string::npos ||
		    MoQDial::IsCleartext(scheme))
			return reject("Bearer token requires a secure relay URL", OBS_OUTPUT_CONNECT_FAILED);
		// A query token would override the configured token on every reconnect.
		auto target = server.substr(0, server.find('#'));
		if (scheme == "unix")
			target = MoQQueryValue(target, "path").value_or("");
		if (MoQQueryValue(target, "jwt"))
			return reject("Remove the URL's jwt parameter before setting a bearer token",
				      OBS_OUTPUT_CONNECT_FAILED);
		config.tokens = {token};
	}

	// Path (broadcast name) is optional; an empty string publishes to the unnamed broadcast.
	const char *path_value = obs_service_get_connect_info(service, OBS_SERVICE_CONNECT_INFO_STREAM_KEY);
	const std::string path = path_value ? path_value : "";

	// Count drops on one timeline even though libobs counts packets across all
	// renditions. Pick the lowest configured rate, breaking ties by output slot.
	obs_encoder_t *lowest = nullptr;
	int lowest_kbps = 0;
	for (uint32_t idx = 0; idx < MAX_OUTPUT_VIDEO_ENCODERS; idx++) {
		auto encoder = obs_output_get_video_encoder2(output, idx);
		if (!encoder)
			continue;
		OBSDataAutoRelease settings = obs_encoder_get_settings(encoder);
		const int kbps = EncoderCapKbps(PeakOf(encoder, settings), settings);
		if (!lowest || (kbps > 0 && (lowest_kbps <= 0 || kbps < lowest_kbps))) {
			lowest = encoder;
			lowest_kbps = kbps;
		}
	}
	if (!lowest)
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

	// Advanced settings live on the service alongside the URL and path. With the group
	// switched off the client keeps the library defaults.
	config.publish = next_origin;
	config.implementation = MoQImplementation();
	OBSDataAutoRelease service_settings = obs_service_get_settings(service);
	std::string invalid = MoQSettings::Configure(service_settings, config);
	std::shared_ptr<moq::Client> client;
	if (invalid.empty()) {
		if (auto init = moq::Client::init(config))
			client = *init;
		else
			invalid = init.error().to_string();
	}
	if (!client)
		return reject("Invalid advanced MoQ settings: " + invalid, OBS_OUTPUT_CONNECT_FAILED);

	// The cap goes on before initialization, which reads the settings it builds the encoder from.
	const std::string uncapped = CapEncoders(output);
	if (!uncapped.empty())
		return reject(uncapped);

	if (!obs_output_initialize_encoders(output, 0))
		return reject("Failed to initialize encoders");

	auto next = std::make_shared<Attempt>();
	next->client = client;
	next->url = server;
	auto next_identity = (*next_route)->identity()->text();

	LOG_INFO("Connecting to MoQ server: %s", MoQRedactUrl(server).c_str());

	// Held from the connect through obs_output_begin_data_capture. Every
	// continuation takes the same lock before reporting anything, so this attempt's
	// failure cannot signal against an output that is only half started: it waits
	// until the output is committed, and OBS then handles the stop through its
	// normal active-output path.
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
		identity = std::move(next_identity);
	}
	{
		std::lock_guard<std::mutex> lock(media_mutex);
		primary = lowest;
		publishing = next;
		encode_error = false;
		origin = next_origin;
		route = *next_route;
		broadcast = next_broadcast;
	}

	if (!obs_output_begin_data_capture(output, 0)) {
		Reset();
		return reject("Failed to begin data capture");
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
		recv_bandwidth = session->recv_bandwidth();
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
		// `connects` only grows, so a session that reached the server stays past kPending.
		link = live ? Link::kLive : state.connects > 0 ? Link::kLost : Link::kPending;
		if (const auto *failure = PhaseFailure(state.phase)) {
			last_failure_code = FailureCode(*failure);
			last_failure_reason = failure->to_string();
		} else if (live) {
			last_failure_code = MoQError::None;
			last_failure_reason.clear();
		}
	}
	if (live) {
		std::lock_guard<std::mutex> lock(media_mutex);
		ClearUnsent();
	}
	LOG_INFO("MoQ connection state changed (connect %llu): %s", (unsigned long long)state.connects,
		 MoQRedactUrl(current->url).c_str());
	// A second wait at the terminal revision returns its close reason through Fail.
	WatchState(current);
}

void MoQOutput::Fail(const std::shared_ptr<Attempt> &current, const moq::Error &error)
{
	current->signalling = output;
	if (!current->signalling)
		return;
	{
		std::lock_guard<std::mutex> lock(media_mutex);
		++encode_generation;
		encode_error = true;
	}
	const std::string reason = error.to_string();
	bool was_connected = false;

	// Retire the attempt, which also limits the failure signal to one per Start().
	// The broadcast stays until Reset(), as OBS stops or restarts the output next.
	attempt.reset();
	{
		std::lock_guard<std::mutex> lock(mutex);
		was_connected = link != Link::kPending;
		recv_bandwidth.reset();
		session.reset();
		link = Link::kPending;
		last_failure_code = FailureCode(error);
		last_failure_reason = reason;
	}
	connect_time_ms = 0;

	LOG_ERROR("MoQ session failed: %s: %s", MoQRedactUrl(current->url).c_str(), reason.c_str());

	// Reconnection gave up, so nothing is reaching the server any more. Without
	// this OBS keeps encoding and reporting the stream as live forever.
	obs_output_set_last_error(output, reason.c_str());
	// CONNECT_FAILED is terminal for OBS. DISCONNECTED lets its own reconnect
	// logic retry, which is only worth offering once we know the server works.
	obs_output_signal_stop(output, was_connected ? OBS_OUTPUT_DISCONNECTED : OBS_OUTPUT_CONNECT_FAILED);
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
		recv_bandwidth.reset();
		session.reset();
		link = Link::kPending;
		url.clear();
		identity.clear();
		last_failure_code = MoQError::None;
		last_failure_reason.clear();
		token_refusal.Clear();
	}
	connect_time_ms = 0;

	// Following the grant rewrote the encoder's bitrate, which the next Start()
	// reads back as the configured rate. Restored after media_mutex is released:
	// an idle encoder applies the update inline.
	struct Restore {
		OBSWeakEncoder encoder;
		const char *key;
		uint64_t bitrate_bps;
		long long average_kbps;
	};
	std::vector<Restore> restore;

	std::unique_lock<std::mutex> lock(media_mutex);
	publishing.reset();
	if (!preserve_encode_error) {
		++encode_generation;
		encode_error = true;
	}
	primary = nullptr;
	ClearUnsent();
	offset_seconds.reset();
	for (auto &[encoder, track] : video_tracks) {
		if (track.producer)
			track.producer->finish();
		if (track.retuned)
			restore.push_back({track.encoder, track.rate_key, track.bitrate_bps, track.average_kbps});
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
			SetBitrate(strong, r.key, r.bitrate_bps, r.average_kbps);
	}
}

std::string MoQOutput::GetIdentity()
{
	std::lock_guard<std::mutex> lock(mutex);
	return identity;
}

bool MoQOutput::TryGetConnectionStats(ConnectionStats *out)
{
	if (!out)
		return false;

	std::shared_ptr<moq::Session> current;
	std::shared_ptr<moq::BandwidthConsumer> receive;
	std::string dial_url;
	bool current_live = false;
	{
		std::lock_guard<std::mutex> lock(mutex);
		if (!session)
			return false;
		current = session;
		receive = recv_bandwidth;
		dial_url = url;
		current_live = link == Link::kLive;
	}

	if (!current_live) {
		return false;
	}

	const moq::ConnectionStats raw = current->stats();

	ConnectionStats snapshot;
	snapshot.reconnects = GetReconnectCount();
	snapshot.rtt_valid = raw.rtt.has_value();
	snapshot.rtt_ms = raw.rtt ? std::chrono::duration<double, std::milli>(*raw.rtt).count() : 0;
	snapshot.estimated_send_rate_valid = raw.estimated_send_rate_bps.has_value();
	snapshot.estimated_send_rate_bps =
		raw.estimated_send_rate_bps ? static_cast<double>(*raw.estimated_send_rate_bps) : 0;
	const auto recv_rate = receive ? receive->rate() : std::nullopt;
	snapshot.estimated_recv_rate_valid = recv_rate.has_value();
	snapshot.estimated_recv_rate_bps = recv_rate ? static_cast<double>(*recv_rate) : 0;
	snapshot.bytes_sent_valid = raw.bytes_sent.has_value();
	snapshot.bytes_sent = raw.bytes_sent.value_or(0);
	if (raw.packets_sent && raw.packets_lost && *raw.packets_sent > 0) {
		snapshot.loss_valid = true;
		snapshot.loss_pct =
			100.0 * static_cast<double>(*raw.packets_lost) / static_cast<double>(*raw.packets_sent);
	}
	snapshot.protocol = raw.version.value_or("");
	snapshot.dial = DialSchemeLabel(dial_url);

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
	std::shared_ptr<moq::Session> current;
	{
		std::lock_guard<std::mutex> lock(mutex);
		current = session;
	}
	// The cumulative count survives a reconnect that finishes between UI reads.
	const uint64_t connects = current ? current->state().connects : 0;
	return connects > 1 ? static_cast<int>(connects - 1) : 0;
}

bool MoQOutput::IsLiveSession()
{
	std::lock_guard<std::mutex> lock(mutex);
	return link != Link::kPending && session != nullptr;
}

void MoQOutput::CopyLastFailure(int *code, std::string *reason)
{

	std::lock_guard<std::mutex> lock(mutex);
	if (code)
		*code = last_failure_code;
	if (reason)
		*reason = last_failure_reason;
}

std::string MoQOutput::TokenRefusal()
{
	std::lock_guard<std::mutex> lock(mutex);
	return token_refusal.Reason();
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
		ticket = token_refusal.Present();
	}
	auto refused = [this, ticket](const std::string &reason) {
		bool current;
		{
			std::lock_guard<std::mutex> lock(mutex);
			current = token_refusal.Refuse(ticket, reason);
		}
		if (current)
			LOG_WARNING("MoQ relay refused the new publish token: %s", reason.c_str());
	};
	if (auto set = tokens->set({token}); !set) {
		attempt->presenting.reset();
		refused(set.error().to_string());
		return true;
	}

	// Replacing `presenting` drops the wait on a token this one replaced.
	attempt->presenting = tokens->answered().then(
		worker.Executor(), Current(attempt, [refused](const std::shared_ptr<Attempt> &current, auto result) {
			if (!result) {
				refused(result.error().to_string());
				return;
			}
			LOG_INFO("MoQ relay accepted the new publish token: %s", MoQRedactUrl(current->url).c_str());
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
	worker.Executor()(Current(weak, [this, reason = std::move(reason)](const auto &current) {
		current->signalling = output;
		if (!current->signalling)
			return;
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
	const bool video = packet->type == OBS_ENCODER_VIDEO && packet->encoder == primary;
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
			if (encoder == primary)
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
		if (track.enabled && encoder == primary)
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
		if (encoder == primary)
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
		track.retune_pending = worker.Executor()(
			Current(publishing, [this, encoder, weak = track.encoder, key = track.rate_key,
					     average = track.average_kbps](const auto &) {
				uint64_t bps;
				{
					std::lock_guard<std::mutex> lock(media_mutex);
					auto &track = video_tracks.at(encoder);
					track.retune_pending = false;
					track.retuned = true;
					bps = track.applied_bps;
				}
				if (OBSEncoder strong = OBSGetStrongRef(weak))
					SetBitrate(strong, key, bps, average);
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
		if (encoder == primary)
			return InitFailed(reason);
		LOG_ERROR("Skipping upper video rendition: %s", reason.c_str());
		video_tracks[encoder] = Track{};
	};

	OBSDataAutoRelease settings = obs_encoder_get_settings(encoder);
	const auto video_width = obs_encoder_get_width(encoder);
	const auto video_height = obs_encoder_get_height(encoder);
	const MoQPeak peak = PeakOf(encoder, settings);
	const int video_bitrate_kbps = EncoderCapKbps(peak, settings);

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

	// Seed catalog fields a downstream moq-transcode needs before measured rates
	// arrive: coded size (also from SPS once parsed) and the encoder's hard peak, which
	// CBR and capped VBR both configure, so same-height ladder rungs can undercut the
	// mezzanine. The catalog prices a rendition at that peak, never its measured rate.
	moq::VideoHint hint{};
	if (video_width > 0 && video_height > 0)
		hint.coded = moq::Dimensions{video_width, video_height};
	const std::string rate_control = settings ? MoQString(settings, "rate_control") : "";
	if (peak.key)
		hint.bitrate = (uint64_t)video_bitrate_kbps * 1000ULL;
	hint.optimize_for_latency = true;
	config.hint = hint;

	// Every video encoder on the output encodes the same program, so the encoder with
	// the next lower bitrate is this rendition's fallback. That track is published
	// first, so this one can sit one priority below it and the allocator funds it first.
	obs_encoder_t *lower = nullptr;
	int lower_kbps = 0;
	for (uint32_t idx = 0; idx < MAX_OUTPUT_VIDEO_ENCODERS; idx++) {
		obs_encoder_t *other = obs_output_get_video_encoder2(output, idx);
		if (!other || other == encoder)
			continue;
		// An encoder already publishing may have been retuned, so read the bitrate it
		// was configured with.
		int kbps = 0;
		if (auto known = video_tracks.find(other); known != video_tracks.end()) {
			kbps = (int)(known->second.bitrate_bps / 1000);
		} else {
			OBSDataAutoRelease other_settings = obs_encoder_get_settings(other);
			kbps = EncoderCapKbps(PeakOf(other, other_settings), other_settings);
		}
		if (kbps > lower_kbps && kbps < video_bitrate_kbps) {
			lower = other;
			lower_kbps = kbps;
		}
	}
	std::optional<uint64_t> lower_bps;
	if (lower) {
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
			lower_bps = (uint64_t)lower_kbps * 1000ULL;
		}
	}

	auto track = moq::MediaTrackProducer::video(broadcast, moq::MediaTarget::kNamed{}, config);
	if (!track) {
		return failed("Failed to initialize video track: " + track.error().to_string());
	}

	Track entry;
	entry.producer = *track;
	if (video_bitrate_kbps > 0) {
		entry.bitrate_bps = (uint64_t)video_bitrate_kbps * 1000ULL;
		// Following needs an encoder that retunes live and either holds a peak or has a
		// rate control the bitrate drives; a quality target (CQP, CRF) only reserves.
		const bool dynamic = obs_encoder_get_caps(encoder) & OBS_ENCODER_CAP_DYN_BITRATE;
		if (dynamic && (peak.key || BitrateDriven(rate_control))) {
			entry.rate_key = peak.key ? peak.key : "bitrate";
			entry.average_kbps = peak.average_kbps;
			entry.rate = moq::RateControl::init(moq::RatePolicy{entry.bitrate_bps, lower_bps});
			entry.applied_bps = entry.bitrate_bps;
			entry.encoder = OBSGetWeakRef(encoder);
		} else {
			LOG_INFO("Video bitrate stays at %d kbps: the encoder cannot follow the bandwidth grant (%s)",
				 video_bitrate_kbps, rate_control.empty() ? "no rate control" : rate_control.c_str());
		}
	}
	video_tracks[encoder] = std::move(entry);

	if (lower_bps)
		LOG_INFO("Video track initialized (%ux%u, %d kbps, above a %d kbps rendition)", video_width,
			 video_height, video_bitrate_kbps, lower_kbps);
	else
		LOG_INFO("Video track initialized (%ux%u, %d kbps)", video_width, video_height, video_bitrate_kbps);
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
