#include "av-tools.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/mem.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <cmath>
#include <cstring>

namespace sg::av {

namespace {

constexpr double kPi = 3.14159265358979323846;

std::string errStr(int code)
{
	char buf[AV_ERROR_MAX_STRING_SIZE] = {};
	av_strerror(code, buf, sizeof(buf));
	return buf;
}

bool setExtradata(AVCodecContext *c, const std::vector<std::uint8_t> &data)
{
	if (data.empty())
		return true;
	c->extradata = static_cast<std::uint8_t *>(av_mallocz(data.size() + AV_INPUT_BUFFER_PADDING_SIZE));
	if (!c->extradata)
		return false;
	std::memcpy(c->extradata, data.data(), data.size());
	c->extradata_size = static_cast<int>(data.size());
	return true;
}

AVCodecID codecId(const std::string &codec)
{
	if (codec == "hevc")
		return AV_CODEC_ID_HEVC;
	if (codec == "av1")
		return AV_CODEC_ID_AV1;
	return AV_CODEC_ID_H264;
}

} // namespace

double bleepFrequency(int sampleRate)
{
	const double cyclesPerFrame = std::max(1.0, std::round(1000.0 * 1024.0 / std::max(1, sampleRate)));
	return cyclesPerFrame * sampleRate / 1024.0;
}

std::vector<std::uint8_t> encodeAacFrame(int sampleRate, int channels, double toneHz, double amplitude,
					 std::string &error)
{
	std::vector<std::uint8_t> result;
	const AVCodec *codec = avcodec_find_encoder(AV_CODEC_ID_AAC);
	if (!codec) {
		error = "FFmpeg has no AAC encoder";
		return result;
	}
	AVCodecContext *c = avcodec_alloc_context3(codec);
	AVFrame *f = av_frame_alloc();
	AVPacket *pkt = av_packet_alloc();
	auto cleanup = [&] {
		av_packet_free(&pkt);
		av_frame_free(&f);
		avcodec_free_context(&c);
	};
	if (!c || !f || !pkt) {
		error = "Out of memory";
		cleanup();
		return result;
	}
	c->sample_rate = sampleRate;
	c->sample_fmt = AV_SAMPLE_FMT_FLTP;
	av_channel_layout_default(&c->ch_layout, channels);
	c->bit_rate = 64'000 * std::max(1, channels);
	c->profile = AV_PROFILE_AAC_LOW;
	int r = avcodec_open2(c, codec, nullptr);
	if (r < 0) {
		error = "Could not open the AAC encoder: " + errStr(r);
		cleanup();
		return result;
	}
	const int frameSize = c->frame_size > 0 ? c->frame_size : 1024;
	// Encode a run of identical periodic frames and keep one from the
	// middle, where the encoder has reached a steady state.
	constexpr int kFrames = 16;
	constexpr int kPick = 10;
	std::vector<std::vector<std::uint8_t>> packets;
	long long sample = 0;
	for (int i = 0; i <= kFrames; ++i) {
		const bool flush = i == kFrames;
		if (!flush) {
			f->nb_samples = frameSize;
			f->format = c->sample_fmt;
			f->sample_rate = sampleRate;
			av_channel_layout_copy(&f->ch_layout, &c->ch_layout);
			if (av_frame_get_buffer(f, 0) < 0 || av_frame_make_writable(f) < 0) {
				error = "Out of memory";
				cleanup();
				return result;
			}
			for (int s = 0; s < frameSize; ++s, ++sample) {
				const float v = toneHz > 0
							? static_cast<float>(amplitude * std::sin(2.0 * kPi * toneHz * sample / sampleRate))
							: 0.0f;
				for (int ch = 0; ch < channels; ++ch)
					reinterpret_cast<float *>(f->data[ch])[s] = v;
			}
			f->pts = sample - frameSize;
			r = avcodec_send_frame(c, f);
			av_frame_unref(f);
		} else {
			r = avcodec_send_frame(c, nullptr);
		}
		if (r < 0) {
			error = "AAC encoding failed: " + errStr(r);
			cleanup();
			return result;
		}
		while (avcodec_receive_packet(c, pkt) == 0) {
			packets.emplace_back(pkt->data, pkt->data + pkt->size);
			av_packet_unref(pkt);
		}
	}
	cleanup();
	if (packets.size() <= kPick) {
		error = "The AAC encoder produced too few frames";
		return result;
	}
	return packets[kPick];
}

std::vector<Packet> processBleep(const ProcessingJob &job,
				 const std::shared_ptr<const std::vector<std::uint8_t>> &bleepFrame)
{
	std::vector<Packet> out;
	for (const Packet &p : job.packets) {
		Packet q = p;
		if (!p.isVideo() && bleepFrame && job.requested.contains(p.pts))
			q.data = bleepFrame;
		out.push_back(std::move(q));
	}
	return out;
}

bool decodePreview(const std::string &codecName, const std::vector<std::uint8_t> &extradata,
		   const std::vector<Packet> &gop, Micros pts, int maxWidth, int maxHeight, Image &out,
		   std::string &error)
{
	const AVCodec *codec = avcodec_find_decoder(codecId(codecName));
	if (!codec) {
		error = "No decoder for " + codecName;
		return false;
	}
	AVCodecContext *c = avcodec_alloc_context3(codec);
	AVFrame *f = av_frame_alloc();
	AVFrame *best = av_frame_alloc();
	AVPacket *pkt = av_packet_alloc();
	SwsContext *sws = nullptr;
	bool ok = false;
	bool have = false;
	auto take = [&](AVFrame *frame) {
		// Keep the latest frame presented at or before `pts`, or the first.
		const Micros t = frame->best_effort_timestamp;
		if (!have || t <= pts) {
			av_frame_unref(best);
			av_frame_ref(best, frame);
			have = true;
		}
	};
	do {
		if (!c || !f || !best || !pkt || !setExtradata(c, extradata)) {
			error = "Out of memory";
			break;
		}
		c->pkt_timebase = AVRational{1, 1'000'000};
		c->thread_count = 2;
		int r = avcodec_open2(c, codec, nullptr);
		if (r < 0) {
			error = "Could not open the decoder: " + errStr(r);
			break;
		}
		for (const Packet &p : gop) {
			if (!p.data || p.data->empty())
				continue;
			if (av_new_packet(pkt, static_cast<int>(p.data->size())) < 0)
				break;
			std::memcpy(pkt->data, p.data->data(), p.data->size());
			pkt->pts = p.pts;
			pkt->dts = p.dts;
			if (p.keyframe)
				pkt->flags |= AV_PKT_FLAG_KEY;
			avcodec_send_packet(c, pkt);
			av_packet_unref(pkt);
			while (avcodec_receive_frame(c, f) == 0) {
				take(f);
				av_frame_unref(f);
			}
		}
		avcodec_send_packet(c, nullptr);
		while (avcodec_receive_frame(c, f) == 0) {
			take(f);
			av_frame_unref(f);
		}
		if (!have) {
			error = "Nothing decodable in this part of the buffer";
			break;
		}
		const double scale = std::min({1.0, static_cast<double>(maxWidth) / best->width,
					       static_cast<double>(maxHeight) / best->height});
		out.width = std::max(1, static_cast<int>(best->width * scale));
		out.height = std::max(1, static_cast<int>(best->height * scale));
		out.pts = best->best_effort_timestamp;
		out.rgba.assign(static_cast<std::size_t>(out.width) * out.height * 4, 0);
		sws = sws_getContext(best->width, best->height, static_cast<AVPixelFormat>(best->format), out.width,
				     out.height, AV_PIX_FMT_RGBA, SWS_BILINEAR, nullptr, nullptr, nullptr);
		if (!sws) {
			error = "Unsupported picture format";
			break;
		}
		std::uint8_t *dst[1] = {out.rgba.data()};
		const int stride[1] = {out.width * 4};
		sws_scale(sws, best->data, best->linesize, 0, best->height, dst, stride);
		ok = true;
	} while (false);
	sws_freeContext(sws);
	av_packet_free(&pkt);
	av_frame_free(&best);
	av_frame_free(&f);
	avcodec_free_context(&c);
	return ok;
}

AudioDecoder::~AudioDecoder()
{
	close();
}

void AudioDecoder::close()
{
	swr_free(&swr_);
	av_frame_free(&frame_);
	av_packet_free(&pkt_);
	avcodec_free_context(&ctx_);
}

bool AudioDecoder::open(int sampleRate, int channels, const std::vector<std::uint8_t> &extradata, int outRate,
			std::string &error)
{
	close();
	outRate_ = outRate;
	const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_AAC);
	ctx_ = codec ? avcodec_alloc_context3(codec) : nullptr;
	frame_ = av_frame_alloc();
	pkt_ = av_packet_alloc();
	if (!ctx_ || !frame_ || !pkt_ || !setExtradata(ctx_, extradata)) {
		error = "Could not set up the AAC decoder";
		close();
		return false;
	}
	ctx_->sample_rate = sampleRate;
	av_channel_layout_default(&ctx_->ch_layout, channels);
	int r = avcodec_open2(ctx_, codec, nullptr);
	if (r < 0) {
		error = "Could not open the AAC decoder: " + errStr(r);
		close();
		return false;
	}
	AVChannelLayout mono = AV_CHANNEL_LAYOUT_MONO;
	r = swr_alloc_set_opts2(&swr_, &mono, AV_SAMPLE_FMT_FLT, outRate, &ctx_->ch_layout, ctx_->sample_fmt,
				ctx_->sample_rate, 0, nullptr);
	if (r < 0 || swr_init(swr_) < 0) {
		error = "Could not set up resampling";
		close();
		return false;
	}
	return true;
}

bool AudioDecoder::decode(const Packet &p, std::vector<float> &out)
{
	if (!ctx_ || !p.data)
		return false;
	if (av_new_packet(pkt_, static_cast<int>(p.data->size())) < 0)
		return false;
	std::memcpy(pkt_->data, p.data->data(), p.data->size());
	const int r = avcodec_send_packet(ctx_, pkt_);
	av_packet_unref(pkt_);
	if (r < 0)
		return false;
	while (avcodec_receive_frame(ctx_, frame_) == 0) {
		const int maxOut = swr_get_out_samples(swr_, frame_->nb_samples);
		const std::size_t at = out.size();
		out.resize(at + static_cast<std::size_t>(std::max(0, maxOut)));
		std::uint8_t *dst[1] = {reinterpret_cast<std::uint8_t *>(out.data() + at)};
		const int n = swr_convert(swr_, dst, maxOut, const_cast<const std::uint8_t **>(frame_->extended_data),
					  frame_->nb_samples);
		out.resize(at + static_cast<std::size_t>(std::max(0, n)));
		av_frame_unref(frame_);
	}
	return true;
}

} // namespace sg::av
