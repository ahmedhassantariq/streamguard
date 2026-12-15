// Tests for the FFmpeg helpers used by the plugin (no OBS needed).
#include "mini_test.hpp"

#include "plugin/av-tools.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
}

#include <cmath>
#include <cstring>

using namespace sg;

namespace {

// AudioSpecificConfig for AAC-LC, as the live encoder would send it.
std::vector<std::uint8_t> asc(int rate, int channels)
{
	const int sfi = rate == 48000 ? 3 : rate == 44100 ? 4 : 3;
	const unsigned v = (2u << 11) | (static_cast<unsigned>(sfi) << 7) | (static_cast<unsigned>(channels) << 3);
	return {static_cast<std::uint8_t>(v >> 8), static_cast<std::uint8_t>(v & 0xff)};
}

std::vector<float> decodeRepeated(const std::vector<std::uint8_t> &frame, int rate, int channels, int count)
{
	av::AudioDecoder dec;
	std::string err;
	std::vector<float> pcm;
	if (!dec.open(rate, channels, asc(rate, channels), rate, err)) {
		std::printf("    decoder: %s\n", err.c_str());
		return pcm;
	}
	auto data = std::make_shared<const std::vector<std::uint8_t>>(frame);
	for (int i = 0; i < count; ++i) {
		Packet p;
		p.type = TrackType::Audio;
		p.pts = p.dts = i * 21'333;
		p.data = data;
		dec.decode(p, pcm);
	}
	return pcm;
}

double rms(const std::vector<float> &v, std::size_t from, std::size_t to)
{
	double s = 0;
	for (std::size_t i = from; i < to && i < v.size(); ++i)
		s += static_cast<double>(v[i]) * v[i];
	return std::sqrt(s / static_cast<double>(std::max<std::size_t>(1, std::min(to, v.size()) - from)));
}

} // namespace

TEST_CASE("Bleep frequency fits whole cycles into each AAC frame")
{
	CHECK(std::abs(av::bleepFrequency(48000) - 984.375) < 1e-9);
	const double f = av::bleepFrequency(44100);
	const double cycles = f * 1024.0 / 44100.0;
	CHECK(std::abs(cycles - std::round(cycles)) < 1e-9);
	CHECK(f > 900 && f < 1100);
}

TEST_CASE("Silent AAC frame decodes to silence (stereo 48 kHz)")
{
	std::string err;
	const auto frame = av::encodeAacFrame(48000, 2, 0.0, 0.0, err);
	REQUIRE(!frame.empty());
	CHECK(frame.size() < 64); // silence compresses to a few bytes
	const auto pcm = decodeRepeated(frame, 48000, 2, 20);
	REQUIRE(pcm.size() > 10000u);
	CHECK(rms(pcm, 0, pcm.size()) < 1e-3);
}

TEST_CASE("Bleep AAC frame repeats into a steady ~1 kHz tone")
{
	for (int rate : {48000, 44100}) {
		std::string err;
		const double f = av::bleepFrequency(rate);
		const auto frame = av::encodeAacFrame(rate, 2, f, 0.35, err);
		REQUIRE(!frame.empty());
		const auto pcm = decodeRepeated(frame, rate, 2, 40);
		REQUIRE(pcm.size() > static_cast<std::size_t>(rate / 2));
		// Skip decoder start-up, then measure level and pitch.
		const std::size_t a = 4096, b = pcm.size() - 2048;
		const double level = rms(pcm, a, b);
		// Sine RMS is 0.35/sqrt(2); the stereo->mono downmix adds both
		// channels at -3 dB each (x sqrt(2)), so expect ~0.35.
		if (!(level > 0.30 && level < 0.40))
			std::printf("    level %.4f at %d Hz\n", level, rate);
		CHECK(level > 0.30 && level < 0.40);
		int crossings = 0;
		for (std::size_t i = a + 1; i < b; ++i)
			if ((pcm[i - 1] < 0) != (pcm[i] < 0))
				++crossings;
		const double measured = crossings / 2.0 / (static_cast<double>(b - a) / rate);
		CHECK(std::abs(measured - f) < 15.0);
	}
}

