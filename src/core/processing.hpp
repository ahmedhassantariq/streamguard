// Processing jobs (Replace edits) and filler content (delay refill), plus the
// built-in processors that need no decoder or encoder.
#pragma once

#include "types.hpp"

#include <functional>
#include <string>
#include <vector>

namespace sg {

// Work handed to a processor for a Replace edit. `packets` are copies of the
// buffered packets of the masked tracks inside [start, end), in decode order,
// with payloads loaded. The processor returns replacement packets for exactly
// those tracks, on the same input timeline:
//   * every packet lies inside the range (video by dts, audio by pts),
//   * per track, decode timestamps strictly increase,
//   * the first video packet is a keyframe at `start` (same pts and dts),
//     so the stream stays decodable from the cut points.
struct ProcessingJob {
	CutId id = 0;
	std::string effect;
	std::uint8_t tracks = kBothTracks;
	KeyPoint start;
	KeyPoint end;
	TimeRange requested;
	std::vector<Packet> packets;
	// The video keyframe just before the range (buffered or already aired),
	// if known. Lets "freeze" hold a picture the viewers have already seen.
	std::optional<Packet> previousKeyframe;
};

// Filler for a delay refill: `duration` of content placed at an insertion
// point. Returned packets use timestamps relative to the insertion point
// (video dts from 0, audio pts from 0) and must stay below `duration`.
struct FillerRequest {
	Micros duration = 0;
	Micros reorderDelay = 0;           // live stream's keyframe pts - dts
	Micros frameInterval = 0;          // live video frame interval (estimate)
	std::optional<Packet> lastKeyframe; // last video keyframe that aired
	std::shared_ptr<const std::vector<std::uint8_t>> silentAudioFrame;
	Micros audioFrameDuration = 0;
	int audioTrack = 0;
};

using FillerProvider = std::function<std::vector<Packet>(const FillerRequest &)>;

// Checks a processor's output against a job (see ProcessingJob). Returns an
// empty string when valid, else a description of the first problem.
std::string validateReplacement(const ProcessingJob &job, const std::vector<Packet> &out);

// --- Built-in processors (no codec needed) ----------------------------------

// Video: every frame in the range becomes a copy of `previousKeyframe`
// (an intra frame, so each copy decodes on its own). Audio is left alone.
// Falls back to the range's own first keyframe when nothing earlier exists.
std::vector<Packet> processFreeze(const ProcessingJob &job);

// Audio: every frame in the range is replaced with `silentFrame`.
std::vector<Packet> processSilence(const ProcessingJob &job,
				   const std::shared_ptr<const std::vector<std::uint8_t>> &silentFrame);

// Default filler: the last aired keyframe repeated at the live frame interval
// (a frozen picture) plus silent audio frames when a silent frame is known.
std::vector<Packet> makeFreezeFiller(const FillerRequest &req);

} // namespace sg
