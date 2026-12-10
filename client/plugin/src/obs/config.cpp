#include "config.h"

#include <algorithm>
#include <chrono>

#include <obs-frontend-api.h>
#include <obs-module.h>
#include <util/platform.h>

namespace gamecap {

namespace {

std::string normalize_dir(std::string s)
{
	std::replace(s.begin(), s.end(), '\\', '/');
	while (s.size() > 1 && s.back() == '/')
		s.pop_back();
	return s;
}

std::string trimmed(const std::string &s)
{
	const char *blank = " \t\r\n";
	const size_t first = s.find_first_not_of(blank);
	if (first == std::string::npos)
		return {};
	return s.substr(first, s.find_last_not_of(blank) - first + 1);
}

std::string to_lower(std::string s)
{
	for (char &c : s)
		if (c >= 'A' && c <= 'Z')
			c = (char)(c - 'A' + 'a');
	return s;
}

} // namespace

// 0 leaves OBS alone; anything else is a height a picture can have.
int clamp_record_height(int height)
{
	if (height <= 0)
		return 0;
	return height < 240 ? 240 : height > 4320 ? 4320 : height;
}

std::string config_dir()
{
	char *p = obs_module_config_path("");
	std::string dir = normalize_dir(p ? p : "");
	bfree(p);
	return dir;
}

std::string default_data_dir()
{
	char *rec = obs_frontend_get_current_record_output_path();
	std::string dir = rec && *rec ? normalize_dir(rec) + "/gamecap" : config_dir();
	bfree(rec);
	return dir;
}

std::string Config::sessions_dir() const
{
	return data_dir + "/sessions";
}

Config load_config()
{
	Config cfg;
	const std::string dir = config_dir();
	os_mkdirs(dir.c_str());
	cfg.config_path = dir + "/config.json";

	obs_data_t *data = obs_data_create_from_json_file_safe(cfg.config_path.c_str(), "bak");
	if (!data)
		data = obs_data_create();

	// Write every key back so the file documents what can be changed.
	bool dirty = false;
	auto ensure_bool = [&](const char *k, bool v) {
		if (!obs_data_has_user_value(data, k)) {
			obs_data_set_bool(data, k, v);
			dirty = true;
		}
	};
	auto ensure_int = [&](const char *k, long long v) {
		if (!obs_data_has_user_value(data, k)) {
			obs_data_set_int(data, k, v);
			dirty = true;
		}
	};
	auto ensure_string = [&](const char *k, const char *v) {
		if (!obs_data_has_user_value(data, k)) {
			obs_data_set_string(data, k, v);
			dirty = true;
		}
	};

	ensure_bool("enabled", cfg.enabled);
	ensure_int("segment_seconds", cfg.segment_seconds);
	ensure_int("retention_minutes", cfg.retention_minutes);
	ensure_string("server_url", "");
	ensure_string("token", "");
	ensure_string("nickname", "");
	ensure_string("data_dir", "");
	ensure_int("disk_quota_gb", cfg.disk_quota_gb);
	ensure_bool("game_audio_only", cfg.game_audio_only);
	ensure_string("video_codec", cfg.video_codec.c_str());
	ensure_int("record_height", cfg.record_height);
	ensure_bool("auto_update", cfg.auto_update);
	ensure_string("target_exes", "");
	const char *client_id = obs_data_get_string(data, "client_id");
	if (!client_id || !*client_id) {
		char *uuid = os_generate_uuid();
		obs_data_set_string(data, "client_id", uuid ? uuid : "unknown");
		bfree(uuid);
		dirty = true;
	}

	cfg.enabled = obs_data_get_bool(data, "enabled");
	cfg.segment_seconds = (int)obs_data_get_int(data, "segment_seconds");
	cfg.retention_minutes = (int)obs_data_get_int(data, "retention_minutes");
	cfg.server_url = obs_data_get_string(data, "server_url");
	cfg.token = trimmed(obs_data_get_string(data, "token"));
	cfg.nickname = trimmed(obs_data_get_string(data, "nickname"));
	cfg.data_dir = normalize_dir(obs_data_get_string(data, "data_dir"));
	cfg.disk_quota_gb = (int)obs_data_get_int(data, "disk_quota_gb");
	cfg.game_audio_only = obs_data_get_bool(data, "game_audio_only");
	cfg.video_codec = obs_data_get_string(data, "video_codec");
	cfg.record_height = clamp_record_height((int)obs_data_get_int(data, "record_height"));
	cfg.auto_update = obs_data_get_bool(data, "auto_update");
	cfg.client_id = obs_data_get_string(data, "client_id");

	// Semicolon separated, e.g. "game.exe;launcher.exe".
	std::string exes = obs_data_get_string(data, "target_exes");
	size_t pos = 0;
	while (pos <= exes.size()) {
		size_t end = exes.find(';', pos);
		if (end == std::string::npos)
			end = exes.size();
		std::string name = exes.substr(pos, end - pos);
		const size_t first = name.find_first_not_of(" \t");
		const size_t last = name.find_last_not_of(" \t");
		if (first != std::string::npos)
			cfg.target_exes.push_back(to_lower(name.substr(first, last - first + 1)));
		pos = end + 1;
	}

	if (cfg.segment_seconds < 5)
		cfg.segment_seconds = 5;
	if (cfg.retention_minutes < 0)
		cfg.retention_minutes = 0;
	if (cfg.data_dir.empty()) {
		// Store the resolved folder so the uploader, which cannot ask OBS,
		// looks in the same place.
		cfg.data_dir = default_data_dir();
		if (cfg.data_dir != dir) {
			obs_data_set_string(data, "data_dir", cfg.data_dir.c_str());
			dirty = true;
		}
	}

	if (dirty)
		obs_data_save_json_pretty_safe(data, cfg.config_path.c_str(), "tmp", "bak");
	obs_data_release(data);
	return cfg;
}

long long save_config(const Config &cfg)
{
	const std::string dir = config_dir();
	os_mkdirs(dir.c_str());
	const std::string path = dir + "/config.json";

	obs_data_t *data = obs_data_create_from_json_file_safe(path.c_str(), "bak");
	if (!data)
		data = obs_data_create();

	std::string exes;
	for (const std::string &exe : cfg.target_exes) {
		if (!exes.empty())
			exes += ";";
		exes += exe;
	}
	const std::string data_dir = normalize_dir(cfg.data_dir);

	obs_data_set_bool(data, "enabled", cfg.enabled);
	obs_data_set_int(data, "segment_seconds", cfg.segment_seconds < 5 ? 5 : cfg.segment_seconds);
	obs_data_set_int(data, "retention_minutes", cfg.retention_minutes < 0 ? 0 : cfg.retention_minutes);
	obs_data_set_string(data, "server_url", cfg.server_url.c_str());
	obs_data_set_string(data, "token", trimmed(cfg.token).c_str());
	obs_data_set_string(data, "nickname", trimmed(cfg.nickname).c_str());
	obs_data_set_string(data, "data_dir", data_dir.c_str());
	obs_data_set_string(data, "target_exes", exes.c_str());
	obs_data_set_int(data, "disk_quota_gb", cfg.disk_quota_gb);
	obs_data_set_bool(data, "game_audio_only", cfg.game_audio_only);
	obs_data_set_string(data, "video_codec", cfg.video_codec == "keep" ? "keep" : "hevc");
	obs_data_set_int(data, "record_height", clamp_record_height(cfg.record_height));
	obs_data_set_bool(data, "auto_update", cfg.auto_update);
	// The time, so that no two saves share a stamp.
	const long long stamp = std::chrono::duration_cast<std::chrono::milliseconds>(
					std::chrono::system_clock::now().time_since_epoch())
					.count();
	obs_data_set_int(data, "settings_stamp", stamp);

	obs_data_save_json_pretty_safe(data, path.c_str(), "tmp", "bak");
	obs_data_release(data);
	return stamp;
}

} // namespace gamecap
