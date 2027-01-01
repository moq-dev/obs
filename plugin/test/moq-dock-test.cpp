// SPDX-License-Identifier: GPL-2.0-or-later
// Run the dock offscreen with real Qt events, libobs settings and MoQService.
// Model the frontend's retained output and the order of its startup callbacks.
#include "moq-dock.h"
#include "moq-output.h"
#include "moq-service.h"
#include "moq-dock-window.h"
#include <util/config-file.h>

#include <QApplication>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QTemporaryDir>
#include <QTimer>

#include <cassert>
#include <cstdio>

struct obs_output {
	const char *id = "rtmp_output";
	bool active = false;
	obs_service_t *service = nullptr;
} stream, recording, replay, camera;

struct obs_weak_service {
	obs_service_t *service;
};

struct obs_service {
	obs_weak_service_t *weak = nullptr;
	int refs = 1;
	OBSData settings;
	std::unique_ptr<MoQService> moq;
	bool attached = false;
};

static OBSService current;
static obs_frontend_event_cb callback;
static void *context;
static std::string filename, presented;
static bool rewrite, stopOnRefusal, cancelSetup, asyncSetup, startEvent, frontendActive, reconnecting;
static config_t *profile;
static const char *lastError;
static std::string sessionError;
static DockWindow *window;
static std::string savedType, savedKey;
static MoQOutput::ConnectionStats connectionStats;
void *obs_frontend_get_main_window()
{
	return window;
}
static int starts, stops, saves;
static MoQTokenPresentation::Status answer;

static void Event(obs_frontend_event event)
{
	callback(event, context);
}

obs_module_t *obs_current_module()
{
	return nullptr;
}
char *obs_module_get_config_path(obs_module_t *, const char *)
{
	return bstrdup(filename.c_str());
}
config_t *obs_frontend_get_profile_config()
{
	return profile;
}
bool obs_frontend_add_dock_by_id(const char *, const char *, void *)
{
	return true;
}
void obs_frontend_add_event_callback(obs_frontend_event_cb cb, void *data)
{
	callback = cb;
	context = data;
}
void obs_frontend_remove_event_callback(obs_frontend_event_cb, void *)
{
	callback = nullptr;
}
obs_output_t *obs_frontend_get_streaming_output()
{
	return &stream;
}
obs_output_t *obs_frontend_get_recording_output()
{
	return &recording;
}
obs_output_t *obs_frontend_get_replay_buffer_output()
{
	return &replay;
}
obs_output_t *obs_frontend_get_virtualcam_output()
{
	return &camera;
}
bool obs_frontend_streaming_active()
{
	return frontendActive;
}
bool obs_output_active(const obs_output_t *output)
{
	return output->active;
}
void obs_output_release(obs_output_t *) {}
const char *obs_output_get_id(const obs_output_t *output)
{
	return output->id;
}
obs_service_t *obs_output_get_service(const obs_output_t *output)
{
	return output->service;
}
const char *obs_output_get_last_error(obs_output_t *)
{
	return lastError;
}
int obs_output_get_connect_time_ms(obs_output_t *)
{
	return 0;
}

obs_service_t *obs_service_create(const char *id, const char *, obs_data_t *settings, obs_data_t *)
{
	auto *service = new obs_service;
	service->settings = settings;
	if (strcmp(id, "moq_service") == 0)
		service->moq = std::make_unique<MoQService>(settings, service);
	return service;
}

obs_service_t *obs_service_get_ref(obs_service_t *service)
{
	if (service)
		service->refs++;
	return service;
}

obs_weak_service_t *obs_service_get_weak_service(obs_service_t *service)
{
	assert(!service->weak);
	return service->weak = new obs_weak_service{service};
}
void obs_weak_service_release(obs_weak_service_t *weak)
{
	if (weak && weak->service)
		weak->service->weak = nullptr;
	delete weak;
}
bool obs_weak_service_references_service(obs_weak_service_t *weak, obs_service_t *service)
{
	return service && weak->service == service;
}

