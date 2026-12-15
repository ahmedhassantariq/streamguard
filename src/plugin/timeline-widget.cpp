#include "timeline-widget.hpp"

#include <QMouseEvent>
#include <QPainter>

#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace sg {

namespace {
const QColor kBackground(30, 31, 36);
const QColor kBuffered(52, 56, 66);
const QColor kLocked(70, 40, 40);
const QColor kKeyframe(120, 126, 140);
const QColor kCut(200, 50, 50, 170);
const QColor kCutLocked(130, 30, 30, 200);
const QColor kMute(230, 160, 40, 160);
const QColor kReplace(150, 90, 220, 160);
const QColor kFailed(110, 110, 110, 180);
const QColor kInsert(80, 200, 200);
const QColor kFlag(255, 200, 0, 90);
const QColor kSelection(70, 140, 255, 110);
const QColor kOnAir(255, 70, 70);
const QColor kLive(80, 210, 120);
constexpr int kRulerHeight = 18;
} // namespace

TimelineWidget::TimelineWidget(QWidget *parent) : QWidget(parent)
{
	setMouseTracking(true);
	setCursor(Qt::IBeamCursor);
	setFocusPolicy(Qt::ClickFocus);
}

void TimelineWidget::setSnapshot(const EngineSnapshot &s)
{
	snap_ = s;
	if (s.liveEdge) {
		// Show the whole delay window plus a little context on each side.
		viewEnd_ = *s.liveEdge + kSecond;
		viewStart_ = *s.liveEdge - std::max(s.delay, s.effectiveDelay) - 3 * kSecond;
	}
	// Drop selections that have scrolled into broadcast territory.
	if (selection_ && s.onAir && selection_->end <= *s.onAir) {
		selection_.reset();
		emit selectionChanged();
	}
	update();
}

void TimelineWidget::clearSelection()
{
	selection_.reset();
	emit selectionChanged();
	update();
}

double TimelineWidget::xFor(Micros t) const
{
	const double span = static_cast<double>(std::max<Micros>(viewEnd_ - viewStart_, 1));
	return static_cast<double>(t - viewStart_) / span * width();
}

Micros TimelineWidget::timeAt(double x) const
{
	const double span = static_cast<double>(viewEnd_ - viewStart_);
	return viewStart_ + static_cast<Micros>(x / std::max(1, width()) * span);
}

Micros TimelineWidget::snapToKeyframe(Micros t) const
{
	Micros best = t;
	Micros bestDist = -1;
	for (const KeyPoint &k : snap_.keyframes) {
		const Micros d = std::llabs(k.pts - t);
		if (bestDist < 0 || d < bestDist) {
			best = k.pts;
			bestDist = d;
		}
	}
	return best;
}

void TimelineWidget::updateDrag(double x, bool freePlacement)
{
	Micros t = timeAt(x);
	Micros a = dragAnchor_;
	if (!freePlacement) {
		t = snapToKeyframe(t);
		a = snapToKeyframe(a);
	}
	selection_ = TimeRange{std::min(a, t), std::max(a, t)};
	if (selection_->empty())
		selection_.reset();
	emit selectionChanged();
	update();
}

void TimelineWidget::mousePressEvent(QMouseEvent *e)
{
	if (e->button() != Qt::LeftButton || !snap_.running)
		return;
	dragging_ = true;
	dragAnchor_ = timeAt(e->position().x());
	updateDrag(e->position().x(), e->modifiers().testFlag(Qt::ShiftModifier));
}

void TimelineWidget::mouseMoveEvent(QMouseEvent *e)
{
	if (dragging_)
		updateDrag(e->position().x(), e->modifiers().testFlag(Qt::ShiftModifier));
	if (snap_.running && snap_.oldest && snap_.liveEdge) {
		const Micros t = timeAt(e->position().x());
		if (t >= *snap_.oldest && t <= *snap_.liveEdge)
			emit hovered(static_cast<qint64>(t));
	}
}

void TimelineWidget::mouseReleaseEvent(QMouseEvent *e)
{
	if (e->button() == Qt::LeftButton && dragging_) {
		dragging_ = false;
		updateDrag(e->position().x(), e->modifiers().testFlag(Qt::ShiftModifier));
	}
}

