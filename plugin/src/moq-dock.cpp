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
#include <QPushButton>
#include <QStringList>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>

#include <cstring>
#include <string>
#include <utility>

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

QString LastError(MoQOutput *moq, obs_output_t *output)
{
	std::string reason;
	if (moq)
		moq->CopyLastFailure(&reason);
	if (!reason.empty())
		return QString::fromStdString(reason);
	const char *error = output ? obs_output_get_last_error(output) : nullptr;
	return error && *error ? QString::fromUtf8(error) : QString();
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
	connect(tokenEdit, &QLineEdit::textEdited, this, [this] { tokenEdited = true; });
	connect(tokenEdit, &QLineEdit::editingFinished, this, &MoQDock::OnTokenEdited);
	connect(pathEdit, &QLineEdit::editingFinished, this, &MoQDock::SaveSettings);

	LoadSettings();
	obs_frontend_add_event_callback(OnFrontendEvent, this);
	callbackRegistered = true;
	SetRunning(false);
	status->setText("● Disconnected");
	status->setStyleSheet("color: #888888;");
	statsBox->setText("Waiting for the first connect.");
}

MoQDock::~MoQDock()
{
	if (callbackRegistered)
		obs_frontend_remove_event_callback(OnFrontendEvent, this);
	pollTimer->stop();
	if (!frontendReady)
		return;

	StopStream();
}

void MoQDock::ToggleStream()
{
	if (running || pendingMoqStart)
		StopStream();
	else
		StartStream();
}

void MoQDock::OnRelayUrlEdited()
{
	if (!PeelJwtFromRelayUrl())
		return;
	SaveSettings();
}

