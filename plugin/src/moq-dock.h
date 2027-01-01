// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "moq-dock-state.h"

#include <QWidget>
#include <obs-frontend-api.h>
#include <obs.hpp>

#include <optional>
#include <string>

class MoQOutput;

class QLabel;
class QLineEdit;
class QPushButton;
class QTimer;

class MoQDock : public QWidget {
	Q_OBJECT

public:
	explicit MoQDock(QWidget *parent = nullptr);
	~MoQDock() override;

private slots:
	void ToggleStream();
	void UpdateStatus();
	void OnStreamingPreparing();
	void OnStreamingStopped(bool withDelay);
	void OnRelayUrlEdited();
	void OnTokenEdited();

private:
	static void OnFrontendEvent(enum obs_frontend_event event, void *private_data);

	void Dispatch(moq_dock::Event event, obs_service_t *replacement = nullptr);
	OBSServiceAutoRelease PrepareService();
	void ActivateService(obs_service_t *service);
	void StopStream();
	void RestoreStartupService();
	void SetRunningUi();
	void ShowStats(MoQOutput *moq, obs_service_t *service, const QString &failure);
	void SaveDraft();
	bool PeelJwtFromRelayUrl();
	void LoadSettings();
	void SaveSettings();

	QLineEdit *urlEdit = nullptr;
	QLineEdit *tokenEdit = nullptr;
	QLineEdit *pathEdit = nullptr;
	QPushButton *button = nullptr;
	QLabel *status = nullptr;
	QLabel *statsBox = nullptr;
	QTimer *pollTimer = nullptr;

	moq_dock::State state;
	struct StartupService {
		OBSWeakServiceAutoRelease installed;
		std::string type;
		std::string name;
		OBSDataAutoRelease settings;
	};
	std::optional<StartupService> startup;
	QString tokenNotice;
	QString queuedToken;
	// Values persisted in dock.json. While a stream is live, the visible
	// destination may describe the active service, so never serialize it as the
	// user's next-stream draft.
	QString liveRelay;
	QString livePath;
	QString draftRelay;
	QString draftPath;
	QString draftToken;
};

void register_moq_dock();
