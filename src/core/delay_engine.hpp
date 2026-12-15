#pragma once

#include "clock.hpp"
#include "edit_list.hpp"
#include "packet_buffer.hpp"
#include "processing.hpp"
#include "types.hpp"

#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace sg {

// What happens when a Replace edit's processing misses its broadcast time.
enum class FailSafe : std::uint8_t {
	Drop,        // suppress the masked tracks (silence / frozen picture)
	Hold,        // stall the output up to maxHold, then Drop
	AirOriginal, // send the unprocessed content (least safe)
};

// What happens when a flag awaiting approval reaches its broadcast time.
enum class GatePolicy : std::uint8_t {
	Cut,   // remove the flagged range (audio and video)
	Mute,  // silence the flagged words, keep the picture
	Hold,  // stall the output (extends the delay) up to maxHold, then Cut
	Allow, // air it unchanged
};

// The streamer's (or a rule's) verdict on a flag.
enum class FlagDecision : std::uint8_t { Allow, Cut, Mute, Bleep };

// What raising a flag does immediately.
enum class FlagAction : std::uint8_t {
	Review, // hold it for approval (a gate); `deadlinePolicy` applies if unanswered
	Cut,
	Mute,
	Bleep,
};

enum class OverflowPolicy : std::uint8_t {
	StopOutput, // report overflow; the output stops (nothing unreviewed airs)
	DropOldest, // discard the oldest GOP(s) unaired (viewers see a skip)
};

// How the delay used up by cuts is won back (filler: a held frame + silence).
enum class RefillMode : std::uint8_t {
	Manual,  // only when asked (refill())
	AtCut,   // hold the picture where the content was removed, for as long
	         // as was removed: the delay never shrinks
	Gradual, // short holds spread out over time until the delay is back
};

const char *toString(GatePolicy p);
const char *toString(FailSafe f);

struct EngineConfig {
	Micros delay = 30 * kSecond;               // 5..120 s
	Micros commitGuard = 250 * kMillisecond;   // edits must start this far ahead of air
	Micros minEffectiveDelay = 2 * kSecond;    // cuts may not eat the delay below this

	FailSafe processingFailSafe = FailSafe::Drop;
	GatePolicy defaultGatePolicy = GatePolicy::Cut;
	Micros maxHold = 10 * kSecond;             // longest a Hold may stall

	// One encoded frame of silence for the live audio encoder (AAC). When set,
	// mutes air silence instead of an audio gap and refills include sound.
	std::vector<std::uint8_t> silentAudioFrame;
	Micros audioFrameDuration = 21'333;        // 1024 samples at 48 kHz

	// Memory: keep at most ramLimitBytes of payload in RAM and spill the
	// rest to spillDir (0 / empty = RAM only). maxBufferBytes caps RAM+disk.
	std::size_t ramLimitBytes = 0;
	std::string spillDir;
	std::size_t maxBufferBytes = 0;            // 0 = unlimited
	OverflowPolicy overflow = OverflowPolicy::StopOutput;

	RefillMode refillMode = RefillMode::Manual;
	Micros refillChunk = 500 * kMillisecond;   // Gradual: length of each hold
	Micros refillInterval = 5 * kSecond;       // Gradual: time between holds

	static constexpr Micros kMinDelay = 5 * kSecond;
	static constexpr Micros kMaxDelay = 120 * kSecond;
};

enum class EditStatus {
	Ok,
	NotRunning,       // nothing buffered yet
	EmptyRange,
	AlreadyBroadcast, // the range (or the edit being undone) has reached air
	DelayExhausted,   // would leave less than minEffectiveDelay of delay
	NothingToDo,
	InvalidReplacement, // processor output rejected (see validateReplacement)
	TooLate,          // processing finished after its deadline
};

const char *toString(EditStatus s);

struct EditResult {
	EditResult() = default;
	EditResult(EditStatus s, CutId cut = 0, Micros start = 0) : status(s), id(cut), startPts(start) {}

	EditStatus status = EditStatus::Ok;
	CutId id = 0;
	Micros startPts = 0;                 // effective (snapped) range
	std::optional<Micros> endPts;
	std::string detail;
	bool ok() const { return status == EditStatus::Ok; }
};

enum class ProcState : std::uint8_t { WaitingForEnd, Queued, Processing, Ready, Failed };
const char *toString(ProcState s);

struct CutView {
	CutId id = 0;
	EditKind kind = EditKind::Cut;
	std::uint8_t tracks = kBothTracks;
	std::string effect;
	TimeRange requested;
	Micros startPts = 0;
	std::optional<Micros> endPts;
	Micros insertLength = 0;
	bool locked = false; // started going through the scheduler; can't be undone
	std::optional<ProcState> proc; // Replace edits
};

