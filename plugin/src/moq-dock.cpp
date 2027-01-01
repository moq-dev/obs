// SPDX-License-Identifier: GPL-2.0-or-later
#include "moq-dock.h"

#include "logger.h"
#include "moq-guard.h"
#include "moq-output.h"
#include "moq-service.h"
#include "moq-url.h"

#include <obs-frontend-api.h>
#include <obs-module.h>
#include <util/config-file.h>

#include <QDir>
#include <QFileInfo>
#include <QFormLayout>
#include <QFont>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPointer>
#include <QPushButton>
#include <QStringList>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>

#include <cstring>
#include <string>
#include <utility>

using moq_dock::Action;
using moq_dock::Event;
using moq_dock::Phase;

namespace {

OBSService CurrentService()
{
	return OBSService(obs_frontend_get_streaming_service());
}

bool OutputActive(obs_output_t *output)
{
	return output && obs_output_active(output);
}

bool IsMoQService(obs_service_t *service)
{
	const char *type = service ? obs_service_get_type(service) : nullptr;
	return type && strcmp(type, "moq_service") == 0;
}

// OBS retains stopped outputs. During Stream Delay the output is already active
// even though the frontend still reports streaming inactive.
struct Stream {
	OBSOutputAutoRelease output{obs_frontend_get_streaming_output()};
	OBSService service = CurrentService();

	bool Active() const { return OutputActive(output) || obs_frontend_streaming_active(); }

	MoQOutput *MoQ() const
	{
		const char *id = output ? obs_output_get_id(output) : nullptr;
		if (!id || strcmp(id, "moq_output") != 0 || !IsMoQService(service) ||
		    obs_output_get_service(output) != service.Get())
			return nullptr;
		return static_cast<MoQOutput *>(obs_obj_get_data(output));
	}
};

bool ConcurrentOutputActive()
{
	OBSOutputAutoRelease recording(obs_frontend_get_recording_output());
	OBSOutputAutoRelease replay(obs_frontend_get_replay_buffer_output());
	OBSOutputAutoRelease virtualcam(obs_frontend_get_virtualcam_output());
	return OutputActive(recording) || OutputActive(replay) || OutputActive(virtualcam);
}

QString SettingsPath()
{
	char *path = obs_module_config_path("dock.json");
	std::string result = path ? path : "";
	bfree(path);
	return QString::fromStdString(result);
}

// Never show credentials, query parameters, or fragments from a configured service.
QString RedactRelay(const QString &value)
{
	return QString::fromStdString(MoQRedactUrlKeepPath(value.trimmed().toStdString()));
}

QString RedactBroadcast(const QString &value)
{
	return QString::fromStdString(MoQRedactBroadcast(value.toStdString()));
}

} // namespace

