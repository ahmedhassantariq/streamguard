// Tests for the M2-M5 engine features: mute, replace/processing, flags and
// deadline policies, delay refill, disk spill, overflow, keyword rules, the
// output pump (reconnect, multi-destination) and a randomised soak.
#include "mini_test.hpp"
#include "sim_stream.hpp"

#include "core/output_pump.hpp"
#include "core/rules.hpp"

#include <cstdlib>
#include <filesystem>
#include <random>

using namespace sim;
using sg::EditStatus;
using sg::TrackType;

namespace {

constexpr Micros kSilentMarker = -7;
constexpr Micros kProcessedOffset = 1'000'000'000'000;

sg::EngineConfig cfg30(bool silent = false)
{
	sg::EngineConfig c;
	c.delay = 30 * kSecond;
	if (silent) {
		auto t = tag(kSilentMarker, 16);
		c.silentAudioFrame.assign(t->begin(), t->end());
	}
	return c;
}

Micros absd(Micros a)
{
	return a < 0 ? -a : a;
}

// Per track: strictly increasing decode timestamps, pts >= dts, and no hole
// in the output timeline bigger than `maxGap`.
int continuityErrors(const Runner &r, TrackType tt, Micros maxGap)
{
	int bad = 0;
	Micros prev = sg::kNegInf;
	for (const Emitted *e : r.track(tt)) {
		const Micros t = e->packet.scheduleTs();
		if (t <= prev)
			++bad;
		if (e->packet.pts < e->packet.dts)
			++bad;
		if (prev != sg::kNegInf && t - prev > maxGap)
			++bad;
		prev = t;
	}
	return bad;
}

std::size_t countOriginal(const Runner &r, TrackType tt, Micros from, Micros to)
{
	std::size_t n = 0;
	for (const Emitted *e : r.track(tt))
		if (e->original >= from && e->original < to)
			++n;
	return n;
}

std::size_t countMarker(const Runner &r, TrackType tt, Micros marker)
{
	std::size_t n = 0;
	for (const Emitted *e : r.track(tt))
		if (e->original == marker)
			++n;
	return n;
}

// Replacement for a job: same timestamps, payload tagged as processed.
std::vector<sg::Packet> processed(const sg::ProcessingJob &j)
{
	std::vector<sg::Packet> out;
	for (const sg::Packet &p : j.packets) {
		sg::Packet q = p;
		q.data = tag(p.pts + kProcessedOffset, p.size());
		out.push_back(std::move(q));
	}
	return out;
}

} // namespace

// --- Mute ---------------------------------------------------------------------

