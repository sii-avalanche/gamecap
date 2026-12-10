#include "upload_status_file.h"

#include <ctime>

#include <obs-module.h>

#include "../core/upload_status.h"

namespace gamecap {

namespace {

// The uploader writes its status again at least once a minute. Older than
// this, it is not running.
const long long kStaleSeconds = 180;

std::string status_text(const char *key)
{
	const std::string full = std::string("Gamecap.Settings.UploadStatus.") + key;
	return obs_module_text(full.c_str());
}

} // namespace

UploadStatus read_upload_status(const Config &cfg, long long stamp)
{
	UploadReport report;
	bool current = false;
	const std::string path = cfg.data_dir + "/uploader_status.json";
	obs_data_t *data = obs_data_create_from_json_file(path.c_str());
	if (data) {
		const long long age = (long long)time(nullptr) - obs_data_get_int(data, "updated_unix");
		current = !stamp || obs_data_get_int(data, "settings_stamp") == stamp;
		if (age <= kStaleSeconds) {
			report.state = obs_data_get_string(data, "state");
			report.code = obs_data_get_string(data, "code");
			report.message = obs_data_get_string(data, "message");
			report.nickname = obs_data_get_string(data, "nickname");
			report.tokens_required = obs_data_get_bool(data, "tokens_required");
			report.pending = (int)obs_data_get_int(data, "pending_sessions");
		}
		obs_data_release(data);
	}
	const UploadStatusText described = describe_upload(report, status_text);
	return UploadStatus{described.text, described.ok, current};
}

} // namespace gamecap
