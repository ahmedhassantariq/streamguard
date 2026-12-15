#pragma once

#include "core/clock.hpp"
#include "core/delay_engine.hpp"
#include "core/output_pump.hpp"
#include "core/rules.hpp"
#include "ffmpeg-sink.hpp"
#include "transcriber.hpp"

#include <obs.h>

#include <atomic>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace sg {

struct PluginSettings {
	int delaySeconds = 30;
	std::string videoEncoderId = "obs_x264";
	int videoBitrateKbps = 6000;
	int audioBitrateKbps = 160;
	int keyframeIntervalSec = 1; // cut granularity: smaller = more precise cuts
	int panicSeconds = 10;

	// Moderation policies.
	int gatePolicy = static_cast<int>(GatePolicy::Cut);   // unanswered flags
	int failSafe = static_cast<int>(FailSafe::Drop);      // late processing
	int maxHoldSeconds = 10;
	// Winning back the delay cuts use up (see RefillMode).
	int refillMode = static_cast<int>(RefillMode::Gradual);
	int refillChunkMs = 500;     // Gradual: length of each hold
	int refillIntervalSec = 5;   // Gradual: time between holds

	// Memory.
	int ramLimitMB = 0;      // 0: RAM only
	std::string spillDir;    // default: <module config>/spill
	int maxBufferMB = 0;     // 0: unlimited
	int overflowPolicy = static_cast<int>(OverflowPolicy::StopOutput);

	// Extra RTMP(S) destinations, one URL (including key) each.
	std::vector<std::string> extraDestinations;

	// Keyword moderation.
	std::string rulesText;
	bool asrEnabled = false;
	std::string asrModelPath;
	std::string asrLanguage = "en";
	int asrThreads = 4;
};

// What the output learned from the live encoders when it started.
struct StreamMedia {
	VideoParams video;
	AudioParams audio;
};

// Process-wide owner of the delay engine, the StreamGuard output and its
// encoders, settings, hotkeys and the moderation workers (processing,
// speech recognition). Lives on the OBS UI thread except where noted.
class Controller {
public:
	static Controller &instance();

	void load();   // obs_module_load
	void unload(); // obs_module_unload

	bool start(std::string &error);
	void stop();
	bool isActive() const;
	std::string lastError() const;

	DelayEngine &engine() { return engine_; }
	PluginSettings settings() const;
	void setSettings(const PluginSettings &s); // saves, reloads rules
	void saveSettings();

	// Rules currently in force (copy; thread-safe).
	RuleSet rules() const;
	std::string rulesError() const;

	// Hotkey/dock actions (any thread).
	EditResult panicCut();
	EditResult undo();
	EditResult redo();
	EditResult refill();
	void resolveAllFlags(FlagDecision d);

	// Called by the output (sender side) - any thread.
	EngineConfig engineConfig(const StreamMedia &m) const;
	void streamStarting(const StreamMedia &m); // resets engine, starts workers
	void streamStopped();
	void onAudioPacket(const Packet &p);       // encoder thread
	void setPump(OutputPump *pump);            // for status; null when stopped
	std::vector<SinkStatus> destinations() const;
	std::string asrStatus() const;
	std::string lastHeard() const; // the recogniser's latest words
	StreamMedia media() const;
	// Why the last stream stopped, if it stopped on its own ("" otherwise).
	std::string stopReason() const;

private:
	Controller();
	void loadSettings();
	void releaseOutput();
	void workerLoop();
	static void onSave(obs_data_t *data, bool saving, void *param);
	static void onOutputStop(void *param, calldata_t *cd);

	SteadyClock clock_;
	DelayEngine engine_;
	mutable std::mutex settingsMu_;
	PluginSettings settings_;
	RuleSet rules_;
	std::string rulesError_;

	obs_output_t *output_ = nullptr;
	obs_encoder_t *videoEncoder_ = nullptr;
	obs_encoder_t *audioEncoder_ = nullptr;

	// Moderation workers (while a stream runs).
	std::thread worker_;
	std::atomic<bool> workerRunning_{false};
	std::shared_ptr<const std::vector<std::uint8_t>> silentFrame_;
	std::shared_ptr<const std::vector<std::uint8_t>> bleepFrame_;
	Transcriber transcriber_;
	mutable std::mutex statusMu_;
	OutputPump *pump_ = nullptr;
	StreamMedia media_;
	std::string stopReason_;
	std::deque<std::string> heard_;
	LiveMatcher matcher_; // used from the recogniser's thread only

	std::vector<obs_hotkey_id> hotkeys_;
};

// Registers the "streamguard_output" output type (streamguard-output.cpp).
void registerStreamGuardOutput();

} // namespace sg
