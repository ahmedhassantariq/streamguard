#pragma once

#include "clock.hpp"
#include "edit_list.hpp"
#include "packet_buffer.hpp"
#include "types.hpp"

#include <mutex>
#include <string>
#include <vector>

namespace sg {

struct EngineConfig {
	Micros delay = 30 * kSecond;               // 5..120 s
	Micros commitGuard = 250 * kMillisecond;   // edits must start this far ahead of air
	Micros minEffectiveDelay = 2 * kSecond;    // cuts may not eat the delay below this

	static constexpr Micros kMinDelay = 5 * kSecond;
	static constexpr Micros kMaxDelay = 120 * kSecond;
};

enum class EditStatus {
	Ok,
	NotRunning,       // nothing buffered yet
	EmptyRange,
	AlreadyBroadcast, // the range (or the cut being undone) has reached air
	DelayExhausted,   // would leave less than minEffectiveDelay of delay
	NothingToDo,
};

const char *toString(EditStatus s);

struct EditResult {
	EditResult() = default;
	EditResult(EditStatus s, CutId cut = 0, Micros start = 0) : status(s), id(cut), startPts(start) {}

	EditStatus status = EditStatus::Ok;
	CutId id = 0;
	Micros startPts = 0;                 // effective (snapped) range
	std::optional<Micros> endPts;
	bool ok() const { return status == EditStatus::Ok; }
};

struct CutView {
	CutId id = 0;
	TimeRange requested;
	Micros startPts = 0;
	std::optional<Micros> endPts;
	bool locked = false; // started going through the scheduler; can't be undone
};

// Everything the UI needs, copied out under the lock.
struct EngineSnapshot {
	bool running = false;
	Micros delay = 0;
	Micros effectiveDelay = 0; // delay minus time removed by cuts
	std::optional<Micros> liveEdge;    // newest captured pts
	std::optional<Micros> oldest;      // oldest buffered pts
	std::optional<Micros> onAir;       // input pts of the last packet sent/dropped
	std::optional<Micros> editableFrom;// earliest pts a new cut may start at
	std::vector<KeyPoint> keyframes;
	std::vector<CutView> cuts;
	bool canUndo = false;
	bool canRedo = false;
	std::size_t bufferedBytes = 0;
	std::size_t bufferedPackets = 0;
	std::uint64_t emittedPackets = 0;
	std::uint64_t droppedPackets = 0;
	bool stalled = false;
};

// The delay line and output scheduler.
//
//  * push() is fed by the encoder thread with packets in OBS' interleaved order.
//  * poll() is called by the sender thread; it returns the packets whose
//    broadcast time has come, with timestamps rewritten onto a continuous
//    output timeline (time removed by cuts is subtracted, identically for
//    audio and video, so A/V sync is preserved and the viewer never sees a
//    gap - the stream simply catches up by the removed duration).
//  * addCut()/undo()/redo() come from the UI or hotkeys at any time. Anything
//    that would touch content already sent (or about to be, see commitGuard)
//    is refused, so a modification can never be half-applied on air.
//
// Thread-safe: every public method takes the internal mutex.
class DelayEngine {
public:
	DelayEngine(EngineConfig cfg, const Clock &clock);

	// Clears all state; call before each stream. Delay is clamped to 5..120 s.
	void reset(EngineConfig cfg);
	void reset();

	void push(Packet p);
	std::vector<Packet> poll();

	// Remove [range) of the input timeline (snapped outward to keyframes,
	// or inward at the start if the outward keyframe is already committed).
	EditResult addCut(TimeRange range);
	// Emergency: cut the most recent `seconds` of captured content.
	EditResult cutLast(Micros duration);
	EditResult removeCut(CutId id);
	EditResult undo();
	EditResult redo();

	EngineSnapshot snapshot() const;
	EngineConfig config() const;

private:
	enum class Verdict { Keep, Drop, Pending };
	struct Decision {
		Verdict verdict;
		Micros shift;
	};

	Decision classify(const Packet &p) const;
	bool editable(const KeyPoint &k) const;
	void markConsumed(const Packet &p);
	Micros removedTotal(const std::vector<Interval> &ivs) const;
	bool fitsDelayBudget(const std::vector<Interval> &ivs) const;
	void refreshIntervals();
	void retirePassed();
	std::optional<Micros> editableFromLocked() const;

	mutable std::mutex mu_;
	const Clock &clock_;
	EngineConfig cfg_;

	PacketBuffer buffer_;
	EditList edits_;
	std::vector<Interval> intervals_; // cache of edits_.merged()

	bool anchored_ = false;
	Micros anchorWall_ = 0; // wall clock when the first packet was accepted
	Micros anchorTs_ = 0;   // its schedule timestamp

	Micros consumedVideoDts_ = kNegInf; // newest video dts sent or dropped
	Micros consumedAudioPts_ = kNegInf; // newest audio pts sent or dropped
	Micros consumedPts_ = kNegInf;      // newest pts of anything sent or dropped
	Micros retiredShift_ = 0;           // removed time of cuts fully behind us
	bool sawAudio_ = false;

	std::uint64_t emitted_ = 0;
	std::uint64_t dropped_ = 0;
	bool stalled_ = false;
};

} // namespace sg
