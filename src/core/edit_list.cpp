#include "edit_list.hpp"

#include <algorithm>

namespace sg {

const char *toString(EditKind k)
{
	switch (k) {
	case EditKind::Cut: return "cut";
	case EditKind::Mute: return "mute";
	case EditKind::Replace: return "replace";
	case EditKind::Insert: return "insert";
	}
	return "?";
}

bool Edit::covers(const Packet &p) const
{
	if (!maskHas(tracks, p.type))
		return false;
	if (!p.isVideo() && kind == EditKind::Mute && !maskHas(tracks, TrackType::Video))
		return requested.contains(p.pts);
	if (p.isVideo()) {
		if (p.dts < start.dts)
			return false;
		return !end || p.dts < end->dts;
	}
	if (p.pts < start.pts)
		return false;
	return !end || p.pts < end->pts;
}

CutId EditList::add(Cut c)
{
	c.id = nextId_++;
	const CutId id = c.id;
	cuts_[id] = std::move(c);
	history_.resize(cursor_); // a new edit discards the redo branch
	history_.push_back({Op::Add, id});
	apply(history_.back(), true);
	cursor_ = history_.size();
	return id;
}

CutId EditList::addSilent(Cut c)
{
	c.id = nextId_++;
	const CutId id = c.id;
	cuts_[id] = std::move(c);
	active_.insert(id);
	return id;
}

bool EditList::removeSilent(CutId id)
{
	if (!active_.count(id))
		return false;
	active_.erase(id);
	cuts_.erase(id);
	return true;
}

bool EditList::remove(CutId id)
{
	if (!active_.count(id))
		return false;
	history_.resize(cursor_);
	history_.push_back({Op::Remove, id});
	apply(history_.back(), true);
	cursor_ = history_.size();
	return true;
}

std::optional<EditList::Command> EditList::undoTop() const
{
	if (!canUndo())
		return std::nullopt;
	return history_[cursor_ - 1];
}

std::optional<EditList::Command> EditList::redoTop() const
{
	if (!canRedo())
		return std::nullopt;
	return history_[cursor_];
}

void EditList::undo()
{
	if (!canUndo())
		return;
	--cursor_;
	apply(history_[cursor_], false);
}

void EditList::redo()
{
	if (!canRedo())
		return;
	apply(history_[cursor_], true);
	++cursor_;
}

void EditList::apply(const Command &c, bool forward)
{
	const bool activate = (c.op == Op::Add) == forward;
	if (activate)
		active_.insert(c.id);
	else
		active_.erase(c.id);
}

const Cut *EditList::find(CutId id) const
{
	auto it = cuts_.find(id);
	return it == cuts_.end() ? nullptr : &it->second;
}

std::vector<Cut> EditList::activeCuts() const
{
	std::vector<Cut> out;
	out.reserve(active_.size());
	for (CutId id : active_)
		out.push_back(cuts_.at(id));
	return out;
}

bool EditList::resolveEnds(const std::function<std::optional<KeyPoint>(Micros)> &keyframeAtOrAfter)
{
	bool changed = false;
	for (auto &[id, c] : cuts_) {
		if (c.end)
			continue;
		if (auto k = keyframeAtOrAfter(c.requested.end)) {
			// A cut always spans at least one GOP.
			if (k->pts <= c.start.pts)
				continue;
			c.end = *k;
			changed = true;
		}
	}
	return changed;
}

std::vector<Edit> EditList::activeOfKind(EditKind k) const
{
	std::vector<Edit> out;
	for (CutId id : active_) {
		const Edit &e = cuts_.at(id);
		if (e.kind == k)
			out.push_back(e);
	}
	std::sort(out.begin(), out.end(), [](const Edit &a, const Edit &b) { return a.start.pts < b.start.pts; });
	return out;
}

std::vector<Interval> EditList::merged() const
{
	std::vector<const Cut *> list;
	list.reserve(active_.size());
	for (CutId id : active_)
		if (cuts_.at(id).kind == EditKind::Cut)
			list.push_back(&cuts_.at(id));
	std::sort(list.begin(), list.end(),
		  [](const Cut *a, const Cut *b) { return a->start.pts < b->start.pts; });

	std::vector<Interval> out;
	for (const Cut *c : list) {
		const Micros known = c->end ? c->end->pts : c->requested.end;
		if (!out.empty()) {
			Interval &cur = out.back();
			// An open interval may extend arbitrarily far, so anything that
			// starts inside its known part or beyond must merge with it.
			const bool overlaps = !cur.end || c->start.pts <= cur.end->pts;
			if (overlaps) {
				cur.ids.push_back(c->id);
				if (!c->end)
					cur.end.reset();
				else if (cur.end && c->end->pts > cur.end->pts)
					cur.end = c->end;
				cur.knownEndPts = std::max(cur.knownEndPts, known);
				continue;
			}
		}
		out.push_back(Interval{c->start, c->end, {c->id}, known});
	}
	return out;
}

void EditList::forget(const std::vector<CutId> &ids)
{
	if (ids.empty())
		return;
	std::set<CutId> gone(ids.begin(), ids.end());
	std::vector<Command> kept;
	std::size_t newCursor = 0;
	for (std::size_t i = 0; i < history_.size(); ++i) {
		if (gone.count(history_[i].id))
			continue;
		kept.push_back(history_[i]);
		if (i < cursor_)
			++newCursor;
	}
	history_ = std::move(kept);
	cursor_ = newCursor;
	for (CutId id : gone) {
		active_.erase(id);
		cuts_.erase(id);
	}
}

void EditList::forgetInactiveIf(const std::function<bool(const Cut &)> &pred)
{
	std::vector<CutId> ids;
	for (const auto &[id, c] : cuts_)
		if (!active_.count(id) && pred(c))
			ids.push_back(id);
	forget(ids);
}

void EditList::clear()
{
	cuts_.clear();
	active_.clear();
	history_.clear();
	cursor_ = 0;
}

} // namespace sg
