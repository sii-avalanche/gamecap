// OBS module entry points.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shellapi.h>

#include <cstring>
#include <string>

#include <obs-frontend-api.h>
#include <obs-module.h>
#include <util/platform.h>

#include "config.h"
#include "encoder_policy.h"
#include "recorder.h"
#include "settings_ui.h"
#include "version.h"

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("gamecap", "en-US")

#define LOG(level, fmt, ...) blog(level, "[gamecap] " fmt, ##__VA_ARGS__)

namespace {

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

// The uploader is a separate process so that network trouble can never
// affect a recording. It keeps running after OBS exits until its queue is
// drained; a second instance exits immediately.
void launch_uploader(const gamecap::Config &cfg)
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

void open_in_shell(const std::string &path)
{
	ShellExecuteW(nullptr, L"open", to_backslashes(widen(path)).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

void menu_open_data(void *)
{
	const gamecap::Config cfg = gamecap::load_config();
	os_mkdirs(cfg.sessions_dir().c_str());
	open_in_shell(cfg.sessions_dir());
}

void menu_open_settings(void *)
{
	gamecap::settings_ui_open();
}

void on_frontend_event(enum obs_frontend_event event, void *)
{
	switch (event) {
	case OBS_FRONTEND_EVENT_FINISHED_LOADING:
		launch_uploader(gamecap::load_config());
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
extern "C" MODULE_EXPORT bool gamecap_test_arm(obs_output_t *output, const char *data_dir, int segment_seconds)
{
	gamecap::Config cfg;
	cfg.data_dir = data_dir ? data_dir : "";
	cfg.segment_seconds = segment_seconds;
	cfg.client_id = "test";
	return gamecap::recorder_arm(output, cfg);
}

// Copies the armed session's directory into `buf`; returns its length.
extern "C" MODULE_EXPORT size_t gamecap_test_session_dir(char *buf, size_t size)
{
	const std::string dir = gamecap::recorder_session_dir();
	if (buf && size) {
		strncpy(buf, dir.c_str(), size - 1);
		buf[size - 1] = 0;
	}
	return dir.size();
}
