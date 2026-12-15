// End-to-end check against a real RTMP ingest, without OBS:
//   real H.264 (x264, B-frames) + AAC encoded in-process
//   -> DelayEngine on the wall clock (cut, mute, bleep, refill)
//   -> OutputPump -> FfmpegSink -> RTMP server.
//
// Run an ingest first, e.g.
//   ffmpeg -y -listen 1 -i rtmp://127.0.0.1:19350/live/test -c copy out.flv
// then: streamguard_rtmp_e2e rtmp://127.0.0.1:19350/live/test
// and inspect out.flv (tests/rtmp_e2e_check.py does that).
#include "core/output_pump.hpp"
#include "plugin/av-tools.hpp"
#include "plugin/ffmpeg-sink.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/opt.h>
}

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <thread>

using namespace sg;

namespace {

constexpr int kFps = 30;
constexpr int kRate = 48000;
constexpr Micros kDuration = 24 * kSecond;

struct Timed {
	Micros arrival;
	Packet p;
};

bool encodeVideo(std::vector<Timed> &out, VideoParams &vp)
{
	const AVCodec *enc = avcodec_find_encoder_by_name("libx264");
	if (!enc)
		return false;
	AVCodecContext *c = avcodec_alloc_context3(enc);
	c->width = 640;
	c->height = 360;
	c->pix_fmt = AV_PIX_FMT_YUV420P;
	c->time_base = {1, kFps};
	c->framerate = {kFps, 1};
	c->gop_size = kFps; // 1 s keyframes, like StreamGuard's encoder settings
	c->max_b_frames = 2;
	c->bit_rate = 1'500'000;
	c->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
	av_opt_set(c->priv_data, "preset", "veryfast", 0);
	av_opt_set(c->priv_data, "x264-params", "scenecut=0:open_gop=0", 0);
	if (avcodec_open2(c, enc, nullptr) < 0)
		return false;
	vp.codec = "h264";
	vp.width = c->width;
	vp.height = c->height;
	vp.extradata.assign(c->extradata, c->extradata + c->extradata_size);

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
			p.pts = pkt->pts * kSecond / kFps;
			p.dts = pkt->dts * kSecond / kFps;
			p.keyframe = (pkt->flags & AV_PKT_FLAG_KEY) != 0;
			p.data = std::make_shared<const std::vector<std::uint8_t>>(pkt->data, pkt->data + pkt->size);
			out.push_back({0, std::move(p)});
			av_packet_unref(pkt);
		}
	};
	const int frames = static_cast<int>(kDuration * kFps / kSecond);
	for (int i = 0; i < frames; ++i) {
		av_frame_make_writable(f);
		// A bar that moves with time plus a per-second brightness, so cuts
		// are visible when the recording is watched.
		const int second = i / kFps;
		for (int y = 0; y < c->height; ++y) {
			std::uint8_t *row = f->data[0] + y * f->linesize[0];
			std::memset(row, 40 + (second % 8) * 25, static_cast<size_t>(c->width));
			const int x = (i % kFps) * c->width / kFps;
			std::memset(row + x, 235, 20);
		}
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
	return true;
}

bool encodeAudio(std::vector<Timed> &out, AudioParams &ap)
{
	const AVCodec *enc = avcodec_find_encoder(AV_CODEC_ID_AAC);
	AVCodecContext *c = avcodec_alloc_context3(enc);
	c->sample_rate = kRate;
	c->sample_fmt = AV_SAMPLE_FMT_FLTP;
	av_channel_layout_default(&c->ch_layout, 2);
	c->bit_rate = 160'000;
	c->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
	if (avcodec_open2(c, enc, nullptr) < 0)
		return false;
	ap.sampleRate = kRate;
	ap.channels = 2;
	ap.extradata.assign(c->extradata, c->extradata + c->extradata_size);
	AVFrame *f = av_frame_alloc();
	AVPacket *pkt = av_packet_alloc();
	auto drain = [&] {
		while (avcodec_receive_packet(c, pkt) == 0) {
			Packet p;
			p.type = TrackType::Audio;
			p.pts = p.dts = pkt->pts * kSecond / kRate;
			p.keyframe = true;
			p.data = std::make_shared<const std::vector<std::uint8_t>>(pkt->data, pkt->data + pkt->size);
			out.push_back({0, std::move(p)});
			av_packet_unref(pkt);
		}
	};
	const long long total = kDuration * kRate / kSecond;
	for (long long s = 0; s < total; s += c->frame_size) {
		f->nb_samples = c->frame_size;
		f->format = c->sample_fmt;
		f->sample_rate = kRate;
		av_channel_layout_copy(&f->ch_layout, &c->ch_layout);
		av_frame_get_buffer(f, 0);
		for (int i = 0; i < c->frame_size; ++i) {
			const double t = static_cast<double>(s + i) / kRate;
			const float v = static_cast<float>(0.2 * std::sin(2 * 3.14159265358979 * 440.0 * t));
			reinterpret_cast<float *>(f->data[0])[i] = v;
			reinterpret_cast<float *>(f->data[1])[i] = v;
		}
		f->pts = s;
		avcodec_send_frame(c, f);
		av_frame_unref(f);
		drain();
	}
	avcodec_send_frame(c, nullptr);
	drain();
	av_packet_free(&pkt);
	av_frame_free(&f);
	avcodec_free_context(&c);
	return true;
}

} // namespace

