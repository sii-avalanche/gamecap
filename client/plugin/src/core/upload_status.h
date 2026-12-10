// What the settings window says about uploading, from what the uploader
// reported in uploader_status.json.
#pragma once

#include <functional>
#include <string>

namespace gamecap {

// The fields of the uploader's status file that matter here.
struct UploadReport {
	std::string state;   // "", "no_server", "ok", "rejected", "unreachable", "error"
	std::string code;    // the server's reason when rejected, e.g. "token_unknown"
	std::string message; // the error as the uploader saw it
	std::string nickname;
	bool tokens_required = false;
	int pending = 0; // sessions with something left to send
	std::string update_state;
	std::string update_version;
};

struct UploadStatusText {
	std::string text;
	bool ok; // false: something the user has to put right
};

// Returns the text for a key such as "Ok" or "TokenUnknown". A "%1" in it
// is replaced by a name, a number or an error message.
using UploadTextLookup = std::function<std::string(const char *key)>;

UploadStatusText describe_upload(const UploadReport &report, const UploadTextLookup &text);
UploadStatusText describe_update(const UploadReport &report, const std::string &current_version,
				 const UploadTextLookup &text);

} // namespace gamecap