MoQDock::MoQDock(QWidget *parent) : QWidget(parent)
{
	urlEdit = new QLineEdit(this);
	urlEdit->setPlaceholderText("https://cdn.moq.dev/anon/your-stream");
	urlEdit->setToolTip("Relay URL. A ?jwt= query is moved to Publish token.");

	tokenEdit = new QLineEdit(this);
	tokenEdit->setPlaceholderText("(optional) publish JWT");
	tokenEdit->setEchoMode(QLineEdit::Password);
	tokenEdit->setToolTip("Publish token. It can be renewed while a MoQ stream is live.");

	pathEdit = new QLineEdit(this);
	pathEdit->setPlaceholderText("(optional) broadcast name");
	pathEdit->setToolTip("Broadcast name on the relay. Leave empty to use the relay URL path.");

	auto *form = new QFormLayout();
	form->setRowWrapPolicy(QFormLayout::WrapAllRows);
	form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
	form->addRow("Relay URL", urlEdit);
	form->addRow("Publish token", tokenEdit);
	form->addRow("Broadcast name (optional)", pathEdit);

	button = new QPushButton("Go Live", this);
	button->setCursor(Qt::PointingHandCursor);
	button->setToolTip("Start or stop publishing with OBS's native streaming controls.");
	connect(button, &QPushButton::clicked, this, &MoQDock::ToggleStream);

	status = new QLabel(this);
	status->setWordWrap(true);
	status->setTextFormat(Qt::PlainText);
	QFont statusFont = status->font();
	statusFont.setBold(true);
	status->setFont(statusFont);

	statsBox = new QLabel(this);
	statsBox->setWordWrap(true);
	statsBox->setTextFormat(Qt::PlainText);
	statsBox->setTextInteractionFlags(Qt::TextSelectableByMouse);
	statsBox->setAlignment(Qt::AlignTop | Qt::AlignLeft);
	statsBox->setMinimumHeight(48);
	statsBox->setStyleSheet("QLabel { color: #d0d0d0; background: #1c1c1c; border: 1px solid #464646; "
				"border-radius: 4px; padding: 6px; }");

	auto *layout = new QVBoxLayout(this);
	layout->setContentsMargins(8, 8, 8, 8);
	layout->setSpacing(10);
	layout->addLayout(form);
	layout->addWidget(button);
	layout->addWidget(status);
	layout->addWidget(statsBox);
	layout->addStretch();

	pollTimer = new QTimer(this);
	pollTimer->setInterval(1000);
	connect(pollTimer, &QTimer::timeout, this, &MoQDock::UpdateStatus);

	connect(urlEdit, &QLineEdit::editingFinished, this, &MoQDock::OnRelayUrlEdited);
	connect(tokenEdit, &QLineEdit::textEdited, this, [this] { tokenEdit->setModified(true); });
	connect(tokenEdit, &QLineEdit::editingFinished, this, &MoQDock::OnTokenEdited);
	connect(pathEdit, &QLineEdit::editingFinished, this, [this] { Dispatch({Event::DraftEdited}); });

	LoadSettings();
	obs_frontend_add_event_callback(OnFrontendEvent, this);
	SetRunningUi();
	status->setText("● Disconnected");
	status->setStyleSheet("color: #888888;");
	statsBox->setText("Waiting for the first connect.");
}

MoQDock::~MoQDock()
{
	if (state.phase == Phase::Live)
		StopStream();
	Dispatch({Event::Exit});
}

void MoQDock::ToggleStream()
{
	if (state.Running())
		StopStream();
	else
		Dispatch({Event::StartRequested});
}

void MoQDock::StopStream()
{
	Stream stream;
	Dispatch({Event::StopRequested, OutputActive(stream.output), stream.MoQ() != nullptr});
}

void MoQDock::OnRelayUrlEdited()
{
	if (!state.Running() && PeelJwtFromRelayUrl())
		Dispatch({Event::DraftEdited});
}

void MoQDock::OnTokenEdited()
{
	if (!state.Running()) {
		Dispatch({Event::DraftEdited});
		return;
	}
	if (state.phase != Phase::Live || !tokenEdit->isModified())
		return;
	tokenEdit->setModified(false);
	const QString token = tokenEdit->text().trimmed();
	if (token.isEmpty())
		return;

	Stream stream;
	MoQOutput *moq = stream.MoQ();
	if (!moq || !OutputActive(stream.output))
		return;

	OBSDataAutoRelease settings = obs_service_get_settings(stream.service);
	const QString relay = QString::fromUtf8(MoQString(settings, "server"));
	const QString broadcast = QString::fromUtf8(MoQString(settings, "key"));
	if (relay != liveRelay || broadcast != livePath) {
		tokenNotice = QStringLiteral("Stream destination changed. Restart before renewing the token.");
		status->setText(tokenNotice);
		return;
	}
	const std::string invalid = MoQValidateRelayUrl(relay.toStdString(), token.toStdString());
	if (!invalid.empty()) {
		tokenNotice = QString::fromStdString(invalid);
		status->setText(tokenNotice);
		return;
	}

	// MoQService moved any URL credential into bearer_token before dialing.
	obs_data_set_string(settings, "bearer_token", token.toUtf8().constData());
	obs_service_update(stream.service, settings);
	obs_frontend_save_streaming_service();
	if (relay == draftRelay && broadcast == draftPath) {
		draftToken = token;
		SaveSettings();
	}

	tokenNotice.clear();
	// A dial in progress may already have copied the previous token.
	const bool presented = moq->PresentToken(token.toStdString());
	queuedToken = presented ? QString() : token;
	status->setText(presented ? "New publish token pending relay acceptance" : "Token saved for the next connect");
}

