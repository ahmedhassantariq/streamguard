#include "mini_test.hpp"
#include "sim_stream.hpp"

#include "core/edit_list.hpp"
#include "core/packet_buffer.hpp"

#include <cstdlib>

using namespace sim;
using sg::EditStatus;
using sg::TrackType;

namespace {

sg::EngineConfig cfg30()
{
	sg::EngineConfig c;
	c.delay = 30 * kSecond;
	return c;
}

Micros absd(Micros a)
{
	return a < 0 ? -a : a;
}

// The properties the MVP promises, checked on everything that went to air:
//  * nothing whose original pts lies in `removed` was sent,
//  * every other packet was sent, shifted by exactly the removed length if it
//    comes after the cut (same shift for audio and video => in sync),
//  * per track, output timestamps are strictly increasing with no gap larger
//    than one frame (no freeze, no jump),
//  * each packet left at a constant offset from its output timestamp
//    (wall-clock continuity: the stream was never interrupted).
//
// `input` is the generated stream (no B-frames, so anchor = 0); completeness
// is checked for everything whose output timestamp is <= horizon.
void checkCutResult(const Runner &r, const std::vector<Timed> &input, sg::TimeRange removed, Micros horizon)
{
	const Micros len = removed.length();
	for (TrackType tt : {TrackType::Video, TrackType::Audio}) {
		const auto v = r.track(tt);
		std::size_t expected = 0, got = 0;
		for (const Timed &t : input) {
			if (t.packet.type != tt || removed.contains(t.packet.pts))
				continue;
			if (t.packet.pts - (t.packet.pts >= removed.end ? len : 0) <= horizon)
				++expected;
		}
		for (const Emitted *e : v)
			if (e->packet.scheduleTs() <= horizon)
				++got;
		CHECK_EQ(got, expected);
		if (v.empty())
			continue;
		const Micros base = v.front()->original - v.front()->packet.pts; // anchor offset
		const Micros wallOffset = v.front()->wall - v.front()->packet.scheduleTs();
		Micros prevSched = sg::kNegInf;
		int bad = 0;
		for (const Emitted *e : v) {
			const Micros orig = e->original;
			if (removed.contains(orig))
				++bad;
			const Micros shift = orig >= removed.end ? len : 0;
			if (e->packet.pts != orig - shift - base)
				++bad;
			const Micros sched = e->packet.scheduleTs();
			if (sched <= prevSched)
				++bad;
			if (prevSched != sg::kNegInf &&
			    sched - prevSched > (tt == TrackType::Video ? 34 * kMillisecond : 22 * kMillisecond))
				++bad;
			// Polled every 1 ms, so a packet leaves within 1 ms of its slot.
			if (absd(e->wall - sched - wallOffset) > kMillisecond)
				++bad;
			prevSched = sched;
		}
		CHECK_EQ(bad, 0);
	}
	// Audio and video share the same anchor => same mapping => in sync.
	const auto vv = r.track(TrackType::Video);
	const auto aa = r.track(TrackType::Audio);
	if (!vv.empty() && !aa.empty()) {
		// Find the audio packet presented closest to the first post-cut video
		// frame; its offset must be under one audio frame.
		for (const Emitted *e : vv) {
			if (e->original < removed.end)
				continue;
			Micros best = sg::kNegInf;
			for (const Emitted *a : aa)
				if (best == sg::kNegInf || absd(a->packet.pts - e->packet.pts) < absd(best - e->packet.pts))
					best = a->packet.pts;
			CHECK(absd(best - e->packet.pts) <= 11 * kMillisecond);
			CHECK_EQ(e->original - removed.end, (e->packet.pts + (vv.front()->original - vv.front()->packet.pts)) -
								    (removed.end - len));
			break;
		}
	}
}

} // namespace

// ---------------------------------------------------------------------------

