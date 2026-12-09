#include "settings_ui.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <dwmapi.h>
#include <shellapi.h>

#include <cstring>
#include <string>
#include <vector>

#include <obs-frontend-api.h>
#include <obs-module.h>
#include <util/platform.h>

#include "../win/input_capture.h"
#include "config.h"
#include "encoder_policy.h"

namespace gamecap {

namespace {

const char *kSourceId = "gamecap_settings";

#define T(key) obs_module_text("Gamecap.Settings." key)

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
	obs_data_set_string(settings, "data_dir", cfg.data_dir.c_str());
	obs_data_set_string(settings, "target_exes", join_exes(cfg).c_str());
	obs_data_set_int(settings, "disk_quota_gb", cfg.disk_quota_gb);
	obs_data_set_bool(settings, "game_audio_only", cfg.game_audio_only);
	obs_data_set_string(settings, "video_codec", cfg.video_codec.c_str());
}

struct WindowItem {
	std::string exe;
	std::string title;
	std::string cls;
};

std::string to_utf8(const wchar_t *w)
{
	const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
	if (n <= 1)
		return {};
	std::string out((size_t)n - 1, '\0');
	WideCharToMultiByte(CP_UTF8, 0, w, -1, &out[0], n, nullptr, nullptr);
	return out;
}

// Top-level application windows, the same kind a user would see on the
// taskbar; one entry per program.
BOOL CALLBACK enum_window(HWND hwnd, LPARAM param)
{
	auto *items = reinterpret_cast<std::vector<WindowItem> *>(param);
	if (!IsWindowVisible(hwnd) || GetWindow(hwnd, GW_OWNER))
		return TRUE;
	if (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOOLWINDOW)
		return TRUE;
	BOOL cloaked = FALSE; // hidden store apps and windows on other virtual desktops
	if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked)
		return TRUE;
	wchar_t title[256];
	if (GetWindowTextW(hwnd, title, 256) <= 0)
		return TRUE;

	DWORD pid = 0;
	const std::string exe = window_exe_name(hwnd, &pid);
	if (exe.empty() || pid == GetCurrentProcessId())
		return TRUE;
	for (const WindowItem &item : *items)
		if (item.exe == exe)
			return TRUE;
	wchar_t cls[256] = {0};
	GetClassNameW(hwnd, cls, 256);
	items->push_back(WindowItem{exe, to_utf8(title), to_utf8(cls)});
	return TRUE;
}

// OBS stores a capture target as "title:class:exe" with these escapes.
std::string encode_window_part(const std::string &in)
{
	std::string out;
	for (char c : in) {
		if (c == '#')
			out += "#22";
		else if (c == ':')
			out += "#3A";
		else
			out += c;
	}
	return out;
}

struct FindSource {
	const char *id;
	obs_source_t *found;
};

bool find_source_by_id(obs_scene_t *, obs_sceneitem_t *item, void *param)
{
	FindSource *find = static_cast<FindSource *>(param);
	obs_source_t *source = obs_sceneitem_get_source(item);
	const char *id = obs_source_get_unversioned_id(source);
	if (id && strcmp(id, find->id) == 0) {
		find->found = source;
		return false; // first one wins
	}
	return true;
}

const char *kProcessAudioId = "wasapi_process_output_capture";

// Records only the chosen program's sound: an Application Audio Capture
// source follows it, and the global desktop / microphone devices are muted
// so the game is not recorded twice and nothing else leaks in. The mutes
// are ordinary mixer mutes the user can undo at any time.
void point_audio_at(obs_scene_t *scene, const std::string &window, const std::string &exe)
{
	if (!obs_source_get_display_name(kProcessAudioId)) {
		blog(LOG_WARNING, "[gamecap] Application Audio Capture is not available on this system; "
				  "audio settings were left unchanged");
		return;
	}

	obs_data_t *s = obs_data_create();
	obs_data_set_string(s, "window", window.c_str());
	obs_data_set_int(s, "priority", 2);

	FindSource find = {kProcessAudioId, nullptr};
	obs_scene_enum_items(scene, find_source_by_id, &find);
	if (find.found) {
		obs_source_update(find.found, s);
		obs_source_set_muted(find.found, false);
	} else {
		obs_source_t *source = obs_source_create(kProcessAudioId, T("AudioSourceName"), s, nullptr);
		if (source) {
			obs_scene_add(scene, source);
			obs_source_release(source);
		}
	}
	obs_data_release(s);

	// Channels 1-2 are the global desktop audio devices, 3-6 the mic/aux ones.
	for (uint32_t channel = 1; channel <= 6; channel++) {
		obs_source_t *global = obs_get_output_source(channel);
		if (global && !obs_source_muted(global)) {
			obs_source_set_muted(global, true);
			blog(LOG_INFO, "[gamecap] muted '%s'", obs_source_get_name(global));
		}
		obs_source_release(global);
	}
	blog(LOG_INFO, "[gamecap] audio is captured from %s only", exe.c_str());
}

