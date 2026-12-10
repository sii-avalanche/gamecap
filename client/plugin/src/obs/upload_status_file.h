// Reads what the uploader last reported, as text for the settings window.
#pragma once

#include <string>

#include "config.h"

namespace gamecap {

struct UploadStatus {
	std::string text;
	bool ok;      // false: shown as a warning
	bool current; // the report belongs to the settings with the stamp asked for
	std::string update_text;
	bool update_ok = true;
};

// stamp: what save_config() returned, to ask whether the uploader has
// already worked with those settings; 0 takes whatever was reported last.
UploadStatus read_upload_status(const Config &cfg, long long stamp = 0);

} // namespace gamecap
