#include "moderation-dock.hpp"

#include "av-tools.hpp"
#include "controller.hpp"
#include "settings-dialog.hpp"
#include "timeline-widget.hpp"

#include <obs-module.h>

#include <QGroupBox>
#include <QHBoxLayout>
#include <QImage>
#include <QKeySequence>
#include <QLabel>
#include <QListWidget>
#include <QPixmap>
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
QString kindLabel(const CutView &c)
{
	switch (c.kind) {
	case EditKind::Cut: return T("StreamGuard.Kind.Cut");
	case EditKind::Mute:
		return c.tracks == kVideoTrack ? T("StreamGuard.Kind.Freeze") : T("StreamGuard.Kind.Mute");
	case EditKind::Replace: return QString::fromStdString(c.effect);
	case EditKind::Insert: return T("StreamGuard.Kind.Refill");
	}
	return {};
}
} // namespace

ModerationDock::ModerationDock(QWidget *parent) : QWidget(parent)
{
	auto *root = new QVBoxLayout(this);
	root->setContentsMargins(6, 6, 6, 6);

	status_ = new QLabel(this);
	status_->setWordWrap(true);
	root->addWidget(status_);

	auto *top = new QHBoxLayout;
	timeline_ = new TimelineWidget(this);
	top->addWidget(timeline_, 1);
	preview_ = new QLabel(this);
	preview_->setFixedSize(192, 108);
	preview_->setAlignment(Qt::AlignCenter);
	preview_->setStyleSheet("QLabel { background: #111; color: #888; }");
	preview_->setText(T("StreamGuard.Preview.Hint"));
	preview_->setWordWrap(true);
	top->addWidget(preview_);
	root->addLayout(top, 1);

	auto *edit = new QHBoxLayout;
	cutButton_ = new QPushButton(T("StreamGuard.CutSelection"), this);
	muteButton_ = new QPushButton(T("StreamGuard.MuteSelection"), this);
	bleepButton_ = new QPushButton(T("StreamGuard.BleepSelection"), this);
	freezeButton_ = new QPushButton(T("StreamGuard.FreezeSelection"), this);
	undoButton_ = new QPushButton(T("StreamGuard.Undo"), this);
	redoButton_ = new QPushButton(T("StreamGuard.Redo"), this);
	refillButton_ = new QPushButton(T("StreamGuard.Refill"), this);
	refillButton_->setToolTip(T("StreamGuard.Refill.Tip"));
	panicButton_ = new QPushButton(T("StreamGuard.Panic"), this);
	panicButton_->setStyleSheet("QPushButton { background: #a02020; color: white; font-weight: bold; }");
	for (QPushButton *b : {cutButton_, muteButton_, bleepButton_, freezeButton_, undoButton_, redoButton_, refillButton_})
		edit->addWidget(b);
	edit->addStretch();
	edit->addWidget(panicButton_);
	root->addLayout(edit);

	auto *lists = new QHBoxLayout;
	auto *flagsBox = new QGroupBox(T("StreamGuard.Flags"), this);
	auto *fl = new QVBoxLayout(flagsBox);
	flagList_ = new QListWidget(flagsBox);
	flagList_->setMaximumHeight(90);
	fl->addWidget(flagList_);
	auto *fb = new QHBoxLayout;
	const struct {
		const char *key;
		FlagDecision d;
	} decisions[] = {{"StreamGuard.Flag.Allow", FlagDecision::Allow},
			 {"StreamGuard.Flag.Cut", FlagDecision::Cut},
			 {"StreamGuard.Flag.Mute", FlagDecision::Mute},
			 {"StreamGuard.Flag.Bleep", FlagDecision::Bleep}};
	for (const auto &d : decisions) {
		auto *b = new QPushButton(T(d.key), flagsBox);
		const int decision = static_cast<int>(d.d);
		connect(b, &QPushButton::clicked, this, [this, decision] { resolveSelectedFlag(decision); });
		flagButtons_ << b;
		fb->addWidget(b);
	}
	fl->addLayout(fb);
	lists->addWidget(flagsBox, 1);

	auto *editsBox = new QGroupBox(T("StreamGuard.Edits"), this);
	auto *el = new QVBoxLayout(editsBox);
	cutList_ = new QListWidget(editsBox);
	cutList_->setMaximumHeight(90);
	el->addWidget(cutList_);
	removeButton_ = new QPushButton(T("StreamGuard.RemoveCut"), editsBox);
	el->addWidget(removeButton_);
	lists->addWidget(editsBox, 1);
	root->addLayout(lists);

	auto *bottom = new QHBoxLayout;
	bottom->addWidget(new QLabel(T("StreamGuard.Delay"), this));
	delaySpin_ = new QSpinBox(this);
	delaySpin_->setRange(5, 120);
	delaySpin_->setSuffix(" s");
	delaySpin_->setValue(Controller::instance().settings().delaySeconds);
	bottom->addWidget(delaySpin_);
	auto *settingsButton = new QPushButton(T("StreamGuard.Settings"), this);
	bottom->addWidget(settingsButton);
	bottom->addStretch();
	liveButton_ = new QPushButton(this);
	bottom->addWidget(liveButton_);
	root->addLayout(bottom);

	destinations_ = new QLabel(this);
	destinations_->setWordWrap(true);
	root->addWidget(destinations_);
	message_ = new QLabel(this);
	message_->setWordWrap(true);
	root->addWidget(message_);

	connect(liveButton_, &QPushButton::clicked, this, &ModerationDock::toggleLive);
	connect(cutButton_, &QPushButton::clicked, this, &ModerationDock::cutSelection);
	connect(muteButton_, &QPushButton::clicked, this, &ModerationDock::muteSelection);
	connect(bleepButton_, &QPushButton::clicked, this, &ModerationDock::bleepSelection);
	connect(freezeButton_, &QPushButton::clicked, this, &ModerationDock::freezeSelection);
	connect(undoButton_, &QPushButton::clicked, this, &ModerationDock::undo);
	connect(redoButton_, &QPushButton::clicked, this, &ModerationDock::redo);
	connect(refillButton_, &QPushButton::clicked, this, &ModerationDock::refillDelay);
	connect(panicButton_, &QPushButton::clicked, this, &ModerationDock::panic);
	connect(removeButton_, &QPushButton::clicked, this, &ModerationDock::removeSelectedCut);
	connect(settingsButton, &QPushButton::clicked, this, &ModerationDock::openSettings);
	connect(timeline_, &TimelineWidget::selectionChanged, this, [this] {
		if (auto sel = timeline_->selection())
			previewAt(static_cast<qint64>(sel->start));
		refresh();
	});
	connect(timeline_, &TimelineWidget::hovered, this, &ModerationDock::previewAt);
	connect(delaySpin_, &QSpinBox::valueChanged, this, [](int v) {
		Controller &c = Controller::instance();
		PluginSettings s = c.settings();
		s.delaySeconds = v;
		c.setSettings(s);
	});

	auto shortcut = [this](const QKeySequence &k, void (ModerationDock::*slot)()) {
		auto *s = new QShortcut(k, this);
		s->setContext(Qt::WidgetWithChildrenShortcut);
		connect(s, &QShortcut::activated, this, slot);
	};
	shortcut(QKeySequence::Delete, &ModerationDock::cutSelection);
	shortcut(QKeySequence(Qt::Key_M), &ModerationDock::muteSelection);
	shortcut(QKeySequence(Qt::Key_B), &ModerationDock::bleepSelection);
	shortcut(QKeySequence(Qt::Key_F), &ModerationDock::freezeSelection);
	shortcut(QKeySequence::Undo, &ModerationDock::undo);
	shortcut(QKeySequence::Redo, &ModerationDock::redo);

	previewClock_.start();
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

	const bool sel = live && timeline_->selection().has_value();
	liveButton_->setText(live ? T("StreamGuard.Stop") : T("StreamGuard.GoLive"));
	delaySpin_->setEnabled(!live);
	for (QPushButton *b : {cutButton_, muteButton_, bleepButton_, freezeButton_})
		b->setEnabled(sel);
	undoButton_->setEnabled(live && s.canUndo);
	redoButton_->setEnabled(live && s.canRedo);
	refillButton_->setEnabled(live && s.effectiveDelay < s.delay);
	panicButton_->setEnabled(live);
	removeButton_->setEnabled(live && cutList_->currentItem() != nullptr);
	for (QPushButton *b : flagButtons_)
		b->setEnabled(live && flagList_->currentItem() != nullptr);

	if (!live) {
		status_->setText(T("StreamGuard.Status.Offline"));
		destinations_->clear();
		// Say why a stream ended by itself (e.g. the server was unreachable).
		const std::string reason = c.stopReason();
		if (!reason.empty() && reason != lastStopReason_) {
			lastStopReason_ = reason;
			message_->setText("<b style='color:#ff6060'>" + QString::fromStdString(reason).toHtmlEscaped() + "</b>");
		}
	} else {
		const double mb = static_cast<double>(s.bufferedBytes) / (1024.0 * 1024.0);
		QString text = QString("<b style='color:#ff5050'>&#9679; %1</b> &nbsp; %2 %3 &nbsp;|&nbsp; %4 %5 &nbsp;|&nbsp; %6 MB")
				       .arg(T("StreamGuard.Status.Live"))
				       .arg(T("StreamGuard.Status.Delay"))
				       .arg(seconds(s.delay))
				       .arg(T("StreamGuard.Status.Effective"))
				       .arg(seconds(s.effectiveDelay))
				       .arg(mb, 0, 'f', 1);
		if (s.effectiveDelay < s.delay) {
			const PluginSettings ps = c.settings();
			text += " &nbsp;<span style='color:#80c0ff'>" +
				(ps.refillMode == static_cast<int>(RefillMode::Manual) ? T("StreamGuard.Status.RefillManual")
											: T("StreamGuard.Status.Refilling")) +
				"</span>";
		}
		if (s.diskBytes)
			text += QString(" (%1 MB %2)").arg(static_cast<double>(s.diskBytes) / (1024.0 * 1024.0), 0, 'f', 1).arg(T("StreamGuard.Status.OnDisk"));
		if (s.holding)
			text += " &nbsp;<b style='color:#ffc000'>" + T("StreamGuard.Status.Holding") + "</b>";
		else if (s.stalled)
			text += " &nbsp;<b>" + T("StreamGuard.Status.Waiting") + "</b>";
		if (s.overflowed)
			text += " &nbsp;<b style='color:#ff5050'>" + T("StreamGuard.Status.Overflow") + "</b>";
		status_->setText(text);

		QStringList lines;
		for (const SinkStatus &d : c.destinations()) {
			const QString state = d.gaveUp ? T("StreamGuard.Dest.Failed")
					      : d.connected ? T("StreamGuard.Dest.Connected")
							    : T("StreamGuard.Dest.Reconnecting");
			QString line = QString("%1: %2").arg(QString::fromStdString(d.name), state);
			if (d.reconnects)
				line += QString(" (%1 %2)").arg(d.reconnects).arg(T("StreamGuard.Dest.Reconnects"));
			if (!d.connected && !d.lastError.empty())
				line += " - " + QString::fromStdString(d.lastError);
			lines << line;
		}
		const std::string asr = c.asrStatus();
		if (!asr.empty()) {
			lines << T("StreamGuard.Asr.Label") + ": " + QString::fromStdString(asr);
			const std::string heard = c.lastHeard();
			if (!heard.empty())
				lines << T("StreamGuard.Asr.Heard") + ": <i>" + QString::fromStdString(heard).toHtmlEscaped() + "</i>";
			// Words are recognised ~5-7 s after they're spoken.
			if (s.delay < 10 * kSecond)
				lines << "<b style='color:#ffc000'>" + T("StreamGuard.Asr.DelayTooShort") + "</b>";
		}
		destinations_->setText(lines.join("<br>"));
	}
	refreshFlags(s);
	refreshEdits(s);
}