// Makes the picture follow the chosen program: the Game Capture source of
// the current scene is pointed at it, or one is created if the scene has
// none. This is what picking the window in that source's own properties
// would do.
void point_capture_at(const std::string &exe, bool game_audio_only)
{
	std::vector<WindowItem> items;
	EnumWindows(enum_window, reinterpret_cast<LPARAM>(&items));
	const WindowItem *target = nullptr;
	for (const WindowItem &item : items)
		if (item.exe == exe)
			target = &item;
	if (!target) {
		blog(LOG_INFO, "[gamecap] '%s' is not running; the capture source was left unchanged", exe.c_str());
		return;
	}

	obs_source_t *scene_source = obs_frontend_get_current_scene();
	obs_scene_t *scene = scene_source ? obs_scene_from_source(scene_source) : nullptr;
	if (!scene) {
		obs_source_release(scene_source);
		return;
	}

	const std::string window = encode_window_part(target->title) + ":" + encode_window_part(target->cls) + ":" +
				   encode_window_part(target->exe);
	obs_data_t *s = obs_data_create();
	obs_data_set_string(s, "capture_mode", "window");
	obs_data_set_string(s, "window", window.c_str());
	obs_data_set_int(s, "priority", 2); // match by executable, so title changes do not matter

	FindSource find = {"game_capture", nullptr};
	obs_scene_enum_items(scene, find_source_by_id, &find);
	if (find.found) {
		obs_source_update(find.found, s);
		blog(LOG_INFO, "[gamecap] Game Capture source '%s' now captures %s", obs_source_get_name(find.found),
		     exe.c_str());
	} else {
		obs_data_set_bool(s, "capture_cursor", true);
		obs_source_t *source = obs_source_create("game_capture", T("CaptureSourceName"), s, nullptr);
		if (source) {
			obs_sceneitem_t *item = obs_scene_add(scene, source);
			struct obs_video_info ovi = {};
			if (item && obs_get_video_info(&ovi)) {
				// Fill the canvas whatever resolution the game runs at.
				struct vec2 bounds;
				vec2_set(&bounds, (float)ovi.base_width, (float)ovi.base_height);
				obs_sceneitem_set_bounds_type(item, OBS_BOUNDS_SCALE_INNER);
				obs_sceneitem_set_bounds(item, &bounds);
			}
			blog(LOG_INFO, "[gamecap] added a Game Capture source for %s to the current scene", exe.c_str());
			obs_source_release(source);
		}
	}
	obs_data_release(s);

	if (game_audio_only)
		point_audio_at(scene, window, exe);
	obs_source_release(scene_source);
}