void MoQDock::OnTokenEdited()
{
	if (!running) {
		tokenEdited = false;
		SaveSettings();
		return;
	}
	if (!tokenEdited)
		return;
	tokenEdited = false;
	const QString token = tokenEdit->text().trimmed();
	if (token.isEmpty())
		return;

	Stream stream;
	MoQOutput *moq = stream.MoQ();
	if (!moq || !OutputActive(stream.output) || pendingMoqStart || foreignStreamPending)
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

void MoQDock::StartStream()
{
	if (!frontendReady)
		return;
	OBSService current = CurrentService();
	const bool currentMoq = IsMoQService(current);
	auto canStart = [&] {
		if (streamingPreparing || startupServicePending || foreignStreamPending || pendingMoqStart ||
		    Stream{}.Active() || current.Get() != obs_frontend_get_streaming_service()) {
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
		return;
	if (!PeelJwtFromRelayUrl())
		return;
	const QString relay = urlEdit->text().trimmed();
	const QString token = tokenEdit->text().trimmed();
	const std::string invalid = MoQValidateRelayUrl(relay.toStdString(), token.toStdString());
	if (!invalid.empty()) {
		status->setText(QString::fromStdString(invalid));
		return;
	}
	// Catch a malformed host before replacing the profile's service.
	if (!QUrl(relay).isValid()) {
		status->setText("A valid relay URL is required");
		return;
	}
	if (config_t *config = obs_frontend_get_profile_config()) {
		const char *auth = config_get_string(config, "Auth", "Type");
		if (auth && *auth) {
			QMessageBox::warning(this, "Disconnect streaming account",
					     "This OBS Profile has a connected streaming account. Disconnect it or "
					     "use a separate OBS Profile before going live with MoQ.");
			return;
		}
	}

	tokenEdited = false;
	tokenNotice.clear();

	if (!currentMoq && current) {
		OBSDataAutoRelease currentSettings = obs_service_get_settings(current);
		const char *server = obs_data_get_string(currentSettings, "server");
		const char *key = obs_data_get_string(currentSettings, "key");
		if ((server && *server) || (key && *key)) {
			const auto answer = QMessageBox::question(
				this, "Replace streaming service",
				"Go Live will replace this profile's configured streaming service with MoQ. "
				"Use a separate OBS Profile to keep the existing service and key intact. Continue?",
				QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
			if (answer != QMessageBox::Yes)
				return;
		}
	}
	// The confirmation dialog pumps events. A stream or recording may have
	// started, or the profile may have changed while it was open.
	if (!canStart())
		return;

	// Keep the profile recoverable if an in-memory account rewrites the key.
	// Only the settings can outlive the swap. Keeping the old service alive
	// would let its destructor detach the new service from a reused output.
	const std::string previousType = current ? obs_service_get_type(current) : "";
	const std::string previousName = current ? obs_service_get_name(current) : "";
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
	if (!service) {
		status->setText("Failed to create the MoQ streaming service");
		return;
	}
	auto *native = static_cast<MoQService *>(obs_obj_get_data(service));
	if (!native) {
		status->setText("Failed to create the MoQ streaming service");
		return;
	}

	startupPreviousType = previousType;
	startupPreviousName = previousName;
	startupPreviousSettings = std::move(previous);
	startupServicePending = true;
	streamingPreparing = false;
	SaveSettings();
	obs_frontend_set_streaming_service(service);
	current = nullptr;
	// OBS runs setup synchronously on the UI thread without Enhanced
	// Broadcasting. A cancelled broadcast dialog returns before STARTING.
	button->setEnabled(false);
	status->clear();
	native->startup = MoQService::Startup::Checking;
	obs_frontend_streaming_start();
	const bool refused = native->startup == MoQService::Startup::Refused;
	if (!frontendReady || obs_frontend_get_streaming_service() != service.Get()) {
		DiscardStartupService();
		if (refused)
			status->setText("Disconnect the streaming account or use a separate OBS Profile");
		return;
	}
	if (refused || (!running && !streamingPreparing)) {
		RestoreStartupService();
		if (refused)
			status->setText("Disconnect the streaming account or use a separate OBS Profile");
		else if (status->text().isEmpty())
			status->setText("OBS did not activate the MoQ output");
	}
}

void MoQDock::StopStream()
{
	Stream stream;
	// STARTING alone cannot authorize a stop. OBS may have switched outputs.
	if (pendingMoqStart || foreignStreamPending || !OutputActive(stream.output) || !stream.MoQ())
		return;
	stopRequested = true;
	obs_frontend_streaming_stop();
}

void MoQDock::SetRunning(bool value)
{
	const bool changed = running != value;
	if (changed) {
		tokenEdited = false;
		tokenNotice.clear();
		queuedToken.clear();
		if (value) {
			draftRelay = urlEdit->text().trimmed();
			draftToken = tokenEdit->text().trimmed();
			draftPath = pathEdit->text().trimmed();
			OBSDataAutoRelease settings = obs_service_get_settings(obs_frontend_get_streaming_service());
			liveRelay = QString::fromUtf8(MoQString(settings, "server"));
			livePath = QString::fromUtf8(MoQString(settings, "key"));
			urlEdit->setText(RedactRelay(liveRelay));
			pathEdit->setText(RedactBroadcast(livePath));
			tokenEdit->clear();
		} else {
			urlEdit->setText(draftRelay);
			pathEdit->setText(draftPath);
			tokenEdit->setText(draftToken);
			liveRelay.clear();
			livePath.clear();
		}
	}
	running = value;
	button->setEnabled(!pendingMoqStart);
	button->setText(value ? "Stop" : "Go Live");
	button->setStyleSheet(QString("QPushButton { padding: 8px; border-radius: 4px; font-weight: bold; "
				      "color: white; background-color: %1; }"
				      "QPushButton:hover { background-color: %2; }")
				      .arg(value ? "#c0392b" : "#2d8a4e")
				      .arg(value ? "#e04434" : "#36a45e"));
	urlEdit->setEnabled(!value);
	pathEdit->setEnabled(!value);
	// Tokens remain editable while a MoQ session is live for in-band renewal.
	tokenEdit->setEnabled(!pendingMoqStart);
	if (!value && changed) {
		status->setText("● Disconnected");
		status->setStyleSheet("color: #888888;");
		ClearLiveStats();
	}
}

void MoQDock::ClearLiveStats()
{
	statsBox->setText("Waiting for the first connect.");
	tokenNotice.clear();
}

void MoQDock::OnStreamingStopped(bool withDelay)
{
	// OBS 33.0.3's DisplayStreamStartError emits the Qt signal but skips
	// STREAMING_STOPPED. A connecting RTMP output can still be inactive,
	// so only a lifecycle signal can release the pending guard.
	if (!frontendReady || withDelay)
		return;
	if (startupServicePending && !pendingMoqStart && !running) {
		RestoreStartupService();
		status->setText("OBS did not activate the MoQ output");
		return;
	}
	if (foreignStreamPending) {
		foreignStreamPending = false;
		UpdateStatus();
	} else if (pendingMoqStart) {
		OnFrontendEvent(OBS_FRONTEND_EVENT_STREAMING_STOPPED, this);
	}
}

void MoQDock::OnStreamingPreparing()
{
	if (frontendReady && startupServicePending)
		streamingPreparing = true;
}

void MoQDock::CommitStartupService()
{
	if (!startupServicePending)
		return;
	if (auto *service = obs_frontend_get_streaming_service(); IsMoQService(service)) {
		if (auto *native = static_cast<MoQService *>(obs_obj_get_data(service));
		    native && native->startup == MoQService::Startup::Refused)
			return;
	}
	startupServicePending = false;
	streamingPreparing = false;
	startupPreviousType.clear();
	startupPreviousName.clear();
	startupPreviousSettings = nullptr;
	if (auto *service = obs_frontend_get_streaming_service(); IsMoQService(service)) {
		if (auto *native = static_cast<MoQService *>(obs_obj_get_data(service)))
			native->startup = MoQService::Startup::Idle;
	}
	obs_frontend_save_streaming_service();
}

void MoQDock::RestoreStartupService()
{
	if (!startupServicePending)
		return;
	startupServicePending = false;
	streamingPreparing = false;
	pendingMoqStart = false;
	pollTimer->stop();
	SetRunning(false);
	if (startupPreviousSettings) {
		OBSServiceAutoRelease restored = obs_service_create(
			startupPreviousType.c_str(), startupPreviousName.c_str(), startupPreviousSettings, nullptr);
		if (!restored || !obs_obj_get_data(restored)) {
			status->setText("Could not restore the previous streaming service. Reload the profile.");
			startupPreviousType.clear();
			startupPreviousName.clear();
			startupPreviousSettings = nullptr;
			return;
		}
		obs_frontend_set_streaming_service(restored);
		obs_frontend_save_streaming_service();
	}
	startupPreviousType.clear();
	startupPreviousName.clear();
	startupPreviousSettings = nullptr;
}

void MoQDock::DiscardStartupService()
{
	startupServicePending = false;
	streamingPreparing = false;
	startupPreviousType.clear();
	startupPreviousName.clear();
	startupPreviousSettings = nullptr;
}

void MoQDock::UpdateStatus()
{
	if (!frontendReady || streamingPreparing)
		return;

	Stream stream;
	MoQOutput *moq = stream.MoQ();
	obs_output_t *output = stream.output;
	if (foreignStreamPending || (!moq && stream.Active())) {
		pendingMoqStart = false;
		pollTimer->start();
		SetRunning(false);
		button->setEnabled(false);
		urlEdit->setEnabled(false);
		tokenEdit->setEnabled(false);
		pathEdit->setEnabled(false);
		status->setText("● Another streaming service is active");
		status->setStyleSheet("color: #d08b1d;");
		statsBox->setText("The MoQ dock is idle while another OBS stream is active.");
		return;
	}
	// A deferred dial may be inactive, and stream delay can be active
	// before STARTED. Neither flag authorizes another start or a stop.
	if (pendingMoqStart) {
		// A session may already be redialing before capture. Its transient
		// failure doesn't end startup. Only a failure reported to OBS does.
		return;
	}
	if (!moq || !OutputActive(output)) {
		const QString failure = moq ? LastError(moq, output) : QString();
		pollTimer->stop();
		SetRunning(false);
		if (!failure.isEmpty()) {
			status->setText(QString("● %1").arg(failure));
			status->setStyleSheet("color: #c0392b;");
			statsBox->setText(failure);
		} else {
			status->setText("● Disconnected");
			status->setStyleSheet("color: #888888;");
			ClearLiveStats();
		}
		return;
	}

	SetRunning(true);
	pollTimer->start();

	std::string failureReason;
	moq->CopyLastFailure(&failureReason);
	const bool connected = moq->IsLiveSession() || obs_output_get_connect_time_ms(output) > 0;
	if (!connected) {
		const QString failure = failureReason.empty() ? QString() : QString::fromStdString(failureReason);
		status->setText(failure.isEmpty() ? "● Connecting…" : QString("● Connecting… · %1").arg(failure));
		status->setStyleSheet("color: #d08b1d;");
		if (!failure.isEmpty())
			statsBox->setText(failure);
		return;
	}

	MoQOutput::ConnectionStats stats;
	const bool haveStats = moq->TryGetConnectionStats(&stats);
	if (!haveStats) {
		QString message = failureReason.empty() ? QStringLiteral("Relay connection is unavailable")
							: QString::fromStdString(failureReason);
		status->setText(QString("● Reconnecting… · %1").arg(message));
		status->setStyleSheet("color: #d08b1d;");
		statsBox->setText(message);
		return;
	}
	if (!queuedToken.isEmpty()) {
		OBSDataAutoRelease settings = obs_service_get_settings(stream.service);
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

void MoQDock::OnFrontendEvent(enum obs_frontend_event event, void *private_data)
{
	auto *dock = static_cast<MoQDock *>(private_data);
	if (!dock)
		return;

	MoQGuard([&] {
		switch (event) {
		case OBS_FRONTEND_EVENT_STREAMING_STARTING: {
			if (!dock->frontendReady)
				return;
			dock->streamingPreparing = false;
			dock->stopRequested = false;
			OBSOutputAutoRelease output(obs_frontend_get_streaming_output());
			const char *id = output ? obs_output_get_id(output) : nullptr;
			if (!IsMoQService(CurrentService()) || (output && (!id || strcmp(id, "moq_output") != 0))) {
				dock->foreignStreamPending = true;
				dock->UpdateStatus();
				return;
			}
			dock->tokenEdited = false;
			dock->tokenNotice.clear();
			dock->pendingMoqStart = true;
			dock->SetRunning(true);
			dock->pollTimer->start();
			dock->status->setText("● Connecting…");
			dock->status->setStyleSheet("color: #d08b1d;");
			break;
		}
		case OBS_FRONTEND_EVENT_STREAMING_STARTED:
			dock->foreignStreamPending = false;
			dock->pendingMoqStart = false;
			dock->CommitStartupService();
			dock->UpdateStatus();
			break;
		case OBS_FRONTEND_EVENT_STREAMING_STOPPING:
			if (dock->running || dock->pendingMoqStart) {
				dock->status->setText("● Stopping…");
				dock->status->setStyleSheet("color: #d08b1d;");
			}
			break;
		case OBS_FRONTEND_EVENT_STREAMING_STOPPED: {
			const bool foreignStreamPending = dock->foreignStreamPending;
			dock->foreignStreamPending = false;
			if (!dock->running && !dock->pendingMoqStart) {
				if (dock->startupServicePending)
					dock->RestoreStartupService();
				if (foreignStreamPending || Stream{}.Active())
					dock->UpdateStatus();
				else
					dock->SetRunning(false);
				break;
			}
			Stream stream;
			MoQOutput *moq = stream.MoQ();
			QString failure = moq ? LastError(moq, stream.output) : QString();
			if (dock->pendingMoqStart && failure.isEmpty())
				failure = QStringLiteral("OBS did not activate the MoQ output");
			const bool intentional = dock->stopRequested;
			const bool restoreStartupService = dock->startupServicePending;
			dock->stopRequested = false;
			dock->pendingMoqStart = false;
			dock->pollTimer->stop();
			dock->SetRunning(false);
			if (restoreStartupService)
				dock->RestoreStartupService();
			if (!failure.isEmpty() && !intentional) {
				dock->status->setText(QString("● %1").arg(failure));
				dock->status->setStyleSheet("color: #c0392b;");
				dock->statsBox->setText(failure);
			}
			break;
		}
		case OBS_FRONTEND_EVENT_FINISHED_LOADING:
			connect(static_cast<QWidget *>(obs_frontend_get_main_window()), SIGNAL(StreamingPreparing()),
				dock, SLOT(OnStreamingPreparing()), Qt::UniqueConnection);
			connect(static_cast<QWidget *>(obs_frontend_get_main_window()), SIGNAL(StreamingStopped(bool)),
				dock, SLOT(OnStreamingStopped(bool)), Qt::UniqueConnection);
			dock->frontendReady = true;
			dock->UpdateStatus();
			break;
		case OBS_FRONTEND_EVENT_EXIT:
			dock->frontendReady = false;
			dock->callbackRegistered = false;
			dock->pollTimer->stop();
			obs_frontend_remove_event_callback(OnFrontendEvent, dock);
			dock->DiscardStartupService();
			dock->pendingMoqStart = false;
			dock->running = false;
			break;
		case OBS_FRONTEND_EVENT_PROFILE_CHANGING:
			dock->foreignStreamPending = false;
			dock->DiscardStartupService();
			dock->pendingMoqStart = false;
			dock->pollTimer->stop();
			dock->SetRunning(false);
			break;
		case OBS_FRONTEND_EVENT_PROFILE_CHANGED:
			dock->UpdateStatus();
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
	if (!running) {
		draftRelay = urlEdit->text().trimmed();
		draftToken = tokenEdit->text().trimmed();
		draftPath = pathEdit->text().trimmed();
	}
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
