// Streaming speech recognition on the buffered audio (whisper.cpp), producing
// timed words on the input timeline for the keyword rules.
#pragma once

#include "core/rules.hpp"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace sg {

struct TranscriberConfig {
	std::string modelPath;      // ggml model file, e.g. ggml-base.en.bin
	std::string language = "en";
	int threads = 4;
	Micros window = 5 * kSecond; // audio per recognition pass
	Micros step = 3 * kSecond;   // new audio between passes (each pass must finish within it)
	bool useGpu = true;
};

class Transcriber {
public:
	using WordsCallback = std::function<void(std::vector<Word>)>;

	Transcriber() = default;
	~Transcriber();
	Transcriber(const Transcriber &) = delete;
	Transcriber &operator=(const Transcriber &) = delete;

	// True if this build includes whisper.cpp.
	static bool available();
	// Languages the recogniser knows: (code, English name), e.g. ("de", "german").
	static std::vector<std::pair<std::string, std::string>> languages();
	// Where whisper's own warnings and errors go (default: stderr).
	static void setLogger(std::function<void(const char *)> log);

	bool start(const TranscriberConfig &cfg, int sampleRate, int channels, std::vector<std::uint8_t> aacConfig,
		   WordsCallback onWords, std::string &error);
	void push(const Packet &audio); // any thread; cheap
	void stop();
	bool running() const { return running_; }
	std::string status() const;

private:
	void run();

	TranscriberConfig cfg_;
	int sampleRate_ = 48000;
	int channels_ = 2;
	std::vector<std::uint8_t> aacConfig_;
	WordsCallback onWords_;
	void *ctx_ = nullptr; // whisper_context

	std::thread thread_;
	std::atomic<bool> running_{false};
	mutable std::mutex mu_;
	std::condition_variable cv_;
	std::deque<Packet> queue_;
	std::string status_;
};

} // namespace sg