TEST_CASE("Audio-only mute is exact to the audio frame and airs silence")
{
	StreamSpec spec;
	spec.duration = 60 * kSecond;
	const auto input = generate(spec);
	Runner r(cfg30(true));
	sg::EditResult res;
	r.run(input, 55 * kSecond,
	      {{25 * kSecond, [&] { res = r.engine.addMute({15'200 * kMillisecond, 16'700 * kMillisecond}); }}});
	REQUIRE(res.ok());
	CHECK_EQ(res.startPts, 15'200 * kMillisecond);
	// Audio frames starting inside the range are silent, nothing else.
	int wrong = 0;
	for (const Emitted *e : r.track(TrackType::Audio)) {
		const bool inside = e->packet.pts >= 15'200 * kMillisecond && e->packet.pts < 16'700 * kMillisecond;
		if (inside != (e->original == kSilentMarker))
			++wrong;
	}
	CHECK_EQ(wrong, 0);
	CHECK(countMarker(r, TrackType::Audio, kSilentMarker) > 60u);
	CHECK_EQ(r.engine.snapshot().droppedPackets, 0u);
	CHECK_EQ(r.engine.snapshot().effectiveDelay, 30 * kSecond);
	CHECK_EQ(continuityErrors(r, TrackType::Audio, 22 * kMillisecond), 0);
	CHECK_EQ(continuityErrors(r, TrackType::Video, 34 * kMillisecond), 0);
}

TEST_CASE("Mute without a silent frame drops audio; video mute freezes whole GOPs")
{
	StreamSpec spec;
	spec.duration = 60 * kSecond;
	const auto input = generate(spec);
	{
		Runner r(cfg30());
		r.run(input, 55 * kSecond, {{25 * kSecond, [&] { r.engine.addMute({15 * kSecond, 16 * kSecond}); }}});
		CHECK_EQ(countOriginal(r, TrackType::Audio, 15 * kSecond, 16 * kSecond), 0u);
		CHECK_EQ(countOriginal(r, TrackType::Video, 15 * kSecond, 16 * kSecond), 30u);
	}
	{
		Runner r(cfg30());
		sg::EditResult res;
		r.run(input, 55 * kSecond, {{25 * kSecond, [&] {
						     res = r.engine.addMute({15'400 * kMillisecond, 16'500 * kMillisecond},
									    sg::kVideoTrack);
					     }}});
		REQUIRE(res.ok());
		CHECK_EQ(res.startPts, 15 * kSecond);
		CHECK_EQ(*res.endPts, 17 * kSecond);
		CHECK_EQ(countOriginal(r, TrackType::Video, 15 * kSecond, 17 * kSecond), 0u);
		CHECK(countOriginal(r, TrackType::Audio, 15 * kSecond, 17 * kSecond) > 90u);
		// No time removed: content after the freeze airs at its normal slot.
		for (const Emitted *e : r.track(TrackType::Video))
			if (e->original >= 17 * kSecond)
				CHECK_EQ(e->packet.pts, e->original);
	}
}

// --- Replace / processing -------------------------------------------------------

TEST_CASE("Replace: processed packets are spliced in with timing and sync unchanged")
{
	StreamSpec spec;
	spec.duration = 60 * kSecond;
	const auto input = generate(spec);
	Runner r(cfg30());
	sg::EditResult res, done;
	std::size_t jobs = 0;
	std::optional<sg::ProcState> state;
	r.run(input, 55 * kSecond,
	      {{25 * kSecond, [&] { res = r.engine.addReplace({15 * kSecond, 17 * kSecond}, sg::kAudioTrack, "test"); }},
	       {26 * kSecond, [&] {
			auto js = r.engine.takeJobs();
			jobs = js.size();
			if (!js.empty()) {
				CHECK(js[0].effect == std::string("test"));
				CHECK(js[0].previousKeyframe.has_value());
				done = r.engine.completeJob(js[0].id, processed(js[0]));
			}
			CHECK(r.engine.takeJobs().empty()); // each job is handed out once
			state = r.engine.snapshot().cuts.front().proc;
		}}});
	REQUIRE(res.ok());
	CHECK_EQ(jobs, 1u);
	CHECK(done.ok());
	CHECK(state == sg::ProcState::Ready);
	int wrong = 0;
	for (const Emitted *e : r.track(TrackType::Audio)) {
		const bool inside = e->packet.pts >= 15 * kSecond && e->packet.pts < 17 * kSecond;
		if (inside != (e->original == e->packet.pts + kProcessedOffset))
			++wrong;
	}
	CHECK_EQ(wrong, 0);
	CHECK_EQ(countOriginal(r, TrackType::Video, 15 * kSecond, 17 * kSecond), 60u);
	CHECK_EQ(r.engine.snapshot().droppedPackets, 0u);
	CHECK_EQ(continuityErrors(r, TrackType::Audio, 22 * kMillisecond), 0);
}

TEST_CASE("Replace: undo before air restores the original packets")
{
	StreamSpec spec;
	spec.duration = 60 * kSecond;
	const auto input = generate(spec);
	Runner r(cfg30());
	sg::EditResult undo;
	r.run(input, 55 * kSecond,
	      {{25 * kSecond, [&] { r.engine.addReplace({15 * kSecond, 17 * kSecond}, sg::kBothTracks, "test"); }},
	       {26 * kSecond, [&] {
			for (auto &j : r.engine.takeJobs())
				r.engine.completeJob(j.id, processed(j));
		}},
	       {27 * kSecond, [&] { undo = r.engine.undo(); }}});
	CHECK(undo.ok());
	CHECK_EQ(countOriginal(r, TrackType::Video, 15 * kSecond, 17 * kSecond), 60u);
	CHECK_EQ(countOriginal(r, TrackType::Audio, 15 * kSecond, 17 * kSecond), 93u); // AAC frames 704..796
	CHECK_EQ(continuityErrors(r, TrackType::Video, 34 * kMillisecond), 0);
}

TEST_CASE("Replace: missed deadline applies the fail-safe (drop / air original / hold)")
{
	StreamSpec spec;
	spec.duration = 70 * kSecond;
	const auto input = generate(spec);
	auto runWith = [&](sg::FailSafe fs, Runner &r) {
		r.run(input, 60 * kSecond,
		      {{25 * kSecond, [&] { r.engine.addReplace({15 * kSecond, 16 * kSecond}, sg::kAudioTrack, "slow"); }},
		       {26 * kSecond, [&] { r.engine.takeJobs(); }}});
		(void)fs;
	};
	{
		auto c = cfg30();
		c.processingFailSafe = sg::FailSafe::Drop;
		Runner r(c);
		runWith(c.processingFailSafe, r);
		CHECK_EQ(countOriginal(r, TrackType::Audio, 15 * kSecond, 16 * kSecond), 0u);
		CHECK_EQ(countOriginal(r, TrackType::Video, 15 * kSecond, 16 * kSecond), 30u);
		CHECK(!r.engine.snapshot().holding);
		CHECK_EQ(r.engine.snapshot().heldExtra, 0);
		// A late result is refused.
		CHECK_EQ(continuityErrors(r, TrackType::Video, 34 * kMillisecond), 0);
	}
	{
		auto c = cfg30();
		c.processingFailSafe = sg::FailSafe::AirOriginal;
		Runner r(c);
		runWith(c.processingFailSafe, r);
		CHECK_EQ(countOriginal(r, TrackType::Audio, 15 * kSecond, 16 * kSecond), 46u); // frames 704..749
	}
	{
		auto c = cfg30();
		c.processingFailSafe = sg::FailSafe::Hold;
		c.maxHold = 3 * kSecond;
		Runner r(c);
		bool sawHolding = false;
		std::multimap<Micros, std::function<void()>> acts{
			{25 * kSecond, [&] { r.engine.addReplace({15 * kSecond, 16 * kSecond}, sg::kAudioTrack, "slow"); }},
			{26 * kSecond, [&] { r.engine.takeJobs(); }}};
		for (Micros t = 45 * kSecond; t < 48 * kSecond; t += 100 * kMillisecond)
			acts.emplace(t, [&] { sawHolding = sawHolding || r.engine.snapshot().holding; });
		r.run(input, 60 * kSecond, acts);
		CHECK(sawHolding);
		const auto s = r.engine.snapshot();
		CHECK(absd(s.heldExtra - 3 * kSecond) <= 2 * kMillisecond);
		CHECK(absd(s.effectiveDelay - 33 * kSecond) <= 2 * kMillisecond);
		CHECK_EQ(countOriginal(r, TrackType::Audio, 15 * kSecond, 16 * kSecond), 0u);
		// After the hold the stream continues at its pace (no burst): every
		// packet after it leaves 3 s later relative to its timestamp.
		const Emitted &first = r.emitted.front(), &last = r.emitted.back();
		const Micros before = first.wall - first.packet.scheduleTs();
		CHECK(absd(last.wall - last.packet.scheduleTs() - before - 3 * kSecond) <= 2 * kMillisecond);
	}
}

TEST_CASE("Replace: invalid or late results are refused")
{
	StreamSpec spec;
	spec.duration = 60 * kSecond;
	const auto input = generate(spec);
	{
		Runner r(cfg30());
		sg::EditResult res;
		r.run(input, 55 * kSecond,
		      {{25 * kSecond, [&] { r.engine.addReplace({15 * kSecond, 16 * kSecond}, sg::kAudioTrack, "x"); }},
		       {26 * kSecond, [&] {
				auto js = r.engine.takeJobs();
				REQUIRE(js.size() == 1u);
				auto bad = processed(js[0]);
				bad.back().pts = bad.back().dts = 20 * kSecond; // outside the range
				res = r.engine.completeJob(js[0].id, bad);
			}}});
		CHECK(res.status == EditStatus::InvalidReplacement);
		CHECK(!res.detail.empty());
		CHECK_EQ(countOriginal(r, TrackType::Audio, 15 * kSecond, 16 * kSecond), 0u); // fail-safe: drop
	}
	{
		Runner r(cfg30());
		sg::EditResult res;
		std::vector<sg::ProcessingJob> js;
		r.run(input, 55 * kSecond,
		      {{25 * kSecond, [&] { r.engine.addReplace({15 * kSecond, 16 * kSecond}, sg::kAudioTrack, "x"); }},
		       {26 * kSecond, [&] { js = r.engine.takeJobs(); }},
		       {45'500 * kMillisecond, [&] { res = r.engine.completeJob(js.at(0).id, processed(js.at(0))); }}});
		CHECK(res.status == EditStatus::TooLate);
	}
}

TEST_CASE("Built-in freeze processor holds an already-aired picture")
{
	StreamSpec spec;
	spec.duration = 60 * kSecond;
	spec.bframes = true;
	const auto input = generate(spec);
	Runner r(cfg30());
	sg::EditResult done;
	r.run(input, 55 * kSecond,
	      {{25 * kSecond, [&] { r.engine.addReplace({15 * kSecond, 17 * kSecond}, sg::kVideoTrack, "freeze"); }},
	       {26 * kSecond, [&] {
			for (auto &j : r.engine.takeJobs())
				done = r.engine.completeJob(j.id, sg::processFreeze(j));
		}}});
	CHECK(done.ok());
	// Every frame in 15-17 s now carries the 14 s keyframe's picture.
	CHECK_EQ(countOriginal(r, TrackType::Video, 15 * kSecond, 17 * kSecond), 0u);
	CHECK_EQ(countOriginal(r, TrackType::Video, 14 * kSecond, 14 * kSecond + 1), 61u);
	CHECK_EQ(continuityErrors(r, TrackType::Video, 34 * kMillisecond), 0);
	// The intra copies leave the decoder in decode order: their presentation
	// times must ascend in that order too. (Frozen frames carry the 14 s
	// keyframe's payload; skip the real 14 s keyframe itself.)
	Micros prev = sg::kNegInf;
	int outOfOrder = 0, frozen = 0;
	for (const Emitted *e : r.track(TrackType::Video)) {
		if (e->original != 14 * kSecond || e->packet.dts <= 14 * kSecond)
			continue;
		++frozen;
		if (e->packet.pts <= prev)
			++outOfOrder;
		prev = e->packet.pts;
	}
	CHECK_EQ(frozen, 60);
	CHECK_EQ(outOfOrder, 0);
}

// --- Flags ----------------------------------------------------------------------

TEST_CASE("Flags: content under review is held; approval airs it unchanged")
{
	StreamSpec spec;
	spec.duration = 60 * kSecond;
	const auto input = generate(spec);
	Runner r(cfg30());
	sg::EditResult flag, ok;
	std::size_t pending = 0;
	r.run(input, 55 * kSecond,
	      {{25 * kSecond, [&] {
			sg::Flag f;
			f.range = {15'300 * kMillisecond, 15'800 * kMillisecond};
			f.label = "heck";
			f.source = "test";
			flag = r.engine.raiseFlag(f);
			pending = r.engine.snapshot().flags.size();
		}},
	       {30 * kSecond, [&] {
			auto s = r.engine.snapshot();
			REQUIRE(s.flags.size() == 1u);
			// Due at anchor (~34 ms: first frame arrival) + 30 s + 15 s.
			CHECK(absd(s.flags[0].timeLeft - 15 * kSecond) < 50 * kMillisecond);
			ok = r.engine.resolveFlag(flag.id, sg::FlagDecision::Allow);
		}}});
	REQUIRE(flag.ok());
	CHECK_EQ(pending, 1u);
	CHECK(ok.ok());
	CHECK(r.engine.snapshot().flags.empty());
	CHECK_EQ(r.engine.snapshot().droppedPackets, 0u);
	CHECK_EQ(r.engine.snapshot().effectiveDelay, 30 * kSecond);
}

TEST_CASE("Flags: unanswered at the deadline -> cut / mute per policy")
{
	StreamSpec spec;
	spec.duration = 70 * kSecond;
	const auto input = generate(spec);
	{
		Runner r(cfg30());
		r.run(input, 65 * kSecond, {{25 * kSecond, [&] {
						     sg::Flag f;
						     f.range = {15'300 * kMillisecond, 15'800 * kMillisecond};
						     f.deadlinePolicy = sg::GatePolicy::Cut;
						     r.engine.raiseFlag(f);
					     }}});
		CHECK_EQ(countOriginal(r, TrackType::Video, 15 * kSecond, 16 * kSecond), 0u);
		CHECK_EQ(countOriginal(r, TrackType::Audio, 15 * kSecond, 16 * kSecond), 0u);
		CHECK_EQ(r.engine.snapshot().effectiveDelay, 29 * kSecond);
		CHECK_EQ(continuityErrors(r, TrackType::Video, 34 * kMillisecond), 0);
		CHECK_EQ(continuityErrors(r, TrackType::Audio, 22 * kMillisecond), 0);
		// The cut came at the on-air head: no stall, A/V still share one shift.
		for (const Emitted *e : r.track(TrackType::Audio))
			if (e->original >= 16 * kSecond)
				CHECK_EQ(e->packet.pts, e->original - kSecond);
	}
	{
		Runner r(cfg30(true));
		r.run(input, 65 * kSecond, {{25 * kSecond, [&] {
						     sg::Flag f;
						     f.range = {15'300 * kMillisecond, 15'800 * kMillisecond};
						     f.deadlinePolicy = sg::GatePolicy::Mute;
						     r.engine.raiseFlag(f);
					     }}});
		CHECK_EQ(countOriginal(r, TrackType::Video, 15 * kSecond, 16 * kSecond), 30u);
		CHECK_EQ(countOriginal(r, TrackType::Audio, 15'300 * kMillisecond, 15'800 * kMillisecond), 0u);
		CHECK(countOriginal(r, TrackType::Audio, 15 * kSecond, 15'300 * kMillisecond) > 10u);
		CHECK(countMarker(r, TrackType::Audio, kSilentMarker) >= 23u);
		CHECK_EQ(r.engine.snapshot().effectiveDelay, 30 * kSecond);
	}
}

TEST_CASE("Flags: Hold extends the delay until the streamer answers")
{
	StreamSpec spec;
	spec.duration = 70 * kSecond;
	const auto input = generate(spec);
	auto c = cfg30();
	c.maxHold = 8 * kSecond;
	Runner r(c);
	sg::EditResult flag;
	bool held = false;
	r.run(input, 65 * kSecond,
	      {{25 * kSecond, [&] {
			sg::Flag f;
			f.range = {15'300 * kMillisecond, 15'800 * kMillisecond};
			f.deadlinePolicy = sg::GatePolicy::Hold;
			flag = r.engine.raiseFlag(f);
		}},
	       {46 * kSecond, [&] { held = r.engine.snapshot().holding; }},
	       {47 * kSecond, [&] { r.engine.resolveFlag(flag.id, sg::FlagDecision::Allow); }}});
	CHECK(held);
	const auto s = r.engine.snapshot();
	// Due at ~45.03 s, answered at 47 s.
	CHECK(absd(s.heldExtra - 2 * kSecond) <= 50 * kMillisecond);
	CHECK_EQ(s.effectiveDelay, 30 * kSecond + s.heldExtra);
	CHECK_EQ(s.droppedPackets, 0u);
	CHECK_EQ(continuityErrors(r, TrackType::Video, 34 * kMillisecond), 0);
}

TEST_CASE("Flags: holds never push the delay past the maximum")
{
	StreamSpec spec;
	spec.duration = 160 * kSecond;
	const auto input = generate(spec);
	sg::EngineConfig c;
	c.delay = 118 * kSecond;
	c.maxHold = 10 * kSecond;
	Runner r(c);
	r.run(input, 150 * kSecond, {{20 * kSecond, [&] {
					      sg::Flag f;
					      f.range = {15 * kSecond, 15'500 * kMillisecond};
					      f.deadlinePolicy = sg::GatePolicy::Hold;
					      r.engine.raiseFlag(f);
				      }}});
	const auto s = r.engine.snapshot();
	// Held only ~2 s (up to the 120 s cap), then the fallback cut applied.
	CHECK(s.heldExtra <= 2 * kSecond + 40 * kMillisecond);
	CHECK(s.effectiveDelay <= sg::EngineConfig::kMaxDelay);
	CHECK_EQ(countOriginal(r, TrackType::Video, 15 * kSecond, 16 * kSecond), 0u);
}

TEST_CASE("Flags: automatic actions and resolving to a bleep")
{
	StreamSpec spec;
	spec.duration = 60 * kSecond;
	const auto input = generate(spec);
	Runner r(cfg30());
	sg::EditResult cut, review, bleep;
	r.run(input, 30 * kSecond,
	      {{25 * kSecond, [&] {
			sg::Flag f;
			f.range = {10 * kSecond, 11 * kSecond};
			f.action = sg::FlagAction::Cut;
			cut = r.engine.raiseFlag(f);
			f.range = {15 * kSecond, 16 * kSecond};
			f.action = sg::FlagAction::Review;
			review = r.engine.raiseFlag(f);
			bleep = r.engine.resolveFlag(review.id, sg::FlagDecision::Bleep);
		}}});
	CHECK(cut.ok());
	CHECK(bleep.ok());
	const auto s = r.engine.snapshot();
	REQUIRE(s.cuts.size() == 2u);
	CHECK(s.cuts[0].kind == sg::EditKind::Cut);
	CHECK(s.cuts[1].kind == sg::EditKind::Replace);
	CHECK(s.cuts[1].effect == std::string("bleep"));
	CHECK(s.flags.empty());
}

// --- Refill -------------------------------------------------------------------------

TEST_CASE("Refill restores the delay with frozen filler, timelines stay continuous")
{
	for (bool bframes : {false, true}) {
		StreamSpec spec;
		spec.duration = 80 * kSecond;
		spec.bframes = bframes;
		const auto input = generate(spec);
		Runner r(cfg30(true));
		sg::EditResult cut, fill;
		Micros effAfterCut = 0;
		r.run(input, 75 * kSecond,
		      {{25 * kSecond, [&] {
				cut = r.engine.addCut({15 * kSecond, 20 * kSecond});
				effAfterCut = r.engine.snapshot().effectiveDelay;
			}},
		       {26 * kSecond, [&] { fill = r.engine.refill(); }}});
		REQUIRE(cut.ok());
		REQUIRE(fill.ok());
		CHECK_EQ(effAfterCut, 25 * kSecond);
		const auto s = r.engine.snapshot();
		// The refill is rounded up to whole audio frames (235 x 21.333 ms).
		CHECK_EQ(s.effectiveDelay, 25 * kSecond + 235 * 21'333);
		CHECK(s.cuts.empty()); // both retired
		CHECK(s.fillerPackets > 150u + 200u);
		CHECK_EQ(continuityErrors(r, TrackType::Video, 2 * 34 * kMillisecond), 0);
		int crowded = 0; // frames closer than one interval (two in one CFR slot)
		const auto vv0 = r.track(TrackType::Video);
		for (std::size_t i = 1; i < vv0.size(); ++i)
			if (vv0[i]->packet.dts - vv0[i - 1]->packet.dts < 33'000)
				++crowded;
		CHECK_EQ(crowded, 0);
		// The filler sits on the audio frame grid: no gap and no overlap
		// around it (the cut seam itself may leave less than one frame).
		CHECK_EQ(continuityErrors(r, TrackType::Audio, 22 * kMillisecond), 0);
		int offGrid = 0;
		const auto aa = r.track(TrackType::Audio);
		for (std::size_t i = 1; i < aa.size(); ++i) {
			const Micros d = aa[i]->packet.pts - aa[i - 1]->packet.pts;
			const bool seam = aa[i]->original >= 20 * kSecond && aa[i - 1]->original < 15 * kSecond;
			if (!seam && (d < 21'000 || d > 21'700))
				++offGrid;
		}
		CHECK_EQ(offGrid, 0);
		// Filler is the last aired keyframe and silence.
		CHECK(countMarker(r, TrackType::Audio, kSilentMarker) > 200u);
		// After both, content airs a full delay after capture again
		// (+34 ms: the first frame's arrival anchors the schedule).
		// Lag = wall time minus capture (decode) time minus the delay. It
		// must be what it was before any edit (the schedule's anchor).
		auto lagOf = [](const Emitted *e, Micros delay) {
			return e->wall - (e->original - (e->packet.pts - e->packet.dts)) - delay;
		};
		const auto vv = r.track(TrackType::Video);
		CHECK(absd(lagOf(vv.back(), s.effectiveDelay) - lagOf(vv.front(), 30 * kSecond)) <= 2 * kMillisecond);
	}
}

TEST_CASE("Refill is undoable until its filler is queued; budget rules hold")
{
	StreamSpec spec;
	spec.duration = 60 * kSecond;
	const auto input = generate(spec);
	Runner r(cfg30());
	sg::EditResult nothing, fill, undo;
	r.run(input, 30 * kSecond, {{25 * kSecond, [&] {
					     nothing = r.engine.refill();
					     fill = r.engine.refill(3 * kSecond);
					     CHECK_EQ(r.engine.snapshot().effectiveDelay, 30 * kSecond + 141 * 21'333);
					     undo = r.engine.undo();
				     }}});
	CHECK(nothing.status == EditStatus::NothingToDo);
	CHECK(fill.ok());
	CHECK(undo.ok());
	CHECK_EQ(r.engine.snapshot().effectiveDelay, 30 * kSecond);
}

TEST_CASE("Auto refill at the cut: viewers see a hold instead of a skip, delay never shrinks")
{
	StreamSpec spec;
	spec.duration = 80 * kSecond;
	const auto input = generate(spec);
	auto c = cfg30(true);
	c.refillMode = sg::RefillMode::AtCut;
	Runner r(c);
	sg::EditResult cut;
	Micros effLater = 0;
	r.run(input, 75 * kSecond,
	      {{25 * kSecond, [&] { cut = r.engine.addCut({15 * kSecond, 20 * kSecond}); }},
	       {26 * kSecond, [&] { effLater = r.engine.snapshot().effectiveDelay; }}});
	REQUIRE(cut.ok());
	// Compensated as soon as the cut's end was known: 235 audio frames.
	CHECK_EQ(effLater, 25 * kSecond + 235 * 21'333);
	const auto s = r.engine.snapshot();
	CHECK_EQ(s.effectiveDelay, 25 * kSecond + 235 * 21'333);
	CHECK(!s.canUndo); // automatic refills stay out of the undo history
	CHECK_EQ(countOriginal(r, TrackType::Video, 15 * kSecond, 20 * kSecond), 0u);
	CHECK_EQ(countOriginal(r, TrackType::Audio, 15 * kSecond, 20 * kSecond), 0u);
	CHECK_EQ(continuityErrors(r, TrackType::Video, 2 * 34 * kMillisecond), 0);
	CHECK_EQ(continuityErrors(r, TrackType::Audio, 22 * kMillisecond), 0);
	// The hold sits at the seam: content after the cut airs at its normal
	// time again, and the frozen picture is from before the cut (14 s).
	for (const Emitted *e : r.track(TrackType::Video))
		if (e->original >= 20 * kSecond && e->original != 14 * kSecond)
			CHECK(absd(e->packet.pts - (e->original + 13'333)) <= kMillisecond);
	CHECK(countOriginal(r, TrackType::Video, 14 * kSecond, 14 * kSecond + 1) > 100u);
}

TEST_CASE("Auto refill at the cut is withdrawn when the cut is undone")
{
	StreamSpec spec;
	spec.duration = 60 * kSecond;
	const auto input = generate(spec);
	auto c = cfg30(true);
	c.refillMode = sg::RefillMode::AtCut;
	Runner r(c);
	std::size_t editsBefore = 0;
	r.run(input, 55 * kSecond,
	      {{25 * kSecond, [&] { r.engine.addCut({15 * kSecond, 20 * kSecond}); }},
	       {26 * kSecond, [&] {
			editsBefore = r.engine.snapshot().cuts.size();
			CHECK(r.engine.undo().ok());
		}}});
	CHECK_EQ(editsBefore, 2u); // the cut and its refill
	const auto s = r.engine.snapshot();
	CHECK_EQ(s.effectiveDelay, 30 * kSecond);
	CHECK_EQ(s.fillerPackets, 0u);
	CHECK_EQ(s.droppedPackets, 0u);
}

TEST_CASE("Gradual auto refill wins the delay back in short holds")
{
	StreamSpec spec;
	spec.duration = 120 * kSecond;
	const auto input = generate(spec);
	auto c = cfg30(true);
	c.refillMode = sg::RefillMode::Gradual;
	c.refillChunk = 500 * kMillisecond;
	c.refillInterval = 3 * kSecond;
	Runner r(c);
	Micros effAt40 = 0;
	std::size_t insertsAt40 = 0;
	r.run(input, 115 * kSecond,
	      {{25 * kSecond, [&] { r.engine.addCut({15 * kSecond, 17 * kSecond}); }},
	       {40 * kSecond, [&] {
			const auto s = r.engine.snapshot();
			effAt40 = s.effectiveDelay;
			for (const auto &e : s.cuts)
				insertsAt40 += e.kind == sg::EditKind::Insert;
		}}});
	// 2 s back in 4 holds of ~0.5 s, one every 3 s: done well before 40 s.
	CHECK(effAt40 >= 30 * kSecond);
	CHECK(effAt40 < 30 * kSecond + 4 * 21'333 + 1);
	const auto s = r.engine.snapshot();
	CHECK(s.effectiveDelay >= 30 * kSecond);
	CHECK(s.fillerPackets > 4u * (15 + 23));
	CHECK_EQ(continuityErrors(r, TrackType::Video, 2 * 34 * kMillisecond), 0);
	CHECK_EQ(continuityErrors(r, TrackType::Audio, 22 * kMillisecond), 0);
	(void)insertsAt40;
}

// --- Memory -----------------------------------------------------------------------

TEST_CASE("Disk spill: identical output, bounded RAM, files cleaned up")
{
	StreamSpec spec;
	spec.duration = 50 * kSecond;
	const auto input = generate(spec);
	const auto dir = (std::filesystem::temp_directory_path() / "streamguard-test-spill").string();
	std::filesystem::remove_all(dir);

	Runner ram(cfg30());
	ram.run(input, 50 * kSecond, {{25 * kSecond, [&] { ram.engine.addCut({15 * kSecond, 20 * kSecond}); }}});

	auto c = cfg30();
	c.ramLimitBytes = 256 * 1024;
	c.spillDir = dir;
	Runner disk(c);
	sg::EngineSnapshot mid;
	disk.run(input, 50 * kSecond,
		 {{25 * kSecond, [&] { disk.engine.addCut({15 * kSecond, 20 * kSecond}); }},
		  {28 * kSecond, [&] { mid = disk.engine.snapshot(); }}});
	CHECK(mid.diskBytes > 1'500'000u);
	CHECK(mid.ramBytes <= 256u * 1024u);
	CHECK_EQ(mid.bufferedBytes, mid.ramBytes + mid.diskBytes);
	REQUIRE(ram.emitted.size() == disk.emitted.size());
	int diff = 0;
	for (std::size_t i = 0; i < ram.emitted.size(); ++i) {
		const auto &a = ram.emitted[i], &b = disk.emitted[i];
		if (a.original != b.original || a.packet.pts != b.packet.pts || a.wall != b.wall ||
		    a.packet.size() != b.packet.size())
			++diff;
	}
	CHECK_EQ(diff, 0);
	disk.engine.reset();
	std::size_t files = 0;
	for ([[maybe_unused]] auto &f : std::filesystem::directory_iterator(dir))
		++files;
	CHECK_EQ(files, 0u);
	std::filesystem::remove_all(dir);
}

TEST_CASE("Overflow: DropOldest keeps the buffer under the cap; StopOutput reports")
{
	StreamSpec spec;
	spec.duration = 40 * kSecond;
	const auto input = generate(spec);
	{
		auto c = cfg30();
		c.maxBufferBytes = 600 * 1024; // ~8 s of this stream
		c.overflow = sg::OverflowPolicy::DropOldest;
		Runner r(c);
		std::size_t maxBytes = 0;
		std::multimap<Micros, std::function<void()>> acts;
		for (Micros t = kSecond; t < 40 * kSecond; t += kSecond)
			acts.emplace(t, [&] { maxBytes = std::max(maxBytes, r.engine.snapshot().bufferedBytes); });
		r.run(input, 40 * kSecond, acts);
		CHECK(r.engine.snapshot().overflowed);
		CHECK(r.engine.snapshot().droppedPackets > 0u);
		CHECK(maxBytes <= 600u * 1024u);
		CHECK_EQ(continuityErrors(r, TrackType::Video, 34 * kMillisecond), 0);
	}
	{
		auto c = cfg30();
		c.maxBufferBytes = 600 * 1024;
		Runner r(c);
		r.run(input, 12 * kSecond);
		CHECK(r.engine.snapshot().overflowed);
		CHECK_EQ(r.engine.snapshot().droppedPackets, 0u);
	}
}

TEST_CASE("Preview returns the GOP containing a time, keyframe first")
{
	StreamSpec spec;
	spec.duration = 20 * kSecond;
	spec.bframes = true;
	const auto input = generate(spec);
	Runner r(cfg30());
	std::vector<sg::Packet> gop;
	r.run(input, 15 * kSecond, {{15 * kSecond, [&] { gop = r.engine.previewGop(7'500 * kMillisecond); }}});
	REQUIRE(gop.size() == 30u);
	CHECK(gop.front().keyframe);
	CHECK_EQ(gop.front().pts, 7 * kSecond);
	for (auto &p : gop)
		CHECK(p.isVideo() && p.data);
}

// --- Keyword rules -------------------------------------------------------------------

TEST_CASE("Keyword rules: parse, words, prefixes, phrases, regex, confidence")
{
	std::string err;
	const auto rs = sg::RuleSet::parse(R"(
# profanity list
[mild]
action = bleep
pad_ms = 100
words = darn, heck*, "oh no"   ; trailing comment

[strong]
action = review
deadline = mute
min_confidence = 0.5
regex = ^fr[i1]ck$
)",
					   &err);
	CHECK(err.empty());
	REQUIRE(rs.rules().size() == 2u);
	CHECK(rs.rules()[0].action == sg::FlagAction::Bleep);
	CHECK(rs.rules()[1].deadline == sg::GatePolicy::Mute);

	auto w = [](const char *t, double s, double e, float c = 1.0f) {
		return sg::Word{t, static_cast<Micros>(s * 1e6), static_cast<Micros>(e * 1e6), c};
	};
	const std::vector<sg::Word> words{
		w("Well,", 10.0, 10.3), w("DARN", 10.4, 10.7), w("it", 10.75, 10.9), w("heckin'", 12.0, 12.4),
		w("oh", 14.0, 14.2), w("no!", 14.25, 14.5), w("fr1ck", 16.0, 16.3, 0.9f), w("frick", 18.0, 18.3, 0.2f),
		w("hecktic", 20.0, 20.5)};
	const auto flags = rs.match(words);
	REQUIRE(flags.size() == 5u);
	CHECK_EQ(flags[0].range.start, 10'300 * kMillisecond);
	CHECK_EQ(flags[0].range.end, 10'800 * kMillisecond);
	CHECK(flags[0].action == sg::FlagAction::Bleep);
	CHECK(flags[0].source == std::string("keyword:mild"));
	CHECK(flags[1].label == std::string("heckin'"));
	CHECK(flags[2].label == std::string("oh no!"));
	CHECK_EQ(flags[2].range.end, 14'600 * kMillisecond);
	CHECK(flags[3].label == std::string("hecktic")); // heck* is a prefix match
	CHECK(flags[4].action == sg::FlagAction::Review);
	CHECK(flags[4].label == std::string("fr1ck")); // 0.2 confidence one ignored

	std::string bad;
	sg::RuleSet::parse("[x]\naction = explode\nregex = (\nfoo\n", &bad);
	CHECK(bad.find("line 2") != std::string::npos);
}

TEST_CASE("Sounds-like keys: Roman and Devanagari agree, recognition slips forgiven")
{
	using sg::RuleSet;
	auto same = [](const char *a, const char *b) { return RuleSet::phoneticKey(a) == RuleSet::phoneticKey(b); };
	CHECK(RuleSet::phoneticKey("kutte") == std::string("KTi"));
	CHECK(same("kutte", "कुत्ते"));
	CHECK(same("kutti", "गुटी"));      // k/g, t/T, e/i
	CHECK(same("bache", "मच्छे"));     // b/m, ch/chh
	CHECK(same("bacche", "बच्चे"));
	CHECK(same("madarchod", "मादरचोद"));
	CHECK(same("behenchod", "भेनचोद"));
	CHECK(same("chutiya", "चूतिया"));
	CHECK(same("kaminey", "कमीने"));
	CHECK(same("bhosdike", "भोसड़ीके"));
	// ... but different words stay different.
	CHECK(!same("gandu", "ganda"));   // dirty
	CHECK(!same("harami", "राम"));
	CHECK(!same("chutiya", "छोटा"));  // small
	// Punctuation that sticks to Devanagari words is ignored.
	CHECK(RuleSet::normalise("बच्चे।") == RuleSet::normalise("बच्चे"));
}

TEST_CASE("Sounds-like rules catch misheard and merged words; exact rules don't")
{
	auto w = [](const char *t, double s) {
		return sg::Word{t, static_cast<Micros>(s * 1e6), static_cast<Micros>((s + 0.3) * 1e6), 0.5f};
	};
	const auto fuzzy = sg::RuleSet::parse("[hi]\naction = bleep\nmatch = sounds-like\nwords = \"kutti ke bache\", chutiy*\n");
	const auto exact = sg::RuleSet::parse("[hi]\naction = bleep\nwords = \"kutti ke bache\"\n");
	// What the small model actually wrote for "kutti ke bache" in a test.
	const std::vector<sg::Word> heard{w("और", 1.0), w("गुटी", 1.3), w("के", 1.6), w("मच्छे", 1.9), w("यें", 2.2)};
	auto f = fuzzy.match(heard);
	REQUIRE(f.size() == 1u);
	CHECK(f[0].label == std::string("गुटी के मच्छे"));
	CHECK(exact.match(heard).empty());
	// Merged by the recogniser.
	CHECK_EQ(fuzzy.match({w("कुत्तीके", 1.0), w("बच्चे", 1.4)}).size(), 1u);
	// Prefix: chutiy* catches chutiye / चूतिया, not छोटा.
	CHECK_EQ(fuzzy.match({w("चूतिया", 1.0)}).size(), 1u);
	CHECK_EQ(fuzzy.match({w("chutiye", 1.0)}).size(), 1u);
	CHECK(fuzzy.match({w("छोटा", 1.0), w("बच्चा", 1.3)}).empty());
	// Ordinary speech doesn't trigger it.
	CHECK(fuzzy.match({w("गंदे", 1.0), w("के", 1.3), w("बच्चे", 1.6)}).empty());
	CHECK(fuzzy.match({w("कुत्ता", 1.0), w("भौंकता", 1.3), w("है", 1.6)}).empty());
	// A single-word rule never spans two words: "kamina" vs "काम ना" (don't work).
	const auto single = sg::RuleSet::parse("[hi]\naction = bleep\nmatch = sounds-like\nwords = kamina\n");
	CHECK(single.match({w("काम", 1.0), w("ना", 1.3), w("करो", 1.6)}).empty());
	CHECK_EQ(single.match({w("कमीना", 1.0)}).size(), 1u);
}

TEST_CASE("Live matching: phrases split across recognition passes are caught once")
{
	auto w = [](const char *t, double s, double e) {
		return sg::Word{t, static_cast<Micros>(s * 1e6), static_cast<Micros>(e * 1e6), 0.5f};
	};
	const auto rules = sg::RuleSet::parse("[hi]\naction = bleep\nmatch = sounds-like\nwords = \"kutti ke bache\"\n");
	sg::LiveMatcher m;
	// What two overlapping passes actually reported at 28 s in a test: the
	// first ends mid-phrase; the second re-hears the first word differently
	// and drops the repeated "के" (already reported).
	CHECK(m.push(rules, {w("गडियान्सा", 25.78, 27.48), w("कुटी", 27.80, 28.08), w("के", 28.22, 28.26)}).empty());
	auto f = m.push(rules, {w("गुटी", 27.80, 28.08), w("मिच्छे", 28.38, 28.98)});
	REQUIRE(f.size() == 1u);
	CHECK(f[0].label == std::string("गुटी के मिच्छे"));
	// The next pass hears it again: not reported twice.
	CHECK(m.push(rules, {w("गुटी", 27.81, 28.08), w("के", 28.20, 28.26), w("मिच्छे", 28.38, 28.98)}).empty());
	// A new occurrence later is.
	CHECK_EQ(m.push(rules, {w("कुटी", 39.0, 39.3), w("के", 39.4, 39.5), w("मिच्छे", 39.6, 40.0)}).size(), 1u);
}

TEST_CASE("Keyword rules drive the engine end to end")
{
	StreamSpec spec;
	spec.duration = 60 * kSecond;
	const auto input = generate(spec);
	const auto rs = sg::RuleSet::parse("[x]\naction = mute\npad_ms = 0\nwords = blah\n");
	Runner r(cfg30(true));
	r.run(input, 55 * kSecond, {{25 * kSecond, [&] {
					     std::vector<sg::Word> ws{{"blah", 15'000 * kMillisecond, 15'500 * kMillisecond},
								      {"fine", 15'600 * kMillisecond, 16'000 * kMillisecond}};
					     for (const auto &f : rs.match(ws))
						     CHECK(r.engine.raiseFlag(f).ok());
				     }}});
	CHECK_EQ(countOriginal(r, TrackType::Audio, 15 * kSecond, 15'500 * kMillisecond), 0u);
	CHECK(countOriginal(r, TrackType::Audio, 15'500 * kMillisecond, 16 * kSecond) > 20u);
}

// --- Output pump ----------------------------------------------------------------------

namespace {

struct FakeSink final : sg::Sink {
	std::string id;
	const sg::Clock *clock = nullptr;
	Micros failAt = -1;          // first write at/after this wall time fails
	Micros downFrom = -1;        // opens fail in [downFrom, downUntil)
	Micros downUntil = -1;
	bool neverOpen = false;
	bool open_ = false;
	std::vector<std::pair<Micros, sg::Packet>> got;
	int opens = 0;

	std::string name() const override { return id; }
	bool open(std::string &err) override
	{
		++opens;
		if (neverOpen || (clock->now() >= downFrom && clock->now() < downUntil)) {
			err = "refused";
			return false;
		}
		open_ = true;
		return true;
	}
	bool write(const sg::Packet &p) override
	{
		if (failAt >= 0 && clock->now() >= failAt) {
			failAt = -1;
			return false;
		}
		got.emplace_back(clock->now(), p);
		return true;
	}
	void close() override { open_ = false; }
	bool isOpen() const override { return open_; }
};

} // namespace

TEST_CASE("Output pump: reconnect resumes at a keyframe; other destinations unaffected")
{
	StreamSpec spec;
	spec.duration = 70 * kSecond;
	const auto input = generate(spec);
	sg::ManualClock clock;
	sg::DelayEngine engine(cfg30(), clock);
	sg::OutputPump pump(engine, clock);
	auto a = std::make_unique<FakeSink>();
	auto b = std::make_unique<FakeSink>();
	auto c = std::make_unique<FakeSink>();
	FakeSink *A = a.get(), *B = b.get(), *C = c.get();
	A->id = "a";
	B->id = "b";
	C->id = "c";
	A->clock = B->clock = C->clock = &clock;
	A->failAt = 40 * kSecond;
	A->downFrom = 40 * kSecond;
	A->downUntil = 45 * kSecond;
	C->neverOpen = true;
	pump.addSink(std::move(a));
	pump.addSink(std::move(b));
	pump.addSink(std::move(c));
	std::string err;
	CHECK(pump.start(err));
	CHECK(err.find("c:") == 0);

	std::size_t next = 0;
	sg::OutputPump::State st = sg::OutputPump::State::Running;
	for (Micros t = 0; t <= 70 * kSecond; t += kMillisecond) {
		clock.set(t);
		while (next < input.size() && input[next].arrival <= t)
			engine.push(input[next++].packet);
		st = pump.step();
	}
	CHECK(st == sg::OutputPump::State::Running);
	const auto status = pump.status();
	REQUIRE(status.size() == 3u);
	CHECK_EQ(status[0].reconnects, 1);
	CHECK(status[0].skipped > 0u);
	CHECK(status[2].gaveUp);
	CHECK(!status[1].gaveUp);
	CHECK_EQ(B->got.size(), engine.snapshot().emittedPackets);

	// A: nothing during the outage; resumes on a keyframe at/after 45 s;
	// output timestamps continue (no rebase).
	bool afterGap = false;
	int bad = 0;
	Micros prevVideo = sg::kNegInf;
	for (std::size_t i = 0; i < A->got.size(); ++i) {
		const auto &[wall, p] = A->got[i];
		if (wall >= 40 * kSecond && wall < 45 * kSecond)
			++bad;
		if (!afterGap && wall >= 45 * kSecond) {
			afterGap = true;
			if (!(p.isVideo() && p.keyframe))
				++bad;
		}
		if (p.isVideo()) {
			if (p.dts <= prevVideo)
				++bad;
			prevVideo = p.dts;
		}
	}
	CHECK(afterGap);
	CHECK_EQ(bad, 0);
	CHECK(A->got.back().second.pts > 39 * kSecond);
}

TEST_CASE("Output pump: fails once every destination has given up")
{
	sg::ManualClock clock;
	sg::DelayEngine engine(cfg30(), clock);
	sg::PumpConfig pc;
	pc.giveUpAfter = 5 * kSecond;
	sg::OutputPump pump(engine, clock, pc);
	auto s = std::make_unique<FakeSink>();
	s->id = "x";
	s->clock = &clock;
	s->neverOpen = true;
	FakeSink *S = s.get();
	pump.addSink(std::move(s));
	std::string err;
	CHECK(!pump.start(err));
	auto st = sg::OutputPump::State::Running;
	for (Micros t = 0; t <= 6 * kSecond && st == sg::OutputPump::State::Running; t += 10 * kMillisecond) {
		clock.set(t);
		st = pump.step();
	}
	CHECK(st == sg::OutputPump::State::Failed);
	CHECK(S->opens >= 3); // initial + retries every 2 s
}

// --- Soak --------------------------------------------------------------------------------

TEST_CASE("Soak: random edits, flags and refills never break the output")
{
	// STREAMGUARD_SOAK_MINUTES=720 runs the 12-hour version.
	Micros minutes = 20;
	if (const char *env = std::getenv("STREAMGUARD_SOAK_MINUTES"))
		minutes = std::max<Micros>(1, std::atoll(env));
	StreamSpec spec;
	spec.duration = minutes * 60 * kSecond;
	spec.bframes = true;
	const auto input = generate(spec);
	auto c = cfg30(true);
	c.delay = 45 * kSecond;
	c.minEffectiveDelay = 8 * kSecond;
	c.maxHold = 3 * kSecond;
	Runner r(c);
	std::mt19937 rng(1234);
	std::multimap<Micros, std::function<void()>> acts;
	int okEdits = 0;
	for (Micros t = 20 * kSecond; t < spec.duration; t += 7 * kSecond) {
		acts.emplace(t, [&, t] {
			std::uniform_int_distribution<int> kind(0, 9);
			std::uniform_int_distribution<Micros> off(2 * kSecond, 35 * kSecond);
			std::uniform_int_distribution<Micros> len(300 * kMillisecond, 3 * kSecond);
			const Micros a = t - off(rng);
			const sg::TimeRange range{a, a + len(rng)};
			sg::EditResult res;
			switch (kind(rng)) {
			case 0: res = r.engine.addCut(range); break;
			case 1: res = r.engine.addMute(range); break;
			case 2: res = r.engine.addMute(range, sg::kVideoTrack); break;
			case 3: res = r.engine.refill(); break;
			case 4: res = r.engine.undo(); break;
			case 5: res = r.engine.redo(); break;
			case 6: {
				sg::Flag f;
				f.range = range;
				f.deadlinePolicy = static_cast<sg::GatePolicy>(std::uniform_int_distribution<int>(0, 3)(rng));
				res = r.engine.raiseFlag(f);
				break;
			}
			case 7: res = r.engine.addReplace(range, sg::kAudioTrack, "silence"); break;
			case 8:
				for (auto &j : r.engine.takeJobs())
					res = r.engine.completeJob(j.id, sg::processSilence(j, nullptr));
				break;
			default:
				for (auto &f : r.engine.snapshot().flags)
					res = r.engine.resolveFlag(f.id, sg::FlagDecision::Mute);
				break;
			}
			if (res.ok())
				++okEdits;
			const auto s = r.engine.snapshot();
			CHECK(s.effectiveDelay >= c.minEffectiveDelay);
			// Holds may extend the delay, but never past the maximum.
			CHECK(s.effectiveDelay <= sg::EngineConfig::kMaxDelay + c.maxHold);
		});
	}
	std::size_t maxPackets = 0;
	int unexpectedStalls = 0;
	for (Micros t = 60 * kSecond; t < spec.duration; t += 60 * kSecond)
		acts.emplace(t, [&] {
			const auto s = r.engine.snapshot();
			maxPackets = std::max(maxPackets, s.bufferedPackets);
			// Only deliberate holds may stall (open cuts can't reach air
			// with this much delay).
			if (s.stalled && !s.holding)
				++unexpectedStalls;
		});
	r.run(input, spec.duration, acts, 5 * kMillisecond);
	CHECK(okEdits > static_cast<int>(minutes) * 3);
	// Per track monotonic with no backwards step. (Gaps are expected:
	// mutes without a silent frame, frozen video, holds.)
	CHECK_EQ(continuityErrors(r, TrackType::Video, 200 * kSecond), 0);
	CHECK_EQ(continuityErrors(r, TrackType::Audio, 200 * kSecond), 0);
	CHECK_EQ(unexpectedStalls, 0);
	// Bounded by the maximum delay (120 s of ~78 packets/s), however long.
	CHECK(maxPackets < static_cast<std::size_t>(78 * 125));
	CHECK(r.engine.snapshot().bufferedPackets < static_cast<std::size_t>(78 * 125));
}
