#include "delay_engine.hpp"

#include <algorithm>

namespace sg {

const char *toString(EditStatus s)
{
	switch (s) {
	case EditStatus::Ok: return "OK";
	case EditStatus::NotRunning: return "Nothing is buffered yet";
	case EditStatus::EmptyRange: return "The selection is empty";
	case EditStatus::AlreadyBroadcast: return "That content has already been broadcast";
	case EditStatus::DelayExhausted: return "Not enough delay left for this cut";
	case EditStatus::NothingToDo: return "Nothing to do";
	}
	return "?";
}

namespace {
EngineConfig clamp(EngineConfig c)
{
	c.delay = std::clamp(c.delay, EngineConfig::kMinDelay, EngineConfig::kMaxDelay);
	c.commitGuard = std::max<Micros>(c.commitGuard, 0);
	c.minEffectiveDelay = std::clamp<Micros>(c.minEffectiveDelay, 0, c.delay);
	return c;
}
} // namespace

DelayEngine::DelayEngine(EngineConfig cfg, const Clock &clock) : clock_(clock), cfg_(clamp(cfg)) {}

void DelayEngine::reset(EngineConfig cfg)
{
	std::lock_guard lk(mu_);
	cfg_ = clamp(cfg);
	buffer_.clear();
	edits_.clear();
	intervals_.clear();
	anchored_ = false;
	anchorWall_ = anchorTs_ = 0;
	consumedVideoDts_ = consumedAudioPts_ = consumedPts_ = kNegInf;
	retiredShift_ = 0;
	sawAudio_ = false;
	emitted_ = dropped_ = 0;
	stalled_ = false;
}

void DelayEngine::reset()
{
	reset(config());
}

EngineConfig DelayEngine::config() const
{
	std::lock_guard lk(mu_);
	return cfg_;
}

void DelayEngine::push(Packet p)
{
	std::lock_guard lk(mu_);
	const Micros ts = p.scheduleTs();
	const bool audio = !p.isVideo();
	if (!buffer_.push(std::move(p)))
		return;
	if (audio)
		sawAudio_ = true;
	if (!anchored_) {
		anchored_ = true;
		anchorWall_ = clock_.now();
		anchorTs_ = ts;
	}
}

DelayEngine::Decision DelayEngine::classify(const Packet &p) const
{
	Micros shift = retiredShift_;
	const bool video = p.isVideo();
	const Micros t = p.scheduleTs();
	for (const Interval &iv : intervals_) { // sorted by start
		const Micros s = video ? iv.start.dts : iv.start.pts;
		if (t < s)
			break;
		if (!iv.end) {
			// End keyframe not here yet: anything before the requested end
			// is certainly removed; beyond it we must wait to know.
			if (p.pts < iv.knownEndPts)
				return {Verdict::Drop, 0};
			return {Verdict::Pending, 0};
		}
		const Micros e = video ? iv.end->dts : iv.end->pts;
		if (t < e)
			return {Verdict::Drop, 0};
		shift += iv.length();
	}
	return {Verdict::Keep, shift};
}

void DelayEngine::markConsumed(const Packet &p)
{
	if (p.isVideo())
		consumedVideoDts_ = std::max(consumedVideoDts_, p.dts);
	else
		consumedAudioPts_ = std::max(consumedAudioPts_, p.pts);
	consumedPts_ = std::max(consumedPts_, p.pts);
}

std::vector<Packet> DelayEngine::poll()
{
	std::lock_guard lk(mu_);
	std::vector<Packet> out;
	if (!anchored_)
		return out;

	const Micros now = clock_.now();
	if (edits_.resolveEnds([this](Micros t) { return buffer_.keyframeAtOrAfter(t); }))
		refreshIntervals();

	stalled_ = false;
	while (!buffer_.empty()) {
		const Packet &p = buffer_.front();
		const Decision d = classify(p);
		if (d.verdict == Verdict::Pending) {
			stalled_ = true;
			break;
		}
		if (d.verdict == Verdict::Drop) {
			markConsumed(p);
			buffer_.popFront();
			++dropped_;
			continue;
		}
		const Micros outTs = p.scheduleTs() - d.shift - anchorTs_;
		const Micros due = anchorWall_ + cfg_.delay + outTs;
		if (due > now)
			break;

		Packet q = buffer_.popFront();
		markConsumed(q);
		q.pts -= d.shift + anchorTs_;
		q.dts -= d.shift + anchorTs_;
		out.push_back(std::move(q));
		++emitted_;
	}

	retirePassed();
	buffer_.pruneKeyframes(consumedVideoDts_);
	// Undone cuts whose start has gone to air can never be redone.
	edits_.forgetInactiveIf([this](const Cut &c) { return !editable(c.start); });
	return out;
}

void DelayEngine::retirePassed()
{
	while (!intervals_.empty()) {
		const Interval &iv = intervals_.front();
		if (!iv.end)
			break;
		const bool videoPast = consumedVideoDts_ >= iv.end->dts;
		const bool audioPast = !sawAudio_ || consumedAudioPts_ >= iv.end->pts;
		if (!(videoPast && audioPast))
			break;
		// Every future packet lies after this interval: fold it into a
		// constant so long streams don't accumulate cut bookkeeping.
		retiredShift_ += iv.length();
		edits_.forget(iv.ids);
		intervals_.erase(intervals_.begin());
	}
}

void DelayEngine::refreshIntervals()
{
	intervals_ = edits_.merged();
}

bool DelayEngine::editable(const KeyPoint &k) const
{
	return k.dts > consumedVideoDts_ + cfg_.commitGuard && k.pts > consumedAudioPts_ + cfg_.commitGuard;
}

Micros DelayEngine::removedTotal(const std::vector<Interval> &ivs) const
{
	Micros total = retiredShift_;
	for (const Interval &iv : ivs)
		total += iv.end ? iv.length() : iv.knownEndPts - iv.start.pts;
	return total;
}

bool DelayEngine::fitsDelayBudget(const std::vector<Interval> &ivs) const
{
	return cfg_.delay - removedTotal(ivs) >= cfg_.minEffectiveDelay;
}

EditResult DelayEngine::addCut(TimeRange range)
{
	std::lock_guard lk(mu_);
	if (!anchored_)
		return {EditStatus::NotRunning};
	// Nothing exists beyond the newest frame; keep that frame itself inside.
	if (auto live = buffer_.liveEdge())
		range.end = std::min(range.end, *live + 1);
	if (range.empty())
		return {EditStatus::EmptyRange};

	// Snap the start outward to the GOP containing it; if that GOP is
	// already committed, shrink inward to the first editable keyframe.
	std::optional<KeyPoint> start = buffer_.keyframeAtOrBefore(range.start);
	if (!start || !editable(*start)) {
		start.reset();
		for (const KeyPoint &k : buffer_.keyframes()) {
			if (k.pts >= range.end)
				break;
			if (editable(k)) {
				start = k;
				break;
			}
		}
	}
	if (!start)
		return {EditStatus::AlreadyBroadcast};

	Cut c;
	c.requested = range;
	c.start = *start;
	c.end = buffer_.keyframeAtOrAfter(range.end);

	const CutId id = edits_.add(c);
	auto ivs = edits_.merged();
	if (!fitsDelayBudget(ivs)) {
		edits_.undo();
		edits_.forget({id});
		return {EditStatus::DelayExhausted};
	}
	intervals_ = std::move(ivs);

	EditResult r{EditStatus::Ok, id, c.start.pts};
	if (c.end)
		r.endPts = c.end->pts;
	return r;
}

EditResult DelayEngine::cutLast(Micros duration)
{
	std::optional<Micros> live;
	{
		std::lock_guard lk(mu_);
		live = buffer_.liveEdge();
	}
	if (!live)
		return {EditStatus::NotRunning};
	// addCut clamps the end to just past the newest frame; the cut then
	// extends to the next keyframe, which may still be on its way.
	return addCut({*live - duration, *live + 1});
}

EditResult DelayEngine::removeCut(CutId id)
{
	std::lock_guard lk(mu_);
	const Cut *c = edits_.find(id);
	if (!c || !edits_.isActive(id))
		return {EditStatus::NothingToDo};
	if (!editable(c->start))
		return {EditStatus::AlreadyBroadcast, id};
	edits_.remove(id);
	refreshIntervals();
	return {EditStatus::Ok, id};
}

EditResult DelayEngine::undo()
{
	std::lock_guard lk(mu_);
	auto top = edits_.undoTop();
	if (!top)
		return {EditStatus::NothingToDo};
	const Cut *c = edits_.find(top->id);
	if (!c || !editable(c->start))
		return {EditStatus::AlreadyBroadcast, top->id};
	edits_.undo();
	auto ivs = edits_.merged();
	if (top->op == EditList::Op::Remove && !fitsDelayBudget(ivs)) {
		edits_.redo();
		return {EditStatus::DelayExhausted, top->id};
	}
	intervals_ = std::move(ivs);
	return {EditStatus::Ok, top->id};
}

EditResult DelayEngine::redo()
{
	std::lock_guard lk(mu_);
	auto top = edits_.redoTop();
	if (!top)
		return {EditStatus::NothingToDo};
	const Cut *c = edits_.find(top->id);
	if (!c || !editable(c->start))
		return {EditStatus::AlreadyBroadcast, top->id};
	edits_.redo();
	auto ivs = edits_.merged();
	if (top->op == EditList::Op::Add && !fitsDelayBudget(ivs)) {
		edits_.undo();
		return {EditStatus::DelayExhausted, top->id};
	}
	intervals_ = std::move(ivs);
	return {EditStatus::Ok, top->id};
}

std::optional<Micros> DelayEngine::editableFromLocked() const
{
	for (const KeyPoint &k : buffer_.keyframes())
		if (editable(k))
			return k.pts;
	return std::nullopt;
}

EngineSnapshot DelayEngine::snapshot() const
{
	std::lock_guard lk(mu_);
	EngineSnapshot s;
	s.running = anchored_;
	s.delay = cfg_.delay;
	s.effectiveDelay = cfg_.delay - removedTotal(intervals_);
	s.liveEdge = buffer_.liveEdge();
	s.oldest = buffer_.oldest();
	if (consumedPts_ != kNegInf)
		s.onAir = consumedPts_;
	s.editableFrom = editableFromLocked();
	s.keyframes.assign(buffer_.keyframes().begin(), buffer_.keyframes().end());
	for (const Cut &c : edits_.activeCuts()) {
		CutView v;
		v.id = c.id;
		v.requested = c.requested;
		v.startPts = c.start.pts;
		if (c.end)
			v.endPts = c.end->pts;
		v.locked = !editable(c.start);
		s.cuts.push_back(v);
	}
	std::sort(s.cuts.begin(), s.cuts.end(), [](const CutView &a, const CutView &b) { return a.startPts < b.startPts; });
	s.canUndo = edits_.canUndo();
	s.canRedo = edits_.canRedo();
	s.bufferedBytes = buffer_.bytes();
	s.bufferedPackets = buffer_.packetCount();
	s.emittedPackets = emitted_;
	s.droppedPackets = dropped_;
	s.stalled = stalled_;
	return s;
}

} // namespace sg
