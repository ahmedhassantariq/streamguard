#include "transcriber.hpp"

#include "av-tools.hpp"


#include <algorithm>
#include <cmath>

#ifdef STREAMGUARD_HAVE_WHISPER
#include <whisper.h>
#endif

namespace sg {

namespace {
constexpr int kRate = 16000; // whisper's input rate
}

bool Transcriber::available()
{
#ifdef STREAMGUARD_HAVE_WHISPER
	return true;
#else
	return false;
#endif
}

Transcriber::~Transcriber()
{
	stop();
}

std::string Transcriber::status() const
{
	std::lock_guard lk(mu_);
	return status_;
}

bool Transcriber::start(const TranscriberConfig &cfg, int sampleRate, int channels,
			std::vector<std::uint8_t> aacConfig, WordsCallback onWords, std::string &error)
{
	stop();
#ifndef STREAMGUARD_HAVE_WHISPER
	(void)cfg;
	(void)sampleRate;
	(void)channels;
	(void)aacConfig;
	(void)onWords;
	error = "This build of StreamGuard has no speech recognition (built without whisper.cpp)";
	return false;
#else
	if (cfg.modelPath.empty()) {
		error = "No speech model selected";
		return false;
	}
	whisper_context_params cp = whisper_context_default_params();
	cp.use_gpu = cfg.useGpu;
	whisper_context *ctx = whisper_init_from_file_with_params(cfg.modelPath.c_str(), cp);
	if (!ctx) {
		error = "Could not load the speech model " + cfg.modelPath;
		return false;
	}
	cfg_ = cfg;
	sampleRate_ = sampleRate;
	channels_ = channels;
	aacConfig_ = std::move(aacConfig);
	onWords_ = std::move(onWords);
	ctx_ = ctx;
	{
		std::lock_guard lk(mu_);
		queue_.clear();
		status_ = "listening";
	}
	running_ = true;
	thread_ = std::thread(&Transcriber::run, this);
	return true;
#endif
}

void Transcriber::push(const Packet &audio)
{
	if (!running_)
		return;
	{
		std::lock_guard lk(mu_);
		// Never let a stalled recogniser hold more than ~30 s of audio.
		if (queue_.size() > 1500)
			queue_.pop_front();
		queue_.push_back(audio);
	}
	cv_.notify_one();
}

void Transcriber::stop()
{
	running_ = false;
	cv_.notify_all();
	if (thread_.joinable())
		thread_.join();
#ifdef STREAMGUARD_HAVE_WHISPER
	if (ctx_)
		whisper_free(static_cast<whisper_context *>(ctx_));
#endif
	ctx_ = nullptr;
}

void Transcriber::run()
{
#ifdef STREAMGUARD_HAVE_WHISPER
	auto *ctx = static_cast<whisper_context *>(ctx_);
	av::AudioDecoder dec;
	std::string err;
	if (!dec.open(sampleRate_, channels_, aacConfig_, kRate, err)) {
		std::lock_guard lk(mu_);
		status_ = err;
		running_ = false;
		return;
	}
	auto samplesToMicros = [](std::size_t n) { return static_cast<Micros>(n) * kSecond / kRate; };
	const std::size_t windowSamples = static_cast<std::size_t>(cfg_.window * kRate / kSecond);
	const std::size_t stepSamples = static_cast<std::size_t>(cfg_.step * kRate / kSecond);

	std::vector<float> pcm;
	Micros pcmStart = 0;
	std::size_t fresh = 0;
	Micros emittedUntil = kNegInf;

	whisper_full_params wp = whisper_full_default_params(WHISPER_SAMPLING_GREEDY);
	wp.n_threads = std::max(1, cfg_.threads);
	wp.language = cfg_.language.empty() ? "en" : cfg_.language.c_str();
	wp.translate = false;
	wp.no_context = true;
	wp.token_timestamps = true;
	wp.print_progress = false;
	wp.print_realtime = false;
	wp.print_special = false;
	wp.print_timestamps = false;
	wp.suppress_blank = true;

	while (running_) {
		std::deque<Packet> batch;
		{
			std::unique_lock lk(mu_);
			cv_.wait_for(lk, std::chrono::milliseconds(200), [this] { return !running_ || !queue_.empty(); });
			batch.swap(queue_);
		}
		for (const Packet &p : batch) {
			const Micros expected = pcmStart + samplesToMicros(pcm.size());
			if (pcm.empty() || std::llabs(p.pts - expected) > 100 * kMillisecond) {
				// Start, or a discontinuity: begin a new window here.
				pcm.clear();
				pcmStart = p.pts;
				fresh = 0;
			}
			const std::size_t before = pcm.size();
			dec.decode(p, pcm);
			fresh += pcm.size() - before;
		}
		if (pcm.size() < stepSamples || fresh < stepSamples)
			continue;

		const std::size_t n = std::min(pcm.size(), windowSamples);
		const std::size_t off = pcm.size() - n;
		const Micros windowStart = pcmStart + samplesToMicros(off);
		const Micros windowEnd = pcmStart + samplesToMicros(pcm.size());
		if (whisper_full(ctx, wp, pcm.data() + off, static_cast<int>(n)) != 0) {
			std::lock_guard lk(mu_);
			status_ = "recognition failed";
			continue;
		}
		std::vector<Word> words;
		const whisper_token eot = whisper_token_eot(ctx);
		for (int s = 0; s < whisper_full_n_segments(ctx); ++s) {
			for (int t = 0; t < whisper_full_n_tokens(ctx, s); ++t) {
				const whisper_token_data d = whisper_full_get_token_data(ctx, s, t);
				if (d.id >= eot)
					continue;
				const std::string text = whisper_full_get_token_text(ctx, s, t);
				const Micros t0 = windowStart + d.t0 * 10 * kMillisecond;
				const Micros t1 = windowStart + d.t1 * 10 * kMillisecond;
				const bool newWord = words.empty() || (!text.empty() && text.front() == ' ');
				if (newWord) {
					words.push_back(Word{text, t0, std::max(t0, t1), d.p});
				} else {
					words.back().text += text;
					words.back().end = std::max(words.back().end, t1);
					words.back().confidence = std::min(words.back().confidence, d.p);
				}
			}
		}
		// Windows overlap: report each word once, and leave words touching
		// the end of the window to the next pass (they may be cut off).
		std::vector<Word> out;
		for (Word &w : words) {
			if (w.start < emittedUntil || w.end > windowEnd - 300 * kMillisecond)
				continue;
			while (!w.text.empty() && w.text.front() == ' ')
				w.text.erase(w.text.begin());
			if (w.text.empty())
				continue;
			emittedUntil = std::max(emittedUntil, w.end);
			out.push_back(std::move(w));
		}
		{
			std::lock_guard lk(mu_);
			status_ = "listening (" + std::to_string(out.size()) + " words in the last pass)";
		}
		if (!out.empty() && onWords_)
			onWords_(std::move(out));

		// Keep the overlap for the next pass.
		const std::size_t keep = std::min(pcm.size(), windowSamples > stepSamples ? windowSamples - stepSamples : 0);
		pcmStart += samplesToMicros(pcm.size() - keep);
		pcm.erase(pcm.begin(), pcm.end() - static_cast<std::ptrdiff_t>(keep));
		fresh = 0;
	}
#endif
}

} // namespace sg
