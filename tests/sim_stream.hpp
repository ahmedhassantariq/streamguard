// Synthetic encoder output: 30 fps H.264-like video (optionally with B-frame
// reordering) and 48 kHz AAC-like audio, timed like OBS delivers them.
#pragma once

#include "core/clock.hpp"
#include "core/delay_engine.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <functional>
#include <map>
#include <vector>

namespace sim {

using sg::kMillisecond;
using sg::kSecond;
using sg::Micros;

struct StreamSpec {
	int fps = 30;
	int gopFrames = 30;      // keyframe every second
	bool bframes = false;    // IPBB-style reordering, closed GOPs
	int sampleRate = 48000;
	int samplesPerFrame = 1024;
	Micros duration = 60 * kSecond;
};

struct Timed {
	Micros arrival;
	sg::Packet packet;
};

inline Micros frameTime(long long i, int fps)
{
	return static_cast<Micros>(std::llround(static_cast<double>(i) * 1e6 / fps));
}

// The original (input) pts is stored in the payload so tests can tell which
// content each emitted packet carries after timestamps were rewritten.
inline std::shared_ptr<const std::vector<std::uint8_t>> tag(Micros originalPts, std::size_t size)
{
	auto v = std::make_shared<std::vector<std::uint8_t>>(std::max<std::size_t>(size, sizeof(Micros)));
	std::memcpy(v->data(), &originalPts, sizeof(Micros));
	return v;
}

inline Micros originalPts(const sg::Packet &p)
{
	Micros v;
	std::memcpy(&v, p.data->data(), sizeof(Micros));
	return v;
}

// Presentation index order within one GOP when decoding with B-frames:
// 0, 3,1,2, 6,4,5, ... and a short tail.
inline std::vector<int> decodeOrder(int gop, bool bframes)
{
	std::vector<int> order;
	if (!bframes) {
		for (int i = 0; i < gop; ++i)
			order.push_back(i);
		return order;
	}
	order.push_back(0);
	int next = 1;
	while (next + 2 < gop) {
		order.push_back(next + 2);
		order.push_back(next);
		order.push_back(next + 1);
		next += 3;
	}
	if (next + 1 < gop) {
		order.push_back(next + 1);
		order.push_back(next);
	} else if (next < gop) {
		order.push_back(next);
	}
	return order;
}

inline std::vector<Timed> generate(const StreamSpec &s)
{
	std::vector<Timed> out;
	const long long frames = s.duration * s.fps / kSecond;
	const auto order = decodeOrder(s.gopFrames, s.bframes);
	const int reorderDelay = s.bframes ? 2 : 0;
	const Micros frameDur = kSecond / s.fps;
	long long decodeIndex = 0;
	for (long long gopStart = 0; gopStart < frames; gopStart += s.gopFrames) {
		for (int k : order) {
			const long long pi = gopStart + k;
			if (pi >= frames)
				continue;
			sg::Packet p;
			p.type = sg::TrackType::Video;
			p.pts = frameTime(pi, s.fps);
			p.dts = frameTime(decodeIndex - reorderDelay, s.fps);
			p.keyframe = (k == 0);
			p.data = tag(p.pts, 2000);
			// Encoder emits a frame once everything it references was captured.
			out.push_back({frameTime(decodeIndex + reorderDelay, s.fps) + frameDur, std::move(p)});
			++decodeIndex;
		}
	}
	for (long long j = 0;; ++j) {
		const Micros pts = static_cast<Micros>(std::llround(static_cast<double>(j) * s.samplesPerFrame * 1e6 / s.sampleRate));
		if (pts >= s.duration)
			break;
		sg::Packet p;
		p.type = sg::TrackType::Audio;
		p.pts = p.dts = pts;
		p.keyframe = true;
		p.data = tag(pts, 300);
		const Micros dur = static_cast<Micros>(s.samplesPerFrame) * kSecond / s.sampleRate;
		out.push_back({pts + dur, std::move(p)});
	}
	// OBS interleaves encoder output by decode time before handing it to an
	// output, holding each packet until everything that sorts before it has
	// been produced.
	std::stable_sort(out.begin(), out.end(), [](const Timed &a, const Timed &b) {
		return a.packet.scheduleTs() < b.packet.scheduleTs();
	});
	Micros released = 0;
	for (Timed &t : out) {
		released = std::max(released, t.arrival);
		t.arrival = released;
	}
	return out;
}

struct Emitted {
	Micros wall;
	sg::Packet packet;
	Micros original;
};

// Drives the engine with a manual clock, 1 ms per tick. `actions` run at the
// given wall times (before that tick's poll).
struct Runner {
	sg::ManualClock clock;
	sg::DelayEngine engine;
	std::vector<Emitted> emitted;

	explicit Runner(sg::EngineConfig cfg) : engine(cfg, clock) {}

	void run(const std::vector<Timed> &input, Micros until, std::multimap<Micros, std::function<void()>> actions = {},
		 Micros step = kMillisecond)
	{
		std::size_t next = 0;
		auto act = actions.begin();
		for (Micros t = clock.now(); t <= until; t += step) {
			clock.set(t);
			while (next < input.size() && input[next].arrival <= t)
				engine.push(input[next++].packet);
			while (act != actions.end() && act->first <= t) {
				act->second();
				++act;
			}
			for (auto &p : engine.poll()) {
				const Micros orig = originalPts(p);
				emitted.push_back({t, std::move(p), orig});
			}
		}
	}

	std::vector<const Emitted *> track(sg::TrackType type) const
	{
		std::vector<const Emitted *> v;
		for (auto &e : emitted)
			if (e.packet.type == type)
				v.push_back(&e);
		return v;
	}
};

} // namespace sim