void obs_service_release(obs_service_t *service)
{
	if (!service || --service->refs)
		return;
	// libobs clears this unconditionally, even if a new service was attached.
	if (service->attached)
		stream.service = nullptr;
	if (service->weak)
		service->weak->service = nullptr;
	delete service;
}

const char *obs_service_get_name(const obs_service_t *)
{
	return "test";
}
const char *obs_service_get_type(const obs_service_t *service)
{
	return service->moq ? "moq_service" : "rtmp_common";
}
obs_data_t *obs_service_get_settings(const obs_service_t *service)
{
	obs_data_addref(service->settings);
	return service->settings;
}

void obs_service_update(obs_service_t *service, obs_data_t *settings)
{
	obs_data_apply(service->settings, settings);
	service->moq->Update(service->settings);
}

obs_service_t *obs_frontend_get_streaming_service()
{
	return current;
}
void obs_frontend_set_streaming_service(obs_service_t *service)
{
	current = service;
}
void obs_frontend_save_streaming_service()
{
	++saves;
	savedType = obs_service_get_type(current);
	savedKey = obs_data_get_string(current.Get()->settings, "key");
}
void obs_frontend_streaming_stop()
{
	++stops;
}

void obs_frontend_streaming_start()
{
	++starts;
	if (cancelSetup)
		return; // The account's broadcast dialog closed before preparation.
	if (asyncSetup) {
		window->StreamingPreparing();
		return; // Advanced output setup continues after this API call returns.
	}
	auto *service = current.Get();
	if (rewrite) {
		const auto intended = service->moq->path;
		// OAuthStreamKey::OnStreamConfig mutates the shared settings in place.
		obs_data_set_string(service->settings, "key", "account-secret");
		obs_service_update(service, service->settings);
		assert(service->moq->path == intended);
		assert(obs_data_get_string(service->settings, "key") == intended);
		assert(!service->moq->CanTryToConnect());
	}
	// Advanced mode attaches the service after STARTING.
	stream.id = "moq_output";
	Event(OBS_FRONTEND_EVENT_STREAMING_STARTING);
	stream.service = service;
	service->attached = true;
	stream.active = service->moq->CanTryToConnect();
	if (rewrite && stopOnRefusal)
		window->StreamingStopped(false);
	if (startEvent)
		Event(OBS_FRONTEND_EVENT_STREAMING_STARTED);
}

MoQOutput::MoQOutput(obs_data_t *, obs_output_t *out) : output(out) {}
MoQOutput::~MoQOutput() = default;
void MoQOutput::CopyLastFailure(std::string *reason)
{
	*reason = sessionError;
}
bool MoQOutput::IsLiveSession()
{
	return true;
}
bool MoQOutput::TryGetConnectionStats(ConnectionStats *out)
{
	*out = connectionStats;
	return true;
}
bool MoQOutput::TryGetVideoRate(VideoRate *)
{
	return false;
}
bool MoQOutput::PresentToken(const std::string &token)
{
	if (reconnecting)
		return false;
	presented = token;
	answer = {MoQTokenPresentation::State::Pending, {}};
	return true;
}
MoQTokenPresentation::Status MoQOutput::PollToken()
{
	return answer;
}

void *obs_obj_get_data(void *obj)
{
	if (obj == &stream) {
		assert(strcmp(stream.id, "moq_output") == 0);
		static MoQOutput output(nullptr, &stream);
		return &output;
	}
	auto *service = static_cast<obs_service_t *>(obj);
	return service->moq ? static_cast<void *>(service->moq.get()) : obj;
}