TEST_CASE("processBleep replaces only the requested audio frames")
{
	ProcessingJob job;
	job.tracks = kAudioTrack;
	job.start = {0, 0};
	job.end = KeyPoint{kSecond, kSecond};
	job.requested = {300 * kMillisecond, 600 * kMillisecond};
	auto orig = std::make_shared<const std::vector<std::uint8_t>>(10, 1);
	auto beep = std::make_shared<const std::vector<std::uint8_t>>(10, 2);
	for (Micros t = 0; t < kSecond; t += 21'333) {
		Packet p;
		p.type = TrackType::Audio;
		p.pts = p.dts = t;
		p.data = orig;
		job.packets.push_back(p);
	}
	const auto out = av::processBleep(job, beep);
	REQUIRE(out.size() == job.packets.size());
	int wrong = 0;
	for (const Packet &p : out)
		if ((p.data == beep) != job.requested.contains(p.pts))
			++wrong;
	CHECK_EQ(wrong, 0);
	CHECK(validateReplacement(job, out).empty());
}

TEST_CASE("Preview decodes the frame shown at a time (if an H.264 encoder exists)")
{
	const AVCodec *enc = nullptr;
	for (const char *name : {"libx264", "libopenh264", "h264_mf", "h264_nvenc", "h264_qsv", "h264_amf"})
		if ((enc = avcodec_find_encoder_by_name(name)))
			break;
	if (!enc) {
		std::printf("    (skipped: this FFmpeg has no H.264 encoder)\n");
		return;
	}
	AVCodecContext *c = avcodec_alloc_context3(enc);
	c->width = 320;
	c->height = 180;
	c->pix_fmt = AV_PIX_FMT_YUV420P;
	c->time_base = {1, 30};
	c->framerate = {30, 1};
	c->gop_size = 30;
	c->max_b_frames = 0;
	c->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
	if (avcodec_open2(c, enc, nullptr) < 0) {
		std::printf("    (skipped: %s would not open)\n", enc->name);
		avcodec_free_context(&c);
		return;
	}
	std::vector<std::uint8_t> extradata(c->extradata, c->extradata + c->extradata_size);
	std::vector<Packet> gop;
	AVFrame *f = av_frame_alloc();
	f->format = c->pix_fmt;
	f->width = c->width;
	f->height = c->height;
	av_frame_get_buffer(f, 0);
	AVPacket *pkt = av_packet_alloc();
	auto drain = [&] {
		while (avcodec_receive_packet(c, pkt) == 0) {
			Packet p;
			p.type = TrackType::Video;
			p.pts = pkt->pts * kSecond / 30;
			p.dts = pkt->dts * kSecond / 30;
			p.keyframe = (pkt->flags & AV_PKT_FLAG_KEY) != 0;
			p.data = std::make_shared<const std::vector<std::uint8_t>>(pkt->data, pkt->data + pkt->size);
			gop.push_back(std::move(p));
			av_packet_unref(pkt);
		}
	};
	for (int i = 0; i < 30; ++i) {
		av_frame_make_writable(f);
		// Brightness ramps with the frame index, so the decoded frame tells
		// us which one we got.
		for (int y = 0; y < c->height; ++y)
			std::memset(f->data[0] + y * f->linesize[0], 16 + i * 7, static_cast<size_t>(c->width));
		for (int y = 0; y < c->height / 2; ++y) {
			std::memset(f->data[1] + y * f->linesize[1], 128, static_cast<size_t>(c->width / 2));
			std::memset(f->data[2] + y * f->linesize[2], 128, static_cast<size_t>(c->width / 2));
		}
		f->pts = i;
		avcodec_send_frame(c, f);
		drain();
	}
	avcodec_send_frame(c, nullptr);
	drain();
	av_packet_free(&pkt);
	av_frame_free(&f);
	avcodec_free_context(&c);
	REQUIRE(!gop.empty());

	av::Image img;
	std::string err;
	const Micros at = 20 * kSecond / 30 + 1000;
	REQUIRE(av::decodePreview("h264", extradata, gop, at, 160, 90, img, err));
	CHECK_EQ(img.width, 160);
	CHECK_EQ(img.height, 90);
	CHECK_EQ(img.pts, 20 * kSecond / 30);
	// Frame 20: luma 156 -> roughly that grey in RGB.
	const int g = img.rgba[(45 * 160 + 80) * 4 + 1];
	CHECK(std::abs(g - (156 - 16) * 255 / 219) < 12);
}

int main()
{
	return mt::runAll();
}
