#include "ffmpeg-sink.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/mem.h>
}

#include <cerrno>
#include <cstring>

namespace sg {

namespace {

bool setExtradata(AVCodecParameters *par, const std::vector<std::uint8_t> &data)
{
	if (data.empty())
		return true;
	par->extradata = static_cast<std::uint8_t *>(av_mallocz(data.size() + AV_INPUT_BUFFER_PADDING_SIZE));
	if (!par->extradata)
		return false;
	std::memcpy(par->extradata, data.data(), data.size());
	par->extradata_size = static_cast<int>(data.size());
	return true;
}

std::string errStr(int code)
{
	char buf[AV_ERROR_MAX_STRING_SIZE] = {};
	av_strerror(code, buf, sizeof(buf));
	return buf;
}

// Connection errors in words a streamer can act on.
std::string connectError(int code)
{
	if (code == AVERROR(ECONNREFUSED) || code == AVERROR(ETIMEDOUT) || code == AVERROR(EHOSTUNREACH) ||
	    code == AVERROR(ENETUNREACH))
		return "the server can't be reached (is it running, and is the address right?)";
	if (code == AVERROR(EIO) || code == AVERROR(ECONNRESET))
		return "the server closed the connection (check the stream key)";
	if (code == AVERROR_EXIT)
		return "stopped";
	return errStr(code);
}

constexpr AVRational kMicros{1, 1'000'000};

} // namespace

FfmpegSink::FfmpegSink(std::string name, std::string url, VideoParams v, AudioParams a)
	: name_(std::move(name)), url_(std::move(url)), video_(std::move(v)), audio_(std::move(a))
{
}

FfmpegSink::~FfmpegSink()
{
	close();
}

int FfmpegSink::interruptCallback(void *opaque)
{
	return static_cast<FfmpegSink *>(opaque)->abort_.load() ? 1 : 0;
}

bool FfmpegSink::open(std::string &error)
{
	close();
	if (abort_) {
		error = "Stopped";
		return false;
	}
	const std::string &url = url_;
	const VideoParams &v = video_;
	const AudioParams &a = audio_;

	int r = avformat_alloc_output_context2(&ctx_, nullptr, "flv", url.c_str());
	if (r < 0 || !ctx_) {
		error = "Could not create FLV muxer: " + errStr(r);
		ctx_ = nullptr;
		return false;
	}
	ctx_->interrupt_callback.callback = &FfmpegSink::interruptCallback;
	ctx_->interrupt_callback.opaque = this;

	vst_ = avformat_new_stream(ctx_, nullptr);
	ast_ = avformat_new_stream(ctx_, nullptr);
	if (!vst_ || !ast_) {
		error = "Out of memory";
		close();
		return false;
	}

	AVCodecParameters *vp = vst_->codecpar;
	vp->codec_type = AVMEDIA_TYPE_VIDEO;
	// HEVC and AV1 go out as enhanced FLV (FFmpeg 6.1+).
	vp->codec_id = v.codec == "hevc" ? AV_CODEC_ID_HEVC : v.codec == "av1" ? AV_CODEC_ID_AV1 : AV_CODEC_ID_H264;
	vp->width = v.width;
	vp->height = v.height;
	vst_->time_base = AVRational{1, 1000};

	AVCodecParameters *ap = ast_->codecpar;
	ap->codec_type = AVMEDIA_TYPE_AUDIO;
	ap->codec_id = AV_CODEC_ID_AAC;
	ap->sample_rate = a.sampleRate;
	ap->frame_size = 1024;
	av_channel_layout_default(&ap->ch_layout, a.channels);
	ast_->time_base = AVRational{1, 1000};

	if (!setExtradata(vp, v.extradata) || !setExtradata(ap, a.extradata)) {
		error = "Out of memory";
		close();
		return false;
	}

	AVDictionary *opts = nullptr;
	av_dict_set(&opts, "rw_timeout", "10000000", 0); // 10 s, in microseconds
	r = avio_open2(&ctx_->pb, url.c_str(), AVIO_FLAG_WRITE, &ctx_->interrupt_callback, &opts);
	av_dict_free(&opts);
	if (r < 0) {
		error = "Could not connect: " + connectError(r);
		close();
		return false;
	}

	r = avformat_write_header(ctx_, nullptr);
	if (r < 0) {
		error = "Could not start the stream: " + connectError(r);
		close();
		return false;
	}
	headerWritten_ = true;
	return true;
}

bool FfmpegSink::write(const Packet &p)
{
	if (!ctx_ || !p.data)
		return false;

	AVPacket *pkt = av_packet_alloc();
	if (!pkt || av_new_packet(pkt, static_cast<int>(p.size())) < 0) {
		av_packet_free(&pkt);
		return false;
	}
	if (p.size())
		std::memcpy(pkt->data, p.data->data(), p.size());

	AVStream *st = p.isVideo() ? vst_ : ast_;
	pkt->stream_index = st->index;
	pkt->pts = av_rescale_q(p.pts, kMicros, st->time_base);
	pkt->dts = av_rescale_q(p.dts, kMicros, st->time_base);
	if (p.isVideo() && p.keyframe)
		pkt->flags |= AV_PKT_FLAG_KEY;

	const int r = av_interleaved_write_frame(ctx_, pkt); // takes ownership of the payload
	av_packet_free(&pkt);
	if (r < 0)
		return false;
	bytes_ += p.size();
	return true;
}

void FfmpegSink::close()
{
	if (!ctx_)
		return;
	if (headerWritten_ && !abort_)
		av_write_trailer(ctx_);
	if (ctx_->pb)
		avio_closep(&ctx_->pb);
	avformat_free_context(ctx_);
	ctx_ = nullptr;
	vst_ = ast_ = nullptr;
	headerWritten_ = false;
}

} // namespace sg