int main(int argc, char **argv)
{
	QApplication app(argc, argv);
	QTemporaryDir dir;
	assert(dir.isValid());
	assert(config_open_string(&profile, "[Stream1]\nEnableMultitrackVideo=true\n") == CONFIG_SUCCESS);
	// Use the frontend profile and real libobs settings, as OBS does before capture.
	{
		OBSDataAutoRelease video = obs_data_create();
		config_set_string(profile, "SimpleOutput", "StreamEncoder", "nvenc_hevc");
		obs_data_set_bool(video, "lookahead", true);
		obs_data_set_int(video, "bf", 3);
		obs_data_set_int(video, "keyint_sec", 5);
		MoQService::ApplyEncoderSettings(video, nullptr);
		assert(obs_data_get_bool(video, "repeat_headers"));
		assert(obs_data_get_int(video, "keyint_sec") == 2);
		assert(strcmp(obs_data_get_string(video, "tune"), "ull") == 0);
		assert(!obs_data_get_bool(video, "lookahead") && obs_data_get_int(video, "bf") == 0);

		config_set_string(profile, "Output", "Mode", "Advanced");
		config_set_string(profile, "AdvOut", "Encoder", "obs_x264");
		obs_data_set_int(video, "keyint_sec", 1);
		obs_data_set_int(video, "bf", 2);
		obs_data_set_string(video, "x264opts", "keyint=90 crf=18");
		obs_data_set_string(video, "rate_control", "CRF");
		MoQService::ApplyEncoderSettings(video, nullptr);
		assert(obs_data_get_int(video, "keyint_sec") == 1);
		assert(obs_data_get_int(video, "bf") == 0);
		assert(strcmp(obs_data_get_string(video, "tune"), "zerolatency") == 0);
		assert(strcmp(obs_data_get_string(video, "x264opts"), "keyint=90 crf=18") == 0);
		assert(strcmp(obs_data_get_string(video, "rate_control"), "CRF") == 0);
		config_remove_value(profile, "Output", "Mode");
		config_remove_value(profile, "AdvOut", "Encoder");
		config_remove_value(profile, "SimpleOutput", "StreamEncoder");
	}
	filename = dir.filePath("dock.json").toStdString();
	obs_properties_t *props = MoQService::Properties();
	assert(obs_property_get_type(obs_properties_get(props, "insecure_tls_origin")) == OBS_PROPERTY_TEXT);
	assert(obs_property_get_type(obs_properties_get(props, "keylog")) == OBS_PROPERTY_BOOL);
	// Automatic, then every version the library offers.
	obs_property_t *versions = obs_properties_get(props, "protocol_version");
	assert(obs_property_list_item_count(versions) == moq::versions().size() + 1);
	assert(std::string(obs_property_list_item_string(versions, 0)).empty());
	assert(obs_property_list_item_string(versions, 1) == moq::versions().front());
	obs_properties_destroy(props);

	OBSDataAutoRelease initial = obs_data_create();
	obs_data_set_string(initial, "server", "rtmp://other");
	current = OBSServiceAutoRelease(obs_service_create("rtmp_common", "test", initial, nullptr));
	DockWindow main;
	window = &main;
	MoQDock dock;
	Event(OBS_FRONTEND_EVENT_FINISHED_LOADING);
	auto *button = dock.findChild<QPushButton *>();
	const auto fields = dock.findChildren<QLineEdit *>();
	assert(fields.size() == 3 && button);
	auto *url = fields[0], *token = fields[1], *path = fields[2];
	auto edit = [](QLineEdit *field, const QString &value) {
		field->setText(value);
		field->textEdited(value);
		field->editingFinished();
	};
	auto shows = [&](const QString &text) {
		for (auto *label : dock.findChildren<QLabel *>())
			if (label->text().contains(text))
				return true;
		return false;
	};
	auto stopped = [&] {
		stream.active = frontendActive = false;
		Event(OBS_FRONTEND_EVENT_STREAMING_STOPPED);
		assert(button->isEnabled() && button->text() == "Go Live");
	};
	edit(url, "https://a/live?jwt=first");
	assert(url->text() == "https://a/live" && token->text() == "first");
	edit(url, "https://b/live?jwt=");
	assert(url->text() == "https://b/live" && token->text().isEmpty());
	config_set_bool(profile, "Stream1", "EnableMultitrackVideo", false);
	edit(token, "secret");
	for (auto [relay, reason] :
	     {std::pair{"", "A valid relay URL is required"}, std::pair{"relay", "A valid relay URL is required"},
	      std::pair{"https://bad host", "A valid relay URL is required"},
	      std::pair{"rtmp://a/live", "Unsupported relay URL scheme"},
	      std::pair{"TCP://a/live", "Bearer token requires a secure relay URL"}}) {
		edit(url, relay);
		button->click();
		assert(shows(reason) && !current.Get()->moq && starts == 0);
	}
	config_set_bool(profile, "Stream1", "EnableMultitrackVideo", true);
	edit(url, "https://a/live?jwt=first");
	button->click();
	assert(shows("Disable Enhanced Broadcasting") && !current.Get()->moq && starts == 0 && saves == 0);
	config_set_bool(profile, "Stream1", "EnableMultitrackVideo", false);
	config_set_string(profile, "Auth", "Type", "connected");
	QTimer::singleShot(0, [] {
		auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
		assert(box && box->windowTitle() == "Disconnect streaming account");
		box->accept();
	});
	button->click();
	assert(starts == 0 && saves == 0 && !current.Get()->moq);
	config_remove_value(profile, "Auth", "Type");

	// A retained idle foreign output is safe to replace. Active outputs are not.
	for (auto *other : {&recording, &replay, &camera}) {
		other->active = true;
		button->click();
		assert(starts == 0 && shows("Stop recording"));
		other->active = false;
	}
	Event(OBS_FRONTEND_EVENT_STREAMING_STARTING);
	auto *timer = dock.findChild<QTimer *>();
	assert(timer && timer->isActive());
	QMetaObject::invokeMethod(timer, "timeout");
	assert(!button->isEnabled());
	// DisplayStreamStartError emits the Qt signal alone.
	main.StreamingStopped(false);
	assert(button->isEnabled());
	// STOPPED can precede libobs clearing the active flag.
	stream.active = true;
	Event(OBS_FRONTEND_EVENT_STREAMING_STOPPED);
	assert(!button->isEnabled() && timer->isActive());
	stream.active = false;
	QMetaObject::invokeMethod(timer, "timeout");
	assert(button->isEnabled() && !timer->isActive());
	stream.active = true;
	button->click();
	assert(!button->isEnabled() && starts == 0);
	stopped();
	QTimer::singleShot(0, [] {
		stream.active = true;
		auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
		assert(box);
		box->button(QMessageBox::Yes)->click();
	});
	button->click();
	assert(!button->isEnabled() && starts == 0 && saves == 0);
	stopped();

	// The same profile service and an idle output can survive a complete
	// lifecycle inside the confirmation's nested event loop.
	for (auto interruption : {OBS_FRONTEND_EVENT_PROFILE_CHANGING, OBS_FRONTEND_EVENT_STREAMING_STARTING}) {
		QTimer::singleShot(0, [&, interruption] {
			auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
			assert(box && !button->isEnabled());
			Event(interruption);
			if (interruption == OBS_FRONTEND_EVENT_PROFILE_CHANGING)
				Event(OBS_FRONTEND_EVENT_PROFILE_CHANGED);
			else
				main.StreamingStopped(false);
			box->button(QMessageBox::Yes)->click();
		});
		button->click();
		assert(button->isEnabled() && starts == 0 && saves == 0 && !current.Get()->moq);
	}
	QTimer::singleShot(0, [] {
		auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
		assert(box);
		box->button(QMessageBox::No)->click();
	});
	button->click();
	assert(button->isEnabled() && starts == 0 && saves == 0);
	obs_data_set_string(initial, "server", "");
	cancelSetup = true;
	button->click();
	assert(!current.Get()->moq && savedType == "rtmp_common" && current.Get()->settings.Get() == initial.Get());
	assert(shows("OBS did not activate") && button->isEnabled() && !timer->isActive());
	cancelSetup = false;
	asyncSetup = true;
	button->click();
	assert(current.Get()->moq && !button->isEnabled());
	main.StreamingStopped(false);
	assert(!current.Get()->moq && savedType == "rtmp_common" && button->isEnabled());
	asyncSetup = false;
	rewrite = true;
	for (auto name : {"", "public-name"}) {
		stopOnRefusal = *name != 0;
		edit(path, name);
		button->click();
		assert(!stream.active && shows("Disconnect the streaming account") && !shows("account-secret"));
		assert(!current.Get()->moq && savedType == "rtmp_common" && savedKey.empty());
		assert(current.Get()->settings.Get() == initial.Get());
	}
	rewrite = false;
	startEvent = true;
	button->click();
	assert(stream.active && current.Get()->moq && savedType == "moq_service");
	startEvent = false;
	Event(OBS_FRONTEND_EVENT_STREAMING_STARTING);
	// A delayed output and an inactive pending dial both wait for STARTED.
	QMetaObject::invokeMethod(timer, "timeout");
	assert(!button->isEnabled() && !token->isEnabled() && shows("Connecting"));
	stream.active = false;
	sessionError = "Lost connection before capture";
	QMetaObject::invokeMethod(timer, "timeout");
	assert(!button->isEnabled() && shows("Connecting") && timer->isActive());
	assert(shows("Connecting… · Lost connection before capture"));
	bool failureStats = false;
	for (auto *label : dock.findChildren<QLabel *>())
		if (label->text() == "Lost connection before capture")
			failureStats = true;
	assert(failureStats);
	sessionError.clear();
	QMetaObject::invokeMethod(timer, "timeout");
	assert(shows("Connecting") && !shows("Lost connection") && !button->isEnabled());
	button->click();
	assert(stops == 0);
	main.StreamingStopped(false);
	assert(button->isEnabled() && !timer->isActive() && shows("OBS did not activate"));

	// An external service change need not rebuild OBS's multitrack handler.
	config_set_bool(profile, "Stream1", "EnableMultitrackVideo", true);
	const int previousStarts = starts;
	button->click();
	assert(starts == previousStarts && shows("Disable Enhanced Broadcasting"));
	config_set_bool(profile, "Stream1", "EnableMultitrackVideo", false);

	button->click();
	stream.active = false;
	lastError = "Relay unavailable";
	QMetaObject::invokeMethod(timer, "timeout");
	assert(!button->isEnabled() && timer->isActive() && shows("Connecting"));
	lastError = nullptr;
	main.StreamingStopped(false);
	assert(button->isEnabled() && !timer->isActive() && shows("OBS did not activate"));
	recording.active = true;
	button->click();
	assert(stream.active && stream.service == current.Get() && button->text() == "Stop");
	assert(obs_data_has_default_value(current.Get()->settings, "insecure_tls_origin"));
	assert(std::string(obs_data_get_string(current.Get()->settings, "insecure_tls_origin")).empty());
	recording.active = false;
	frontendActive = true;
	Event(OBS_FRONTEND_EVENT_STREAMING_STARTED);
	assert(button->isEnabled() && token->isEnabled());
	// A foreign output replaces a started MoQ stream before Stop.
	stream.id = "rtmp_output";
	button->click();
	assert(stops == 0);
	stream.id = "moq_output";
	button->click();
	assert(stops == 1);
	stopped();

	const int before = saves;
	edit(url, "https://b/live");
	edit(token, "second");
	assert(saves == before && current.Get()->moq->token == "first" && presented.empty());
	OBSDataAutoRelease data = obs_data_create();
	obs_data_set_string(data, "server", "https://user:pass@a/live?jwt=old&keep=%2f#frag");
	obs_data_set_string(data, "key", "external");
	obs_data_set_string(data, "bearer_token", "");
	obs_service_update(current, data);
	assert(current.Get()->moq->server == "https://user:pass@a/live?keep=%2f#frag");
	assert(current.Get()->moq->token == "old" && current.Get()->moq->path == "external");
	// Simple mode attaches before STARTING.
	Event(OBS_FRONTEND_EVENT_STREAMING_STARTING);
	stream.active = frontendActive = true;
	Event(OBS_FRONTEND_EVENT_STREAMING_STARTED);
	assert(url->text() == "https://a/live" && path->text() == "external" && token->text().isEmpty());
	assert(!shows("pass@") && !shows("keep="));

	// Each transport metric is optional. An available zero is still a measurement.
	QLabel *stats = nullptr;
	for (auto *label : dock.findChildren<QLabel *>())
		if (label->textInteractionFlags().testFlag(Qt::TextSelectableByMouse))
			stats = label;
	assert(stats && stats->textFormat() == Qt::PlainText);
	assert(stats->textInteractionFlags().testFlag(Qt::TextSelectableByMouse));
	const QString destination = "Relay https://a/live\nBroadcast external";
	assert(stats->text() == destination);
	connectionStats.tls_insecure = true;
	QMetaObject::invokeMethod(timer, "timeout");
	assert(stats->text() == destination + "\nTLS verification disabled");
	bool warningStyle = false;
	for (auto *label : dock.findChildren<QLabel *>())
		if (label->text().contains("Connected") && label->styleSheet().contains("#d08b1d"))
			warningStyle = true;
	assert(warningStyle);
	connectionStats.tls_insecure = false;
	QMetaObject::invokeMethod(timer, "timeout");
	assert(stats->text() == destination);
	connectionStats.rtt_valid = true;
	connectionStats.rtt_ms = 12.3;
	connectionStats.loss_valid = true;
	connectionStats.loss_pct = 1.25;
	connectionStats.estimated_send_rate_valid = true;
	connectionStats.estimated_send_rate_bps = 5'000'500;
	connectionStats.bytes_sent_valid = true;
	connectionStats.bytes_sent = 5'000'000'001;
	QMetaObject::invokeMethod(timer, "timeout");
	assert(stats->text() ==
	       destination + "\nRTT 12.3 ms\nLoss 1.25%\nEstimated send rate 5000.5 kbps\nBytes sent 5000000001");
	connectionStats.rtt_valid = false;
	connectionStats.estimated_send_rate_valid = false;
	connectionStats.loss_pct = 0;
	connectionStats.bytes_sent = 0;
	QMetaObject::invokeMethod(timer, "timeout");
	assert(stats->text() == destination + "\nLoss 0.00%\nBytes sent 0");
	connectionStats = {};
	QMetaObject::invokeMethod(timer, "timeout");
	assert(stats->text() == destination);

	edit(token, "renewed");
	assert(saves == before + 1 && presented == "renewed" && current.Get()->moq->token == presented);
	assert(std::string(obs_data_get_string(current.Get()->settings, "server")) == current.Get()->moq->server);
	answer = {MoQTokenPresentation::State::Refused, "expired"};
	QMetaObject::invokeMethod(&dock, "UpdateStatus");
	assert(shows("new token not in use") && shows("expired"));
	stream.service = nullptr;
	edit(token, "unrelated");
	assert(saves == before + 1 && presented == "renewed");
	stream.service = current;
	reconnecting = true;
	edit(token, "next-attempt");
	assert(shows("Token saved for the next connect"));
	assert(current.Get()->moq->token == "next-attempt");
	reconnecting = false;
	answer = {};
	QMetaObject::invokeMethod(&dock, "UpdateStatus");
	assert(shows("Connected") && !shows("not in use") && !shows("saved for the next connect"));
	assert(presented == "next-attempt" && shows("pending relay acceptance"));
	answer = {MoQTokenPresentation::State::Accepted, {}};
	QMetaObject::invokeMethod(timer, "timeout");
	assert(shows("new token accepted"));
	// Never present a stale edit after the service has replaced the token.
	reconnecting = true;
	edit(token, "superseded");
	obs_data_set_string(current.Get()->settings, "bearer_token", "newer");
	obs_service_update(current, current.Get()->settings);
	reconnecting = false;
	QMetaObject::invokeMethod(timer, "timeout");
	assert(presented == "next-attempt" && current.Get()->moq->token == "newer");
	stopped();
	assert(url->text() == "https://b/live" && token->text() == "second");
	OBSDataAutoRelease draft = obs_data_create_from_json_file(filename.c_str());
	assert(std::string(obs_data_get_string(draft, "url")) == "https://b/live");
	assert(std::string(obs_data_get_string(draft, "token")) == "second");
	// Hidden connection settings follow a path-only change but are cleared when
	// the relay origin changes.
	obs_data_set_string(current.Get()->settings, "server", "https://b/old");
	obs_service_update(current, current.Get()->settings);
	auto startAndStop = [&](const char *relay, const char *origin, bool keylog, const char *version) {
		obs_data_set_string(current.Get()->settings, "insecure_tls_origin", origin);
		obs_data_set_bool(current.Get()->settings, "keylog", keylog);
		obs_data_set_string(current.Get()->settings, "protocol_version", version);
		obs_service_update(current, current.Get()->settings);
		edit(url, relay);
		startEvent = true;
		button->click();
		startEvent = false;
		assert(stream.active && current.Get()->moq);
		stream.active = frontendActive = false;
		Event(OBS_FRONTEND_EVENT_STREAMING_STOPPED);
		assert(button->isEnabled());
	};
	startAndStop("https://b/path", "https://b", true, "moq-test-version");
	assert(std::string(obs_data_get_string(current.Get()->settings, "insecure_tls_origin")) == "https://b");
	assert(obs_data_get_bool(current.Get()->settings, "keylog"));
	assert(std::string(obs_data_get_string(current.Get()->settings, "protocol_version")) == "moq-test-version");
	startAndStop("https://c/path", "https://b", true, "moq-test-version");
	assert(std::string(obs_data_get_string(current.Get()->settings, "insecure_tls_origin")).empty());
	assert(!obs_data_get_bool(current.Get()->settings, "keylog"));
	assert(std::string(obs_data_get_string(current.Get()->settings, "protocol_version")).empty());
	// The client dials this as user:pass@a, while QUrl reads the credentials as a path.
	obs_data_set_string(data, "server", "https:///user:pass@a/live");
	obs_data_set_string(data, "key", "");
	obs_data_set_string(data, "bearer_token", "");
	obs_service_update(current, data);
	Event(OBS_FRONTEND_EVENT_STREAMING_STARTING);
	stream.active = frontendActive = true;
	Event(OBS_FRONTEND_EVENT_STREAMING_STARTED);
	assert(shows("redacted relay URL") && !shows("pass") && !url->text().contains("pass"));
	stopped();
	// Replacing the service releases rollback ownership, but OBS can
	// still be preparing or dialing with an inactive output.
	const int priorSaves = saves;
	for (bool preparing : {true, false}) {
		asyncSetup = preparing;
		button->click();
		assert(!button->isEnabled() && current.Get()->moq);
		stream.active = false;
		current = OBSServiceAutoRelease(obs_service_create("rtmp_common", "test", initial, nullptr));
		auto *replacement = current.Get();
		QMetaObject::invokeMethod(&dock, "UpdateStatus");
		assert(!button->isEnabled() && timer->isActive() == !preparing);
		main.StreamingStopped(true);
		assert(!button->isEnabled());
		main.StreamingStopped(false);
		assert(button->isEnabled() && current.Get() == replacement && saves == priorSaves);
	}

	obs_data_set_string(initial, "server", "rtmp://other");
	auto *foreign = current.Get();
	const int priorStarts = starts;
	QTimer::singleShot(0, [] {
		auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
		assert(box);
		Event(OBS_FRONTEND_EVENT_EXIT);
		box->button(QMessageBox::Yes)->click();
	});
	button->click();
	assert(!callback && !timer->isActive() && starts == priorStarts && saves == priorSaves &&
	       current.Get() == foreign);
	config_close(profile);
	current = nullptr;
	std::puts("dock lifecycle, service ownership and token isolation: ok");
}
