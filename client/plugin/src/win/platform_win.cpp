#include "../obs/platform.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <dwmapi.h>
#include <shellapi.h>

#include <cstring>

#include <obs-frontend-api.h>
#include <obs-module.h>

#include "../core/util.h"
#include "input_capture.h"

#define LOG(level, fmt, ...) blog(level, "[gamecap] " fmt, ##__VA_ARGS__)
#define T(key) obs_module_text("Gamecap.Settings." key)

namespace gamecap {
namespace platform {

namespace {

std::string to_lower(std::string s)
{
	for (char &c : s)
		if (c >= 'A' && c <= 'Z')
			c = (char)(c - 'A' + 'a');
	return s;
}

std::wstring widen(const std::string &s)
{
	const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
	std::wstring w((size_t)n, L'\0');
	if (n > 0)
		MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
	return w;
}

std::wstring to_backslashes(std::wstring s)
{
	for (wchar_t &c : s)
		if (c == L'/')
			c = L'\\';
	return s;
}

std::string to_utf8(const wchar_t *w)
{
	const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
	if (n <= 1)
		return {};
	std::string out((size_t)n - 1, '\0');
	WideCharToMultiByte(CP_UTF8, 0, w, -1, &out[0], n, nullptr, nullptr);
	return out;
}

bool enum_hooked(void *param, obs_source_t *source)
{
	auto *found = static_cast<std::vector<App> *>(param);
	// Only game capture counts: a window capture may point at any
	// application, and its keystrokes must not be logged implicitly.
	const char *id = obs_source_get_unversioned_id(source);
	if (!id || strcmp(id, "game_capture") != 0 || !obs_source_active(source))
		return true;

	calldata_t cd = {0};
	if (proc_handler_call(obs_source_get_proc_handler(source), "get_hooked", &cd) &&
	    calldata_bool(&cd, "hooked")) {
		const char *exe = calldata_string(&cd, "executable");
		const char *title = calldata_string(&cd, "title");
		const char *cls = calldata_string(&cd, "class");
		if (exe && *exe) {
			const std::string name = to_lower(exe);
			found->push_back(App{name, name, title ? title : "", cls ? cls : ""});
		}
	}
	calldata_free(&cd);
	return true;
}

// Top-level application windows, the same kind a user would see on the
// taskbar; one entry per program.
BOOL CALLBACK enum_window(HWND hwnd, LPARAM param)
{
	auto *items = reinterpret_cast<std::vector<App> *>(param);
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
	for (const App &item : *items)
		if (item.exe == exe)
			return TRUE;
	wchar_t cls[256] = {0};
	GetClassNameW(hwnd, cls, 256);
	items->push_back(App{exe, exe, to_utf8(title), to_utf8(cls)});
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
		LOG(LOG_WARNING, "Application Audio Capture is not available on this system; "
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
			LOG(LOG_INFO, "muted '%s'", obs_source_get_name(global));
		}
		obs_source_release(global);
	}
	LOG(LOG_INFO, "audio is captured from %s only", exe.c_str());
}

} // namespace

const char *name()
{
	return "windows";
}

int64_t process_id()
{
	return (int64_t)GetCurrentProcessId();
}

void write_input_meta(JsonWriter &j)
{
	int mouse_speed = 0;
	int mouse_params[3] = {0, 0, 0};
	SystemParametersInfoW(SPI_GETMOUSESPEED, 0, &mouse_speed, 0);
	SystemParametersInfoW(SPI_GETMOUSE, 0, mouse_params, 0);
	char layout[KL_NAMELENGTH] = {0};
	GetKeyboardLayoutNameA(layout);
	j.field("mouse_speed", (int64_t)mouse_speed);
	j.field("mouse_acceleration", mouse_params[2] != 0);
	j.field("keyboard_layout", layout);
	j.field("game_sensitivity", ""); // not readable; fill in by hand if needed
}

std::vector<App> captured_apps(const Config &)
{
	std::vector<App> found;
	obs_enum_sources(enum_hooked, &found);
	return found;
}

std::vector<App> list_apps()
{
	std::vector<App> items;
	EnumWindows(enum_window, reinterpret_cast<LPARAM>(&items));
	return items;
}

// Makes the picture follow the chosen program: the Game Capture source of
// the current scene is pointed at it, or one is created if the scene has
// none. This is what picking the window in that source's own properties
// would do.
void point_capture_at(const std::string &exe, bool game_audio_only)
{
	const std::vector<App> items = list_apps();
	const App *target = nullptr;
	for (const App &item : items)
		if (item.exe == exe)
			target = &item;
	if (!target) {
		LOG(LOG_INFO, "'%s' is not running; the capture source was left unchanged", exe.c_str());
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
		LOG(LOG_INFO, "Game Capture source '%s' now captures %s", obs_source_get_name(find.found), exe.c_str());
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
			LOG(LOG_INFO, "added a Game Capture source for %s to the current scene", exe.c_str());
			obs_source_release(source);
		}
	}
	obs_data_release(s);

	if (game_audio_only)
		point_audio_at(scene, window, exe);
	obs_source_release(scene_source);
}

void refresh_capture(const Config &) {}

bool input_allowed()
{
	return true;
}

void request_input_access() {}

// The uploader is a separate process so that network trouble can never
// affect a recording. It keeps running after OBS exits until its queue is
// drained; a second instance exits immediately.
void launch_uploader(const Config &cfg)
{
	HMODULE self = nullptr;
	if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				(LPCWSTR)&launch_uploader, &self))
		return;
	wchar_t dll_path[MAX_PATH * 2];
	if (!GetModuleFileNameW(self, dll_path, (DWORD)(sizeof(dll_path) / sizeof(dll_path[0]))))
		return;
	std::wstring exe(dll_path);
	const size_t slash = exe.find_last_of(L"\\/");
	exe = exe.substr(0, slash + 1) + L"gamecap-uploader.exe";
	if (GetFileAttributesW(exe.c_str()) == INVALID_FILE_ATTRIBUTES) {
		LOG(LOG_INFO, "uploader not installed next to the plugin; sessions stay local");
		return;
	}

	std::wstring cmd = L"\"" + exe + L"\" --config \"" + to_backslashes(widen(cfg.config_path)) +
			   L"\" --parent-pid " + std::to_wstring(GetCurrentProcessId());
	STARTUPINFOW si{};
	si.cb = sizeof(si);
	PROCESS_INFORMATION pi{};
	if (CreateProcessW(exe.c_str(), &cmd[0], nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP,
			   nullptr, nullptr, &si, &pi)) {
		CloseHandle(pi.hThread);
		CloseHandle(pi.hProcess);
		LOG(LOG_INFO, "uploader started (pid %lu)", pi.dwProcessId);
	} else {
		LOG(LOG_WARNING, "failed to start the uploader, error %lu", GetLastError());
	}
}

void open_folder(const std::string &path)
{
	ShellExecuteW(nullptr, L"open", to_backslashes(widen(path)).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

} // namespace platform
} // namespace gamecap
