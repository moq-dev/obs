// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <QWidget>
#include <obs-frontend-api.h>
#include <obs.hpp>

#include <string>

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

	void StartStream();
	void StopStream();
	void SetRunning(bool running);
	void ClearLiveStats();
	bool PeelJwtFromRelayUrl();
	void LoadSettings();
	void SaveSettings();
	void CommitStartupService();
	void DiscardStartupService();
	void RestoreStartupService();

	QLineEdit *urlEdit = nullptr;
	QLineEdit *tokenEdit = nullptr;
	QLineEdit *pathEdit = nullptr;
	QPushButton *button = nullptr;
	QLabel *status = nullptr;
	QLabel *statsBox = nullptr;
	QTimer *pollTimer = nullptr;

	bool running = false;
	bool pendingMoqStart = false;
	bool frontendReady = false;
	bool callbackRegistered = false;
	bool stopRequested = false;
	bool tokenEdited = false;
	bool foreignStreamPending = false;
	bool streamingPreparing = false;
	bool startupServicePending = false;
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
	std::string startupPreviousType;
	std::string startupPreviousName;
	OBSDataAutoRelease startupPreviousSettings;
};

void register_moq_dock();