void ModerationDock::refreshFlags(const EngineSnapshot &s)
{
	QStringList rows;
	std::vector<CutId> ids;
	for (const FlagView &f : s.flags) {
		const double left = static_cast<double>(f.timeLeft) / kSecond;
		rows << QString("%1  [%2]  %3  - %4")
				.arg(QString::fromStdString(f.label.empty() ? f.source : f.label))
				.arg(QString::fromStdString(f.source))
				.arg(left > 0 ? QString::number(left, 'f', 1) + "s" : T("StreamGuard.Status.Holding"))
				.arg(QString::fromUtf8(toString(f.deadlinePolicy)));
		ids.push_back(f.id);
	}
	bool same = rows.size() == flagList_->count();
	for (int i = 0; same && i < rows.size(); ++i)
		same = flagList_->item(i)->data(Qt::UserRole).toULongLong() == ids[static_cast<size_t>(i)];
	if (!same) {
		flagList_->clear();
		for (int i = 0; i < rows.size(); ++i) {
			auto *item = new QListWidgetItem(rows[i], flagList_);
			item->setData(Qt::UserRole, static_cast<qulonglong>(ids[static_cast<size_t>(i)]));
		}
		if (flagList_->count() && !flagList_->currentItem())
			flagList_->setCurrentRow(0);
	} else {
		for (int i = 0; i < rows.size(); ++i)
			flagList_->item(i)->setText(rows[i]);
	}
}