void TimelineWidget::paintEvent(QPaintEvent *)
{
	QPainter p(this);
	p.setRenderHint(QPainter::Antialiasing, false);
	const int h = height();
	const int trackTop = kRulerHeight;
	const int trackH = h - kRulerHeight;
	p.fillRect(rect(), kBackground);

	if (!snap_.running || !snap_.liveEdge) {
		p.setPen(Qt::gray);
		p.drawText(rect(), Qt::AlignCenter, tr("Not live. Start a delayed stream to moderate it."));
		return;
	}

	auto band = [&](Micros a, Micros b, const QColor &c, int top, int height) {
		const double x0 = std::clamp(xFor(a), 0.0, static_cast<double>(width()));
		const double x1 = std::clamp(xFor(b), 0.0, static_cast<double>(width()));
		if (x1 > x0)
			p.fillRect(QRectF(x0, top, x1 - x0, height), c);
	};

	// Buffered content, and the part that can no longer be edited.
	if (snap_.oldest)
		band(*snap_.oldest, *snap_.liveEdge, kBuffered, trackTop, trackH);
	if (snap_.onAir) {
		const Micros lockEnd = snap_.editableFrom.value_or(*snap_.liveEdge);
		band(viewStart_, lockEnd, kLocked, trackTop, trackH);
	}

	// Keyframes = possible cut points.
	p.setPen(kKeyframe);
	for (const KeyPoint &k : snap_.keyframes) {
		const double x = xFor(k.pts);
		p.drawLine(QPointF(x, trackTop), QPointF(x, trackTop + 6));
	}

	// Edits, by kind. Audio-only edits use the lower half of the track.
	for (const CutView &c : snap_.cuts) {
		if (c.kind == EditKind::Insert) {
			const double x = xFor(c.startPts);
			p.setPen(QPen(kInsert, 2, Qt::DashLine));
			p.drawLine(QPointF(x, trackTop), QPointF(x, h));
			p.drawText(QPointF(x + 3, trackTop + 12),
				   tr("+%1s").arg(static_cast<double>(c.insertLength) / kSecond, 0, 'f', 1));
			continue;
		}
		const Micros end = c.endPts.value_or(std::max(c.requested.end, *snap_.liveEdge));
		QColor color = kCut;
		QString label = tr("CUT");
		if (c.kind == EditKind::Mute) {
			color = kMute;
			label = c.tracks == kVideoTrack ? tr("FREEZE") : c.tracks == kAudioTrack ? tr("MUTE") : tr("MUTE+FREEZE");
		} else if (c.kind == EditKind::Replace) {
			color = c.proc == ProcState::Failed ? kFailed : kReplace;
			label = QString::fromStdString(c.effect).toUpper();
			if (c.proc && *c.proc != ProcState::Ready)
				label += " (" + QString::fromUtf8(toString(*c.proc)) + ")";
		}
		if (c.locked)
			color = color.darker(160);
		const bool audioOnly = c.tracks == kAudioTrack && c.kind != EditKind::Cut;
		const int top = audioOnly ? trackTop + 8 + (trackH - 8) / 2 : trackTop + 8;
		const int height = audioOnly ? (trackH - 8) / 2 : trackH - 8;
		const Micros start = audioOnly && c.kind == EditKind::Mute ? c.requested.start : c.startPts;
		const Micros stop = audioOnly && c.kind == EditKind::Mute ? c.requested.end : end;
		band(start, stop, color, top, height);
		p.setPen(Qt::white);
		p.drawText(QRectF(xFor(start) + 3, top + 2, 160, 16), Qt::AlignLeft, label);
	}

	// Flags awaiting a decision.
	for (const FlagView &f : snap_.flags) {
		const Micros end = f.endPts.value_or(std::max(f.requested.end, *snap_.liveEdge));
		band(f.startPts, end, kFlag, trackTop, trackH);
		p.setPen(QColor(255, 220, 80));
		const double secs = static_cast<double>(f.timeLeft) / kSecond;
		p.drawText(QRectF(xFor(f.startPts) + 3, trackTop + trackH - 18, 200, 16), Qt::AlignLeft,
			   QString("? %1  %2s").arg(QString::fromStdString(f.label)).arg(std::max(0.0, secs), 0, 'f', 1));
	}

	if (selection_)
		band(selection_->start, selection_->end, kSelection, trackTop, trackH);

	// Ruler: seconds relative to live.
	p.setPen(QColor(160, 160, 170));
	const Micros live = *snap_.liveEdge;
	for (Micros rel = 0; rel <= std::max(snap_.delay, snap_.effectiveDelay) + 3 * kSecond; rel += 5 * kSecond) {
		const double x = xFor(live - rel);
		p.drawLine(QPointF(x, kRulerHeight - 5), QPointF(x, kRulerHeight));
		p.drawText(QPointF(x + 2, 12), rel == 0 ? tr("live") : QString("-%1s").arg(rel / kSecond));
	}

	// On-air and live markers.
	if (snap_.onAir) {
		const double x = xFor(*snap_.onAir);
		p.setPen(QPen(kOnAir, 2));
		p.drawLine(QPointF(x, trackTop), QPointF(x, h));
		p.drawText(QPointF(x + 4, h - 4), tr("ON AIR"));
	}
	p.setPen(QPen(kLive, 2));
	const double xl = xFor(live);
	p.drawLine(QPointF(xl, trackTop), QPointF(xl, h));
}

} // namespace sg