// A flag awaiting the streamer's decision.
struct FlagView {
	CutId id = 0;
	TimeRange requested;
	Micros startPts = 0;
	std::optional<Micros> endPts;
	std::string source;
	std::string label;
	float confidence = 1.0f;
	GatePolicy deadlinePolicy = GatePolicy::Cut;
	Micros timeLeft = 0;  // until it reaches air (<= 0: holding the output)
};

// Everything the UI needs, copied out under the lock.
struct EngineSnapshot {
	bool running = false;
	Micros delay = 0;
	Micros effectiveDelay = 0; // delay - removed + inserted + held
	Micros heldExtra = 0;      // delay added by holds
	Micros refillPending = 0;  // automatic filler scheduled but not aired yet
	std::optional<Micros> liveEdge;    // newest captured pts
	std::optional<Micros> oldest;      // oldest buffered pts
	std::optional<Micros> onAir;       // input pts of the last packet sent/dropped
	std::optional<Micros> editableFrom;// earliest pts a new edit may start at
	std::vector<KeyPoint> keyframes;
	std::vector<CutView> cuts;         // every active edit (all kinds)
	std::vector<FlagView> flags;
	bool canUndo = false;
	bool canRedo = false;
	std::size_t bufferedBytes = 0;
	std::size_t ramBytes = 0;
	std::uint64_t diskBytes = 0;
	std::size_t bufferedPackets = 0;
	std::uint64_t emittedPackets = 0;
	std::uint64_t droppedPackets = 0;
	std::uint64_t fillerPackets = 0;
	bool stalled = false;
	bool holding = false;   // stalled on purpose (Hold policy / pending approval)
	bool overflowed = false;
};

struct Flag {
	TimeRange range;
	FlagAction action = FlagAction::Review;
	std::optional<GatePolicy> deadlinePolicy; // default: EngineConfig::defaultGatePolicy
	std::string source; // e.g. "keyword", "asr", "manual"
	std::string label;  // e.g. the matched word
	float confidence = 1.0f;
};

// The delay line and output scheduler.
//
//  * push() is fed by the encoder thread with packets in OBS' interleaved order.
//  * poll() is called by the sender thread; it returns the packets whose
//    broadcast time has come, with timestamps rewritten onto a continuous
//    output timeline (time removed by cuts is subtracted, identically for
//    audio and video, so A/V sync is preserved and the viewer never sees a
//    gap - the stream simply catches up by the removed duration).
//  * Edits (cut, mute, replace, insert), flags and undo/redo come from the
//    UI, hotkeys or the moderation pipeline at any time. Anything that would
//    touch content already sent (or about to be, see commitGuard) is refused,
//    so a modification can never be half-applied on air.
//  * Content under an unresolved flag or an unfinished Replace is never sent
//    unprocessed: the scheduler holds it, and when its broadcast time comes
//    applies the configured fail-safe.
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
	// Suppress tracks in place: audio-only mutes are exact to the audio frame;
	// anything with video is snapped to keyframes (video freezes).
	EditResult addMute(TimeRange range, std::uint8_t tracks = kAudioTrack);
	// Replace tracks with a processor's output for `effect` (see takeJobs).
	EditResult addReplace(TimeRange range, std::uint8_t tracks, std::string effect);
	// Restore delay used up by cuts by inserting filler (default: a frozen
	// picture plus silence) at the next editable keyframe. Without a
	// duration, refills the whole deficit.
	EditResult refill(std::optional<Micros> duration = std::nullopt);
	// Emergency: cut the most recent `seconds` of captured content.
	EditResult cutLast(Micros duration);
	EditResult removeCut(CutId id); // any edit kind
	EditResult undo();
	EditResult redo();

	// Moderation events.
	EditResult raiseFlag(const Flag &f);
	EditResult resolveFlag(CutId id, FlagDecision d);

	// Processing for Replace edits: jobs whose range is complete, each handed
	// out once. Report the result (or failure) with completeJob/failJob.
	std::vector<ProcessingJob> takeJobs();
	EditResult completeJob(CutId id, std::vector<Packet> replacement);
	void failJob(CutId id);

	void setFillerProvider(FillerProvider p);

	// Buffered video of the GOP containing `t` (keyframe first, decode order,
	// payloads loaded), for previews.
	std::vector<Packet> previewGop(Micros t);

	EngineSnapshot snapshot() const;
	EngineConfig config() const;

