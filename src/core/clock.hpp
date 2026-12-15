#pragma once

#include "types.hpp"

#include <atomic>
#include <chrono>

namespace sg {

// Wall-clock source for the scheduler. Injected so tests can drive time.
class Clock {
public:
	virtual ~Clock() = default;
	virtual Micros now() const = 0;
};

class SteadyClock final : public Clock {
public:
	Micros now() const override
	{
		using namespace std::chrono;
		return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
	}
};

class ManualClock final : public Clock {
public:
	explicit ManualClock(Micros start = 0) : t_(start) {}
	Micros now() const override { return t_.load(); }
	void set(Micros t) { t_.store(t); }
	void advance(Micros dt) { t_.fetch_add(dt); }

private:
	std::atomic<Micros> t_;
};

} // namespace sg
