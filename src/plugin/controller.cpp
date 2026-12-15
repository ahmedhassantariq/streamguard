#include "controller.hpp"

#include <obs-frontend-api.h>
#include <obs-module.h>
#include <util/platform.h>

#include <algorithm>

namespace sg {

namespace {

constexpr const char *kSettingsFile = "settings.json";

void hotkeyPanic(void *, obs_hotkey_id, obs_hotkey_t *, bool pressed)
{
	if (!pressed)
		return;
	const EditResult r = Controller::instance().panicCut();
	blog(r.ok() ? LOG_INFO : LOG_WARNING, "[StreamGuard] emergency cut: %s", toString(r.status));
}

void hotkeyUndo(void *, obs_hotkey_id, obs_hotkey_t *, bool pressed)
{
	if (pressed)
		Controller::instance().undo();
}

void hotkeyRedo(void *, obs_hotkey_id, obs_hotkey_t *, bool pressed)
{
	if (pressed)
		Controller::instance().redo();
}

void saveHotkey(obs_data_t *data, const char *name, obs_hotkey_id id)
{
	obs_data_array_t *a = obs_hotkey_save(id);
	obs_data_set_array(data, name, a);
	obs_data_array_release(a);
}

void loadHotkey(obs_data_t *data, const char *name, obs_hotkey_id id)
{
	obs_data_array_t *a = obs_data_get_array(data, name);
	obs_hotkey_load(id, a);
	obs_data_array_release(a);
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

	hkPanic_ = obs_hotkey_register_frontend("streamguard.panic", obs_module_text("StreamGuard.Hotkey.Panic"),
						hotkeyPanic, this);
	hkUndo_ = obs_hotkey_register_frontend("streamguard.undo", obs_module_text("StreamGuard.Hotkey.Undo"),
					       hotkeyUndo, this);
	hkRedo_ = obs_hotkey_register_frontend("streamguard.redo", obs_module_text("StreamGuard.Hotkey.Redo"),
					       hotkeyRedo, this);
	obs_frontend_add_save_callback(&Controller::onSave, this);
}

void Controller::unload()
{
	obs_frontend_remove_save_callback(&Controller::onSave, this);
	stop();
	releaseOutput();
	for (obs_hotkey_id id : {hkPanic_, hkUndo_, hkRedo_})
		if (id != OBS_INVALID_HOTKEY_ID)
			obs_hotkey_unregister(id);
	saveSettings();
}

void Controller::onSave(obs_data_t *data, bool saving, void *param)
{
	auto *self = static_cast<Controller *>(param);
	if (saving) {
		saveHotkey(data, "streamguard_hotkey_panic", self->hkPanic_);
		saveHotkey(data, "streamguard_hotkey_undo", self->hkUndo_);
		saveHotkey(data, "streamguard_hotkey_redo", self->hkRedo_);
	} else {
		loadHotkey(data, "streamguard_hotkey_panic", self->hkPanic_);
		loadHotkey(data, "streamguard_hotkey_undo", self->hkUndo_);
		loadHotkey(data, "streamguard_hotkey_redo", self->hkRedo_);
	}
}

void Controller::loadSettings()
{
	char *path = obs_module_config_path(kSettingsFile);
	obs_data_t *d = path ? obs_data_create_from_json_file_safe(path, "bak") : nullptr;
	bfree(path);
	if (!d)
		return;
	obs_data_set_default_int(d, "delay_seconds", settings_.delaySeconds);
	obs_data_set_default_string(d, "video_encoder", settings_.videoEncoderId.c_str());
	obs_data_set_default_int(d, "video_bitrate", settings_.videoBitrateKbps);
	obs_data_set_default_int(d, "audio_bitrate", settings_.audioBitrateKbps);
	obs_data_set_default_int(d, "keyint_sec", settings_.keyframeIntervalSec);
	obs_data_set_default_int(d, "panic_seconds", settings_.panicSeconds);
	settings_.delaySeconds = static_cast<int>(obs_data_get_int(d, "delay_seconds"));
	settings_.videoEncoderId = obs_data_get_string(d, "video_encoder");
	settings_.videoBitrateKbps = static_cast<int>(obs_data_get_int(d, "video_bitrate"));
	settings_.audioBitrateKbps = static_cast<int>(obs_data_get_int(d, "audio_bitrate"));
	settings_.keyframeIntervalSec = static_cast<int>(obs_data_get_int(d, "keyint_sec"));
	settings_.panicSeconds = static_cast<int>(obs_data_get_int(d, "panic_seconds"));
	obs_data_release(d);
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
	obs_data_t *d = obs_data_create();
	obs_data_set_int(d, "delay_seconds", settings_.delaySeconds);
	obs_data_set_string(d, "video_encoder", settings_.videoEncoderId.c_str());
	obs_data_set_int(d, "video_bitrate", settings_.videoBitrateKbps);
	obs_data_set_int(d, "audio_bitrate", settings_.audioBitrateKbps);
	obs_data_set_int(d, "keyint_sec", settings_.keyframeIntervalSec);
	obs_data_set_int(d, "panic_seconds", settings_.panicSeconds);
	obs_data_save_json_safe(d, path, "tmp", "bak");
	obs_data_release(d);
	bfree(path);
}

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

void Controller::releaseOutput()
{
	if (output_) {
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
	if (!server || !*server) {
		error = obs_module_text("StreamGuard.Error.NoService");
		return false;
	}
	std::string url = server;
	if (key && *key) {
		if (url.back() != '/')
			url += '/';
		url += key;
	}

	releaseOutput();
	settings_.delaySeconds = std::clamp(settings_.delaySeconds, 5, 120);

	obs_data_t *vs = obs_data_create();
	obs_data_set_string(vs, "rate_control", "CBR");
	obs_data_set_int(vs, "bitrate", settings_.videoBitrateKbps);
	obs_data_set_int(vs, "keyint_sec", settings_.keyframeIntervalSec);
	videoEncoder_ = obs_video_encoder_create(settings_.videoEncoderId.c_str(), "StreamGuard video", vs, nullptr);
	obs_data_release(vs);

	obs_data_t *as = obs_data_create();
	obs_data_set_int(as, "bitrate", settings_.audioBitrateKbps);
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
	output_ = obs_output_create("streamguard_output", "StreamGuard", os, nullptr);
	obs_data_release(os);
	if (!output_) {
		error = "Could not create the StreamGuard output";
		releaseOutput();
		return false;
	}
	obs_output_set_video_encoder(output_, videoEncoder_);
	obs_output_set_audio_encoder(output_, audioEncoder_, 0);

	EngineConfig cfg;
	cfg.delay = static_cast<Micros>(settings_.delaySeconds) * kSecond;
	engine_.reset(cfg);

	if (!obs_output_start(output_)) {
		const char *e = obs_output_get_last_error(output_);
		error = e && *e ? e : obs_module_text("StreamGuard.Error.Start");
		return false;
	}
	saveSettings();
	return true;
}

void Controller::stop()
{
	if (output_ && obs_output_active(output_))
		obs_output_stop(output_);
}

EditResult Controller::panicCut()
{
	return engine_.cutLast(static_cast<Micros>(std::max(1, settings_.panicSeconds)) * kSecond);
}

EditResult Controller::undo()
{
	return engine_.undo();
}

EditResult Controller::redo()
{
	return engine_.redo();
}

} // namespace sg