private:
	enum class Verdict { Keep, Drop, Pending };
	enum class Blocker { None, Gate, Replace };
	struct Decision {
		Verdict verdict;
		Micros shift = 0;
		Blocker blocker = Blocker::None;
		CutId blockerId = 0;
		bool silence = false; // keep, but with the silent audio frame
	};
	struct Gate {
		Edit range; // start/end/requested
		GatePolicy policy = GatePolicy::Cut;
		std::string source, label;
		float confidence = 1.0f;
	};
	struct Replace {
		ProcState state = ProcState::WaitingForEnd;
		bool spliced = false;
		bool airOriginal = false; // failed with FailSafe::AirOriginal
		std::vector<Packet> replacement;
		std::vector<Packet> originals;
	};

	Decision classify(const Packet &p) const;
	// Net shift a packet at input time `t` on one track would get, skipping
	// insert `exclude`. If t lies inside a cut, it moves to the cut's end
	// (returned as .second).
	std::pair<Micros, Micros> shiftAt(Micros t, bool video, CutId exclude) const;
	bool editableEdit(const Edit &e) const;
	bool editable(const KeyPoint &k) const;
	bool consumedBefore(const KeyPoint &k) const; // nothing at/after k sent
	void markConsumed(const Packet &p);
	Micros netRemoved(const std::vector<Interval> &ivs, const std::vector<Edit> &ins) const;
	bool fitsDelayBudget(const std::vector<Interval> &ivs, const std::vector<Edit> &ins) const;
	Micros effectiveDelayLocked() const;
	void refreshIntervals();
	void syncReplacements();
	void retirePassed();
	void forgetEdit(CutId id);
	std::optional<Micros> editableFromLocked() const;
	Micros dueOf(Micros outTs) const { return anchorWall_ + cfg_.delay + outTs; }

	struct Snapped {
		KeyPoint start;
		std::optional<KeyPoint> end;
		TimeRange requested;
	};
	std::optional<Snapped> snap(TimeRange range, EditStatus &why) const;
	EditResult addEditLocked(Edit e, bool checkBudget);
	EditResult addCutLocked(TimeRange range);
	EditResult addMuteLocked(TimeRange range, std::uint8_t tracks);
	EditResult addReplaceLocked(TimeRange range, std::uint8_t tracks, std::string effect);
	EditResult toggleChecked(bool undoing);
	void cleanupForgotten();

	bool deadline(const Decision &d, Micros now); // true if resolved
	EditResult applyGate(std::map<CutId, Gate>::iterator it, FlagDecision d, bool atDeadline);
	void generateFiller(const Edit &ins);
	void maybeGenerateFiller(const Packet &p);
	void enforceOverflow();
	void autoRefill(Micros now);
	std::optional<KeyPoint> freeKeyframe(Micros from) const; // editable, outside cuts/gates

	mutable std::mutex mu_;
	const Clock &clock_;
	EngineConfig cfg_;
	std::shared_ptr<const std::vector<std::uint8_t>> silent_;

	PacketBuffer buffer_;
	EditList edits_;
	std::vector<Interval> intervals_; // cache of edits_.merged()
	std::vector<Edit> inserts_;       // active Insert edits, sorted
	std::vector<Edit> overlays_;      // active Mute/Replace edits
	std::map<CutId, Gate> gates_;
	std::map<CutId, Replace> replace_;
	std::set<CutId> filled_;          // inserts whose filler is queued
	std::map<CutId, CutId> autoForCut_; // automatic insert -> the cut it refills
	std::set<CutId> noRefillCuts_;    // cuts whose end aired before a refill fit
	Micros lastAutoRefill_ = kNegInf;
	std::deque<Packet> filler_;       // output-timeline packets awaiting air
	FillerProvider filler_provider_;
	CutId nextGateId_ = 1ull << 40;   // distinct from edit ids

	bool anchored_ = false;
	Micros anchorWall_ = 0; // wall clock when the first packet was accepted
	Micros anchorTs_ = 0;   // its schedule timestamp

	Micros consumedVideoDts_ = kNegInf; // newest video dts sent or dropped
	Micros consumedAudioPts_ = kNegInf; // newest audio pts sent or dropped
	Micros consumedPts_ = kNegInf;      // newest pts of anything sent or dropped
	Micros retiredShift_ = 0;           // net removed time of edits fully behind us
	Micros heldExtra_ = 0;
	std::optional<Micros> holdSince_;   // wall time a hold started
	bool sawAudio_ = false;
	std::set<std::pair<int, int>> tracksSeen_;
	std::optional<Packet> lastKeyframe_;
	Micros lastPushedVideoDts_ = kNegInf;
	Micros frameInterval_ = 0;
	Micros reorderDelay_ = 0;

	std::uint64_t emitted_ = 0;
	std::uint64_t dropped_ = 0;
	std::uint64_t fillerEmitted_ = 0;
	bool stalled_ = false;
	bool holding_ = false;
	bool overflowed_ = false;
};

} // namespace sg
