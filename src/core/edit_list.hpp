#pragma once

#include "types.hpp"

#include <functional>
#include <map>
#include <optional>
#include <set>
#include <vector>

namespace sg {

// A non-destructive removal of everything between two keyframes. The buffered
// packets are never touched; the scheduler consults the active cuts when a
// packet reaches the front of the queue.
struct Cut {
	CutId id = 0;
	TimeRange requested;          // what the user selected
	KeyPoint start;               // snapped: keyframe at/before requested.start
	std::optional<KeyPoint> end;  // snapped: keyframe at/after requested.end,
	                              // unknown until that keyframe has arrived
};

// Union of overlapping active cuts, as the scheduler sees them.
struct Interval {
	KeyPoint start;
	std::optional<KeyPoint> end;
	std::vector<CutId> ids;
	// Presentation time up to which content is certainly removed. Equals
	// end->pts once the end is known; before that it is the furthest
	// requested end (the end keyframe can only come at or after it).
	Micros knownEndPts = 0;
	// Timeline time removed (identical for audio and video, which is what
	// keeps them in sync): both edges are keyframe presentation times.
	Micros length() const { return end ? end->pts - start.pts : 0; }
};

// Active cuts plus an undo/redo history of add/remove commands.
// Validation (is this still editable?) is the DelayEngine's job.
class EditList {
public:
	enum class Op { Add, Remove };
	struct Command {
		Op op;
		CutId id;
	};

	CutId add(Cut c);    // assigns c.id, activates, records history
	bool remove(CutId id); // deactivates, records history

	std::optional<Command> undoTop() const;
	std::optional<Command> redoTop() const;
	void undo(); // caller must have validated undoTop()
	void redo(); // caller must have validated redoTop()
	bool canUndo() const { return cursor_ > 0; }
	bool canRedo() const { return cursor_ < history_.size(); }

	const Cut *find(CutId id) const;
	bool isActive(CutId id) const { return active_.count(id) != 0; }
	std::vector<Cut> activeCuts() const;

	// Fill in end keyframes once they exist. Returns true if anything changed.
	bool resolveEnds(const std::function<std::optional<KeyPoint>(Micros)> &keyframeAtOrAfter);

	// Active cuts merged into sorted, non-overlapping intervals.
	std::vector<Interval> merged() const;

	// Permanently forget cuts (they are fully on air / fully dropped) and every
	// history entry that mentions them.
	void forget(const std::vector<CutId> &ids);
	// Forget inactive cuts for which pred(cut) is true (e.g. can never be
	// re-applied because their start has been broadcast).
	void forgetInactiveIf(const std::function<bool(const Cut &)> &pred);

	void clear();

private:
	void apply(const Command &c, bool forward);

	std::map<CutId, Cut> cuts_;   // every cut referenced by history or active
	std::set<CutId> active_;
	std::vector<Command> history_;
	std::size_t cursor_ = 0;      // history_[0..cursor_) are applied
	CutId nextId_ = 1;
};

} // namespace sg
