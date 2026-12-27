// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <QWidget>

// The OBSBasic signal emitted even when native startup fails synchronously.
class DockWindow : public QWidget {
	Q_OBJECT

signals:
	void StreamingPreparing();
	void StreamingStopped(bool withDelay);
};
