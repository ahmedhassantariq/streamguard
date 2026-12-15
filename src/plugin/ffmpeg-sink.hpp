#pragma once

#include "core/output_pump.hpp"

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

struct AVFormatContext;
struct AVStream;

namespace sg {

struct VideoParams {
	std::string codec = "h264"; // h264 | hevc | av1 (HEVC/AV1 use enhanced FLV)
	int width = 0;
	int height = 0;
	std::vector<std::uint8_t> extradata; // codec configuration from the OBS encoder
};

struct AudioParams {
	int sampleRate = 48000;
	int channels = 2;
	std::vector<std::uint8_t> extradata; // AAC AudioSpecificConfig
};

// Muxes the scheduler's output to FLV over RTMP(S) with libavformat.
// Blocking calls can be interrupted from another thread with abort().
class FfmpegSink final : public Sink {
public:
	FfmpegSink(std::string name, std::string url, VideoParams v, AudioParams a);
	~FfmpegSink() override;

	std::string name() const override { return name_; }
	bool open(std::string &error) override;
	bool write(const Packet &p) override;
	void close() override;
	bool isOpen() const override { return ctx_ != nullptr; }
	void abort() override { abort_ = true; }
	std::uint64_t bytesWritten() const override { return bytes_; }

private:
	static int interruptCallback(void *opaque);

	std::string name_;
	std::string url_;
	VideoParams video_;
	AudioParams audio_;
	AVFormatContext *ctx_ = nullptr;
	AVStream *vst_ = nullptr;
	AVStream *ast_ = nullptr;
	bool headerWritten_ = false;
	std::atomic<bool> abort_{false};
	std::atomic<std::uint64_t> bytes_{0};
};

} // namespace sg
