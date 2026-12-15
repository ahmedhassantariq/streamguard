#include "packet_buffer.hpp"

#include <algorithm>
#include <iterator>

namespace sg {

bool PacketBuffer::push(Packet p)
{
	if (!started_) {
		if (!(p.isVideo() && p.keyframe))
			return false;
		started_ = true;
		firstKeyPts_ = p.pts;
	}
	// Audio captured before the first video frame has no picture to go with.
	if (!p.isVideo() && p.pts < firstKeyPts_)
		return false;

	if (p.isVideo() && p.keyframe) {
		// Keyframes arrive in decode order; guard against duplicates anyway.
		if (kfs_.empty() || p.dts > kfs_.back().dts)
			kfs_.push_back(KeyPoint{p.pts, p.dts});
	}
	maxPts_ = maxPts_ ? std::max(*maxPts_, p.pts) : p.pts;
	bytes_ += p.size();
	q_.push_back(std::move(p));
	return true;
}

Packet PacketBuffer::popFront()
{
	Packet p = std::move(q_.front());
	q_.pop_front();
	bytes_ -= p.size();
	return p;
}

void PacketBuffer::clear()
{
	q_.clear();
	kfs_.clear();
	bytes_ = 0;
	started_ = false;
	firstKeyPts_ = 0;
	maxPts_.reset();
}

std::optional<Micros> PacketBuffer::liveEdge() const
{
	return maxPts_;
}

std::optional<Micros> PacketBuffer::oldest() const
{
	if (q_.empty())
		return std::nullopt;
	return q_.front().pts;
}

std::optional<KeyPoint> PacketBuffer::keyframeAtOrAfter(Micros t) const
{
	auto it = std::lower_bound(kfs_.begin(), kfs_.end(), t,
				   [](const KeyPoint &k, Micros v) { return k.pts < v; });
	if (it == kfs_.end())
		return std::nullopt;
	return *it;
}

std::optional<KeyPoint> PacketBuffer::keyframeAtOrBefore(Micros t) const
{
	auto it = std::upper_bound(kfs_.begin(), kfs_.end(), t,
				   [](Micros v, const KeyPoint &k) { return v < k.pts; });
	if (it == kfs_.begin())
		return std::nullopt;
	return *std::prev(it);
}

void PacketBuffer::pruneKeyframes(Micros consumedDts)
{
	while (!kfs_.empty() && kfs_.front().dts <= consumedDts)
		kfs_.pop_front();
}

std::optional<Micros> PacketBuffer::keyframeInterval() const
{
	if (kfs_.size() < 2)
		return std::nullopt;
	return (kfs_.back().pts - kfs_.front().pts) / static_cast<Micros>(kfs_.size() - 1);
}

} // namespace sg