TEST_CASE("PacketBuffer waits for a keyframe and indexes GOPs")
{
	sg::PacketBuffer b;
	sg::Packet a;
	a.type = TrackType::Audio;
	a.pts = a.dts = 0;
	CHECK(!b.push(a)); // nothing before the first keyframe
	sg::Packet v;
	v.type = TrackType::Video;
	v.pts = v.dts = 0;
	v.keyframe = true;
	CHECK(b.push(v));
	v.keyframe = false;
	v.pts = v.dts = 500 * kMillisecond;
	CHECK(b.push(v));
	v.keyframe = true;
	v.pts = v.dts = kSecond;
	CHECK(b.push(v));
	CHECK_EQ(b.keyframes().size(), 2u);
	CHECK_EQ(b.keyframeAtOrBefore(700 * kMillisecond)->pts, 0);
	CHECK_EQ(b.keyframeAtOrAfter(700 * kMillisecond)->pts, kSecond);
	CHECK_EQ(b.keyframeAtOrAfter(kSecond)->pts, kSecond);
	CHECK(!b.keyframeAtOrAfter(kSecond + 1));
	b.pruneKeyframes(0);
	CHECK_EQ(b.keyframes().size(), 1u);
}

TEST_CASE("EditList merges overlaps and supports undo/redo")
{
	sg::EditList e;
	auto mk = [](Micros s, Micros en) {
		sg::Cut c;
		c.requested = {s, en};
		c.start = {s, s};
		c.end = sg::KeyPoint{en, en};
		return c;
	};
	auto a = e.add(mk(10, 20));
	e.add(mk(15, 30));
	e.add(mk(40, 50));
	auto m = e.merged();
	REQUIRE(m.size() == 2u);
	CHECK_EQ(m[0].start.pts, 10);
	CHECK_EQ(m[0].end->pts, 30);
	CHECK_EQ(m[0].length(), 20);
	CHECK_EQ(m[1].length(), 10);

	e.undo();
	CHECK_EQ(e.merged().size(), 1u);
	e.redo();
	CHECK_EQ(e.merged().size(), 2u);
	e.remove(a);
	CHECK_EQ(e.merged()[0].start.pts, 15);
	e.undo();
	CHECK_EQ(e.merged()[0].start.pts, 10);
	// A new edit drops the redo branch.
	e.undo();
	e.add(mk(60, 70));
	CHECK(!e.canRedo());
	e.forget({a});
	CHECK(!e.find(a));
}

TEST_CASE("MVP: 30 s delay, remove a 5 s segment before broadcast, no gap, A/V in sync")
{
	StreamSpec spec;
	spec.duration = 70 * kSecond;
	const auto input = generate(spec);
	Runner r(cfg30());
	sg::EditResult res;
	// The moderator marks 15-20 s at wall 25 s: captured, not yet on air
	// (input 15 s goes out at wall ~45 s).
	r.run(input, 70 * kSecond,
	      {{25 * kSecond, [&] { res = r.engine.addCut({15 * kSecond, 20 * kSecond}); }}});
	REQUIRE(res.ok());
	CHECK_EQ(res.startPts, 15 * kSecond);
	CHECK_EQ(*res.endPts, 20 * kSecond);

	const sg::TimeRange removed{15 * kSecond, 20 * kSecond};
	auto snap = r.engine.snapshot();
	CHECK_EQ(snap.effectiveDelay, 25 * kSecond);
	CHECK(snap.cuts.empty());   // retired once fully past
	CHECK(!snap.canUndo);       // ...and can no longer be undone
	CHECK_EQ(snap.droppedPackets, 150u + 234u); // 5 s of 30 fps video + AAC frames 704..937

	// By wall 70 s the output timeline has reached ~39.97 s.
	checkCutResult(r, input, removed, 39 * kSecond);
}

TEST_CASE("Selection is snapped outward to keyframes")
{
	StreamSpec spec;
	spec.duration = 40 * kSecond;
	const auto input = generate(spec);
	Runner r(cfg30());
	sg::EditResult res;
	r.run(input, 40 * kSecond,
	      {{25 * kSecond, [&] { res = r.engine.addCut({15'400 * kMillisecond, 19'600 * kMillisecond}); }}});
	REQUIRE(res.ok());
	CHECK_EQ(res.startPts, 15 * kSecond);
	CHECK_EQ(*res.endPts, 20 * kSecond);
}

