#pragma once

#include "core/delay_engine.hpp"

#include <QElapsedTimer>
#include <QWidget>

class QLabel;
class QListWidget;
class QPushButton;
class QSpinBox;
class QTimer;

namespace sg {

class TimelineWidget;

// The "StreamGuard" dock: go live with a delay, see and preview the buffer,
// select a range and cut / mute / bleep / freeze it, answer flags raised by
// keyword rules, undo/redo, refill the delay, and an emergency button.
class ModerationDock : public QWidget {
	Q_OBJECT

public:
	explicit ModerationDock(QWidget *parent = nullptr);

private slots:
	void refresh();
	void toggleLive();
	void cutSelection();
	void muteSelection();
	void bleepSelection();
	void freezeSelection();
	void undo();
	void redo();
	void panic();
	void refillDelay();
	void removeSelectedCut();
	void resolveSelectedFlag(int decision);
	void openSettings();
	void previewAt(qint64 t);

private:
	void report(const EditResult &r, const QString &what);
	void refreshFlags(const EngineSnapshot &s);
	void refreshEdits(const EngineSnapshot &s);

	QLabel *status_ = nullptr;
	QLabel *message_ = nullptr;
	QLabel *preview_ = nullptr;
	QLabel *destinations_ = nullptr;
	TimelineWidget *timeline_ = nullptr;
	QPushButton *liveButton_ = nullptr;
	QPushButton *cutButton_ = nullptr;
	QPushButton *muteButton_ = nullptr;
	QPushButton *bleepButton_ = nullptr;
	QPushButton *freezeButton_ = nullptr;
	QPushButton *undoButton_ = nullptr;
	QPushButton *redoButton_ = nullptr;
	QPushButton *refillButton_ = nullptr;
	QPushButton *panicButton_ = nullptr;
	QPushButton *removeButton_ = nullptr;
	QList<QPushButton *> flagButtons_;
	QSpinBox *delaySpin_ = nullptr;
	QListWidget *cutList_ = nullptr;
	QListWidget *flagList_ = nullptr;
	QTimer *timer_ = nullptr;
	QElapsedTimer previewClock_;
	qint64 previewGopPts_ = -1;
	std::string lastStopReason_;
};

} // namespace sg