bool MoQDock::PeelJwtFromRelayUrl()
{
	const QString relay = urlEdit->text().trimmed();
	std::string normalized = relay.toStdString();
	std::string token;
	if (!MoQPeelJwt(normalized, token)) {
		status->setText("Relay URL contains an invalid or duplicate jwt parameter");
		return false;
	}
	if (token.empty() && normalized == relay.toStdString())
		return true;
	tokenEdit->setText(QString::fromStdString(token));
	urlEdit->setText(QString::fromStdString(normalized));
	return true;
}

OBSServiceAutoRelease MoQDock::PrepareService()
{
	QPointer<MoQDock> self(this);
	auto *current = obs_frontend_get_streaming_service();
	const bool currentMoq = IsMoQService(current);
	auto canStart = [&] {
		if (!self || state.phase != Phase::Confirming)
			return false;
		if (Stream{}.Active()) {
			UpdateStatus();
			return false;
		}
		if (!currentMoq && ConcurrentOutputActive()) {
			status->setText("Stop recording, replay buffer and virtual camera before switching to MoQ");
			return false;
		}
		// Even a previous SetService (e.g. via obs-websocket) leaves OBS's
		// multitrack handler in place. It logs the entire relay URL.
		config_t *config = obs_frontend_get_profile_config();
		if (config && config_get_bool(config, "Stream1", "EnableMultitrackVideo")) {
			status->setText(
				"Disable Enhanced Broadcasting in Settings → Stream or use a separate OBS Profile");
			return false;
		}
		return true;
	};
	if (!canStart())
		return {};
	if (!PeelJwtFromRelayUrl())
		return {};
	const QString relay = urlEdit->text().trimmed();
	const QString token = tokenEdit->text().trimmed();
	const std::string invalid = MoQValidateRelayUrl(relay.toStdString(), token.toStdString());
	if (!invalid.empty()) {
		status->setText(QString::fromStdString(invalid));
		return {};
	}
	// Catch a malformed host before replacing the profile's service.
	if (!QUrl(relay).isValid()) {
		status->setText("A valid relay URL is required");
		return {};
	}
	if (config_t *config = obs_frontend_get_profile_config()) {
		const char *auth = config_get_string(config, "Auth", "Type");
		if (auth && *auth) {
			QMessageBox::warning(this, "Disconnect streaming account",
					     "This OBS Profile has a connected streaming account. Disconnect it or "
					     "use a separate OBS Profile before going live with MoQ.");
			return {};
		}
	}

	if (!currentMoq && current) {
		OBSDataAutoRelease currentSettings = obs_service_get_settings(current);
		const char *server = obs_data_get_string(currentSettings, "server");
		const char *key = obs_data_get_string(currentSettings, "key");
		if ((server && *server) || (key && *key)) {
			OBSWeakServiceAutoRelease original = obs_service_get_weak_service(current);
			const auto answer = QMessageBox::question(
				this, "Replace streaming service",
				"Go Live will replace this profile's configured streaming service with MoQ. "
				"Use a separate OBS Profile to keep the existing service and key intact. Continue?",
				QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
			if (answer != QMessageBox::Yes || !self || state.phase != Phase::Confirming)
				return {};
			current = obs_frontend_get_streaming_service();
			if (!obs_weak_service_references_service(original, current))
				return {};
		}
	}
	// The confirmation dialog pumps events. A stream or recording may have
	// started, or the profile may have changed while it was open.
	if (!canStart())
		return {};

	OBSDataAutoRelease previous = current ? obs_service_get_settings(current) : nullptr;
	OBSDataAutoRelease settings = obs_data_create();
	const char *previousServer = previous ? obs_data_get_string(previous, "server") : nullptr;
	const bool sameRelayOrigin = currentMoq && previousServer &&
				     MoQSameRelayOrigin(relay.toStdString(), previousServer);
	if (currentMoq)
		obs_data_apply(settings, previous);
	// Legacy names are never carried into a new service, even when an old profile
	// happens to reuse the same relay origin.
	obs_data_erase(settings, "insecure_tls");
	obs_data_erase(settings, "quic_keylog");
	if (!sameRelayOrigin) {
		obs_data_set_string(settings, "insecure_tls_origin", "");
		obs_data_set_bool(settings, "keylog", false);
		obs_data_set_string(settings, "protocol_version", "");
	}
	obs_data_set_string(settings, "server", relay.toUtf8().constData());
	obs_data_set_string(settings, "key", pathEdit->text().trimmed().toUtf8().constData());
	obs_data_set_string(settings, "bearer_token", token.toUtf8().constData());

	OBSServiceAutoRelease service = obs_service_create("moq_service", "moq_dock_service", settings, nullptr);
	if (!service || !obs_obj_get_data(service)) {
		status->setText("Failed to create the MoQ streaming service");
		return {};
	}
	return service;
}

void MoQDock::ActivateService(obs_service_t *service)
{
	// Keeping the old service alive through startup lets its destructor
	// detach the new service from a reused output. Retain only its settings.
	auto *current = obs_frontend_get_streaming_service();
	startup.emplace();
	startup->installed = obs_service_get_weak_service(service);
	if (current) {
		startup->type = obs_service_get_type(current);
		startup->name = obs_service_get_name(current);
		startup->settings = obs_service_get_settings(current);
	}
	SaveSettings();
	status->clear();
	auto *native = static_cast<MoQService *>(obs_obj_get_data(service));
	native->startup = MoQService::Startup::Checking;
	QPointer<MoQDock> self(this);
	obs_frontend_set_streaming_service(service);
	if (!self || state.phase != Phase::Activating)
		return;
	obs_frontend_streaming_start();
	if (!self || !startup || !obs_weak_service_references_service(startup->installed, service))
		return;
	if (obs_frontend_get_streaming_service() != service)
		Dispatch({Event::ServiceReplaced});
	else if (native->startup == MoQService::Startup::Refused)
		Dispatch({Event::ServiceRefused});
	else
		Dispatch({Event::StartReturned});
}

void MoQDock::RestoreStartupService()
{
	auto previous = std::move(*startup);
	startup.reset();
	if (previous.settings) {
		OBSServiceAutoRelease restored =
			obs_service_create(previous.type.c_str(), previous.name.c_str(), previous.settings, nullptr);
		if (!restored || !obs_obj_get_data(restored)) {
			status->setText("Could not restore the previous streaming service. Reload the profile.");
		} else {
			obs_frontend_set_streaming_service(restored);
			obs_frontend_save_streaming_service();
		}
	}
	Dispatch({Event::ServiceRestored});
}

void MoQDock::SetRunningUi()
{
	const bool running = state.Running();
	const bool editable = state.phase == Phase::Idle || state.phase == Phase::Confirming ||
			      state.phase == Phase::Loading;
	button->setEnabled(state.phase == Phase::Idle || state.phase == Phase::Live);
	button->setText(running ? "Stop" : "Go Live");
	button->setStyleSheet(QString("QPushButton { padding: 8px; border-radius: 4px; font-weight: bold; "
				      "color: white; background-color: %1; }"
				      "QPushButton:hover { background-color: %2; }")
				      .arg(running ? "#c0392b" : "#2d8a4e")
				      .arg(running ? "#e04434" : "#36a45e"));
	urlEdit->setEnabled(editable);
	pathEdit->setEnabled(editable);
	tokenEdit->setEnabled(editable || state.phase == Phase::Live);
}

void MoQDock::OnStreamingStopped(bool withDelay)
{
	Event event{Event::QtStreamingStopped};
	event.withDelay = withDelay;
	Dispatch(event);
}

void MoQDock::OnStreamingPreparing()
{
	Dispatch({Event::StreamingPreparing});
}

void MoQDock::UpdateStatus()
{
	Dispatch({Event::PollTick});
}

void MoQDock::ShowStats(MoQOutput *moq, obs_service_t *service, const QString &failure)
{
	MoQOutput::ConnectionStats stats;
	const bool haveStats = moq->TryGetConnectionStats(&stats);
	if (!haveStats) {
		QString message = failure.isEmpty() ? QStringLiteral("Relay connection is unavailable") : failure;
		status->setText(QString("● Reconnecting… · %1").arg(message));
		status->setStyleSheet("color: #d08b1d;");
		statsBox->setText(message);
		return;
	}
	if (!queuedToken.isEmpty()) {
		OBSDataAutoRelease settings = obs_service_get_settings(service);
		const QString relay = QString::fromUtf8(MoQString(settings, "server"));
		const QString broadcast = QString::fromUtf8(MoQString(settings, "key"));
		const QString savedToken = QString::fromUtf8(MoQString(settings, "bearer_token"));
		if (relay != liveRelay || broadcast != livePath || savedToken != queuedToken)
			queuedToken.clear();
		else if (moq->PresentToken(queuedToken.toStdString()))
			queuedToken.clear();
	}
	QStringList lines;
	bool warning = false;
	lines << QString("Relay %1").arg(RedactRelay(liveRelay));
	QString broadcast = livePath;
	if (broadcast.isEmpty()) {
		broadcast = QUrl(RedactRelay(liveRelay)).path();
		if (broadcast.startsWith(QLatin1Char('/')))
			broadcast.remove(0, 1);
	}
	if (!broadcast.isEmpty())
		lines << QString("Broadcast %1").arg(RedactBroadcast(broadcast));
	if (!stats.protocol.empty())
		lines << QString("Protocol %1").arg(QString::fromStdString(stats.protocol));
	if (!stats.dial.empty())
		lines << QString("Dial %1").arg(QString::fromStdString(stats.dial));
	if (stats.tls_insecure) {
		lines << "TLS verification disabled";
		warning = true;
	}
	if (stats.keylog)
		lines << "TLS key logging enabled";
	if (stats.reconnects > 0)
		lines << QString("Reconnects %1").arg(stats.reconnects);
	if (stats.rtt_valid)
		lines << QString("RTT %1 ms").arg(stats.rtt_ms, 0, 'f', 1);
	if (stats.loss_valid)
		lines << QString("Loss %1%").arg(stats.loss_pct, 0, 'f', 2);
	if (stats.estimated_send_rate_valid)
		lines << QString("Estimated send rate %1 kbps").arg(stats.estimated_send_rate_bps / 1000, 0, 'f', 1);
	if (stats.bytes_sent_valid)
		lines << QString("Bytes sent %1").arg(stats.bytes_sent);
	MoQOutput::VideoRate rate;
	if (moq->TryGetVideoRate(&rate))
		lines << QString("Video target %1 of %2 configured")
				 .arg(QString::number(rate.target_bps / 1000) + " kbps",
				      QString::number(rate.configured_bps / 1000) + " kbps");

	const auto tokenStatus = moq->PollToken();
	using State = MoQTokenPresentation::State;
	QString summary = "● Connected";
	if (!tokenNotice.isEmpty()) {
		lines << tokenNotice;
		summary += " · new token not in use";
		warning = true;
	} else if (tokenStatus.state == State::Pending) {
		lines << "New publish token pending relay acceptance";
		summary += " · token pending";
		warning = true;
	} else if (tokenStatus.state == State::Accepted) {
		lines << "New publish token accepted";
		summary += " · new token accepted";
	} else if (tokenStatus.state == State::Refused) {
		lines << QString("New publish token refused: %1").arg(QString::fromStdString(tokenStatus.reason));
		summary += " · new token not in use";
		warning = true;
	}
	status->setText(summary);
	status->setStyleSheet(warning ? "color: #d08b1d;" : "color: #36a45e;");
	statsBox->setText(lines.isEmpty() ? "Connected." : lines.join('\n'));
}

void MoQDock::Dispatch(Event event, obs_service_t *replacement)
{
	if (state.phase == Phase::Exited)
		return;

	std::optional<Stream> stream;
	MoQOutput *moq = nullptr;
	QString failure;
	if (event.kind == Event::StreamingStarting || event.kind == Event::StreamingStarted ||
	    event.kind == Event::PollTick || event.kind == Event::StreamingStopped ||
	    (event.kind == Event::QtStreamingStopped && !event.withDelay)) {
		stream.emplace();
		if (startup && !obs_weak_service_references_service(startup->installed, stream->service))
			Dispatch({Event::ServiceReplaced});
		if (event.kind == Event::StreamingStarting) {
			const char *id = stream->output ? obs_output_get_id(stream->output) : nullptr;
			event.isMoq = IsMoQService(stream->service) &&
				      (!stream->output || (id && strcmp(id, "moq_output") == 0));
		} else {
			moq = stream->MoQ();
			event.isMoq = moq != nullptr;
			event.active = moq ? OutputActive(stream->output) : stream->Active();
			// A synchronous stop can consume the snapshot before start returns,
			// even before OBS attaches the output to the refused service.
			if (startup && event.kind != Event::PollTick &&
			    static_cast<MoQService *>(obs_obj_get_data(stream->service))->startup ==
				    MoQService::Startup::Refused) {
				Dispatch({Event::ServiceRefused});
				return;
			}
			if (moq && event.kind != Event::StreamingStarted) {
				std::string reason;
				moq->CopyLastFailure(&reason);
				failure = QString::fromStdString(reason);
				// OBS can retain the previous attempt's error while dialing.
				if (failure.isEmpty() && (event.kind != Event::PollTick ||
							  (!event.active && state.phase != Phase::Starting))) {
					const char *error = obs_output_get_last_error(stream->output);
					if (error)
						failure = QString::fromUtf8(error);
				}
				event.hasFailure = !failure.isEmpty();
				event.connected = event.active && (moq->IsLiveSession() ||
								   obs_output_get_connect_time_ms(stream->output) > 0);
			}
		}
	}

	const auto transition = Reduce(state, event);
	state = transition.next;
	for (Action action : transition.actions) {
		switch (action) {
		case Action::StartStream: {
			QPointer<MoQDock> self(this);
			auto service = PrepareService();
			if (self)
				Dispatch({service ? Event::ServiceActivated : Event::StartConfirmCancelled}, service);
			return;
		}
		case Action::ActivateService:
			ActivateService(replacement);
			return;
		case Action::StopStream:
			obs_frontend_streaming_stop();
			return;
		case Action::SaveDraft:
			SaveDraft();
			break;
		case Action::PersistDraft:
			SaveSettings();
			break;
		case Action::ShowLiveFields: {
			OBSDataAutoRelease settings = obs_service_get_settings(stream->service);
			liveRelay = QString::fromUtf8(MoQString(settings, "server"));
			livePath = QString::fromUtf8(MoQString(settings, "key"));
			urlEdit->setText(RedactRelay(liveRelay));
			pathEdit->setText(RedactBroadcast(livePath));
			tokenEdit->clear();
			tokenEdit->setModified(false);
			tokenNotice.clear();
			queuedToken.clear();
			break;
		}
		case Action::RestoreDraft:
			urlEdit->setText(draftRelay);
			pathEdit->setText(draftPath);
			tokenEdit->setText(draftToken);
			liveRelay.clear();
			livePath.clear();
			tokenNotice.clear();
			queuedToken.clear();
			break;
		case Action::SetRunningUi:
			SetRunningUi();
			break;
		case Action::CommitStartupService:
			startup.reset();
			static_cast<MoQService *>(obs_obj_get_data(stream->service))->startup =
				MoQService::Startup::Idle;
			obs_frontend_save_streaming_service();
			break;
		case Action::RestoreStartupService:
			RestoreStartupService();
			return;
		case Action::DiscardStartupService:
			startup.reset();
			break;
		case Action::StartPoll:
			pollTimer->start();
			break;
		case Action::StopPoll:
			pollTimer->stop();
			break;
		case Action::Refresh:
			UpdateStatus();
			break;
		case Action::ShowForeign:
			status->setText("● Another streaming service is active");
			status->setStyleSheet("color: #d08b1d;");
			statsBox->setText("The MoQ dock is idle while another OBS stream is active.");
			break;
		case Action::ShowConnecting:
			status->setText(failure.isEmpty() ? "● Connecting…"
							  : QString("● Connecting… · %1").arg(failure));
			status->setStyleSheet("color: #d08b1d;");
			statsBox->setText(failure.isEmpty() ? QStringLiteral("Waiting for the first connect.")
							    : failure);
			break;
		case Action::ShowStats:
			ShowStats(moq, stream->service, failure);
			break;
		case Action::ShowStopping:
			status->setText("● Stopping…");
			status->setStyleSheet("color: #d08b1d;");
			break;
		case Action::ShowDisconnected:
			status->setText("● Disconnected");
			status->setStyleSheet("color: #888888;");
			statsBox->setText("Waiting for the first connect.");
			break;
		case Action::ShowError:
			if (failure.isEmpty())
				failure = QStringLiteral("OBS did not activate the MoQ output");
			status->setText(QString("● %1").arg(failure));
			status->setStyleSheet("color: #c0392b;");
			statsBox->setText(failure);
			break;
		case Action::ShowRefusal:
			status->setText("Disconnect the streaming account or use a separate OBS Profile");
			break;
		case Action::Unregister:
			obs_frontend_remove_event_callback(OnFrontendEvent, this);
			break;
		}
	}
}

void MoQDock::OnFrontendEvent(enum obs_frontend_event event, void *private_data)
{
	auto *dock = static_cast<MoQDock *>(private_data);
	MoQGuard([&] {
		switch (event) {
		case OBS_FRONTEND_EVENT_STREAMING_STARTING:
			dock->Dispatch({Event::StreamingStarting});
			break;
		case OBS_FRONTEND_EVENT_STREAMING_STARTED:
			dock->Dispatch({Event::StreamingStarted});
			break;
		case OBS_FRONTEND_EVENT_STREAMING_STOPPING:
			dock->Dispatch({Event::StreamingStopping});
			break;
		case OBS_FRONTEND_EVENT_STREAMING_STOPPED:
			dock->Dispatch({Event::StreamingStopped});
			break;
		case OBS_FRONTEND_EVENT_FINISHED_LOADING:
			connect(static_cast<QWidget *>(obs_frontend_get_main_window()), SIGNAL(StreamingPreparing()),
				dock, SLOT(OnStreamingPreparing()), Qt::UniqueConnection);
			connect(static_cast<QWidget *>(obs_frontend_get_main_window()), SIGNAL(StreamingStopped(bool)),
				dock, SLOT(OnStreamingStopped(bool)), Qt::UniqueConnection);
			dock->Dispatch({Event::FinishedLoading});
			break;
		case OBS_FRONTEND_EVENT_EXIT:
			dock->Dispatch({Event::Exit});
			break;
		case OBS_FRONTEND_EVENT_PROFILE_CHANGING:
			dock->Dispatch({Event::ProfileChanging});
			break;
		case OBS_FRONTEND_EVENT_PROFILE_CHANGED:
			dock->Dispatch({Event::ProfileChanged});
			break;
		default:
			break;
		}
	});
}

void MoQDock::LoadSettings()
{
	const QString path = SettingsPath();
	if (path.isEmpty())
		return;
	OBSDataAutoRelease data = obs_data_create_from_json_file(path.toUtf8().constData());
	if (!data)
		return;
	const char *url = obs_data_get_string(data, "url");
	const char *token = obs_data_get_string(data, "token");
	const char *broadcast = obs_data_get_string(data, "path");
	if (url && *url)
		urlEdit->setText(QString::fromUtf8(url));
	if (obs_data_has_user_value(data, "token"))
		tokenEdit->setText(token ? QString::fromUtf8(token) : QString());
	if (obs_data_has_user_value(data, "path"))
		pathEdit->setText(broadcast ? QString::fromUtf8(broadcast) : QString());
	PeelJwtFromRelayUrl();
	SaveDraft();
}

void MoQDock::SaveDraft()
{
	draftRelay = urlEdit->text().trimmed();
	draftToken = tokenEdit->text().trimmed();
	draftPath = pathEdit->text().trimmed();
}

void MoQDock::SaveSettings()
{
	const QString path = SettingsPath();
	if (path.isEmpty())
		return;
	QDir().mkpath(QFileInfo(path).absolutePath());
	OBSDataAutoRelease data = obs_data_create();
	obs_data_set_string(data, "url", draftRelay.toUtf8().constData());
	obs_data_set_string(data, "token", draftToken.toUtf8().constData());
	obs_data_set_string(data, "path", draftPath.toUtf8().constData());
	if (!obs_data_save_json_safe(data, path.toUtf8().constData(), "tmp", "bak"))
		LOG_ERROR("Failed to save MoQ dock settings");
}

void register_moq_dock()
{
	// OBS takes ownership of the widget when registration succeeds.
	auto *dock = new MoQDock();
	if (!obs_frontend_add_dock_by_id("moq_dock", "MoQ", dock)) {
		LOG_ERROR("Failed to register MoQ dock");
		delete dock;
	}
}
