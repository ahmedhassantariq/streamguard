// StreamGuard - delayed-stream moderation for OBS Studio
// Core value types. Everything in src/core is plain C++20 with no OBS, Qt or
// FFmpeg dependency so it can be unit-tested and reused on every platform.
#pragma once

#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace sg {

// All timestamps inside the core are integer microseconds.
using Micros = std::int64_t;
constexpr Micros kSecond = 1'000'000;
constexpr Micros kMillisecond = 1'000;
// "Minus infinity" that is still safe to add small margins to.
constexpr Micros kNegInf = std::numeric_limits<Micros>::min() / 4;

using CutId = std::uint64_t;

enum class TrackType : std::uint8_t { Video, Audio };

// Which tracks an edit applies to.
enum TrackMask : std::uint8_t { kVideoTrack = 1, kAudioTrack = 2, kBothTracks = 3 };
inline bool maskHas(std::uint8_t mask, TrackType t)
{
	return (mask & (t == TrackType::Video ? kVideoTrack : kAudioTrack)) != 0;
}

// One encoded access unit (a compressed video frame or an audio frame).
struct Packet {
	TrackType type = TrackType::Video;
	int track = 0;       // audio track index (OBS supports several)
	Micros pts = 0;      // presentation time
	Micros dts = 0;      // decode time (== pts for audio)
	bool keyframe = false;
	int priority = 0;    // OBS drop priority, carried through untouched
	std::shared_ptr<const std::vector<std::uint8_t>> data;

	// Set while the payload lives in the disk spill instead of RAM
	// (PacketBuffer manages this; data is null meanwhile).
	std::int32_t spillSegment = -1;
	std::uint64_t spillOffset = 0;
	std::uint32_t spillSize = 0;

	bool spilled() const { return spillSegment >= 0; }
	std::size_t size() const { return data ? data->size() : (spilled() ? spillSize : 0); }
	bool isVideo() const { return type == TrackType::Video; }
	// The timestamp the scheduler orders and classifies by: decode time for
	// video (that is what defines GOP membership), presentation time for audio.
	Micros scheduleTs() const { return isVideo() ? dts : pts; }
};

// A video keyframe's position: the boundaries every cut is snapped to.
// Video packets are classified by dts, audio packets by pts, so both are kept.
struct KeyPoint {
	Micros pts = 0;
	Micros dts = 0;
	friend bool operator==(const KeyPoint &, const KeyPoint &) = default;
};

// Half-open [start, end) range on the input (capture) timeline.
struct TimeRange {
	Micros start = 0;
	Micros end = 0;
	bool empty() const { return end <= start; }
	Micros length() const { return end > start ? end - start : 0; }
	bool contains(Micros t) const { return t >= start && t < end; }
};

} // namespace sg
