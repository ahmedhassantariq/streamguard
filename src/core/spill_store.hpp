#pragma once

#include "types.hpp"

#include <cstdio>
#include <deque>
#include <string>

namespace sg {

// Disk overflow for packet payloads (long delays / high bitrates). Payloads
// are appended to rolling segment files; a segment is deleted once every
// payload in it has been released. Not thread-safe (DelayEngine serialises).
class SpillStore {
public:
	explicit SpillStore(std::string dir = {}, std::uint64_t segmentBytes = 64ull << 20);
	~SpillStore();
	SpillStore(const SpillStore &) = delete;
	SpillStore &operator=(const SpillStore &) = delete;

	void configure(std::string dir, std::uint64_t segmentBytes = 64ull << 20);
	bool enabled() const { return !dir_.empty(); }

	// Moves p's payload to disk (p.data becomes null). False on I/O error,
	// in which case p is unchanged and stays in RAM.
	bool write(Packet &p);
	// Reads a spilled payload back into p and releases its disk copy.
	bool restore(Packet &p);
	// Reads a spilled payload without releasing it.
	std::shared_ptr<const std::vector<std::uint8_t>> read(const Packet &p);
	// The payload is gone (packet dropped while still spilled).
	void release(const Packet &p);

	void clear(); // closes and deletes every segment
	std::uint64_t diskBytes() const { return liveBytes_; }
	std::size_t segmentCount() const { return segments_.size(); }

private:
	struct Segment {
		std::int32_t id = 0;
		std::string path;
		std::FILE *file = nullptr;
		std::uint64_t size = 0;
		std::uint64_t live = 0; // payloads not yet released
	};
	Segment *find(std::int32_t id);
	Segment *current();
	void collect();

	std::string dir_;
	std::uint64_t segmentBytes_;
	std::deque<Segment> segments_;
	std::int32_t nextId_ = 0;
	std::uint64_t liveBytes_ = 0;
};

} // namespace sg
