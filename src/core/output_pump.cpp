#include "output_pump.hpp"

namespace sg {

OutputPump::OutputPump(DelayEngine &engine, const Clock &clock, PumpConfig cfg)
	: engine_(engine), clock_(clock), cfg_(cfg)
{
}

void OutputPump::addSink(std::unique_ptr<Sink> s)
{
	std::lock_guard lk(statusMu_);
	Dest d;
	d.st.name = s->name();
	d.sink = std::move(s);
	dests_.push_back(std::move(d));
}

bool OutputPump::start(std::string &error)
{
	std::lock_guard lk(statusMu_);
	bool any = false;
	const Micros now = clock_.now();
	for (Dest &d : dests_) {
		std::string err;
		d.waitingForKeyframe = true;
		if (d.sink->open(err)) {
			d.st.connected = true;
			any = true;
		} else {
			d.st.connected = false;
			d.st.lastError = err;
			d.lostAt = now;
			d.nextAttempt = now + cfg_.reconnectDelay;
			if (error.empty())
				error = d.st.name + ": " + err;
		}
	}
	return any;
}

void OutputPump::lose(Dest &d, Micros now, const std::string &why)
{
	d.sink->close();
	d.st.connected = false;
	d.st.lastError = why;
	d.lostAt = now;
	d.nextAttempt = now; // first retry right away
}

void OutputPump::deliver(Dest &d, const Packet &p)
{
	if (!d.st.connected || d.st.gaveUp) {
		++d.st.skipped;
		return;
	}
	// A (re)connected viewer's decoder must start on an IDR frame, and no
	// audio is sent ahead of the first picture.
	if (d.waitingForKeyframe) {
		if (!(p.isVideo() && p.keyframe)) {
			++d.st.skipped;
			return;
		}
		d.waitingForKeyframe = false;
	}
	if (d.sink->write(p)) {
		++d.st.packets;
		return;
	}
	lose(d, clock_.now(), "send failed");
}

OutputPump::State OutputPump::step()
{
	const std::vector<Packet> due = engine_.poll();
	std::lock_guard lk(statusMu_);
	for (const Packet &p : due)
		for (Dest &d : dests_)
			deliver(d, p);

	const Micros now = clock_.now();
	bool alive = false;
	for (Dest &d : dests_) {
		if (d.st.gaveUp)
			continue;
		if (!d.st.connected) {
			if (now - d.lostAt > cfg_.giveUpAfter) {
				d.st.gaveUp = true;
				continue;
			}
			if (now >= d.nextAttempt) {
				std::string err;
				d.waitingForKeyframe = true;
				if (d.sink->open(err)) {
					d.st.connected = true;
					++d.st.reconnects;
				} else {
					d.st.lastError = err;
					d.nextAttempt = now + cfg_.reconnectDelay;
				}
			}
		}
		alive = true;
	}
	return alive || dests_.empty() ? State::Running : State::Failed;
}

void OutputPump::abortAll()
{
	// Deliberately without the status lock: step() may be blocked inside a
	// sink while holding it.
	for (Dest &d : dests_)
		d.sink->abort();
}

void OutputPump::stop()
{
	std::lock_guard lk(statusMu_);
	for (Dest &d : dests_) {
		d.sink->close();
		d.st.connected = false;
	}
}

std::vector<SinkStatus> OutputPump::status() const
{
	std::lock_guard lk(statusMu_);
	std::vector<SinkStatus> v;
	for (const Dest &d : dests_)
		v.push_back(d.st);
	return v;
}

std::uint64_t OutputPump::bytesWritten() const
{
	std::lock_guard lk(statusMu_);
	std::uint64_t n = 0;
	for (const Dest &d : dests_)
		n += d.sink->bytesWritten();
	return n;
}

} // namespace sg
