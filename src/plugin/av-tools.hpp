// FFmpeg helpers: synthetic AAC frames (silence, bleep), preview decoding and
// audio decoding for speech recognition.
#pragma once

#include "core/processing.hpp"

#include <string>
#include <vector>

struct AVCodecContext;
struct AVFrame;
struct AVPacket;
struct SwrContext;
struct SwsContext;

namespace sg::av {

// One raw AAC-LC frame (1024 samples) of a steady periodic signal, for
// splicing into the live stream: silence when toneHz is 0. Uses FFmpeg's AAC
// encoder, which produces frames any AAC-LC decoder configured for the same
// rate and channel count accepts.
std::vector<std::uint8_t> encodeAacFrame(int sampleRate, int channels, double toneHz, double amplitude,
					 std::string &error);

// About 1 kHz, adjusted so every 1024-sample frame holds whole cycles: the
// same encoded frame can then be repeated without clicks.
double bleepFrequency(int sampleRate);

// Replace-edit processor for "bleep": audio frames inside the requested range
// become `bleepFrame`; everything else in the job is passed through.
std::vector<Packet> processBleep(const ProcessingJob &job,
				 const std::shared_ptr<const std::vector<std::uint8_t>> &bleepFrame);

struct Image {
	int width = 0;
	int height = 0;
	std::vector<std::uint8_t> rgba; // width * height * 4
	Micros pts = 0;
};

// Decodes a GOP (keyframe first, decode order) and returns the frame
// presented at or just before `pts`, scaled to fit maxWidth x maxHeight.
bool decodePreview(const std::string &codec, const std::vector<std::uint8_t> &extradata,
		   const std::vector<Packet> &gop, Micros pts, int maxWidth, int maxHeight, Image &out,
		   std::string &error);

// AAC packets -> mono float PCM at `outRate`.
class AudioDecoder {
public:
	AudioDecoder() = default;
	~AudioDecoder();
	AudioDecoder(const AudioDecoder &) = delete;
	AudioDecoder &operator=(const AudioDecoder &) = delete;

	bool open(int sampleRate, int channels, const std::vector<std::uint8_t> &extradata, int outRate,
		  std::string &error);
	// Appends the decoded samples of one packet.
	bool decode(const Packet &p, std::vector<float> &out);
	void close();

private:
	AVCodecContext *ctx_ = nullptr;
	SwrContext *swr_ = nullptr;
	AVFrame *frame_ = nullptr;
	AVPacket *pkt_ = nullptr;
	int outRate_ = 16000;
};

} // namespace sg::av