int main(int argc, char **argv)
{
	const std::string url = argc > 1 ? argv[1] : "rtmp://127.0.0.1:19350/live/test";
	VideoParams vp;
	AudioParams ap;
	std::vector<Timed> input;
	if (!encodeVideo(input, vp) || !encodeAudio(input, ap)) {
		std::fprintf(stderr, "encoders unavailable\n");
		return 2;
	}
	// Release order like OBS: interleaved by decode time, each packet once
	// everything sorting before it exists (capture time + one frame).
	std::stable_sort(input.begin(), input.end(),
			 [](const Timed &a, const Timed &b) { return a.p.scheduleTs() < b.p.scheduleTs(); });
	Micros released = 0;
	for (Timed &t : input) {
		released = std::max(released, std::max(t.p.pts, t.p.dts) + kSecond / kFps);
		t.arrival = released;
	}

	std::string err;
	EngineConfig cfg;
	cfg.delay = 8 * kSecond;
	cfg.minEffectiveDelay = 2 * kSecond;
	cfg.audioFrameDuration = 1024 * kSecond / kRate;
	cfg.silentAudioFrame = av::encodeAacFrame(kRate, 2, 0, 0, err);
	auto bleep = std::make_shared<const std::vector<std::uint8_t>>(
		av::encodeAacFrame(kRate, 2, av::bleepFrequency(kRate), 0.3, err));

	SteadyClock clock;
	DelayEngine engine(cfg, clock);
	OutputPump pump(engine, clock);
	pump.addSink(std::make_unique<FfmpegSink>("ingest", url, vp, ap));
	if (!pump.start(err)) {
		std::fprintf(stderr, "connect failed: %s\n", err.c_str());
		return 3;
	}

	struct Action {
		Micros at;
		const char *what;
		std::function<EditResult()> fn;
		bool done = false;
	};
	std::vector<Action> actions = {
		{5 * kSecond, "cut 3.0-5.0 s", [&] { return engine.addCut({3 * kSecond, 5 * kSecond}); }},
		{7 * kSecond, "mute 6.2-6.9 s", [&] { return engine.addMute({6'200 * kMillisecond, 6'900 * kMillisecond}); }},
		{9 * kSecond, "bleep 8.0-9.0 s",
		 [&] { return engine.addReplace({8 * kSecond, 9 * kSecond}, kAudioTrack, "bleep"); }},
		{11 * kSecond, "freeze 10.0-11.0 s",
		 [&] { return engine.addReplace({10 * kSecond, 11 * kSecond}, kVideoTrack, "freeze"); }},
		{12 * kSecond, "refill", [&] { return engine.refill(); }},
	};

	const Micros t0 = clock.now();
	std::size_t next = 0;
	const Micros end = kDuration + cfg.delay + 2 * kSecond;
	for (;;) {
		const Micros now = clock.now() - t0;
		if (now > end)
			break;
		while (next < input.size() && input[next].arrival <= now)
			engine.push(input[next++].p);
		for (Action &a : actions)
			if (!a.done && now >= a.at) {
				a.done = true;
				const EditResult r = a.fn();
				std::printf("[%6.2f s] %-20s %s\n", now / 1e6, a.what, toString(r.status));
			}
		for (ProcessingJob &j : engine.takeJobs()) {
			auto out = j.effect == "bleep" ? av::processBleep(j, bleep) : processFreeze(j);
			const EditResult r = engine.completeJob(j.id, std::move(out));
			std::printf("[%6.2f s] processed %-10s %s %s\n", now / 1e6, j.effect.c_str(), toString(r.status),
				    r.detail.c_str());
		}
		if (pump.step() == OutputPump::State::Failed) {
			std::fprintf(stderr, "output failed\n");
			return 4;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
	}
	const EngineSnapshot s = engine.snapshot();
	pump.stop();
	const auto st = pump.status().front();
	std::printf("emitted %llu packets, dropped %llu, filler %llu, effective delay %.2f s, sent %llu, skipped %llu\n",
		    static_cast<unsigned long long>(s.emittedPackets), static_cast<unsigned long long>(s.droppedPackets),
		    static_cast<unsigned long long>(s.fillerPackets), s.effectiveDelay / 1e6,
		    static_cast<unsigned long long>(st.packets), static_cast<unsigned long long>(st.skipped));
	return 0;
}
