// Plugin settings, stored as config.json in the OBS plugin config directory.
// The uploader reads the same file.
#pragma once

#include <string>
#include <vector>

namespace gamecap {

struct Config {
	bool enabled = true;
	int segment_seconds = 60;
	int retention_minutes = 10;
	std::string server_url;               // empty: keep everything local
	// Who is recording, for a server that takes uploads with a token only:
	// the token its operator handed out, and the name the uploads show under.
	std::string token;
	std::string nickname;
	std::string data_dir;                 // sessions (videos and logs) live in <data_dir>/sessions
	std::vector<std::string> target_exes; // extra game executables, lower case (";"-separated in the file)
	int disk_quota_gb = 50;
	// When a game is chosen in the settings window: also capture only that
	// game's audio and mute the global desktop / microphone devices.
	bool game_audio_only = true;
	// "hevc": keep OBS's recording encoder on HEVC. "keep": leave it alone.
	std::string video_codec = "hevc";
	// Lines of the recorded picture; OBS's output resolution is set to
	// match. 0: leave OBS's setting alone.
	int record_height = 1080;
	bool auto_update = true;
	std::string client_id;

	std::string config_path; // where this was loaded from
	std::string sessions_dir() const;
};

// What record_height may be: 0, or a height between 240 and 4320.
int clamp_record_height(int height);

// Loads config.json, creating it (and any missing keys) with defaults.
Config load_config();

// Writes the user-editable settings back to config.json. Keys the plugin
// manages itself (client_id) are preserved. Returns the stamp written with
// them ("settings_stamp"), which the uploader repeats in its status once it
// works with these settings.
long long save_config(const Config &cfg);

std::string config_dir();

// Where sessions go when the user has not chosen a folder: a "gamecap"
// folder inside OBS's recording path, or the config directory when OBS has
// no frontend (tests).
std::string default_data_dir();

} // namespace gamecap
