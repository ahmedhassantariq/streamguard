#pragma once

#include "core/clock.hpp"
#include "core/delay_engine.hpp"

#include <obs.h>

#include <string>

namespace sg {

struct PluginSettings {
	int delaySeconds = 30;
	std::string videoEncoderId = "obs_x264";
	int videoBitrateKbps = 6000;
	int audioBitrateKbps = 160;
	int keyframeIntervalSec = 1; // cut granularity: smaller = more precise cuts
	int panicSeconds = 10;
};

// Process-wide owner of the delay engine, the StreamGuard output and its
// encoders, settings and hotkeys. Lives on the OBS UI thread except for the
// engine, which is thread-safe.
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
	PluginSettings &settings() { return settings_; }
	void saveSettings();

	// Hotkey/dock actions (any thread).
	EditResult panicCut();
	EditResult undo();
	EditResult redo();

private:
	Controller();
	void loadSettings();
	void releaseOutput();
	static void onSave(obs_data_t *data, bool saving, void *param);

	SteadyClock clock_;
	DelayEngine engine_;
	PluginSettings settings_;

	obs_output_t *output_ = nullptr;
	obs_encoder_t *videoEncoder_ = nullptr;
	obs_encoder_t *audioEncoder_ = nullptr;

	obs_hotkey_id hkPanic_ = OBS_INVALID_HOTKEY_ID;
	obs_hotkey_id hkUndo_ = OBS_INVALID_HOTKEY_ID;
	obs_hotkey_id hkRedo_ = OBS_INVALID_HOTKEY_ID;
};

// Registers the "streamguard_output" output type (streamguard-output.cpp).
void registerStreamGuardOutput();

} // namespace sg
