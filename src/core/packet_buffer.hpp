#pragma once

#include "types.hpp"

#include <deque>
#include <optional>

namespace sg {

// FIFO of encoded packets in arrival order (OBS already interleaves audio and
// video by decode time) plus an index of video keyframes. A "segment" is one
// GOP: the packets from one keyframe up to the next. Segments are the unit the
// scheduler can remove without re-encoding.
//
// Not thread-safe; DelayEngine serialises access.
class PacketBuffer {
public:
	// Returns false when the packet was discarded because no video keyframe
	// has been seen yet (output must start on a keyframe with matching audio).
	bool push(Packet p);

	bool empty() const { return q_.empty(); }
	const Packet &front() const { return q_.front(); }
	Packet popFront();
	void clear();

	std::size_t packetCount() const { return q_.size(); }
	std::size_t bytes() const { return bytes_; }

	// Newest presentation time received on any track.
	std::optional<Micros> liveEdge() const;
	// Presentation time of the oldest buffered packet.
	std::optional<Micros> oldest() const;

	const std::deque<KeyPoint> &keyframes() const { return kfs_; }
	// Smallest keyframe with pts >= t, if it has arrived yet.
	std::optional<KeyPoint> keyframeAtOrAfter(Micros t) const;
	// Largest keyframe with pts <= t still in the index.
	std::optional<KeyPoint> keyframeAtOrBefore(Micros t) const;
	// Forget keyframes with dts <= consumedDts (already on air or dropped).
	void pruneKeyframes(Micros consumedDts);

	// Estimated keyframe interval (median-free: mean of the indexed GOPs).
	std::optional<Micros> keyframeInterval() const;

private:
	std::deque<Packet> q_;
	std::deque<KeyPoint> kfs_;
	std::size_t bytes_ = 0;
	bool started_ = false;
	Micros firstKeyPts_ = 0;
	std::optional<Micros> maxPts_;
};

} // namespace sg
