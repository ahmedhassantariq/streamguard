#pragma once

#include "spill_store.hpp"
#include "types.hpp"

#include <functional>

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
	// Indexed access for the scheduler's per-track lookahead.
	const Packet &at(std::size_t i) const { return q_[i]; }
	Packet takeAt(std::size_t i); // removes it, payload loaded
	void clear();

	std::size_t packetCount() const { return q_.size(); }
	std::size_t bytes() const { return bytes_; }       // RAM + disk
	std::size_t ramBytes() const { return ramBytes_; }
	std::uint64_t diskBytes() const { return spill_.diskBytes(); }

	// Keep at most `ramLimit` payload bytes in RAM; the rest goes to segment
	// files in `dir`. ramLimit 0 or an empty dir disables spilling.
	void setSpill(std::size_t ramLimit, std::string dir);

	// Copies (with payloads loaded) of the buffered packets for which pred is
	// true, in buffer order.
	std::vector<Packet> copyIf(const std::function<bool(const Packet &)> &pred);
	// Presentation time of the first buffered packet matching pred.
	std::optional<Micros> firstPts(const std::function<bool(const Packet &)> &pred) const;
	// Removes the packets for which `remove` is true and inserts `insert`,
	// keeping schedule-timestamp order. Returns the removed packets (loaded).
	std::vector<Packet> splice(const std::function<bool(const Packet &)> &remove, std::vector<Packet> insert);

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
	void account(const Packet &p, bool add);

	std::deque<Packet> q_;
	std::deque<KeyPoint> kfs_;
	std::size_t bytes_ = 0;
	std::size_t ramBytes_ = 0;
	std::size_t ramLimit_ = 0;
	SpillStore spill_;
	bool started_ = false;
	Micros firstKeyPts_ = 0;
	std::optional<Micros> maxPts_;
};

} // namespace sg
