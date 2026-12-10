// OBS module entry points.
#include <cstring>
#include <string>

#include <obs-frontend-api.h>
#include <obs-module.h>
#include <util/platform.h>

#include "config.h"
#include "encoder_policy.h"
#include "platform.h"
#include "recorder.h"
#include "settings_ui.h"
#include "version.h"

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("gamecap", "en-US")

#define LOG(level, fmt, ...) blog(level, "[gamecap] " fmt, ##__VA_ARGS__)

namespace {

void menu_open_data(void *)
{
	const gamecap::Config cfg = gamecap::load_config();
	os_mkdirs(cfg.sessions_dir().c_str());
	gamecap::platform::open_folder(cfg.sessions_dir());
}

void menu_open_settings(void *)
{
	gamecap::settings_ui_open();
}

void on_frontend_event(enum obs_frontend_event event, void *)
{
	switch (event) {
	case OBS_FRONTEND_EVENT_FINISHED_LOADING:
		gamecap::platform::launch_uploader(gamecap::load_config());
		gamecap::apply_resolution_policy(gamecap::load_config());
		break;
	case OBS_FRONTEND_EVENT_PROFILE_CHANGED:
		// Each profile has its own canvas and output resolution.
		gamecap::apply_resolution_policy(gamecap::load_config());
		break;
	case OBS_FRONTEND_EVENT_RECORDING_STARTING:
		gamecap::recorder_on_recording_starting();
		break;
	case OBS_FRONTEND_EVENT_EXIT:
		gamecap::recorder_shutdown();
		break;
	default:
		break;
	}
}

} // namespace

MODULE_EXPORT const char *obs_module_description(void)
{
	return "Records keyboard and mouse input aligned to the recorded video frames";
}

MODULE_EXPORT const char *obs_module_name(void)
{
	return "Gamecap";
}

bool obs_module_load(void)
{
	gamecap::recorder_init();
	obs_frontend_add_event_callback(on_frontend_event, nullptr);
	gamecap::settings_ui_register();
	obs_frontend_add_tools_menu_item(obs_module_text("Gamecap.OpenSettings"), menu_open_settings, nullptr);
	obs_frontend_add_tools_menu_item(obs_module_text("Gamecap.OpenData"), menu_open_data, nullptr);
	LOG(LOG_INFO, "version %s loaded", GAMECAP_VERSION);
	return true;
}

// Runs after every module is loaded (so the available encoders are known)
// and before OBS builds its recording encoder from the profile.
void obs_module_post_load(void)
{
	gamecap::apply_codec_policy(gamecap::load_config());
}

void obs_module_unload(void)
{
	obs_frontend_remove_event_callback(on_frontend_event, nullptr);
	gamecap::recorder_shutdown();
}

// Entry point for the headless integration test, which has no frontend to
// announce that a recording is about to start.
MODULE_EXPORT bool gamecap_test_arm(obs_output_t *output, const char *data_dir, int segment_seconds)
{
	gamecap::Config cfg;
	cfg.data_dir = data_dir ? data_dir : "";
	cfg.segment_seconds = segment_seconds;
	cfg.client_id = "test";
	return gamecap::recorder_arm(output, cfg);
}

// Copies the armed session's directory into `buf`; returns its length.
MODULE_EXPORT size_t gamecap_test_session_dir(char *buf, size_t size)
{
	const std::string dir = gamecap::recorder_session_dir();
	if (buf && size) {
		strncpy(buf, dir.c_str(), size - 1);
		buf[size - 1] = 0;
	}
	return dir.size();
}