void ModerationDock::refreshEdits(const EngineSnapshot &s)
{
	// Rebuild the list only when it changed, to keep the user's selection.
	QStringList rows;
	std::vector<CutId> ids;
	for (const CutView &cv : s.cuts) {
		const Micros rel = s.liveEdge ? *s.liveEdge - cv.startPts : 0;
		QString len = cv.kind == EditKind::Insert ? "+" + seconds(cv.insertLength)
			      : cv.endPts                 ? seconds(*cv.endPts - cv.startPts)
							  : QString("...");
		QString row = QString("%1 %2 -%3 (%4)")
				      .arg(cv.locked ? QString::fromUtf8("\xF0\x9F\x94\x92") : QString::fromUtf8("\xE2\x9C\x82"))
				      .arg(kindLabel(cv))
				      .arg(seconds(rel))
				      .arg(len);
		if (cv.proc && *cv.proc != ProcState::Ready)
			row += " " + QString::fromUtf8(toString(*cv.proc));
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

void ModerationDock::previewAt(qint64 t)
{
	Controller &c = Controller::instance();
	if (!c.isActive())
		return;
	// Decoding a GOP is cheap but not free: at most ~8 previews a second.
	if (previewClock_.elapsed() < 120)
		return;
	previewClock_.restart();
	const std::vector<Packet> gop = c.engine().previewGop(t);
	if (gop.empty())
		return;
	const StreamMedia m = c.media();
	av::Image img;
	std::string err;
	if (!av::decodePreview(m.video.codec, m.video.extradata, gop, t, preview_->width(), preview_->height(), img, err)) {
		preview_->setText(QString::fromStdString(err));
		return;
	}
	QImage q(img.rgba.data(), img.width, img.height, img.width * 4, QImage::Format_RGBA8888);
	preview_->setPixmap(QPixmap::fromImage(q.copy()));
	preview_->setToolTip(seconds(static_cast<Micros>(img.pts)));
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
		lastStopReason_.clear();
		const std::string rulesErr = c.rulesError();
		if (!rulesErr.empty())
			message_->setText(message_->text() + " " + T("StreamGuard.Msg.RulesError") + " " +
					  QString::fromStdString(rulesErr));
	}
	refresh();
}

void ModerationDock::report(const EditResult &r, const QString &what)
{
	if (r.ok())
		message_->setText(r.detail.empty() ? what : what + " " + QString::fromStdString(r.detail));
	else
		message_->setText(QString::fromUtf8(toString(r.status)) +
				  (r.detail.empty() ? QString() : ": " + QString::fromStdString(r.detail)));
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

void ModerationDock::muteSelection()
{
	auto sel = timeline_->selection();
	if (!sel)
		return;
	const EditResult r = Controller::instance().engine().addMute(*sel, kAudioTrack);
	if (r.ok())
		timeline_->clearSelection();
	report(r, T("StreamGuard.Msg.Muted"));
	refresh();
}

void ModerationDock::bleepSelection()
{
	auto sel = timeline_->selection();
	if (!sel)
		return;
	const EditResult r = Controller::instance().engine().addReplace(*sel, kAudioTrack, "bleep");
	if (r.ok())
		timeline_->clearSelection();
	report(r, T("StreamGuard.Msg.Bleeped"));
	refresh();
}

void ModerationDock::freezeSelection()
{
	auto sel = timeline_->selection();
	if (!sel)
		return;
	const EditResult r = Controller::instance().engine().addReplace(*sel, kVideoTrack, "freeze");
	if (r.ok())
		timeline_->clearSelection();
	report(r, T("StreamGuard.Msg.Frozen"));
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

void ModerationDock::refillDelay()
{
	report(Controller::instance().refill(), T("StreamGuard.Msg.Refilled"));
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

void ModerationDock::resolveSelectedFlag(int decision)
{
	auto *item = flagList_->currentItem();
	if (!item)
		return;
	const CutId id = item->data(Qt::UserRole).toULongLong();
	report(Controller::instance().engine().resolveFlag(id, static_cast<FlagDecision>(decision)),
	       T("StreamGuard.Msg.FlagResolved"));
	refresh();
}

void ModerationDock::openSettings()
{
	SettingsDialog dlg(this);
	if (dlg.exec() == QDialog::Accepted)
		message_->setText(Controller::instance().isActive() ? T("StreamGuard.Msg.SettingsNextStream")
								    : T("StreamGuard.Msg.SettingsSaved"));
	delaySpin_->setValue(Controller::instance().settings().delaySeconds);
}

} // namespace sg