TEST_CASE("Edits touching broadcast content are refused or trimmed")
{
	StreamSpec spec;
	spec.duration = 60 * kSecond;
	const auto input = generate(spec);
	Runner r(cfg30());
	sg::EditResult past, partial;
	r.run(input, 50 * kSecond,
	      {{40'500 * kMillisecond, [&] {
			past = r.engine.addCut({5 * kSecond, 9 * kSecond});
			partial = r.engine.addCut({9'500 * kMillisecond, 13 * kSecond});
		}}});
	CHECK(past.status == EditStatus::AlreadyBroadcast);
	REQUIRE(partial.ok());
	// On air is ~10.43 s; keyframe 10 s is committed, so the start moves to 11 s.
	CHECK_EQ(partial.startPts, 11 * kSecond);
	CHECK_EQ(*partial.endPts, 13 * kSecond);
	int inCut = 0, committedPart = 0;
	for (auto &e : r.emitted) {
		if (e.original >= 11 * kSecond && e.original < 13 * kSecond)
			++inCut;
		if (e.original >= 10 * kSecond && e.original < 11 * kSecond)
			++committedPart;
	}
	CHECK_EQ(inCut, 0);
	CHECK(committedPart > 70); // 10-11 s still went out (30 video + ~47 audio)
}

TEST_CASE("Undo before air restores everything; undo after air is refused")
{
	StreamSpec spec;
	spec.duration = 60 * kSecond;
	const auto input = generate(spec);
	{
		Runner r(cfg30());
		sg::EditResult undo;
		bool redoAvailable = false;
		r.run(input, 60 * kSecond,
		      {{25 * kSecond, [&] { r.engine.addCut({15 * kSecond, 20 * kSecond}); }},
		       {30 * kSecond, [&] {
				undo = r.engine.undo();
				redoAvailable = r.engine.snapshot().canRedo;
			}}});
		CHECK(undo.ok());
		CHECK(redoAvailable);
		CHECK_EQ(r.engine.snapshot().droppedPackets, 0u);
		CHECK_EQ(r.engine.snapshot().effectiveDelay, 30 * kSecond);
		// Once 15 s has aired, redoing the cut is impossible and is forgotten.
		CHECK(!r.engine.snapshot().canRedo);
	}
	{
		Runner r(cfg30());
		sg::EditResult undo;
		r.run(input, 50 * kSecond,
		      {{25 * kSecond, [&] { r.engine.addCut({15 * kSecond, 20 * kSecond}); }},
		       {46 * kSecond, [&] { undo = r.engine.undo(); }}});
		CHECK(undo.status == EditStatus::AlreadyBroadcast || undo.status == EditStatus::NothingToDo);
		CHECK(r.engine.snapshot().droppedPackets > 0u);
	}
}

TEST_CASE("B-frame streams: cut on closed GOPs keeps dts monotonic and A/V synced")
{
	StreamSpec spec;
	spec.bframes = true;
	spec.duration = 70 * kSecond;
	const auto input = generate(spec);
	Runner r(cfg30());
	sg::EditResult res;
	r.run(input, 70 * kSecond, {{25 * kSecond, [&] { res = r.engine.addCut({15 * kSecond, 20 * kSecond}); }}});
	REQUIRE(res.ok());
	CHECK_EQ(res.startPts, 15 * kSecond);
	CHECK_EQ(*res.endPts, 20 * kSecond);

	const sg::TimeRange removed{15 * kSecond, 20 * kSecond};
	auto vv = r.track(TrackType::Video);
	REQUIRE(!vv.empty());
	Micros prevDts = sg::kNegInf;
	int bad = 0;
	const Micros base = vv.front()->original - vv.front()->packet.pts;
	for (auto *e : vv) {
		if (removed.contains(e->original))
			++bad;
		if (e->packet.dts <= prevDts)
			++bad;
		if (e->packet.dts > e->packet.pts)
			++bad;
		const Micros shift = e->original >= removed.end ? removed.length() : 0;
		if (e->packet.pts != e->original - shift - base)
			++bad;
		prevDts = e->packet.dts;
	}
	CHECK_EQ(bad, 0);
	for (auto *e : r.track(TrackType::Audio)) {
		const Micros shift = e->original >= removed.end ? removed.length() : 0;
		CHECK_EQ(e->packet.pts, e->original - shift - base);
	}
}

TEST_CASE("Emergency 'cut last N seconds' resolves its end on the next keyframe")
{
	StreamSpec spec;
	spec.duration = 90 * kSecond;
	const auto input = generate(spec);
	Runner r(cfg30());
	sg::EditResult res;
	r.run(input, 90 * kSecond, {{50'500 * kMillisecond, [&] { res = r.engine.cutLast(5 * kSecond); }}});
	REQUIRE(res.ok());
	CHECK_EQ(res.startPts, 45 * kSecond);
	// Live edge ~50.43 s: the end keyframe (51 s) has not arrived yet.
	CHECK(!res.endPts.has_value());
	auto snap = r.engine.snapshot();
	CHECK_EQ(snap.effectiveDelay, 24 * kSecond);
	CHECK(!snap.stalled);
	for (auto &e : r.emitted)
		CHECK(!(e.original >= 45 * kSecond && e.original < 51 * kSecond));
	// Continuity across the seam.
	auto vv = r.track(TrackType::Video);
	for (std::size_t i = 1; i < vv.size(); ++i)
		CHECK(vv[i]->packet.dts - vv[i - 1]->packet.dts <= 34 * kMillisecond);
}

TEST_CASE("Cuts may not consume the delay below the minimum")
{
	StreamSpec spec;
	spec.duration = 30 * kSecond;
	const auto input = generate(spec);
	sg::EngineConfig c;
	c.delay = 10 * kSecond;
	c.minEffectiveDelay = 4 * kSecond;
	Runner r(c);
	sg::EditResult big, ok, second;
	r.run(input, 12 * kSecond, {{11 * kSecond, [&] {
					     big = r.engine.addCut({2 * kSecond, 11 * kSecond});
					     ok = r.engine.addCut({3 * kSecond, 8 * kSecond});
					     second = r.engine.addCut({8 * kSecond, 11 * kSecond});
				     }}});
	CHECK(big.status == EditStatus::DelayExhausted);
	CHECK(ok.ok());
	CHECK(second.status == EditStatus::DelayExhausted);
	CHECK(r.engine.snapshot().canUndo);
}

TEST_CASE("Delay is clamped to 5-120 s")
{
	sg::ManualClock clk;
	sg::EngineConfig c;
	c.delay = kSecond;
	sg::DelayEngine e(c, clk);
	CHECK_EQ(e.config().delay, 5 * kSecond);
	c.delay = 500 * kSecond;
	e.reset(c);
	CHECK_EQ(e.config().delay, 120 * kSecond);
}

TEST_CASE("Long run: buffer stays bounded and repeated cuts are retired")
{
	StreamSpec spec;
	spec.duration = 10 * 60 * kSecond;
	const auto input = generate(spec);
	sg::EngineConfig c;
	c.delay = 60 * kSecond;
	c.minEffectiveDelay = 5 * kSecond;
	Runner r(c);
	std::multimap<Micros, std::function<void()>> acts;
	int okCuts = 0;
	// One 2-second cut every minute.
	for (int m = 1; m <= 8; ++m)
		acts.emplace(m * 60 * kSecond, [&, m] {
			if (r.engine.addCut({(m * 60 - 20) * kSecond, (m * 60 - 18) * kSecond}).ok())
				++okCuts;
		});
	std::size_t maxPackets = 0;
	acts.emplace(9 * 60 * kSecond, [&] { maxPackets = r.engine.snapshot().bufferedPackets; });
	r.run(input, 10 * 60 * kSecond, acts, 5 * kMillisecond);
	CHECK_EQ(okCuts, 8);
	auto snap = r.engine.snapshot();
	CHECK_EQ(snap.effectiveDelay, 60 * kSecond - 16 * kSecond);
	CHECK(snap.cuts.empty());
	// ~(30 video + 47 audio) packets per second of effective delay.
	CHECK(maxPackets < static_cast<std::size_t>(78 * 46));
	CHECK(maxPackets > static_cast<std::size_t>(70 * 40));
}

int main()
{
	return mt::runAll();
}
