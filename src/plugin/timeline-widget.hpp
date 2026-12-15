#pragma once

#include "core/delay_engine.hpp"

#include <QWidget>

#include <optional>

namespace sg {

// Scrolling view of the delay buffer on the capture timeline:
//   left = oldest buffered content (about to go on air), right = live.
// Drag to select a range; the selection snaps to keyframes (hold Shift to
// place it freely; the engine will still snap outward when cutting).
class TimelineWidget : public QWidget {
	Q_OBJECT

public:
	explicit TimelineWidget(QWidget *parent = nullptr);

	void setSnapshot(const EngineSnapshot &s);
	std::optional<TimeRange> selection() const { return selection_; }
	void clearSelection();

	QSize sizeHint() const override { return {480, 120}; }
	QSize minimumSizeHint() const override { return {240, 90}; }

signals:
	void selectionChanged();
	// The pointer is over buffered content at input time `t` (for previews).
	void hovered(qint64 t);

protected:
	void paintEvent(QPaintEvent *) override;
	void mousePressEvent(QMouseEvent *e) override;
	void mouseMoveEvent(QMouseEvent *e) override;
	void mouseReleaseEvent(QMouseEvent *e) override;

private:
	double xFor(Micros t) const;
	Micros timeAt(double x) const;
	Micros snapToKeyframe(Micros t) const;
	void updateDrag(double x, bool freePlacement);

	EngineSnapshot snap_;
	Micros viewStart_ = 0;
	Micros viewEnd_ = 1;
	bool dragging_ = false;
	Micros dragAnchor_ = 0;
	std::optional<TimeRange> selection_;
};

} // namespace sg
