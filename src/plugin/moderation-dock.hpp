#pragma once

#include "core/delay_engine.hpp"

#include <QWidget>

class QLabel;
class QListWidget;
class QPushButton;
class QSpinBox;
class QTimer;

namespace sg {

class TimelineWidget;

// The "StreamGuard" dock: go live with a delay, see the buffer, select a
// range and cut it, undo/redo, and an emergency button.
class ModerationDock : public QWidget {
	Q_OBJECT

public:
	explicit ModerationDock(QWidget *parent = nullptr);

private slots:
	void refresh();
	void toggleLive();
	void cutSelection();
	void undo();
	void redo();
	void panic();
	void removeSelectedCut();

private:
	void report(const EditResult &r, const QString &what);

	QLabel *status_ = nullptr;
	QLabel *message_ = nullptr;
	TimelineWidget *timeline_ = nullptr;
	QPushButton *liveButton_ = nullptr;
	QPushButton *cutButton_ = nullptr;
	QPushButton *undoButton_ = nullptr;
	QPushButton *redoButton_ = nullptr;
	QPushButton *panicButton_ = nullptr;
	QPushButton *removeButton_ = nullptr;
	QSpinBox *delaySpin_ = nullptr;
	QListWidget *cutList_ = nullptr;
	QTimer *timer_ = nullptr;
};

} // namespace sg
