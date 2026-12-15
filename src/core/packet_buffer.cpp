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
	// The newest packet is the one needed last, so it is the one to spill.
	if (ramLimit_ && spill_.enabled() && ramBytes_ + p.size() > ramLimit_)
		spill_.write(p);
	account(p, true);
	q_.push_back(std::move(p));
	return true;
}

void PacketBuffer::account(const Packet &p, bool add)
{
	const std::size_t n = p.size();
	if (add) {
		bytes_ += n;
		if (!p.spilled())
			ramBytes_ += n;
	} else {
		bytes_ -= std::min(bytes_, n);
		if (!p.spilled())
			ramBytes_ -= std::min(ramBytes_, n);
	}
}

Packet PacketBuffer::popFront()
{
	Packet p = std::move(q_.front());
	q_.pop_front();
	account(p, false);
	spill_.restore(p);
	return p;
}

Packet PacketBuffer::takeAt(std::size_t i)
{
	if (i == 0)
		return popFront();
	Packet p = std::move(q_[i]);
	q_.erase(q_.begin() + static_cast<std::ptrdiff_t>(i));
	account(p, false);
	spill_.restore(p);
	return p;
}

void PacketBuffer::setSpill(std::size_t ramLimit, std::string dir)
{
	ramLimit_ = dir.empty() ? 0 : ramLimit;
	spill_.configure(std::move(dir));
}

std::vector<Packet> PacketBuffer::copyIf(const std::function<bool(const Packet &)> &pred)
{
	std::vector<Packet> out;
	for (const Packet &p : q_) {
		if (!pred(p))
			continue;
		Packet c = p;
		if (c.spilled()) {
			c.data = spill_.read(p);
			c.spillSegment = -1;
			c.spillOffset = 0;
			c.spillSize = 0;
		}
		out.push_back(std::move(c));
	}
	return out;
}

std::optional<Micros> PacketBuffer::firstPts(const std::function<bool(const Packet &)> &pred) const
{
	for (const Packet &p : q_)
		if (pred(p))
			return p.pts;
	return std::nullopt;
}

std::vector<Packet> PacketBuffer::splice(const std::function<bool(const Packet &)> &remove, std::vector<Packet> insert)
{
	std::vector<Packet> removed;
	std::deque<Packet> kept;
	for (Packet &p : q_) {
		if (remove(p)) {
			account(p, false);
			spill_.restore(p);
			removed.push_back(std::move(p));
		} else {
			kept.push_back(std::move(p));
		}
	}
	std::stable_sort(insert.begin(), insert.end(),
			 [](const Packet &a, const Packet &b) { return a.scheduleTs() < b.scheduleTs(); });
	// Merge: an inserted packet goes after every kept packet that sorts at or
	// before it, so existing interleaving is preserved.
	std::deque<Packet> merged;
	std::size_t i = 0;
	for (Packet &p : kept) {
		while (i < insert.size() && insert[i].scheduleTs() < p.scheduleTs()) {
			account(insert[i], true);
			merged.push_back(std::move(insert[i++]));
		}
		merged.push_back(std::move(p));
	}
	for (; i < insert.size(); ++i) {
		account(insert[i], true);
		merged.push_back(std::move(insert[i]));
	}
	q_ = std::move(merged);
	return removed;
}

void PacketBuffer::clear()
{
	q_.clear();
	kfs_.clear();
	spill_.clear();
	bytes_ = 0;
	ramBytes_ = 0;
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
