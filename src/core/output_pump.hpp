// Delivers the scheduler's output to one or more destinations, each with its
// own reconnect logic. Pure C++ so reconnect and fault handling are testable.
#pragma once

#include "delay_engine.hpp"

#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace sg {

// A destination (RTMP server, file, test double).
class Sink {
public:
	virtual ~Sink() = default;
	virtual std::string name() const = 0;
	virtual bool open(std::string &error) = 0;
	virtual bool write(const Packet &p) = 0; // false = connection lost
	virtual void close() = 0;
	virtual bool isOpen() const = 0;
	virtual void abort() {} // interrupt blocking I/O from another thread
	virtual std::uint64_t bytesWritten() const { return 0; }
};

struct PumpConfig {
	Micros reconnectDelay = 2 * kSecond;
	Micros giveUpAfter = 60 * kSecond; // per destination, since the loss
};

struct SinkStatus {
	std::string name;
	bool connected = false;
	bool gaveUp = false;
	int reconnects = 0;
	std::uint64_t packets = 0;
	std::uint64_t skipped = 0; // due while disconnected or waiting for a keyframe
	std::string lastError;
};

class OutputPump {
public:
	enum class State { Running, Failed };

	OutputPump(DelayEngine &engine, const Clock &clock, PumpConfig cfg = {});

	void addSink(std::unique_ptr<Sink> s);
	// Opens every destination. True if at least one connected.
	bool start(std::string &error);
	// One scheduler tick: poll the engine, deliver, reconnect. The schedule
	// keeps running while a destination is down, so it never receives late
	// or unreviewed content: packets due during an outage are skipped and a
	// reconnected destination resumes at the next keyframe, with output
	// timestamps continuing where the stream is (server-side continuity).
	State step();
	void stop();
	void abortAll(); // from another thread, before stop()

	std::vector<SinkStatus> status() const;
	std::uint64_t bytesWritten() const;

private:
	struct Dest {
		std::unique_ptr<Sink> sink;
		SinkStatus st;
		bool waitingForKeyframe = true;
		Micros lostAt = 0;
		Micros nextAttempt = 0;
	};
	void deliver(Dest &d, const Packet &p);
	void lose(Dest &d, Micros now, const std::string &why);

	DelayEngine &engine_;
	const Clock &clock_;
	PumpConfig cfg_;
	std::vector<Dest> dests_;
	mutable std::mutex statusMu_;
};

} // namespace sg
