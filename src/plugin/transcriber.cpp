#include "transcriber.hpp"

#include "av-tools.hpp"


#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>

#ifdef STREAMGUARD_HAVE_WHISPER
#include <whisper.h>
#endif

namespace sg {

namespace {
constexpr int kRate = 16000; // whisper's input rate

#ifdef STREAMGUARD_HAVE_WHISPER
// DTW alignment heads for the standard models, picked from the file name
// (ggml-base.en.bin, ggml-small-q5_1.bin, ...). DTW gives word timings
// accurate to a few tens of ms; plain token timestamps can be off by ~1 s,
// which is too coarse to bleep a word reliably.
whisper_alignment_heads_preset alignmentPreset(std::string path)
{
	for (char &c : path)
		c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	path = path.substr(path.find_last_of("/\\") + 1);
	const struct {
		const char *name;
		whisper_alignment_heads_preset preset;
	} table[] = {{"large-v3-turbo", WHISPER_AHEADS_LARGE_V3_TURBO},
		     {"large-v3", WHISPER_AHEADS_LARGE_V3},
		     {"large-v2", WHISPER_AHEADS_LARGE_V2},
		     {"large-v1", WHISPER_AHEADS_LARGE_V1},
		     {"medium.en", WHISPER_AHEADS_MEDIUM_EN},
		     {"medium", WHISPER_AHEADS_MEDIUM},
		     {"small.en", WHISPER_AHEADS_SMALL_EN},
		     {"small", WHISPER_AHEADS_SMALL},
		     {"base.en", WHISPER_AHEADS_BASE_EN},
		     {"base", WHISPER_AHEADS_BASE},
		     {"tiny.en", WHISPER_AHEADS_TINY_EN},
		     {"tiny", WHISPER_AHEADS_TINY}};
	for (const auto &t : table)
		if (path.find(t.name) != std::string::npos)
			return t.preset;
	return WHISPER_AHEADS_NONE;
}
#endif
} // namespace

namespace {
std::function<void(const char *)> &logger()
{
	static std::function<void(const char *)> l;
	return l;
}
} // namespace

void Transcriber::setLogger(std::function<void(const char *)> log)
{
	logger() = std::move(log);
#ifdef STREAMGUARD_HAVE_WHISPER
	whisper_log_set(
		[](enum ggml_log_level level, const char *text, void *) {
			if (level >= GGML_LOG_LEVEL_WARN && logger())
				logger()(text);
		},
		nullptr);
#endif
}

std::vector<std::pair<std::string, std::string>> Transcriber::languages()
{
	std::vector<std::pair<std::string, std::string>> out;
#ifdef STREAMGUARD_HAVE_WHISPER
	for (int i = 0; i <= whisper_lang_max_id(); ++i)
		if (const char *code = whisper_lang_str(i))
			out.emplace_back(code, whisper_lang_str_full(i) ? whisper_lang_str_full(i) : code);
#endif
	return out;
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
	cp.dtw_aheads_preset = alignmentPreset(cfg.modelPath);
	cp.dtw_token_timestamps = cp.dtw_aheads_preset != WHISPER_AHEADS_NONE;
	if (cp.dtw_token_timestamps)
		cp.flash_attn = false; // DTW doesn't work with flash attention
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
		const std::string model = cfg.modelPath.substr(cfg.modelPath.find_last_of("/\\") + 1);
		status_ = "listening (" + model + ", " + (cfg.language.empty() ? "en" : cfg.language) +
			  (cp.dtw_token_timestamps ? ", precise word timing)" : ", approximate word timing)");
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
	std::deque<std::pair<std::string, Micros>> recent; // words already reported
	const bool debug = std::getenv("STREAMGUARD_ASR_DEBUG") != nullptr;
	// Smaller models place words later. Measured against known word times
	// (tests/asr_check.cpp): tiny ~450 ms late, base and up ~200 ms (which
	// the rules' default 350 ms lead covers). Move tiny's words earlier.
	std::string modelName = cfg_.modelPath.substr(cfg_.modelPath.find_last_of("/\\") + 1);
	for (char &c : modelName)
		c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	const Micros lead = modelName.find("tiny") != std::string::npos ? 300 * kMillisecond : 0;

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
	// Whisper encodes 30 s of audio per pass unless told otherwise; our
	// windows are 5 s, so limit the encoder to them (50 frames per second,
	// plus a little room). Several times faster, which decides whether the
	// larger, more accurate models keep up live.
	wp.audio_ctx = std::min(1500, static_cast<int>(cfg_.window * 50 / kSecond) + 64);
	// Live use needs a predictable pass time: no re-decoding at higher
	// temperatures when unsure (it can take 10x longer and tends to loop),
	// and no more tokens than 5 s of speech can hold.
	wp.temperature_inc = 0.0f;
	wp.max_tokens = 64;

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
			}
			dec.decode(p, pcm);
		}
		// Recognise consecutive windows that overlap by (window - step), so
		// every stretch of audio is covered, however the audio arrives.
		// If recognition can't keep up, skip ahead instead of lagging
		// without bound (and say so): flags must arrive before air time.
		const std::size_t maxBacklog = windowSamples * 6;
		if (pcm.size() > maxBacklog) {
			const std::size_t drop = pcm.size() - windowSamples;
			pcm.erase(pcm.begin(), pcm.begin() + static_cast<std::ptrdiff_t>(drop));
			pcmStart += samplesToMicros(drop);
			std::lock_guard lk(mu_);
			status_ = "falling behind: skipped " + std::to_string(drop / kRate) + " s of audio";
		}
		while (running_ && pcm.size() >= windowSamples) {
			const std::size_t n = windowSamples;
			const Micros windowStart = pcmStart;
			const Micros windowEnd = pcmStart + samplesToMicros(n);
			const auto passStart = std::chrono::steady_clock::now();
			const int rc = whisper_full(ctx, wp, pcm.data(), static_cast<int>(n));
			const double passSecs =
				std::chrono::duration<double>(std::chrono::steady_clock::now() - passStart).count();
			if (rc != 0) {
				std::lock_guard lk(mu_);
				status_ = "recognition failed";
			} else {
				std::vector<Word> words;
				const whisper_token eot = whisper_token_eot(ctx);
				for (int s = 0; s < whisper_full_n_segments(ctx); ++s) {
					for (int t = 0; t < whisper_full_n_tokens(ctx, s); ++t) {
						const whisper_token_data d = whisper_full_get_token_data(ctx, s, t);
						if (d.id >= eot)
							continue;
						const std::string text = whisper_full_get_token_text(ctx, s, t);
						// DTW time (when available) marks where the token is
						// spoken; a word runs until the next word starts.
						const int64_t at = d.t_dtw >= 0 ? d.t_dtw : d.t0;
						const Micros t0 = windowStart + at * 10 * kMillisecond;
						const Micros t1 = windowStart + std::max(at, d.t1) * 10 * kMillisecond;
						const bool newWord = words.empty() || (!text.empty() && text.front() == ' ');
						if (newWord) {
							if (!words.empty())
								words.back().end = std::max(words.back().start, std::min(words.back().end, t0));
							words.push_back(Word{text, t0, std::max(t0, t1), d.p});
						} else {
							words.back().text += text;
							words.back().end = std::max(words.back().end, t1);
							words.back().confidence = std::min(words.back().confidence, d.p);
						}
					}
				}
				// Windows overlap: report each word once, and leave words
				// touching the end of the window to the next pass (they may
				// be cut off there).
				if (debug) {
					std::fprintf(stderr, "[asr] window %.2f-%.2f s (%.2f s to recognise):", windowStart / 1e6,
						     windowEnd / 1e6, passSecs);
					for (const Word &w : words)
						std::fprintf(stderr, " %s@%.2f-%.2f", w.text.c_str(), w.start / 1e6, w.end / 1e6);
					std::fprintf(stderr, "\n");
				}
				// Windows overlap, so most words are heard two or three
				// times: report a word once, recognising repeats by text and
				// time. Missing a word is worse than seeing it twice, so
				// nothing is dropped by time alone. Words touching the end of
				// the window wait for the next pass (they may be cut off).
				std::vector<Word> out;
				for (Word &w : words) {
					if (w.end > windowEnd - 300 * kMillisecond)
						continue;
					w.start = std::max(windowStart, w.start - lead);
					while (!w.text.empty() && w.text.front() == ' ')
						w.text.erase(w.text.begin());
					const std::string norm = RuleSet::normalise(w.text);
					if (norm.empty())
						continue;
					bool seen = false;
					for (const auto &[text, at] : recent)
						seen = seen || (text == norm && std::llabs(at - w.start) < 700 * kMillisecond);
					if (seen)
						continue;
					recent.emplace_back(norm, w.start);
					if (recent.size() > 32)
						recent.pop_front();
					out.push_back(std::move(w));
				}
				{
					std::lock_guard lk(mu_);
					status_ = "listening (" + std::to_string(out.size()) + " words in the last pass)";
				}
				if (!out.empty() && onWords_)
					onWords_(std::move(out));
			}
			pcm.erase(pcm.begin(), pcm.begin() + static_cast<std::ptrdiff_t>(stepSamples));
			pcmStart += samplesToMicros(stepSamples);
		}
	}
#endif
}

} // namespace sg
