#pragma once

#include "core/types.hpp"

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

struct AVFormatContext;
struct AVStream;

namespace sg {

struct VideoParams {
	int width = 0;
	int height = 0;
	std::vector<std::uint8_t> extradata; // H.264 SPS/PPS as produced by the OBS encoder
};

struct AudioParams {
	int sampleRate = 48000;
	int channels = 2;
	std::vector<std::uint8_t> extradata; // AAC AudioSpecificConfig
};

// Muxes the scheduler's output to FLV over RTMP(S) with libavformat.
// Blocking calls can be interrupted from another thread with abort().
class FfmpegSink {
public:
	~FfmpegSink();

	bool open(const std::string &url, const VideoParams &v, const AudioParams &a, std::string &error);
	// Packets are dropped until the first video keyframe after (re)opening,
	// so a viewer's decoder always starts on an IDR frame.
	bool write(const Packet &p);
	void close();
	bool isOpen() const { return ctx_ != nullptr; }

	void abort() { abort_ = true; }
	void clearAbort() { abort_ = false; }
	std::uint64_t bytesWritten() const { return bytes_; }

private:
	static int interruptCallback(void *opaque);

	AVFormatContext *ctx_ = nullptr;
	AVStream *video_ = nullptr;
	AVStream *audio_ = nullptr;
	bool headerWritten_ = false;
	bool waitingForKeyframe_ = true;
	std::atomic<bool> abort_{false};
	std::atomic<std::uint64_t> bytes_{0};
};

} // namespace sg