void fill_window_list(obs_property_t *list, const std::string &current)
{
	std::vector<WindowItem> items;
	EnumWindows(enum_window, reinterpret_cast<LPARAM>(&items));

	obs_property_list_clear(list);
	obs_property_list_add_string(list, T("TargetAuto"), "");
	bool found = current.empty();
	for (const WindowItem &item : items) {
		const std::string label = item.title + "  [" + item.exe + "]";
		obs_property_list_add_string(list, label.c_str(), item.exe.c_str());
		found = found || item.exe == current;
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
	obs_data_set_default_string(settings, "data_dir", default_data_dir().c_str());
	obs_data_set_default_string(settings, "target_exes", "");
	obs_data_set_default_int(settings, "disk_quota_gb", def.disk_quota_gb);
	obs_data_set_default_bool(settings, "game_audio_only", def.game_audio_only);
	obs_data_set_default_string(settings, "video_codec", def.video_codec.c_str());
	obs_data_set_default_string(settings, "note", T("Note"));
}

// Called when the user confirms the dialog.
void settings_update(void *, obs_data_t *settings)
{
	Config cfg;
	cfg.enabled = obs_data_get_bool(settings, "enabled");
	cfg.segment_seconds = (int)obs_data_get_int(settings, "segment_seconds");
	cfg.retention_minutes = (int)obs_data_get_int(settings, "retention_minutes");
	cfg.server_url = obs_data_get_string(settings, "server_url");
	cfg.data_dir = obs_data_get_string(settings, "data_dir");
	cfg.disk_quota_gb = (int)obs_data_get_int(settings, "disk_quota_gb");
	cfg.game_audio_only = obs_data_get_bool(settings, "game_audio_only");
	cfg.video_codec = obs_data_get_string(settings, "video_codec");
	const std::string exes = obs_data_get_string(settings, "target_exes");
	if (!exes.empty())
		cfg.target_exes.push_back(exes); // already ";"-separated

	save_config(cfg);
	blog(LOG_INFO, "[gamecap] settings saved");
	if (apply_codec_policy(cfg))
		blog(LOG_INFO, "[gamecap] the new recording encoder is used after OBS is restarted");

	// Confirming the dialog with a program selected makes that program what
	// is recorded, picture and (optionally) sound. Applied every time, so
	// the scene can always be brought back in line by pressing OK.
	if (exes.empty() || exes.find(';') != std::string::npos)
		return;
	if (obs_frontend_recording_active()) {
		blog(LOG_INFO, "[gamecap] recording in progress; capture sources were left unchanged");
		return;
	}
	point_capture_at(exes, cfg.game_audio_only);
}

bool open_sessions_clicked(obs_properties_t *, obs_property_t *, void *)
{
	const std::string dir = load_config().sessions_dir();
	os_mkdirs(dir.c_str());
	std::wstring wide;
	const int n = MultiByteToWideChar(CP_UTF8, 0, dir.c_str(), -1, nullptr, 0);
	if (n > 0) {
		wide.resize((size_t)n - 1);
		MultiByteToWideChar(CP_UTF8, 0, dir.c_str(), -1, &wide[0], n);
	}
	for (wchar_t &c : wide)
		if (c == L'/')
			c = L'\\';
	ShellExecuteW(nullptr, L"open", wide.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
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

	p = obs_properties_add_int(props, "retention_minutes", T("RetentionMinutes"), 0, 100000, 1);
	obs_property_int_set_suffix(p, " min");
	obs_property_set_long_description(p, T("RetentionMinutes.Tip"));

	p = obs_properties_add_path(props, "data_dir", T("DataDir"), OBS_PATH_DIRECTORY, nullptr,
				    default_data_dir().c_str());
	obs_property_set_long_description(p, T("DataDir.Tip"));
	obs_properties_add_button2(props, "open_sessions", T("OpenSessions"), open_sessions_clicked, nullptr);

	p = obs_properties_add_list(props, "target_exes", T("TargetExes"), OBS_COMBO_TYPE_LIST,
				    OBS_COMBO_FORMAT_STRING);
	obs_property_set_long_description(p, T("TargetExes.Tip"));
	fill_window_list(p, data ? current_target(data) : std::string());
	obs_properties_add_button2(props, "refresh_windows", T("RefreshWindows"), refresh_windows_clicked, data);
	p = obs_properties_add_bool(props, "game_audio_only", T("GameAudioOnly"));
	obs_property_set_long_description(p, T("GameAudioOnly.Tip"));

	p = obs_properties_add_list(props, "video_codec", T("VideoCodec"), OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(p, T("VideoCodec.Hevc"), "hevc");
	obs_property_list_add_string(p, T("VideoCodec.Keep"), "keep");
	obs_property_set_long_description(p, T("VideoCodec.Tip"));

	p = obs_properties_add_int(props, "disk_quota_gb", T("DiskQuota"), 1, 100000, 1);
	obs_property_int_set_suffix(p, " GB");
	obs_property_set_long_description(p, T("DiskQuota.Tip"));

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
