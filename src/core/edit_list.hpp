#pragma once

#include "types.hpp"

#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace sg {

// What an edit does to the content in its range.
enum class EditKind : std::uint8_t {
	Cut,     // remove audio and video; later content moves up (uses delay)
	Mute,    // suppress the masked tracks in place: audio becomes silence,
	         // video freezes on the last frame. No time is removed.
	Replace, // swap the masked tracks for processed packets (bleep, freeze,
	         // ...) produced by a processor; gated until the result is ready
	Insert,  // add `insertLength` of filler at `start` (refills the delay)
};

const char *toString(EditKind k);

// A non-destructive edit. The buffered packets are never touched by Cut and
// Mute: the scheduler consults the active edits when a packet reaches the
// front of the queue. Replace splices its processed packets into the buffer
// once they are ready (and back out on undo).
struct Edit {
	CutId id = 0;
	EditKind kind = EditKind::Cut;
	std::uint8_t tracks = kBothTracks; // Mute / Replace
	TimeRange requested;          // what the user selected
	KeyPoint start;               // snapped: keyframe at/before requested.start
	std::optional<KeyPoint> end;  // snapped: keyframe at/after requested.end,
	                              // unknown until that keyframe has arrived
	std::string effect;           // Replace: processor effect name
	Micros insertLength = 0;      // Insert: filler duration

	// Range a packet of type `t` is affected in. Audio-only mutes use the
	// exact requested range (audio frames are independent); everything else
	// uses keyframe boundaries (video by dts, audio by pts).
	bool covers(const Packet &p) const;
};
using Cut = Edit; // v0.1 name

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
	// Edits the engine makes on its own (automatic refills): active like any
	// other, but outside the undo/redo history.
	CutId addSilent(Cut c);
	bool removeSilent(CutId id);

	std::optional<Command> undoTop() const;
	std::optional<Command> redoTop() const;
	void undo(); // caller must have validated undoTop()
	void redo(); // caller must have validated redoTop()
	bool canUndo() const { return cursor_ > 0; }
	bool canRedo() const { return cursor_ < history_.size(); }

	const Cut *find(CutId id) const;
	bool isActive(CutId id) const { return active_.count(id) != 0; }
	std::vector<Cut> activeCuts() const; // every active edit, any kind
	std::vector<Edit> activeOfKind(EditKind k) const;

	// Fill in end keyframes once they exist. Returns true if anything changed.
	bool resolveEnds(const std::function<std::optional<KeyPoint>(Micros)> &keyframeAtOrAfter);

	// Active Cut edits merged into sorted, non-overlapping intervals.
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
