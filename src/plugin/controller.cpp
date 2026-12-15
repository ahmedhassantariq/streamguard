#include "controller.hpp"

#include "av-tools.hpp"

#include <obs-frontend-api.h>
#include <obs-module.h>
#include <util/platform.h>

#include <algorithm>
#include <chrono>
#include <sstream>

namespace sg {

namespace {

constexpr const char *kSettingsFile = "settings.json";

struct HotkeyDef {
	const char *name;
	const char *label;
	void (*fn)();
};

const HotkeyDef kHotkeys[] = {
	{"streamguard.panic", "StreamGuard.Hotkey.Panic",
	 [] {
		 const EditResult r = Controller::instance().panicCut();
		 blog(r.ok() ? LOG_INFO : LOG_WARNING, "[StreamGuard] emergency cut: %s", toString(r.status));
	 }},
	{"streamguard.undo", "StreamGuard.Hotkey.Undo", [] { Controller::instance().undo(); }},
	{"streamguard.redo", "StreamGuard.Hotkey.Redo", [] { Controller::instance().redo(); }},
	{"streamguard.refill", "StreamGuard.Hotkey.Refill", [] { Controller::instance().refill(); }},
	{"streamguard.flags_cut", "StreamGuard.Hotkey.FlagsCut",
	 [] { Controller::instance().resolveAllFlags(FlagDecision::Cut); }},
	{"streamguard.flags_allow", "StreamGuard.Hotkey.FlagsAllow",
	 [] { Controller::instance().resolveAllFlags(FlagDecision::Allow); }},
};

// Saved hotkey bindings keep their v0.1 keys.
std::string hotkeySaveKey(const char *name)
{
	std::string n = name;
	return "streamguard_hotkey_" + n.substr(n.find('.') + 1);
}

void hotkeyFired(void *param, obs_hotkey_id, obs_hotkey_t *, bool pressed)
{
	if (pressed)
		static_cast<const HotkeyDef *>(param)->fn();
}

std::vector<std::string> splitLines(const std::string &s)
{
	std::vector<std::string> out;
	std::istringstream in(s);
	std::string line;
	while (std::getline(in, line)) {
		while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
			line.pop_back();
		if (!line.empty())
			out.push_back(line);
	}
	return out;
}

std::string joinLines(const std::vector<std::string> &v)
{
	std::string s;
	for (const auto &l : v)
		s += l + "\n";
	return s;
}

std::string defaultSpillDir()
{
	char *p = obs_module_config_path("spill");
	std::string s = p ? p : "";
	bfree(p);
	return s;
}

} // namespace

Controller &Controller::instance()
{
	static Controller c;
	return c;
}

Controller::Controller() : engine_(EngineConfig{}, clock_) {}

void Controller::load()
{
	loadSettings();
	registerStreamGuardOutput();
	for (const HotkeyDef &h : kHotkeys)
		hotkeys_.push_back(obs_hotkey_register_frontend(h.name, obs_module_text(h.label), hotkeyFired,
								const_cast<HotkeyDef *>(&h)));
	obs_frontend_add_save_callback(&Controller::onSave, this);
}

void Controller::unload()
{
	obs_frontend_remove_save_callback(&Controller::onSave, this);
	stop();
	streamStopped();
	releaseOutput();
	for (obs_hotkey_id id : hotkeys_)
		if (id != OBS_INVALID_HOTKEY_ID)
			obs_hotkey_unregister(id);
	hotkeys_.clear();
	saveSettings();
}

void Controller::onSave(obs_data_t *data, bool saving, void *param)
{
	auto *self = static_cast<Controller *>(param);
	for (std::size_t i = 0; i < self->hotkeys_.size(); ++i) {
		const std::string key = hotkeySaveKey(kHotkeys[i].name);
		if (saving) {
			obs_data_array_t *a = obs_hotkey_save(self->hotkeys_[i]);
			obs_data_set_array(data, key.c_str(), a);
			obs_data_array_release(a);
		} else {
			obs_data_array_t *a = obs_data_get_array(data, key.c_str());
			obs_hotkey_load(self->hotkeys_[i], a);
			obs_data_array_release(a);
		}
	}
}

// --- Settings ----------------------------------------------------------------------

void Controller::loadSettings()
{
	PluginSettings s;
	char *path = obs_module_config_path(kSettingsFile);
	obs_data_t *d = path ? obs_data_create_from_json_file_safe(path, "bak") : nullptr;
	bfree(path);
	if (d) {
		auto i = [&](const char *k, int def) {
			obs_data_set_default_int(d, k, def);
			return static_cast<int>(obs_data_get_int(d, k));
		};
		auto str = [&](const char *k, const std::string &def) {
			obs_data_set_default_string(d, k, def.c_str());
			return std::string(obs_data_get_string(d, k));
		};
		auto b = [&](const char *k, bool def) {
			obs_data_set_default_bool(d, k, def);
			return obs_data_get_bool(d, k);
		};
		s.delaySeconds = i("delay_seconds", s.delaySeconds);
		s.videoEncoderId = str("video_encoder", s.videoEncoderId);
		s.videoBitrateKbps = i("video_bitrate", s.videoBitrateKbps);
		s.audioBitrateKbps = i("audio_bitrate", s.audioBitrateKbps);
		s.keyframeIntervalSec = i("keyint_sec", s.keyframeIntervalSec);
		s.panicSeconds = i("panic_seconds", s.panicSeconds);
		s.gatePolicy = i("gate_policy", s.gatePolicy);
		s.failSafe = i("fail_safe", s.failSafe);
		s.maxHoldSeconds = i("max_hold_seconds", s.maxHoldSeconds);
		// v0.2.0 had an on/off switch; on meant "refill after each cut".
		const int legacy = b("auto_refill", false) ? static_cast<int>(RefillMode::AtCut) : s.refillMode;
		s.refillMode = i("refill_mode", legacy);
		s.refillChunkMs = i("refill_chunk_ms", s.refillChunkMs);
		s.refillIntervalSec = i("refill_interval_sec", s.refillIntervalSec);
		s.ramLimitMB = i("ram_limit_mb", s.ramLimitMB);
		s.spillDir = str("spill_dir", s.spillDir);
		s.maxBufferMB = i("max_buffer_mb", s.maxBufferMB);
		s.overflowPolicy = i("overflow_policy", s.overflowPolicy);
		s.extraDestinations = splitLines(str("extra_destinations", ""));
		s.rulesText = str("rules", s.rulesText);
		s.asrEnabled = b("asr_enabled", s.asrEnabled);
		s.asrModelPath = str("asr_model", s.asrModelPath);
		s.asrLanguage = str("asr_language", s.asrLanguage);
		s.asrThreads = i("asr_threads", s.asrThreads);
		obs_data_release(d);
	}
	std::string err;
	RuleSet rules = RuleSet::parse(s.rulesText, &err);
	std::lock_guard lk(settingsMu_);
	settings_ = std::move(s);
	rules_ = std::move(rules);
	rulesError_ = err;
}

void Controller::saveSettings()
{
	char *dir = obs_module_config_path("");
	if (dir) {
		os_mkdirs(dir);
		bfree(dir);
	}
	char *path = obs_module_config_path(kSettingsFile);
	if (!path)
		return;
	const PluginSettings s = settings();
	obs_data_t *d = obs_data_create();
	obs_data_set_int(d, "delay_seconds", s.delaySeconds);
	obs_data_set_string(d, "video_encoder", s.videoEncoderId.c_str());
	obs_data_set_int(d, "video_bitrate", s.videoBitrateKbps);
	obs_data_set_int(d, "audio_bitrate", s.audioBitrateKbps);
	obs_data_set_int(d, "keyint_sec", s.keyframeIntervalSec);
	obs_data_set_int(d, "panic_seconds", s.panicSeconds);
	obs_data_set_int(d, "gate_policy", s.gatePolicy);
	obs_data_set_int(d, "fail_safe", s.failSafe);
	obs_data_set_int(d, "max_hold_seconds", s.maxHoldSeconds);
	obs_data_set_int(d, "refill_mode", s.refillMode);
	obs_data_set_int(d, "refill_chunk_ms", s.refillChunkMs);
	obs_data_set_int(d, "refill_interval_sec", s.refillIntervalSec);
	obs_data_set_int(d, "ram_limit_mb", s.ramLimitMB);
	obs_data_set_string(d, "spill_dir", s.spillDir.c_str());
	obs_data_set_int(d, "max_buffer_mb", s.maxBufferMB);
	obs_data_set_int(d, "overflow_policy", s.overflowPolicy);
	obs_data_set_string(d, "extra_destinations", joinLines(s.extraDestinations).c_str());
	obs_data_set_string(d, "rules", s.rulesText.c_str());
	obs_data_set_bool(d, "asr_enabled", s.asrEnabled);
	obs_data_set_string(d, "asr_model", s.asrModelPath.c_str());
	obs_data_set_string(d, "asr_language", s.asrLanguage.c_str());
	obs_data_set_int(d, "asr_threads", s.asrThreads);
	obs_data_save_json_safe(d, path, "tmp", "bak");
	obs_data_release(d);
	bfree(path);
}

PluginSettings Controller::settings() const
{
	std::lock_guard lk(settingsMu_);
	return settings_;
}

void Controller::setSettings(const PluginSettings &s)
{
	std::string err;
	RuleSet rules = RuleSet::parse(s.rulesText, &err);
	{
		std::lock_guard lk(settingsMu_);
		settings_ = s;
		rules_ = std::move(rules);
		rulesError_ = err;
	}
	saveSettings();
}

RuleSet Controller::rules() const
{
	std::lock_guard lk(settingsMu_);
	return rules_;
}

std::string Controller::rulesError() const
{
	std::lock_guard lk(settingsMu_);
	return rulesError_;
}

// --- Output lifecycle (UI thread) -----------------------------------------------------

bool Controller::isActive() const
{
	return output_ && obs_output_active(output_);
}

std::string Controller::lastError() const
{
	if (!output_)
		return {};
	const char *e = obs_output_get_last_error(output_);
	return e ? e : "";
}

void Controller::onOutputStop(void *param, calldata_t *cd)
{
	auto *self = static_cast<Controller *>(param);
	const long long code = calldata_int(cd, "code");
	auto *out = static_cast<obs_output_t *>(calldata_ptr(cd, "output"));
	std::string reason;
	switch (code) {
	case OBS_OUTPUT_SUCCESS: break; // stopped on purpose
	case OBS_OUTPUT_CONNECT_FAILED: reason = obs_module_text("StreamGuard.Stop.ConnectFailed"); break;
	case OBS_OUTPUT_DISCONNECTED: reason = obs_module_text("StreamGuard.Stop.Disconnected"); break;
	case OBS_OUTPUT_ENCODE_ERROR: reason = obs_module_text("StreamGuard.Stop.Encoder"); break;
	default: reason = obs_module_text("StreamGuard.Stop.Error"); break;
	}
	const char *detail = out ? obs_output_get_last_error(out) : nullptr;
	if (!reason.empty() && detail && *detail)
		reason += std::string(" (") + detail + ")";
	std::lock_guard lk(self->statusMu_);
	self->stopReason_ = reason;
}

std::string Controller::stopReason() const
{
	std::lock_guard lk(statusMu_);
	return stopReason_;
}

void Controller::releaseOutput()
{
	if (output_) {
		signal_handler_disconnect(obs_output_get_signal_handler(output_), "stop", &Controller::onOutputStop, this);
		obs_output_release(output_);
		output_ = nullptr;
	}
	if (videoEncoder_) {
		obs_encoder_release(videoEncoder_);
		videoEncoder_ = nullptr;
	}
	if (audioEncoder_) {
		obs_encoder_release(audioEncoder_);
		audioEncoder_ = nullptr;
	}
}

bool Controller::start(std::string &error)
{
	if (isActive())
		return true;
	if (obs_frontend_streaming_active()) {
		error = obs_module_text("StreamGuard.Error.RegularStreamActive");
		return false;
	}

	obs_service_t *service = obs_frontend_get_streaming_service();
	const char *server = service ? obs_service_get_connect_info(service, OBS_SERVICE_CONNECT_INFO_SERVER_URL) : nullptr;
	const char *key = service ? obs_service_get_connect_info(service, OBS_SERVICE_CONNECT_INFO_STREAM_KEY) : nullptr;
	PluginSettings s = settings();
	std::string url = server ? server : "";
	if (!url.empty() && key && *key) {
		if (url.back() != '/')
			url += '/';
		url += key;
	}
	if (url.empty() && s.extraDestinations.empty()) {
		error = obs_module_text("StreamGuard.Error.NoService");
		return false;
	}

	releaseOutput();
	s.delaySeconds = std::clamp(s.delaySeconds, 5, 120);

	obs_data_t *vs = obs_data_create();
	obs_data_set_string(vs, "rate_control", "CBR");
	obs_data_set_int(vs, "bitrate", s.videoBitrateKbps);
	obs_data_set_int(vs, "keyint_sec", s.keyframeIntervalSec);
	videoEncoder_ = obs_video_encoder_create(s.videoEncoderId.c_str(), "StreamGuard video", vs, nullptr);
	obs_data_release(vs);

	obs_data_t *as = obs_data_create();
	obs_data_set_int(as, "bitrate", s.audioBitrateKbps);
	audioEncoder_ = obs_audio_encoder_create("ffmpeg_aac", "StreamGuard audio", as, 0, nullptr);
	obs_data_release(as);

	if (!videoEncoder_ || !audioEncoder_) {
		error = obs_module_text("StreamGuard.Error.Encoder");
		releaseOutput();
		return false;
	}
	obs_encoder_set_video(videoEncoder_, obs_get_video());
	obs_encoder_set_audio(audioEncoder_, obs_get_audio());

	obs_data_t *os = obs_data_create();
	obs_data_set_string(os, "url", url.c_str());
	obs_data_array_t *extra = obs_data_array_create();
	for (const std::string &u : s.extraDestinations) {
		obs_data_t *item = obs_data_create();
		obs_data_set_string(item, "url", u.c_str());
		obs_data_array_push_back(extra, item);
		obs_data_release(item);
	}
	obs_data_set_array(os, "extra", extra);
	obs_data_array_release(extra);
	output_ = obs_output_create("streamguard_output", "StreamGuard", os, nullptr);
	obs_data_release(os);
	if (!output_) {
		error = "Could not create the StreamGuard output";
		releaseOutput();
		return false;
	}
	signal_handler_connect(obs_output_get_signal_handler(output_), "stop", &Controller::onOutputStop, this);
	{
		std::lock_guard lk(statusMu_);
		stopReason_.clear();
	}
	obs_output_set_video_encoder(output_, videoEncoder_);
	obs_output_set_audio_encoder(output_, audioEncoder_, 0);

	if (!obs_output_start(output_)) {
		const char *e = obs_output_get_last_error(output_);
		error = e && *e ? e : obs_module_text("StreamGuard.Error.Start");
		return false;
	}
	{
		std::lock_guard lk(settingsMu_);
		settings_.delaySeconds = s.delaySeconds;
	}
	saveSettings();
	return true;
}

void Controller::stop()
{
	if (output_ && obs_output_active(output_))
		obs_output_stop(output_);
}

// --- Actions (any thread) ---------------------------------------------------------------

EditResult Controller::panicCut()
{
	return engine_.cutLast(static_cast<Micros>(std::max(1, settings().panicSeconds)) * kSecond);
}

EditResult Controller::undo()
{
	return engine_.undo();
}

EditResult Controller::redo()
{
	return engine_.redo();
}

EditResult Controller::refill()
{
	return engine_.refill();
}

void Controller::resolveAllFlags(FlagDecision d)
{
	for (const FlagView &f : engine_.snapshot().flags)
		engine_.resolveFlag(f.id, d);
}

// --- Stream side (sender / encoder threads) ------------------------------------------------

EngineConfig Controller::engineConfig(const StreamMedia &m) const
{
	const PluginSettings s = settings();
	EngineConfig c;
	c.delay = static_cast<Micros>(std::clamp(s.delaySeconds, 5, 120)) * kSecond;
	c.defaultGatePolicy = static_cast<GatePolicy>(std::clamp(s.gatePolicy, 0, 3));
	c.processingFailSafe = static_cast<FailSafe>(std::clamp(s.failSafe, 0, 2));
	c.maxHold = static_cast<Micros>(std::max(0, s.maxHoldSeconds)) * kSecond;
	if (silentFrame_)
		c.silentAudioFrame = *silentFrame_;
	if (m.audio.sampleRate > 0)
		c.audioFrameDuration = static_cast<Micros>(1024) * kSecond / m.audio.sampleRate;
	if (s.ramLimitMB > 0) {
		c.ramLimitBytes = static_cast<std::size_t>(s.ramLimitMB) << 20;
		c.spillDir = s.spillDir.empty() ? defaultSpillDir() : s.spillDir;
	}
	c.maxBufferBytes = static_cast<std::size_t>(std::max(0, s.maxBufferMB)) << 20;
	c.overflow = static_cast<OverflowPolicy>(std::clamp(s.overflowPolicy, 0, 1));
	c.refillMode = static_cast<RefillMode>(std::clamp(s.refillMode, 0, 2));
	c.refillChunk = static_cast<Micros>(std::clamp(s.refillChunkMs, 100, 5000)) * kMillisecond;
	c.refillInterval = static_cast<Micros>(std::clamp(s.refillIntervalSec, 1, 120)) * kSecond;
	return c;
}

void Controller::streamStarting(const StreamMedia &m)
{
	streamStopped();
	{
		std::lock_guard lk(statusMu_);
		media_ = m;
	}
	std::string err;
	auto silent = av::encodeAacFrame(m.audio.sampleRate, m.audio.channels, 0.0, 0.0, err);
	silentFrame_ = silent.empty() ? nullptr : std::make_shared<const std::vector<std::uint8_t>>(std::move(silent));
	if (!silentFrame_)
		blog(LOG_WARNING, "[StreamGuard] no silent AAC frame (%s): mutes will drop audio instead", err.c_str());
	auto tone = av::encodeAacFrame(m.audio.sampleRate, m.audio.channels, av::bleepFrequency(m.audio.sampleRate),
				       0.35, err);
	bleepFrame_ = tone.empty() ? silentFrame_ : std::make_shared<const std::vector<std::uint8_t>>(std::move(tone));

	engine_.reset(engineConfig(m));

	workerRunning_ = true;
	worker_ = std::thread(&Controller::workerLoop, this);

	const PluginSettings s = settings();
	if (s.asrEnabled) {
		TranscriberConfig tc;
		tc.modelPath = s.asrModelPath;
		tc.language = s.asrLanguage;
		tc.threads = s.asrThreads;
		{
			std::lock_guard lk(statusMu_);
			heard_.clear();
		}
		matcher_.clear();
		auto onWords = [this](std::vector<Word> words) {
			{
				std::lock_guard lk(statusMu_);
				for (const Word &w : words) {
					heard_.push_back(w.text);
					if (heard_.size() > 16)
						heard_.pop_front();
				}
			}
			for (const Flag &f : matcher_.push(rules(), words)) {
				const EditResult r = engine_.raiseFlag(f);
				blog(LOG_INFO, "[StreamGuard] %s flagged '%s': %s", f.source.c_str(), f.label.c_str(),
				     toString(r.status));
			}
		};
		Transcriber::setLogger([](const char *text) { blog(LOG_WARNING, "[StreamGuard] whisper: %s", text); });
		if (!transcriber_.start(tc, m.audio.sampleRate, m.audio.channels, m.audio.extradata, onWords, err))
			blog(LOG_WARNING, "[StreamGuard] speech recognition off: %s", err.c_str());
		else
			blog(LOG_INFO, "[StreamGuard] speech recognition on: %s, %zu keyword rule section(s)",
			     transcriber_.status().c_str(), rules().rules().size());
	}
}

void Controller::streamStopped()
{
	transcriber_.stop();
	workerRunning_ = false;
	if (worker_.joinable())
		worker_.join();
}

void Controller::onAudioPacket(const Packet &p)
{
	transcriber_.push(p);
}

void Controller::workerLoop()
{
	using namespace std::chrono;
	while (workerRunning_) {
		for (ProcessingJob &job : engine_.takeJobs()) {
			std::vector<Packet> out;
			if (job.effect == "freeze")
				out = processFreeze(job);
			else if (job.effect == "silence" || job.effect == "mute")
				out = processSilence(job, silentFrame_);
			else if (job.effect == "bleep")
				out = av::processBleep(job, bleepFrame_);
			else {
				blog(LOG_WARNING, "[StreamGuard] unknown effect '%s'", job.effect.c_str());
				engine_.failJob(job.id);
				continue;
			}
			const EditResult r = engine_.completeJob(job.id, std::move(out));
			if (!r.ok())
				blog(LOG_WARNING, "[StreamGuard] %s: %s %s", job.effect.c_str(), toString(r.status),
				     r.detail.c_str());
		}
		std::this_thread::sleep_for(milliseconds(20));
	}
}

void Controller::setPump(OutputPump *pump)
{
	std::lock_guard lk(statusMu_);
	pump_ = pump;
}

std::vector<SinkStatus> Controller::destinations() const
{
	std::lock_guard lk(statusMu_);
	return pump_ ? pump_->status() : std::vector<SinkStatus>{};
}

std::string Controller::asrStatus() const
{
	if (!settings().asrEnabled)
		return {};
	if (!Transcriber::available())
		return obs_module_text("StreamGuard.Asr.Unavailable");
	return transcriber_.running() ? transcriber_.status() : obs_module_text("StreamGuard.Asr.Off");
}

std::string Controller::lastHeard() const
{
	std::lock_guard lk(statusMu_);
	std::string s;
	for (const std::string &w : heard_)
		s += (s.empty() ? "" : " ") + w;
	return s;
}

StreamMedia Controller::media() const
{
	std::lock_guard lk(statusMu_);
	return media_;
}

} // namespace sg
