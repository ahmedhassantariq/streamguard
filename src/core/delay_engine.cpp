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
	case EditStatus::InvalidReplacement: return "The processed content was rejected";
	case EditStatus::TooLate: return "Processing finished too late; the fail-safe was applied";
	}
	return "?";
}

const char *toString(GatePolicy p)
{
	switch (p) {
	case GatePolicy::Cut: return "cut";
	case GatePolicy::Mute: return "mute";
	case GatePolicy::Hold: return "hold";
	case GatePolicy::Allow: return "allow";
	}
	return "?";
}

const char *toString(FailSafe f)
{
	switch (f) {
	case FailSafe::Drop: return "drop";
	case FailSafe::Hold: return "hold";
	case FailSafe::AirOriginal: return "air original";
	}
	return "?";
}

const char *toString(ProcState s)
{
	switch (s) {
	case ProcState::WaitingForEnd: return "waiting";
	case ProcState::Queued: return "queued";
	case ProcState::Processing: return "processing";
	case ProcState::Ready: return "ready";
	case ProcState::Failed: return "failed";
	}
	return "?";
}

namespace {
EngineConfig clamp(EngineConfig c)
{
	c.delay = std::clamp(c.delay, EngineConfig::kMinDelay, EngineConfig::kMaxDelay);
	c.commitGuard = std::max<Micros>(c.commitGuard, 0);
	c.minEffectiveDelay = std::clamp<Micros>(c.minEffectiveDelay, 0, c.delay);
	c.maxHold = std::max<Micros>(c.maxHold, 0);
	if (c.audioFrameDuration <= 0)
		c.audioFrameDuration = 21'333;
	return c;
}

bool sortByStart(const Edit &a, const Edit &b)
{
	return a.start.pts < b.start.pts || (a.start.pts == b.start.pts && a.id < b.id);
}
} // namespace

DelayEngine::DelayEngine(EngineConfig cfg, const Clock &clock) : clock_(clock)
{
	reset(cfg);
}

