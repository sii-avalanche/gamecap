#include "settings_ui.h"

#include <cstring>
#include <string>
#include <vector>

#include <obs-frontend-api.h>
#include <obs-module.h>
#include <util/platform.h>

#include "config.h"
#include "encoder_policy.h"
#include "platform.h"
#include "upload_status_file.h"

namespace gamecap {

namespace {

const char *kSourceId = "gamecap_settings";

#define T(key) obs_module_text("Gamecap.Settings." key)

// Text that differs per platform has a second entry ending in ".Mac".
#ifdef __APPLE__
const char *platform_text(const char *mac_key, const char *key)
{
	const char *out = nullptr;
	return obs_module_get_string(mac_key, &out) && out ? out : obs_module_text(key);
}
#define PT(key) platform_text("Gamecap.Settings." key ".Mac", "Gamecap.Settings." key)
#else
#define PT(key) T(key)
#endif

std::string join_exes(const Config &cfg)
{
	std::string out;
	for (const std::string &exe : cfg.target_exes) {
		if (!out.empty())
			out += ";";
		out += exe;
	}
	return out;
}

void config_to_settings(const Config &cfg, obs_data_t *settings)
{
	obs_data_set_bool(settings, "enabled", cfg.enabled);
	obs_data_set_int(settings, "segment_seconds", cfg.segment_seconds);
	obs_data_set_int(settings, "retention_minutes", cfg.retention_minutes);
	obs_data_set_string(settings, "server_url", cfg.server_url.c_str());
	obs_data_set_string(settings, "token", cfg.token.c_str());
	obs_data_set_string(settings, "nickname", cfg.nickname.c_str());
	const UploadStatus status = read_upload_status(cfg);
	obs_data_set_string(settings, "upload_status", status.text.c_str());
	obs_data_set_string(settings, "data_dir", cfg.data_dir.c_str());
	obs_data_set_string(settings, "target_exes", join_exes(cfg).c_str());
	obs_data_set_int(settings, "disk_quota_gb", cfg.disk_quota_gb);
	obs_data_set_bool(settings, "game_audio_only", cfg.game_audio_only);
	obs_data_set_string(settings, "video_codec", cfg.video_codec.c_str());
	obs_data_set_int(settings, "record_height", cfg.record_height);
	obs_data_set_bool(settings, "auto_update", cfg.auto_update);
	obs_data_set_string(settings, "plugin_version", status.update_text.c_str());
}

void fill_window_list(obs_property_t *list, const std::string &current)
{
	const std::vector<platform::App> items = platform::list_apps();

	obs_property_list_clear(list);
	obs_property_list_add_string(list, PT("TargetAuto"), "");
	bool found = current.empty();
	for (const platform::App &item : items) {
		const std::string label = item.title + "  [" + item.id + "]";
		obs_property_list_add_string(list, label.c_str(), item.id.c_str());
		found = found || item.id == current;
	}
	// Keep a saved choice selectable while that program is not running.
	if (!found) {
		const std::string label = current + T("TargetNotRunning");
		obs_property_list_add_string(list, label.c_str(), current.c_str());
	}
}

std::string current_target(void *data)
{
	obs_source_t *source = *static_cast<obs_source_t **>(data);
	obs_data_t *settings = obs_source_get_settings(source);
	std::string value = obs_data_get_string(settings, "target_exes");
	obs_data_release(settings);
	return value;
}

bool refresh_windows_clicked(obs_properties_t *props, obs_property_t *, void *data)
{
	fill_window_list(obs_properties_get(props, "target_exes"), current_target(data));
	return true; // rebuild the dialog
}

// Saves the three settings that decide where uploads go and as whom, and
// waits for the uploader to say how it fares with them. So a wrong token
// shows here, in the window it was typed into, and not only in a log file.
bool check_upload_clicked(obs_properties_t *props, obs_property_t *, void *data)
{
	obs_source_t *source = *static_cast<obs_source_t **>(data);
	obs_data_t *settings = obs_source_get_settings(source);

	Config cfg = load_config();
	cfg.server_url = obs_data_get_string(settings, "server_url");
	cfg.token = obs_data_get_string(settings, "token");
	cfg.nickname = obs_data_get_string(settings, "nickname");
	const long long stamp = save_config(cfg);

	// The uploader looks at the settings file every second and asks the
	// server at once. It cannot answer while it is sending a large file.
	UploadStatus status = read_upload_status(cfg, stamp);
	for (int waited_ms = 0; !status.current && waited_ms < 8000; waited_ms += 200) {
		os_sleep_ms(200);
		status = read_upload_status(cfg, stamp);
	}
	if (!status.current)
		status = UploadStatus{T("UploadStatus.Busy"), false, false};

	obs_data_set_string(settings, "upload_status", status.text.c_str());
	obs_property_text_set_info_type(obs_properties_get(props, "upload_status"),
					status.ok ? OBS_TEXT_INFO_NORMAL : OBS_TEXT_INFO_WARNING);
	obs_data_release(settings);
	return true; // rebuild the dialog
}

const char *settings_name(void *)
{
	return T("Title");
}

void *settings_create(obs_data_t *, obs_source_t *source)
{
	// The instance only remembers its source, to read the current settings.
	obs_source_t **data = static_cast<obs_source_t **>(bzalloc(sizeof(obs_source_t *)));
	*data = source;
	return data;
}

void settings_destroy(void *data)
{
	bfree(data);
}

void settings_defaults(obs_data_t *settings)
{
	const Config def;
	obs_data_set_default_bool(settings, "enabled", def.enabled);
	obs_data_set_default_int(settings, "segment_seconds", def.segment_seconds);
	obs_data_set_default_int(settings, "retention_minutes", def.retention_minutes);
	obs_data_set_default_string(settings, "server_url", "");
	obs_data_set_default_string(settings, "token", "");
	obs_data_set_default_string(settings, "nickname", "");
	obs_data_set_default_string(settings, "data_dir", default_data_dir().c_str());
	obs_data_set_default_string(settings, "target_exes", "");
	obs_data_set_default_int(settings, "disk_quota_gb", def.disk_quota_gb);
	obs_data_set_default_bool(settings, "game_audio_only", def.game_audio_only);
	obs_data_set_default_string(settings, "video_codec", def.video_codec.c_str());
	obs_data_set_default_int(settings, "record_height", def.record_height);
	obs_data_set_default_bool(settings, "auto_update", def.auto_update);
	obs_data_set_default_string(settings, "note", PT("Note"));
#ifdef __APPLE__
	obs_data_set_default_string(settings, "input_access",
				    platform::input_allowed() ? T("InputAccess.Allowed") : T("InputAccess.Denied"));
#endif
}

// Called when the user confirms the dialog.
void settings_update(void *, obs_data_t *settings)
{
	Config cfg;
	cfg.enabled = obs_data_get_bool(settings, "enabled");
	cfg.segment_seconds = (int)obs_data_get_int(settings, "segment_seconds");
	cfg.retention_minutes = (int)obs_data_get_int(settings, "retention_minutes");
	cfg.server_url = obs_data_get_string(settings, "server_url");
	cfg.token = obs_data_get_string(settings, "token");
	cfg.nickname = obs_data_get_string(settings, "nickname");
	cfg.data_dir = obs_data_get_string(settings, "data_dir");
	cfg.disk_quota_gb = (int)obs_data_get_int(settings, "disk_quota_gb");
	cfg.game_audio_only = obs_data_get_bool(settings, "game_audio_only");
	cfg.video_codec = obs_data_get_string(settings, "video_codec");
	cfg.record_height = (int)obs_data_get_int(settings, "record_height");
	cfg.auto_update = obs_data_get_bool(settings, "auto_update");
	const std::string exes = obs_data_get_string(settings, "target_exes");
	if (!exes.empty())
		cfg.target_exes.push_back(exes); // already ";"-separated

	save_config(cfg);
	blog(LOG_INFO, "[gamecap] settings saved");
	if (apply_codec_policy(cfg))
		blog(LOG_INFO, "[gamecap] the new recording encoder is used after OBS is restarted");
	apply_resolution_policy(cfg);

	// Confirming the dialog with a program selected makes that program what
	// is recorded, picture and (optionally) sound. Applied every time, so
	// the scene can always be brought back in line by pressing OK.
	if (exes.empty() || exes.find(';') != std::string::npos)
		return;
	if (obs_frontend_recording_active()) {
		blog(LOG_INFO, "[gamecap] recording in progress; capture sources were left unchanged");
		return;
	}
	platform::point_capture_at(exes, cfg.game_audio_only);
}

bool open_sessions_clicked(obs_properties_t *, obs_property_t *, void *)
{
	const std::string dir = load_config().sessions_dir();
	os_mkdirs(dir.c_str());
	platform::open_folder(dir);
	return false;
}

obs_properties_t *settings_properties(void *data)
{
	obs_properties_t *props = obs_properties_create();
	// Apply everything at once when the dialog is confirmed.
	obs_properties_set_flags(props, OBS_PROPERTIES_DEFER_UPDATE);

	obs_properties_add_bool(props, "enabled", T("Enabled"));

	obs_property_t *p = obs_properties_add_int(props, "segment_seconds", T("SegmentSeconds"), 5, 3600, 5);
	obs_property_int_set_suffix(p, " s");
	obs_property_set_long_description(p, T("SegmentSeconds.Tip"));

	p = obs_properties_add_text(props, "server_url", T("ServerUrl"), OBS_TEXT_DEFAULT);
	obs_property_set_long_description(p, T("ServerUrl.Tip"));
	p = obs_properties_add_text(props, "token", T("Token"), OBS_TEXT_PASSWORD);
	obs_property_set_long_description(p, T("Token.Tip"));
	p = obs_properties_add_text(props, "nickname", T("Nickname"), OBS_TEXT_DEFAULT);
	obs_property_set_long_description(p, T("Nickname.Tip"));
	p = obs_properties_add_button2(props, "check_upload", T("CheckUpload"), check_upload_clicked, data);
	obs_property_set_long_description(p, T("CheckUpload.Tip"));
	const UploadStatus status = read_upload_status(load_config());
	p = obs_properties_add_text(props, "upload_status", T("UploadStatus"), OBS_TEXT_INFO);
	if (!status.ok)
		obs_property_text_set_info_type(p, OBS_TEXT_INFO_WARNING);

	p = obs_properties_add_int(props, "retention_minutes", T("RetentionMinutes"), 0, 100000, 1);
	obs_property_int_set_suffix(p, " min");
	obs_property_set_long_description(p, T("RetentionMinutes.Tip"));

	p = obs_properties_add_path(props, "data_dir", T("DataDir"), OBS_PATH_DIRECTORY, nullptr,
				    default_data_dir().c_str());
	obs_property_set_long_description(p, T("DataDir.Tip"));
	obs_properties_add_button2(props, "open_sessions", T("OpenSessions"), open_sessions_clicked, nullptr);

	p = obs_properties_add_list(props, "target_exes", T("TargetExes"), OBS_COMBO_TYPE_LIST,
				    OBS_COMBO_FORMAT_STRING);
	obs_property_set_long_description(p, PT("TargetExes.Tip"));
	fill_window_list(p, data ? current_target(data) : std::string());
	obs_properties_add_button2(props, "refresh_windows", T("RefreshWindows"), refresh_windows_clicked, data);
	p = obs_properties_add_bool(props, "game_audio_only", T("GameAudioOnly"));
	obs_property_set_long_description(p, PT("GameAudioOnly.Tip"));

	p = obs_properties_add_list(props, "video_codec", T("VideoCodec"), OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(p, T("VideoCodec.Hevc"), "hevc");
	obs_property_list_add_string(p, T("VideoCodec.Keep"), "keep");
	obs_property_set_long_description(p, PT("VideoCodec.Tip"));

	p = obs_properties_add_list(props, "record_height", T("RecordHeight"), OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(p, T("RecordHeight.720"), 720);
	obs_property_list_add_int(p, T("RecordHeight.1080"), 1080);
	obs_property_list_add_int(p, T("RecordHeight.1440"), 1440);
	obs_property_list_add_int(p, T("RecordHeight.2160"), 2160);
	obs_property_list_add_int(p, T("RecordHeight.Keep"), 0);
	obs_property_set_long_description(p, T("RecordHeight.Tip"));

	p = obs_properties_add_int(props, "disk_quota_gb", T("DiskQuota"), 1, 100000, 1);
	obs_property_int_set_suffix(p, " GB");
	obs_property_set_long_description(p, T("DiskQuota.Tip"));

	p = obs_properties_add_bool(props, "auto_update", T("AutoUpdate"));
	obs_property_set_long_description(p, T("AutoUpdate.Tip"));
	p = obs_properties_add_text(props, "plugin_version", T("PluginVersion"), OBS_TEXT_INFO);
	if (!status.update_ok)
		obs_property_text_set_info_type(p, OBS_TEXT_INFO_WARNING);

#ifdef __APPLE__
	// Without this permission no keyboard input reaches the plugin, and
	// nothing else in OBS tells the user.
	p = obs_properties_add_text(props, "input_access", T("InputAccess"), OBS_TEXT_INFO);
	if (!platform::input_allowed())
		obs_property_text_set_info_type(p, OBS_TEXT_INFO_WARNING);
#endif

	// An info row shows the setting's value, so the text lives in "note".
	obs_properties_add_text(props, "note", T("NoteLabel"), OBS_TEXT_INFO);
	return props;
}

} // namespace

void settings_ui_register()
{
	struct obs_source_info info = {};
	info.id = kSourceId;
	info.type = OBS_SOURCE_TYPE_INPUT;
	// No video or audio, and hidden from the "add source" menu.
	info.output_flags = OBS_SOURCE_CAP_DISABLED;
	info.get_name = settings_name;
	info.create = settings_create;
	info.destroy = settings_destroy;
	info.get_defaults = settings_defaults;
	info.get_properties = settings_properties;
	info.update = settings_update;
	obs_register_source(&info);
}

void settings_ui_open()
{
	obs_data_t *settings = obs_data_create();
	config_to_settings(load_config(), settings);
	// A private source: it never shows up in scenes or gets saved. The
	// properties window keeps it alive until it is closed.
	obs_source_t *source = obs_source_create_private(kSourceId, T("Title"), settings);
	obs_data_release(settings);
	if (!source)
		return;
	obs_frontend_open_source_properties(source);
	obs_source_release(source);
}

} // namespace gamecap
