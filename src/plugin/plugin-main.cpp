#include "controller.hpp"
#include "moderation-dock.hpp"

#include <obs-frontend-api.h>
#include <obs-module.h>

#include <QMainWindow>

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("streamguard", "en-US")

MODULE_EXPORT const char *obs_module_description(void)
{
	return "StreamGuard: delayed-stream moderation (cut content before it reaches viewers).";
}

bool obs_module_load(void)
{
	sg::Controller::instance().load();

	auto *main = static_cast<QMainWindow *>(obs_frontend_get_main_window());
	auto *dock = new sg::ModerationDock(main);
	if (!obs_frontend_add_dock_by_id("streamguard_moderation", obs_module_text("StreamGuard.DockTitle"), dock)) {
		delete dock;
		blog(LOG_WARNING, "[StreamGuard] could not add the moderation dock");
	}

	blog(LOG_INFO, "[StreamGuard] loaded (version %s)", STREAMGUARD_VERSION);
	return true;
}

void obs_module_unload(void)
{
	sg::Controller::instance().unload();
	blog(LOG_INFO, "[StreamGuard] unloaded");
}