void DelayEngine::reset(EngineConfig cfg)
{
	std::lock_guard lk(mu_);
	cfg_ = clamp(std::move(cfg));
	silent_ = cfg_.silentAudioFrame.empty()
			  ? nullptr
			  : std::make_shared<const std::vector<std::uint8_t>>(cfg_.silentAudioFrame);
	buffer_.clear();
	buffer_.setSpill(cfg_.ramLimitBytes, cfg_.spillDir);
	edits_.clear();
	intervals_.clear();
	inserts_.clear();
	overlays_.clear();
	gates_.clear();
	replace_.clear();
	filled_.clear();
	filler_.clear();
	autoForCut_.clear();
	lastAutoRefill_ = kNegInf;
	anchored_ = false;
	anchorWall_ = anchorTs_ = 0;
	consumedVideoDts_ = consumedAudioPts_ = consumedPts_ = kNegInf;
	retiredShift_ = 0;
	heldExtra_ = 0;
	holdSince_.reset();
	sawAudio_ = false;
	tracksSeen_.clear();
	lastKeyframe_.reset();
	lastPushedVideoDts_ = kNegInf;
	frameInterval_ = 0;
	reorderDelay_ = 0;
	emitted_ = dropped_ = fillerEmitted_ = 0;
	stalled_ = holding_ = overflowed_ = false;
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

void DelayEngine::setFillerProvider(FillerProvider p)
{
	std::lock_guard lk(mu_);
	filler_provider_ = std::move(p);
}

// --- Input -------------------------------------------------------------------

void DelayEngine::push(Packet p)
{
	std::lock_guard lk(mu_);
	const Micros ts = p.scheduleTs();
	const bool audio = !p.isVideo();
	const auto key = std::make_pair(static_cast<int>(p.type), p.track);
	if (p.isVideo()) {
		if (lastPushedVideoDts_ != kNegInf && p.dts > lastPushedVideoDts_)
			frameInterval_ = p.dts - lastPushedVideoDts_;
		lastPushedVideoDts_ = p.dts;
		if (p.keyframe)
			reorderDelay_ = std::max<Micros>(0, p.pts - p.dts);
	}
	if (!buffer_.push(std::move(p)))
		return;
	tracksSeen_.insert(key);
	if (audio)
		sawAudio_ = true;
	if (!anchored_) {
		anchored_ = true;
		anchorWall_ = clock_.now();
		anchorTs_ = ts;
	}
	enforceOverflow();
}

void DelayEngine::enforceOverflow()
{
	if (!cfg_.maxBufferBytes || buffer_.bytes() <= cfg_.maxBufferBytes)
		return;
	overflowed_ = true;
	if (cfg_.overflow != OverflowPolicy::DropOldest)
		return;
	// Discard whole GOPs from the front, unaired: the stream skips ahead but
	// nothing unreviewed or half-edited is ever sent.
	while (buffer_.bytes() > cfg_.maxBufferBytes && buffer_.packetCount() > 1) {
		std::size_t n = 0;
		while (!buffer_.empty()) {
			const Packet &f = buffer_.front();
			if (n > 0 && f.isVideo() && f.keyframe)
				break;
			markConsumed(buffer_.popFront());
			++dropped_;
			++n;
		}
	}
	buffer_.pruneKeyframes(consumedVideoDts_);
}

// --- Classification ------------------------------------------------------------

std::pair<Micros, Micros> DelayEngine::shiftAt(Micros t, bool video, CutId exclude) const
{
	Micros shift = retiredShift_;
	for (const Interval &iv : intervals_) {
		const Micros s = video ? iv.start.dts : iv.start.pts;
		if (t < s || !iv.end)
			break;
		const Micros e = video ? iv.end->dts : iv.end->pts;
		if (t < e)
			t = e;
		shift += iv.length();
	}
	for (const Edit &ins : inserts_) {
		if (ins.id == exclude)
			continue;
		const Micros b = video ? ins.start.dts : ins.start.pts;
		// Two inserts at one point: the older one's filler goes first.
		if (t > b || (t == b && (exclude == 0 || ins.id < exclude)))
			shift -= ins.insertLength;
	}
	return {shift, t};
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
				return {Verdict::Drop};
			return {Verdict::Pending};
		}
		const Micros e = video ? iv.end->dts : iv.end->pts;
		if (t < e)
			return {Verdict::Drop};
		shift += iv.length();
	}
	for (const Edit &ins : inserts_) {
		const Micros b = video ? ins.start.dts : ins.start.pts;
		if (t >= b)
			shift -= ins.insertLength;
	}

	// Content awaiting a decision is never sent as is.
	for (const auto &[id, g] : gates_)
		if (g.range.covers(p))
			return {Verdict::Pending, shift, Blocker::Gate, id};

	bool mute = false;
	for (const Edit &e : overlays_) {
		if (!e.covers(p))
			continue;
		if (e.kind == EditKind::Replace) {
			auto it = replace_.find(e.id);
			if (it == replace_.end())
				continue;
			const Replace &r = it->second;
			if (r.spliced)
				continue; // this is the processed content
			if (r.state == ProcState::Failed) {
				if (r.airOriginal)
					continue;
				return {Verdict::Drop};
			}
			return {Verdict::Pending, shift, Blocker::Replace, e.id};
		}
		if (e.kind == EditKind::Mute)
			mute = true;
	}
	if (mute) {
		if (!video && silent_) {
			Decision d{Verdict::Keep, shift};
			d.silence = true;
			return d;
		}
		return {Verdict::Drop};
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

bool DelayEngine::editable(const KeyPoint &k) const
{
	return k.dts > consumedVideoDts_ + cfg_.commitGuard && k.pts > consumedAudioPts_ + cfg_.commitGuard;
}

bool DelayEngine::editableEdit(const Edit &e) const
{
	if (e.kind == EditKind::Mute && e.tracks == kAudioTrack)
		return e.requested.start > consumedAudioPts_ + cfg_.commitGuard;
	return editable(e.start);
}

bool DelayEngine::consumedBefore(const KeyPoint &k) const
{
	return k.dts > consumedVideoDts_ && k.pts > consumedAudioPts_;
}

// --- Scheduler -----------------------------------------------------------------

std::vector<Packet> DelayEngine::poll()
{
	std::lock_guard lk(mu_);
	std::vector<Packet> out;
	if (!anchored_)
		return out;

	const Micros now = clock_.now();
	if (edits_.resolveEnds([this](Micros t) { return buffer_.keyframeAtOrAfter(t); }))
		refreshIntervals();
	for (auto &[id, g] : gates_) {
		if (g.range.end)
			continue;
		auto k = buffer_.keyframeAtOrAfter(g.range.requested.end);
		if (k && k->pts > g.range.start.pts)
			g.range.end = *k;
	}
	autoRefill(now);
	// Inserts that can no longer be undone get their filler now, well
	// before it is due.
	for (const Edit &ins : std::vector<Edit>(inserts_))
		if (!filled_.count(ins.id) && !editable(ins.start))
			generateFiller(ins);

	stalled_ = false;
	holding_ = false;
	// Each track's packets leave in order; across tracks a packet may leave
	// before an earlier-arriving packet of another track that is not due yet
	// (that happens around inserted filler on B-frame streams).
	std::set<std::pair<int, int>> blocked;
	std::size_t i = 0;
	while (i < buffer_.packetCount() && blocked.size() < tracksSeen_.size() && i < 4096) {
		const Packet &p = buffer_.at(i);
		const auto key = std::make_pair(static_cast<int>(p.type), p.track);
		if (blocked.count(key)) {
			++i;
			continue;
		}
		maybeGenerateFiller(p);
		const Decision d = classify(p);
		if (d.verdict == Verdict::Pending) {
			if (d.blocker == Blocker::None) {
				stalled_ = true;
				break;
			}
			const Micros due = dueOf(p.scheduleTs() - d.shift - anchorTs_);
			if (due > now)
				break; // waiting for a decision; not late yet
			if (deadline(d, now))
				continue; // resolved: classify the same packet again
			if (!holdSince_)
				holdSince_ = due;
			stalled_ = holding_ = true;
			break;
		}
		if (d.verdict == Verdict::Drop) {
			markConsumed(buffer_.takeAt(i));
			++dropped_;
			continue;
		}
		if (holdSince_) {
			// A hold just ended: keep the rest of the stream at its pace
			// instead of bursting. The hold becomes extra delay.
			const Micros late = now - *holdSince_;
			if (late > 0) {
				anchorWall_ += late;
				heldExtra_ += late;
			}
			holdSince_.reset();
		}
		const Micros outTs = p.scheduleTs() - d.shift - anchorTs_;
		if (dueOf(outTs) > now) {
			blocked.insert(key);
			++i;
			continue;
		}
		Packet q = buffer_.takeAt(i);
		markConsumed(q);
		if (q.isVideo() && q.keyframe)
			lastKeyframe_ = q;
		if (d.silence)
			q.data = silent_;
		q.pts -= d.shift + anchorTs_;
		q.dts -= d.shift + anchorTs_;
		out.push_back(std::move(q));
		++emitted_;
	}

	while (!filler_.empty() && dueOf(filler_.front().scheduleTs()) <= now) {
		out.push_back(std::move(filler_.front()));
		filler_.pop_front();
		++fillerEmitted_;
	}
	std::stable_sort(out.begin(), out.end(),
			 [](const Packet &a, const Packet &b) { return a.scheduleTs() < b.scheduleTs(); });

	retirePassed();
	buffer_.pruneKeyframes(consumedVideoDts_);
	// Undone edits whose start has gone to air can never be redone.
	edits_.forgetInactiveIf([this](const Cut &c) { return !editableEdit(c); });
	cleanupForgotten();
	return out;
}

bool DelayEngine::deadline(const Decision &d, Micros now)
{
	// A hold adds its length to the delay for good. Holds stop at maxHold,
	// and never push the delay past the maximum: the buffer stays bounded
	// however many holds a long stream sees.
	auto mayHold = [&] {
		const Micros held = holdSince_ ? now - *holdSince_ : 0;
		return held < cfg_.maxHold && effectiveDelayLocked() + held < EngineConfig::kMaxDelay;
	};
	if (d.blocker == Blocker::Gate) {
		auto it = gates_.find(d.blockerId);
		if (it == gates_.end())
			return true;
		GatePolicy policy = it->second.policy;
		if (policy == GatePolicy::Hold) {
			if (mayHold())
				return false;
			policy = GatePolicy::Cut;
		}
		const FlagDecision fd = policy == GatePolicy::Cut    ? FlagDecision::Cut
					: policy == GatePolicy::Mute ? FlagDecision::Mute
								     : FlagDecision::Allow;
		applyGate(it, fd, true);
		return true;
	}
	auto it = replace_.find(d.blockerId);
	if (it == replace_.end())
		return true;
	FailSafe fs = cfg_.processingFailSafe;
	if (fs == FailSafe::Hold) {
		if (mayHold())
			return false;
		fs = FailSafe::Drop;
	}
	it->second.state = ProcState::Failed;
	it->second.airOriginal = fs == FailSafe::AirOriginal;
	return true;
}

void DelayEngine::maybeGenerateFiller(const Packet &p)
{
	if (filled_.size() == inserts_.size())
		return;
	for (const Edit &ins : std::vector<Edit>(inserts_)) {
		if (filled_.count(ins.id))
			continue;
		const Micros b = p.isVideo() ? ins.start.dts : ins.start.pts;
		if (p.scheduleTs() >= b)
			generateFiller(ins);
	}
}

void DelayEngine::generateFiller(const Edit &ins)
{
	filled_.insert(ins.id);
	const auto [sv, tv] = shiftAt(ins.start.dts, true, ins.id);
	auto [sa, ta] = shiftAt(ins.start.pts, false, ins.id);
	// Put the filler's audio on the live frame grid: the last real frame
	// before the insertion point ends exactly where the next one (the first
	// at/after it) starts, so filler there leaves no gap and no overlap.
	{
		const Micros at = ta;
		auto next = buffer_.firstPts([at](const Packet &p) { return !p.isVideo() && p.pts >= at; });
		if (next && *next - at < 2 * cfg_.audioFrameDuration)
			ta = *next;
	}
	const Micros baseV = tv - sv - anchorTs_;
	const Micros baseA = ta - sa - anchorTs_;

	FillerRequest req;
	req.duration = ins.insertLength;
	req.reorderDelay = reorderDelay_;
	req.frameInterval = frameInterval_;
	req.lastKeyframe = lastKeyframe_;
	req.silentAudioFrame = silent_;
	req.audioFrameDuration = cfg_.audioFrameDuration;
	for (const auto &[type, track] : tracksSeen_)
		if (type == static_cast<int>(TrackType::Audio)) {
			req.audioTrack = track;
			break;
		}
	std::vector<Packet> pk = filler_provider_ ? filler_provider_(req) : makeFreezeFiller(req);

	std::vector<Packet> add;
	for (Packet &p : pk) {
		const Micros rel = p.scheduleTs();
		if (rel < 0 || rel >= ins.insertLength || !p.data)
			continue;
		const Micros base = p.isVideo() ? baseV : baseA;
		p.pts += base;
		p.dts += base;
		add.push_back(std::move(p));
	}
	std::vector<Packet> merged(std::make_move_iterator(filler_.begin()), std::make_move_iterator(filler_.end()));
	merged.insert(merged.end(), std::make_move_iterator(add.begin()), std::make_move_iterator(add.end()));
	std::stable_sort(merged.begin(), merged.end(),
			 [](const Packet &a, const Packet &b) { return a.scheduleTs() < b.scheduleTs(); });
	filler_.assign(std::make_move_iterator(merged.begin()), std::make_move_iterator(merged.end()));
}

void DelayEngine::retirePassed()
{
	const bool audioDone = !sawAudio_;
	auto past = [&](const KeyPoint &k) {
		return consumedVideoDts_ >= k.dts && (audioDone || consumedAudioPts_ >= k.pts);
	};
	std::vector<CutId> gone;
	for (const Interval &iv : intervals_) {
		if (!iv.end || !past(*iv.end))
			break;
		// Every future packet lies after this interval: fold it into a
		// constant so long streams don't accumulate cut bookkeeping.
		retiredShift_ += iv.length();
		gone.insert(gone.end(), iv.ids.begin(), iv.ids.end());
	}
	for (const Edit &ins : inserts_) {
		if (!past(ins.start) || !filled_.count(ins.id))
			continue;
		retiredShift_ -= ins.insertLength;
		gone.push_back(ins.id);
		filled_.erase(ins.id);
	}
	for (const Edit &e : overlays_)
		if (e.end && past(*e.end))
			gone.push_back(e.id);
	if (gone.empty())
		return;
	for (CutId id : gone)
		forgetEdit(id);
	refreshIntervals();
}

void DelayEngine::forgetEdit(CutId id)
{
	edits_.forget({id});
	replace_.erase(id);
}

void DelayEngine::cleanupForgotten()
{
	for (auto it = replace_.begin(); it != replace_.end();)
		it = edits_.find(it->first) ? std::next(it) : replace_.erase(it);
}

void DelayEngine::refreshIntervals()
{
	intervals_ = edits_.merged();
	inserts_ = edits_.activeOfKind(EditKind::Insert);
	overlays_ = edits_.activeOfKind(EditKind::Mute);
	for (Edit &e : edits_.activeOfKind(EditKind::Replace)) {
		replace_.try_emplace(e.id);
		overlays_.push_back(std::move(e));
	}
	std::sort(overlays_.begin(), overlays_.end(), sortByStart);
	for (auto &[id, r] : replace_) {
		const Edit *e = edits_.find(id);
		if (e && r.state == ProcState::WaitingForEnd && e->end)
			r.state = ProcState::Queued;
	}
}

void DelayEngine::syncReplacements()
{
	for (auto &[id, r] : replace_) {
		const Edit *e = edits_.find(id);
		if (!e)
			continue;
		const Edit edit = *e;
		const bool active = edits_.isActive(id);
		auto inRange = [&edit](const Packet &p) { return edit.covers(p); };
		if (active && r.state == ProcState::Ready && !r.spliced) {
			if (!consumedBefore(edit.start)) {
				r.state = ProcState::Failed;
				r.airOriginal = cfg_.processingFailSafe == FailSafe::AirOriginal;
				continue;
			}
			r.originals = buffer_.splice(inRange, r.replacement);
			r.spliced = true;
		} else if (!active && r.spliced) {
			buffer_.splice(inRange, std::move(r.originals));
			r.originals.clear();
			r.spliced = false;
		}
	}
}

// --- Delay budget ----------------------------------------------------------------

Micros DelayEngine::netRemoved(const std::vector<Interval> &ivs, const std::vector<Edit> &ins) const
{
	Micros total = retiredShift_;
	for (const Interval &iv : ivs)
		total += iv.end ? iv.length() : iv.knownEndPts - iv.start.pts;
	for (const Edit &e : ins)
		total -= e.insertLength;
	return total;
}

bool DelayEngine::fitsDelayBudget(const std::vector<Interval> &ivs, const std::vector<Edit> &ins) const
{
	return cfg_.delay + heldExtra_ - netRemoved(ivs, ins) >= cfg_.minEffectiveDelay;
}

Micros DelayEngine::effectiveDelayLocked() const
{
	return cfg_.delay + heldExtra_ - netRemoved(intervals_, inserts_);
}

// --- Edits --------------------------------------------------------------------------

std::optional<DelayEngine::Snapped> DelayEngine::snap(TimeRange range, EditStatus &why) const
{
	// Nothing exists beyond the newest frame; keep that frame itself inside.
	if (auto live = buffer_.liveEdge())
		range.end = std::min(range.end, *live + 1);
	if (range.empty()) {
		why = EditStatus::EmptyRange;
		return std::nullopt;
	}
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
	if (!start) {
		why = EditStatus::AlreadyBroadcast;
		return std::nullopt;
	}
	Snapped s;
	s.start = *start;
	s.end = buffer_.keyframeAtOrAfter(range.end);
	if (s.end && s.end->pts <= s.start.pts)
		s.end.reset();
	s.requested = range;
	return s;
}

EditResult DelayEngine::addEditLocked(Edit e, bool checkBudget)
{
	const CutId id = edits_.add(e);
	if (checkBudget) {
		auto ivs = edits_.merged();
		auto ins = edits_.activeOfKind(EditKind::Insert);
		if (!fitsDelayBudget(ivs, ins)) {
			edits_.undo();
			edits_.forget({id});
			return {EditStatus::DelayExhausted};
		}
	}
	refreshIntervals();
	EditResult r{EditStatus::Ok, id, e.start.pts};
	if (e.end)
		r.endPts = e.end->pts;
	return r;
}

EditResult DelayEngine::addCutLocked(TimeRange range)
{
	if (!anchored_)
		return {EditStatus::NotRunning};
	EditStatus why = EditStatus::Ok;
	auto s = snap(range, why);
	if (!s)
		return {why};
	Edit e;
	e.kind = EditKind::Cut;
	e.requested = s->requested;
	e.start = s->start;
	e.end = s->end;
	return addEditLocked(std::move(e), true);
}

EditResult DelayEngine::addCut(TimeRange range)
{
	std::lock_guard lk(mu_);
	return addCutLocked(range);
}

EditResult DelayEngine::addMuteLocked(TimeRange range, std::uint8_t tracks)
{
	if (!anchored_)
		return {EditStatus::NotRunning};
	tracks &= kBothTracks;
	if (!tracks)
		return {EditStatus::NothingToDo};
	Edit e;
	e.kind = EditKind::Mute;
	e.tracks = tracks;
	if (tracks == kAudioTrack) {
		// Audio frames decode independently: mute exactly what was asked.
		if (auto live = buffer_.liveEdge())
			range.end = std::min(range.end, *live + 1);
		const Micros earliest = consumedAudioPts_ + cfg_.commitGuard + 1;
		if (range.end <= earliest)
			return {range.empty() ? EditStatus::EmptyRange : EditStatus::AlreadyBroadcast};
		range.start = std::max(range.start, earliest);
		if (range.empty())
			return {EditStatus::EmptyRange};
		e.requested = range;
		e.start = {range.start, range.start};
		e.end = KeyPoint{range.end, range.end};
		return addEditLocked(std::move(e), false);
	}
	EditStatus why = EditStatus::Ok;
	auto s = snap(range, why);
	if (!s)
		return {why};
	e.requested = s->requested;
	e.start = s->start;
	e.end = s->end;
	return addEditLocked(std::move(e), false);
}

EditResult DelayEngine::addMute(TimeRange range, std::uint8_t tracks)
{
	std::lock_guard lk(mu_);
	return addMuteLocked(range, tracks);
}

EditResult DelayEngine::addReplaceLocked(TimeRange range, std::uint8_t tracks, std::string effect)
{
	if (!anchored_)
		return {EditStatus::NotRunning};
	tracks &= kBothTracks;
	if (!tracks)
		return {EditStatus::NothingToDo};
	EditStatus why = EditStatus::Ok;
	auto s = snap(range, why);
	if (!s)
		return {why};
	Edit e;
	e.kind = EditKind::Replace;
	e.tracks = tracks;
	e.effect = std::move(effect);
	e.requested = s->requested;
	e.start = s->start;
	e.end = s->end;
	return addEditLocked(std::move(e), false);
}

EditResult DelayEngine::addReplace(TimeRange range, std::uint8_t tracks, std::string effect)
{
	std::lock_guard lk(mu_);
	return addReplaceLocked(range, tracks, std::move(effect));
}

std::optional<KeyPoint> DelayEngine::freeKeyframe(Micros from) const
{
	auto inside = [](const KeyPoint &k, const KeyPoint &s, const std::optional<KeyPoint> &e) {
		return k.pts >= s.pts && (!e || k.pts < e->pts);
	};
	for (const KeyPoint &k : buffer_.keyframes()) {
		if (k.pts < from || !editable(k))
			continue;
		// The stream's very first keyframe has no aired picture to hold.
		if (consumedVideoDts_ == kNegInf && k == buffer_.keyframes().front())
			continue;
		bool blocked = false;
		for (const Interval &iv : intervals_)
			blocked = blocked || inside(k, iv.start, iv.end);
		for (const auto &[id, g] : gates_)
			blocked = blocked || inside(k, g.range.start, g.range.end);
		if (!blocked)
			return k;
	}
	return std::nullopt;
}

void DelayEngine::autoRefill(Micros now)
{
	if (cfg_.refillMode == RefillMode::Manual)
		return;
	bool changed = false;
	// A cut that was undone (or removed) before air takes its refill with it.
	for (auto it = autoForCut_.begin(); it != autoForCut_.end();) {
		const Edit *ins = edits_.find(it->first);
		const Edit *cut = edits_.find(it->second);
		if (!ins) {
			it = autoForCut_.erase(it);
			continue;
		}
		if (cut && !edits_.isActive(cut->id) && !filled_.count(ins->id) && editable(ins->start)) {
			edits_.removeSilent(ins->id);
			changed = true;
			it = autoForCut_.erase(it);
			continue;
		}
		++it;
	}
	if (changed)
		refreshIntervals();

	const Micros frame = sawAudio_ ? cfg_.audioFrameDuration : 1;
	auto rounded = [frame](Micros d) { return (d + frame - 1) / frame * frame; };
	auto deficit = [this] { return cfg_.delay - effectiveDelayLocked(); };
	auto insertAt = [&](const KeyPoint &k, Micros len, CutId forCut) {
		Edit e;
		e.kind = EditKind::Insert;
		e.start = k;
		e.end = k;
		e.requested = {k.pts, k.pts};
		e.insertLength = len;
		const CutId id = edits_.addSilent(e);
		if (forCut)
			autoForCut_[id] = forCut;
		refreshIntervals();
	};

	if (cfg_.refillMode == RefillMode::AtCut) {
		// Hold the picture exactly where content was removed, for as long
		// as was removed (what is not yet compensated, within the deficit).
		for (const Interval &iv : std::vector<Interval>(intervals_)) {
			if (!iv.end || deficit() < frame / 2)
				continue;
			Micros done = 0;
			for (const auto &[insId, cutId] : autoForCut_)
				if (std::find(iv.ids.begin(), iv.ids.end(), cutId) != iv.ids.end())
					if (const Edit *ins = edits_.find(insId))
						done += ins->insertLength;
			const Micros need = std::min(iv.length() - done, deficit());
			if (need < frame / 2)
				continue;
			std::optional<KeyPoint> at;
			if (editable(*iv.end))
				at = *iv.end;
			else
				at = freeKeyframe(kNegInf); // the seam is too close to air
			if (at)
				insertAt(*at, rounded(need), iv.ids.front());
		}
		return;
	}

	// Gradual: one short hold per interval until the delay is back.
	if (deficit() < frame / 2 || now - lastAutoRefill_ < cfg_.refillInterval)
		return;
	if (auto at = freeKeyframe(kNegInf)) {
		insertAt(*at, rounded(std::min(cfg_.refillChunk, deficit())), 0);
		lastAutoRefill_ = now;
	}
}

EditResult DelayEngine::refill(std::optional<Micros> duration)
{
	std::lock_guard lk(mu_);
	if (!anchored_)
		return {EditStatus::NotRunning};
	const Micros eff = effectiveDelayLocked();
	Micros d = duration.value_or(cfg_.delay - eff);
	d = std::min(d, EngineConfig::kMaxDelay - eff);
	if (d <= 0)
		return {EditStatus::NothingToDo};
	// Whole audio frames, so the filler's sound ends exactly where the live
	// audio resumes.
	if (sawAudio_) {
		const Micros f = cfg_.audioFrameDuration;
		d = (d + f - 1) / f * f;
	}

	std::optional<KeyPoint> at = freeKeyframe(kNegInf);
	if (!at) {
		EditResult r{EditStatus::NothingToDo};
		r.detail = "no free keyframe in the buffer yet";
		return r;
	}
	Edit e;
	e.kind = EditKind::Insert;
	e.start = *at;
	e.end = *at;
	e.requested = {at->pts, at->pts};
	e.insertLength = d;
	return addEditLocked(std::move(e), true);
}

EditResult DelayEngine::cutLast(Micros duration)
{
	std::lock_guard lk(mu_);
	auto live = buffer_.liveEdge();
	if (!live)
		return {EditStatus::NotRunning};
	// The end is clamped to just past the newest frame; the cut then
	// extends to the next keyframe, which may still be on its way.
	return addCutLocked({*live - duration, *live + 1});
}

EditResult DelayEngine::removeCut(CutId id)
{
	std::lock_guard lk(mu_);
	const Edit *c = edits_.find(id);
	if (!c || !edits_.isActive(id))
		return {EditStatus::NothingToDo};
	if (!editableEdit(*c) || filled_.count(id))
		return {EditStatus::AlreadyBroadcast, id};
	if (c->kind == EditKind::Insert &&
	    effectiveDelayLocked() - c->insertLength < cfg_.minEffectiveDelay)
		return {EditStatus::DelayExhausted, id};
	edits_.remove(id);
	refreshIntervals();
	syncReplacements();
	return {EditStatus::Ok, id};
}

EditResult DelayEngine::toggleChecked(bool undoing)
{
	auto top = undoing ? edits_.undoTop() : edits_.redoTop();
	if (!top)
		return {EditStatus::NothingToDo};
	const Edit *c = edits_.find(top->id);
	if (!c || !editableEdit(*c) || filled_.count(top->id))
		return {EditStatus::AlreadyBroadcast, top->id};
	if (undoing)
		edits_.undo();
	else
		edits_.redo();
	auto ivs = edits_.merged();
	auto ins = edits_.activeOfKind(EditKind::Insert);
	if (!fitsDelayBudget(ivs, ins)) {
		if (undoing)
			edits_.redo();
		else
			edits_.undo();
		return {EditStatus::DelayExhausted, top->id};
	}
	refreshIntervals();
	syncReplacements();
	return {EditStatus::Ok, top->id};
}

EditResult DelayEngine::undo()
{
	std::lock_guard lk(mu_);
	return toggleChecked(true);
}

EditResult DelayEngine::redo()
{
	std::lock_guard lk(mu_);
	return toggleChecked(false);
}

// --- Flags ----------------------------------------------------------------------

EditResult DelayEngine::raiseFlag(const Flag &f)
{
	std::lock_guard lk(mu_);
	if (!anchored_)
		return {EditStatus::NotRunning};
	switch (f.action) {
	case FlagAction::Cut: return addCutLocked(f.range);
	case FlagAction::Mute: return addMuteLocked(f.range, kAudioTrack);
	case FlagAction::Bleep: return addReplaceLocked(f.range, kAudioTrack, "bleep");
	case FlagAction::Review: break;
	}
	EditStatus why = EditStatus::Ok;
	auto s = snap(f.range, why);
	if (!s)
		return {why};
	Gate g;
	g.range.kind = EditKind::Cut;
	g.range.tracks = kBothTracks;
	g.range.requested = s->requested;
	g.range.start = s->start;
	g.range.end = s->end;
	g.policy = f.deadlinePolicy.value_or(cfg_.defaultGatePolicy);
	g.source = f.source;
	g.label = f.label;
	g.confidence = f.confidence;
	const CutId id = nextGateId_++;
	g.range.id = id;
	gates_[id] = std::move(g);
	EditResult r{EditStatus::Ok, id, s->start.pts};
	if (s->end)
		r.endPts = s->end->pts;
	return r;
}

EditResult DelayEngine::resolveFlag(CutId id, FlagDecision d)
{
	std::lock_guard lk(mu_);
	auto it = gates_.find(id);
	if (it == gates_.end())
		return {EditStatus::NothingToDo, id};
	return applyGate(it, d, false);
}

EditResult DelayEngine::applyGate(std::map<CutId, Gate>::iterator it, FlagDecision d, bool atDeadline)
{
	const Gate g = it->second;
	gates_.erase(it);
	// The gated content has been held, so none of it has aired: the edit is
	// safe even though the range may be right at the on-air head.
	Edit e = g.range;
	e.id = 0;
	switch (d) {
	case FlagDecision::Allow: return {EditStatus::Ok, g.range.id};
	case FlagDecision::Cut: {
		e.kind = EditKind::Cut;
		EditResult r = addEditLocked(e, true);
		if (r.ok())
			return r;
		// Out of delay: suppress picture and sound instead of removing time.
		e.kind = EditKind::Mute;
		e.tracks = kBothTracks;
		r = addEditLocked(e, false);
		r.detail = "delay exhausted: muted and froze instead of cutting";
		return r;
	}
	case FlagDecision::Bleep:
		if (!atDeadline) {
			e.kind = EditKind::Replace;
			e.tracks = kAudioTrack;
			e.effect = "bleep";
			return addEditLocked(e, false);
		}
		[[fallthrough]]; // no time left to process: mute
	case FlagDecision::Mute: {
		e.kind = EditKind::Mute;
		e.tracks = kAudioTrack;
		e.start = {e.requested.start, e.requested.start};
		e.end = KeyPoint{e.requested.end, e.requested.end};
		return addEditLocked(e, false);
	}
	}
	return {EditStatus::NothingToDo};
}

// --- Processing --------------------------------------------------------------------

std::vector<ProcessingJob> DelayEngine::takeJobs()
{
	std::lock_guard lk(mu_);
	std::vector<ProcessingJob> jobs;
	for (const Edit &e : overlays_) {
		if (e.kind != EditKind::Replace || !e.end)
			continue;
		auto it = replace_.find(e.id);
		if (it == replace_.end())
			continue;
		Replace &r = it->second;
		if (r.state == ProcState::WaitingForEnd)
			r.state = ProcState::Queued;
		if (r.state != ProcState::Queued)
			continue;
		ProcessingJob j;
		j.id = e.id;
		j.effect = e.effect;
		j.tracks = e.tracks;
		j.start = e.start;
		j.end = *e.end;
		j.requested = e.requested;
		j.packets = buffer_.copyIf([&e](const Packet &p) { return e.covers(p); });
		if (auto k = buffer_.keyframeAtOrBefore(e.start.pts - 1)) {
			auto v = buffer_.copyIf(
				[&k](const Packet &p) { return p.isVideo() && p.keyframe && p.dts == k->dts; });
			if (!v.empty())
				j.previousKeyframe = std::move(v.front());
		}
		if (!j.previousKeyframe)
			j.previousKeyframe = lastKeyframe_;
		r.state = ProcState::Processing;
		jobs.push_back(std::move(j));
	}
	return jobs;
}

EditResult DelayEngine::completeJob(CutId id, std::vector<Packet> replacement)
{
	std::lock_guard lk(mu_);
	auto it = replace_.find(id);
	const Edit *e = edits_.find(id);
	if (it == replace_.end() || !e || !e->end)
		return {EditStatus::NothingToDo, id};
	Replace &r = it->second;
	if (r.state == ProcState::Failed)
		return {EditStatus::TooLate, id};
	if (r.state != ProcState::Processing)
		return {EditStatus::NothingToDo, id};

	ProcessingJob j;
	j.id = id;
	j.tracks = e->tracks;
	j.start = e->start;
	j.end = *e->end;
	const std::string err = validateReplacement(j, replacement);
	if (!err.empty()) {
		r.state = ProcState::Failed;
		r.airOriginal = cfg_.processingFailSafe == FailSafe::AirOriginal;
		EditResult res{EditStatus::InvalidReplacement, id};
		res.detail = err;
		return res;
	}
	if (!consumedBefore(e->start)) {
		r.state = ProcState::Failed;
		return {EditStatus::TooLate, id};
	}
	r.replacement = std::move(replacement);
	r.state = ProcState::Ready;
	syncReplacements();
	return {EditStatus::Ok, id, e->start.pts};
}

void DelayEngine::failJob(CutId id)
{
	std::lock_guard lk(mu_);
	auto it = replace_.find(id);
	if (it == replace_.end() || it->second.state == ProcState::Ready)
		return;
	it->second.state = ProcState::Failed;
	it->second.airOriginal = cfg_.processingFailSafe == FailSafe::AirOriginal;
}

std::vector<Packet> DelayEngine::previewGop(Micros t)
{
	std::lock_guard lk(mu_);
	auto k = buffer_.keyframeAtOrBefore(t);
	if (!k)
		return {};
	auto next = buffer_.keyframeAtOrAfter(k->pts + 1);
	return buffer_.copyIf([&](const Packet &p) {
		return p.isVideo() && p.dts >= k->dts && (!next || p.dts < next->dts);
	});
}

// --- Snapshot ------------------------------------------------------------------------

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
	s.effectiveDelay = effectiveDelayLocked();
	s.heldExtra = heldExtra_;
	for (const Edit &ins : inserts_)
		s.refillPending += ins.insertLength;
	s.liveEdge = buffer_.liveEdge();
	s.oldest = buffer_.oldest();
	if (consumedPts_ != kNegInf)
		s.onAir = consumedPts_;
	s.editableFrom = editableFromLocked();
	s.keyframes.assign(buffer_.keyframes().begin(), buffer_.keyframes().end());
	for (const Edit &c : edits_.activeCuts()) {
		CutView v;
		v.id = c.id;
		v.kind = c.kind;
		v.tracks = c.tracks;
		v.effect = c.effect;
		v.requested = c.requested;
		v.startPts = c.start.pts;
		if (c.end)
			v.endPts = c.end->pts;
		v.insertLength = c.insertLength;
		v.locked = !editableEdit(c) || filled_.count(c.id) != 0;
		if (auto it = replace_.find(c.id); it != replace_.end())
			v.proc = it->second.state;
		s.cuts.push_back(std::move(v));
	}
	std::sort(s.cuts.begin(), s.cuts.end(), [](const CutView &a, const CutView &b) { return a.startPts < b.startPts; });
	const Micros now = clock_.now();
	for (const auto &[id, g] : gates_) {
		FlagView f;
		f.id = id;
		f.requested = g.range.requested;
		f.startPts = g.range.start.pts;
		if (g.range.end)
			f.endPts = g.range.end->pts;
		f.source = g.source;
		f.label = g.label;
		f.confidence = g.confidence;
		f.deadlinePolicy = g.policy;
		const auto [shift, t] = shiftAt(g.range.start.pts, false, 0);
		f.timeLeft = dueOf(t - shift - anchorTs_) - now;
		s.flags.push_back(std::move(f));
	}
	s.canUndo = edits_.canUndo();
	s.canRedo = edits_.canRedo();
	s.bufferedBytes = buffer_.bytes();
	s.ramBytes = buffer_.ramBytes();
	s.diskBytes = buffer_.diskBytes();
	s.bufferedPackets = buffer_.packetCount();
	s.emittedPackets = emitted_;
	s.droppedPackets = dropped_;
	s.fillerPackets = fillerEmitted_;
	s.stalled = stalled_;
	s.holding = holding_;
	s.overflowed = overflowed_;
	return s;
}

} // namespace sg
