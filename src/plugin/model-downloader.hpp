// Speech models: the official whisper.cpp catalog, and a background
// downloader (libcurl, the same library OBS uses) with SHA-1 verification.
#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace sg {

struct SpeechModel {
	const char *id;          // file is ggml-<id>.bin
	const char *description;
	const char *size;        // human readable
	const char *sha1;        // from whisper.cpp's models/README.md
	bool englishOnly;
};

// Ordered from fastest to most accurate. English-only models are a little
// more accurate for English at the same size.
const std::vector<SpeechModel> &speechModels();
const SpeechModel *findSpeechModel(const std::string &id);
std::string speechModelUrl(const SpeechModel &m);
std::string speechModelFile(const SpeechModel &m); // ggml-<id>.bin
// The catalog model a file path belongs to, if any (matched by file name).
const SpeechModel *speechModelForPath(const std::string &path);

class ModelDownloader {
public:
	enum class State { Idle, Downloading, Verifying, Done, Failed, Cancelled };

	ModelDownloader() = default;
	~ModelDownloader();
	ModelDownloader(const ModelDownloader &) = delete;
	ModelDownloader &operator=(const ModelDownloader &) = delete;

	// Downloads to <destination>.part, checks the SHA-1, then renames.
	void start(const std::string &url, const std::string &destination, const std::string &sha1);
	void cancel();
	void wait();

	State state() const { return state_; }
	std::uint64_t received() const { return received_; }
	std::uint64_t total() const { return total_; } // 0 while unknown
	std::string error() const;
	std::string destination() const;

private:
	void run(std::string url, std::string dest, std::string sha1);

	std::thread thread_;
	std::atomic<State> state_{State::Idle};
	std::atomic<bool> cancel_{false};
	std::atomic<std::uint64_t> received_{0};
	std::atomic<std::uint64_t> total_{0};
	mutable std::mutex mu_;
	std::string error_;
	std::string destination_;
};

} // namespace sg
