#include "upload_status.h"

namespace gamecap {

namespace {

std::string fill(std::string text, const std::string &value)
{
	const size_t at = text.find("%1");
	if (at != std::string::npos)
		text.replace(at, 2, value);
	return text;
}

} // namespace

UploadStatusText describe_upload(const UploadReport &r, const UploadTextLookup &text)
{
	if (r.state == "no_server")
		return {text("NoServer"), true};
	if (r.state == "ok") {
		std::string out = r.tokens_required && !r.nickname.empty() ? fill(text("OkAs"), r.nickname) : text("Ok");
		if (r.pending > 0)
			out += fill(text("Pending"), std::to_string(r.pending));
		return {out, true};
	}

	std::string out;
	if (r.state == "rejected") {
		if (r.code == "token_required")
			out = text("TokenRequired");
		else if (r.code == "token_unknown")
			out = text("TokenUnknown");
		else if (r.code == "token_disabled")
			out = text("TokenDisabled");
		else if (r.code == "nickname_required")
			out = text("NicknameRequired");
		else
			out = fill(text("Refused"), r.message);
	} else if (r.state == "unreachable") {
		out = fill(text("Unreachable"), r.message);
	} else if (r.state == "error") {
		out = fill(text("Error"), r.message);
	} else {
		return {text("Unknown"), false};
	}
	// Nothing is lost meanwhile, and the user should know.
	if (r.pending > 0)
		out += fill(text("Kept"), std::to_string(r.pending));
	return {out, false};
}

UploadStatusText describe_update(const UploadReport &r, const std::string &current_version,
				 const UploadTextLookup &text)
{
	const std::string base = "v" + current_version;
	if (!r.update_version.empty()) {
		if (r.update_state == "ready")
			return {base + " — " + fill(text("Ready"), r.update_version), true};
		if (r.update_state == "permission_denied")
			return {base + " — " + fill(text("PermissionDenied"), r.update_version), false};
	}
	return {base, true};
}

} // namespace gamecap
