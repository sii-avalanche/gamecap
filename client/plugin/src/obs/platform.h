// Everything the plugin needs from the operating system besides the input
// capture itself (win/input_capture.h, mac/input_capture.h). One
// implementation per platform: win/platform_win.cpp, mac/platform_mac.mm.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "config.h"

namespace gamecap {

class JsonWriter;

namespace platform {

// A program that can be recorded.
struct App {
	// What the settings store and the input capture matches against the
	// program in the foreground, lower case. Windows: the executable file
	// name ("game.exe"). macOS: the bundle identifier, or the executable
	// name for a program that has none.
	std::string id;
	std::string exe;   // executable name, lower case
	std::string title; // window title (Windows) or application name (macOS)
	std::string cls;   // window class (Windows) or bundle identifier (macOS)
};

// "windows" or "macos"; recorded in meta.json.
const char *name();

int64_t process_id();

// Writes the members of meta.json's "input" object: the system settings
// that change what the recorded mouse counts and key codes mean.
void write_input_meta(JsonWriter &j);

// The programs whose input is recorded right now, besides the ones named in
// the settings. Windows: what the active Game Capture sources are hooked
// to. macOS: the running programs among cfg.target_exes (nothing is added;
// this only supplies their names for meta.json).
std::vector<App> captured_apps(const Config &cfg);

// Running programs the user can pick in the settings window.
std::vector<App> list_apps();

// Makes the current scene record the program with this id, picture and
// (with game_audio_only) sound. Does nothing when it is not running.
void point_capture_at(const std::string &id, bool game_audio_only);

// Called when a recording is about to start. macOS: a Screen Capture source
// only finds the game as it was running when the source last looked, so the
// ones that show a game from the settings are restarted. Nothing to do on
// Windows, where Game Capture keeps looking for its game.
void refresh_capture(const Config &cfg);

// False when the system does not let this process see keyboard and mouse
// input yet (macOS: Input Monitoring). Always true on Windows.
bool input_allowed();

// Asks the user for that permission if it is missing. macOS shows its
// request once per program; the answer applies to the next start of OBS.
void request_input_access();

// Starts the uploader that ships next to the plugin, if it is installed.
void launch_uploader(const Config &cfg);

void open_folder(const std::string &path);

#ifdef __APPLE__
// The part of the screen the recording shows, in global display points
// (origin top left): the window of a window capture, otherwise the display
// being captured. Cursor positions are reported relative to it.
struct Region {
	double x, y, w, h;
};
Region capture_region();
#endif

} // namespace platform
} // namespace gamecap
