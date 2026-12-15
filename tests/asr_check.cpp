// Checks the speech-recognition + keyword-rule path without OBS:
//   raw 48 kHz stereo float PCM -> AAC packets (as OBS would send)
//   -> Transcriber (whisper.cpp) -> RuleSet -> printed flags.
//
// Usage: streamguard_asr_check <audio.f32le> <ggml-model.bin> <rules.ini>
// Make the input with e.g.  ffmpeg -i speech.wav -ar 48000 -ac 2 -f f32le audio.f32le
#include "plugin/transcriber.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
}

#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <mutex>
#include <sstream>
#include <thread>

using namespace sg;

int main(int argc, char **argv)
{
	if (argc < 4) {
		std::fprintf(stderr, "usage: %s audio.f32le model.bin rules.ini [language|auto]\n", argv[0]);
		return 2;
	}
	std::printf("recogniser knows %zu languages\n", Transcriber::languages().size());
	std::ifstream in(argv[1], std::ios::binary);
	std::vector<char> raw((std::istreambuf_iterator<char>(in)), {});
	std::vector<float> pcm(raw.size() / sizeof(float));
	std::memcpy(pcm.data(), raw.data(), pcm.size() * sizeof(float));
	std::ifstream rf(argv[3]);
	std::stringstream rs;
	rs << rf.rdbuf();
	std::string err;
	const RuleSet rules = RuleSet::parse(rs.str(), &err);
	if (!err.empty())
		std::printf("rules: %s\n", err.c_str());

	// Encode to AAC like OBS' ffmpeg_aac encoder.
	const AVCodec *enc = avcodec_find_encoder(AV_CODEC_ID_AAC);
	AVCodecContext *c = avcodec_alloc_context3(enc);
	c->sample_rate = 48000;
	c->sample_fmt = AV_SAMPLE_FMT_FLTP;
	av_channel_layout_default(&c->ch_layout, 2);
	c->bit_rate = 160'000;
	c->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
	if (avcodec_open2(c, enc, nullptr) < 0)
		return 3;
	std::vector<std::uint8_t> asc(c->extradata, c->extradata + c->extradata_size);
	std::vector<Packet> packets;
	AVFrame *f = av_frame_alloc();
	AVPacket *pkt = av_packet_alloc();
	auto drain = [&] {
		while (avcodec_receive_packet(c, pkt) == 0) {
			Packet p;
			p.type = TrackType::Audio;
			p.pts = p.dts = pkt->pts * kSecond / 48000;
			p.data = std::make_shared<const std::vector<std::uint8_t>>(pkt->data, pkt->data + pkt->size);
			packets.push_back(std::move(p));
			av_packet_unref(pkt);
		}
	};
	const std::size_t frames = pcm.size() / 2;
	for (std::size_t s = 0; s < frames; s += static_cast<std::size_t>(c->frame_size)) {
		f->nb_samples = c->frame_size;
		f->format = c->sample_fmt;
		f->sample_rate = 48000;
		av_channel_layout_copy(&f->ch_layout, &c->ch_layout);
		av_frame_get_buffer(f, 0);
		for (int i = 0; i < c->frame_size; ++i) {
			const std::size_t k = s + static_cast<std::size_t>(i);
			reinterpret_cast<float *>(f->data[0])[i] = k < frames ? pcm[2 * k] : 0.0f;
			reinterpret_cast<float *>(f->data[1])[i] = k < frames ? pcm[2 * k + 1] : 0.0f;
		}
		f->pts = static_cast<int64_t>(s);
		avcodec_send_frame(c, f);
		av_frame_unref(f);
		drain();
	}
	avcodec_send_frame(c, nullptr);
	drain();

	std::mutex mu;
	LiveMatcher matcher;
	int flagged = 0;
	Transcriber t;
	TranscriberConfig tc;
	tc.modelPath = argv[2];
	if (argc > 4)
		tc.language = argv[4];
	const bool realtime = argc > 5 && std::string(argv[5]) == "realtime";
	tc.threads = 4;
	const auto t0 = std::chrono::steady_clock::now();
	if (!t.start(tc, 48000, 2, asc, [&](std::vector<Word> words) {
		    std::lock_guard lk(mu);
		    for (const Word &w : words)
			    std::printf("  heard %6.2f-%6.2f s  %-14s (p=%.2f)\n", w.start / 1e6, w.end / 1e6, w.text.c_str(),
					w.confidence);
		    for (const Flag &fl : matcher.push(rules, words)) {
			    ++flagged;
			    std::printf("  FLAG  %6.2f-%6.2f s  %-24s %s -> %s\n", fl.range.start / 1e6, fl.range.end / 1e6,
					fl.label.c_str(), fl.source.c_str(),
					fl.action == FlagAction::Bleep    ? "bleep"
					: fl.action == FlagAction::Review ? "review"
					: fl.action == FlagAction::Cut    ? "cut"
									  : "mute");
		    }
	    }, err)) {
		std::fprintf(stderr, "transcriber: %s\n", err.c_str());
		return 4;
	}
	// Feed in chunks: 10x real time by default, or at real time (as live)
	// to see whether a model keeps up.
	for (std::size_t i = 0; i < packets.size(); ++i) {
		t.push(packets[i]);
		if (i % 47 == 46)
			std::this_thread::sleep_for(std::chrono::milliseconds(realtime ? 1000 : 100));
	}
	// Audio arrives here much faster than real time: give recognition time
	// to work through every window (about a third of real time per pass).
	std::this_thread::sleep_for(std::chrono::milliseconds(static_cast<long long>(frames * 1000 / 48000) + 8000));
	t.stop();
	const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
	std::printf("%zu packets (%.1f s of audio), %d flag(s), %.1f s wall\n", packets.size(),
		    static_cast<double>(frames) / 48000.0, flagged, secs);
	av_packet_free(&pkt);
	av_frame_free(&f);
	avcodec_free_context(&c);
	return flagged > 0 ? 0 : 1;
}
