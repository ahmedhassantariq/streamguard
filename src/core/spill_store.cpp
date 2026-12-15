#include "spill_store.hpp"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <random>

namespace sg {

namespace {

int seek(std::FILE *f, std::uint64_t off)
{
#ifdef _WIN32
	return _fseeki64(f, static_cast<long long>(off), SEEK_SET);
#else
	return fseeko(f, static_cast<off_t>(off), SEEK_SET);
#endif
}

std::string token()
{
	std::random_device rd;
	char buf[32];
	std::snprintf(buf, sizeof(buf), "%08x", rd());
	return buf;
}

} // namespace

SpillStore::SpillStore(std::string dir, std::uint64_t segmentBytes) : dir_(std::move(dir)), segmentBytes_(segmentBytes) {}

SpillStore::~SpillStore()
{
	clear();
}

void SpillStore::configure(std::string dir, std::uint64_t segmentBytes)
{
	clear();
	dir_ = std::move(dir);
	segmentBytes_ = segmentBytes ? segmentBytes : (64ull << 20);
}

SpillStore::Segment *SpillStore::find(std::int32_t id)
{
	for (Segment &s : segments_)
		if (s.id == id)
			return &s;
	return nullptr;
}

SpillStore::Segment *SpillStore::current()
{
	if (!segments_.empty() && segments_.back().size < segmentBytes_)
		return &segments_.back();
	std::error_code ec;
	std::filesystem::create_directories(dir_, ec);
	Segment s;
	s.id = nextId_++;
	s.path = (std::filesystem::path(dir_) / ("streamguard-" + token() + "-" + std::to_string(s.id) + ".spill")).string();
	s.file = std::fopen(s.path.c_str(), "w+b");
	if (!s.file)
		return nullptr;
	segments_.push_back(std::move(s));
	return &segments_.back();
}

bool SpillStore::write(Packet &p)
{
	if (!enabled() || !p.data || p.spilled())
		return false;
	Segment *s = current();
	if (!s)
		return false;
	const auto &bytes = *p.data;
	if (seek(s->file, s->size) != 0)
		return false;
	if (!bytes.empty() && std::fwrite(bytes.data(), 1, bytes.size(), s->file) != bytes.size())
		return false;
	p.spillSegment = s->id;
	p.spillOffset = s->size;
	p.spillSize = static_cast<std::uint32_t>(bytes.size());
	p.data.reset();
	s->size += bytes.size();
	s->live += 1;
	liveBytes_ += bytes.size();
	return true;
}

std::shared_ptr<const std::vector<std::uint8_t>> SpillStore::read(const Packet &p)
{
	if (!p.spilled())
		return p.data;
	Segment *s = find(p.spillSegment);
	if (!s)
		return nullptr;
	auto v = std::make_shared<std::vector<std::uint8_t>>(p.spillSize);
	std::fflush(s->file);
	if (seek(s->file, p.spillOffset) != 0)
		return nullptr;
	if (p.spillSize && std::fread(v->data(), 1, p.spillSize, s->file) != p.spillSize)
		return nullptr;
	return v;
}

bool SpillStore::restore(Packet &p)
{
	if (!p.spilled())
		return true;
	auto data = read(p);
	release(p);
	p.spillSegment = -1;
	p.spillOffset = 0;
	p.spillSize = 0;
	const bool ok = data != nullptr;
	p.data = ok ? std::move(data) : std::make_shared<const std::vector<std::uint8_t>>();
	return ok;
}

void SpillStore::release(const Packet &p)
{
	if (!p.spilled())
		return;
	if (Segment *s = find(p.spillSegment)) {
		if (s->live)
			--s->live;
		liveBytes_ -= std::min<std::uint64_t>(liveBytes_, p.spillSize);
	}
	collect();
}

void SpillStore::collect()
{
	// Drop fully released segments, except the one still being written.
	for (auto it = segments_.begin(); it != segments_.end();) {
		const bool writing = &*it == &segments_.back() && it->size < segmentBytes_;
		if (it->live == 0 && !writing) {
			std::fclose(it->file);
			std::error_code ec;
			std::filesystem::remove(it->path, ec);
			it = segments_.erase(it);
		} else {
			++it;
		}
	}
}

void SpillStore::clear()
{
	for (Segment &s : segments_) {
		if (s.file)
			std::fclose(s.file);
		std::error_code ec;
		std::filesystem::remove(s.path, ec);
	}
	segments_.clear();
	liveBytes_ = 0;
}

} // namespace sg
