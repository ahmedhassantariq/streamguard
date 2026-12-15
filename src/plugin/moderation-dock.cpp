#include "moderation-dock.hpp"

#include "controller.hpp"
#include "timeline-widget.hpp"

#include <obs-module.h>

#include <QHBoxLayout>
#include <QKeySequence>
#include <QLabel>
#include <QListWidget>
#include <QPushButton>
#include <QShortcut>
#include <QSpinBox>
#include <QTimer>
#include <QVBoxLayout>

namespace sg {

namespace {
QString seconds(Micros t)
{
	return QString::number(static_cast<double>(t) / kSecond, 'f', 1) + "s";
}
QString T(const char *key)
{
	return QString::fromUtf8(obs_module_text(key));
}
} // namespace

ModerationDock::ModerationDock(QWidget *parent) : QWidget(parent)
{
	auto *root = new QVBoxLayout(this);
	root->setContentsMargins(6, 6, 6, 6);

	status_ = new QLabel(this);
	root->addWidget(status_);

	timeline_ = new TimelineWidget(this);
	root->addWidget(timeline_, 1);

	auto *edit = new QHBoxLayout;
	cutButton_ = new QPushButton(T("StreamGuard.CutSelection"), this);
	undoButton_ = new QPushButton(T("StreamGuard.Undo"), this);
	redoButton_ = new QPushButton(T("StreamGuard.Redo"), this);
	panicButton_ = new QPushButton(T("StreamGuard.Panic"), this);
	panicButton_->setStyleSheet("QPushButton { background: #a02020; color: white; font-weight: bold; }");
	edit->addWidget(cutButton_);
	edit->addWidget(undoButton_);
	edit->addWidget(redoButton_);
	edit->addStretch();
	edit->addWidget(panicButton_);
	root->addLayout(edit);

	cutList_ = new QListWidget(this);
	cutList_->setMaximumHeight(90);
	root->addWidget(cutList_);

	auto *bottom = new QHBoxLayout;
	bottom->addWidget(new QLabel(T("StreamGuard.Delay"), this));
	delaySpin_ = new QSpinBox(this);
	delaySpin_->setRange(5, 120);
	delaySpin_->setSuffix(" s");
	delaySpin_->setValue(Controller::instance().settings().delaySeconds);
	bottom->addWidget(delaySpin_);
	removeButton_ = new QPushButton(T("StreamGuard.RemoveCut"), this);
	bottom->addWidget(removeButton_);
	bottom->addStretch();
	liveButton_ = new QPushButton(this);
	bottom->addWidget(liveButton_);
	root->addLayout(bottom);

	message_ = new QLabel(this);
	message_->setWordWrap(true);
	root->addWidget(message_);

	connect(liveButton_, &QPushButton::clicked, this, &ModerationDock::toggleLive);
	connect(cutButton_, &QPushButton::clicked, this, &ModerationDock::cutSelection);
	connect(undoButton_, &QPushButton::clicked, this, &ModerationDock::undo);
	connect(redoButton_, &QPushButton::clicked, this, &ModerationDock::redo);
	connect(panicButton_, &QPushButton::clicked, this, &ModerationDock::panic);
	connect(removeButton_, &QPushButton::clicked, this, &ModerationDock::removeSelectedCut);
	connect(timeline_, &TimelineWidget::selectionChanged, this, &ModerationDock::refresh);
	connect(delaySpin_, &QSpinBox::valueChanged, this, [](int v) {
		Controller::instance().settings().delaySeconds = v;
		Controller::instance().saveSettings();
	});

	auto shortcut = [this](const QKeySequence &k, void (ModerationDock::*slot)()) {
		auto *s = new QShortcut(k, this);
		s->setContext(Qt::WidgetWithChildrenShortcut);
		connect(s, &QShortcut::activated, this, slot);
	};
	shortcut(QKeySequence::Delete, &ModerationDock::cutSelection);
	shortcut(QKeySequence::Undo, &ModerationDock::undo);
	shortcut(QKeySequence::Redo, &ModerationDock::redo);

	timer_ = new QTimer(this);
	timer_->setInterval(50);
	connect(timer_, &QTimer::timeout, this, &ModerationDock::refresh);
	timer_->start();
	refresh();
}

void ModerationDock::refresh()
{
	Controller &c = Controller::instance();
	const bool live = c.isActive();
	const EngineSnapshot s = c.engine().snapshot();
	timeline_->setSnapshot(live ? s : EngineSnapshot{});

	liveButton_->setText(live ? T("StreamGuard.Stop") : T("StreamGuard.GoLive"));
	delaySpin_->setEnabled(!live);
	cutButton_->setEnabled(live && timeline_->selection().has_value());
	undoButton_->setEnabled(live && s.canUndo);
	redoButton_->setEnabled(live && s.canRedo);
	panicButton_->setEnabled(live);
	removeButton_->setEnabled(live && cutList_->currentItem() != nullptr);

	if (!live) {
		status_->setText(T("StreamGuard.Status.Offline"));
	} else {
		const double mb = static_cast<double>(s.bufferedBytes) / (1024.0 * 1024.0);
		QString text = QString("<b style='color:#ff5050'>&#9679; %1</b> &nbsp; %2 %3 &nbsp;|&nbsp; %4 %5 &nbsp;|&nbsp; %6 MB")
				       .arg(T("StreamGuard.Status.Live"))
				       .arg(T("StreamGuard.Status.Delay"))
				       .arg(seconds(s.delay))
				       .arg(T("StreamGuard.Status.Effective"))
				       .arg(seconds(s.effectiveDelay))
				       .arg(mb, 0, 'f', 1);
		if (s.stalled)
			text += " &nbsp;<b>" + T("StreamGuard.Status.Waiting") + "</b>";
		status_->setText(text);
	}

	// Rebuild the cut list only when it changed, to keep the user's selection.
	QStringList rows;
	std::vector<CutId> ids;
	for (const CutView &cv : s.cuts) {
		const Micros rel = s.liveEdge ? *s.liveEdge - cv.startPts : 0;
		QString row = QString("%1 -%2 (%3)")
				      .arg(cv.locked ? QString::fromUtf8("\xF0\x9F\x94\x92") : QString("\xE2\x9C\x82"))
				      .arg(seconds(rel))
				      .arg(cv.endPts ? seconds(*cv.endPts - cv.startPts) : QString("..."));
		rows << row;
		ids.push_back(cv.id);
	}
	bool same = rows.size() == cutList_->count();
	for (int i = 0; same && i < rows.size(); ++i)
		same = cutList_->item(i)->data(Qt::UserRole).toULongLong() == ids[static_cast<size_t>(i)];
	if (!same) {
		cutList_->clear();
		for (int i = 0; i < rows.size(); ++i) {
			auto *item = new QListWidgetItem(rows[i], cutList_);
			item->setData(Qt::UserRole, static_cast<qulonglong>(ids[static_cast<size_t>(i)]));
		}
	} else {
		for (int i = 0; i < rows.size(); ++i)
			cutList_->item(i)->setText(rows[i]);
	}
}

void ModerationDock::toggleLive()
{
	Controller &c = Controller::instance();
	if (c.isActive()) {
		c.stop();
		message_->clear();
	} else {
		std::string err;
		if (!c.start(err))
			message_->setText(QString::fromStdString(err));
		else
			message_->setText(T("StreamGuard.Msg.Started"));
	}
	refresh();
}

void ModerationDock::report(const EditResult &r, const QString &what)
{
	if (r.ok())
		message_->setText(what);
	else
		message_->setText(QString::fromUtf8(toString(r.status)));
}

void ModerationDock::cutSelection()
{
	auto sel = timeline_->selection();
	if (!sel)
		return;
	const EditResult r = Controller::instance().engine().addCut(*sel);
	if (r.ok())
		timeline_->clearSelection();
	report(r, T("StreamGuard.Msg.Cut"));
	refresh();
}

void ModerationDock::undo()
{
	report(Controller::instance().undo(), T("StreamGuard.Msg.Undone"));
	refresh();
}

void ModerationDock::redo()
{
	report(Controller::instance().redo(), T("StreamGuard.Msg.Redone"));
	refresh();
}

void ModerationDock::panic()
{
	report(Controller::instance().panicCut(), T("StreamGuard.Msg.Panic"));
	refresh();
}

void ModerationDock::removeSelectedCut()
{
	auto *item = cutList_->currentItem();
	if (!item)
		return;
	const CutId id = item->data(Qt::UserRole).toULongLong();
	report(Controller::instance().engine().removeCut(id), T("StreamGuard.Msg.Removed"));
	refresh();
}

} // namespace sg
