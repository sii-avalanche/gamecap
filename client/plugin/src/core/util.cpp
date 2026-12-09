#include "util.h"

#include <cinttypes>
#include <filesystem>
#include <system_error>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

namespace fs = std::filesystem;

namespace gamecap {

static fs::path to_path(const std::string &utf8)
{
	return fs::u8path(utf8);
}

FILE *fopen_utf8(const std::string &path, const char *mode)
{
#ifdef _WIN32
	wchar_t wmode[8] = {0};
	for (size_t i = 0; i < 7 && mode[i]; i++)
		wmode[i] = (wchar_t)mode[i];
	return _wfopen(to_path(path).c_str(), wmode);
#else
	return fopen(path.c_str(), mode);
#endif
}

bool make_dirs(const std::string &path)
{
	std::error_code ec;
	fs::create_directories(to_path(path), ec);
	return fs::is_directory(to_path(path), ec);
}

bool remove_tree(const std::string &path)
{
	std::error_code ec;
	fs::remove_all(to_path(path), ec);
	return !ec;
}

bool write_file_atomic(const std::string &path, const std::string &content)
{
	const std::string tmp = path + ".tmp";
	FILE *f = fopen_utf8(tmp, "wb");
	if (!f)
		return false;
	const bool ok = fwrite(content.data(), 1, content.size(), f) == content.size();
	if (fclose(f) != 0 || !ok)
		return false;
	std::error_code ec;
	fs::rename(to_path(tmp), to_path(path), ec);
	return !ec;
}

std::string path_join(const std::string &a, const std::string &b)
{
	if (a.empty())
		return b;
	const char last = a.back();
	if (last == '/' || last == '\\')
		return a + b;
	return a + "/" + b;
}

std::string path_basename(const std::string &path)
{
	const size_t pos = path.find_last_of("/\\");
	return pos == std::string::npos ? path : path.substr(pos + 1);
}

void JsonWriter::comma()
{
	if (need_comma_)
		out_ += ',';
	need_comma_ = false;
}

JsonWriter &JsonWriter::begin_object()
{
	comma();
	out_ += '{';
	return *this;
}

JsonWriter &JsonWriter::end_object()
{
	out_ += '}';
	need_comma_ = true;
	return *this;
}

JsonWriter &JsonWriter::begin_array()
{
	comma();
	out_ += '[';
	return *this;
}

JsonWriter &JsonWriter::end_array()
{
	out_ += ']';
	need_comma_ = true;
	return *this;
}

static void append_escaped(std::string &out, const char *s)
{
	out += '"';
	for (; *s; s++) {
		const unsigned char c = (unsigned char)*s;
		switch (c) {
		case '"':
			out += "\\\"";
			break;
		case '\\':
			out += "\\\\";
			break;
		case '\n':
			out += "\\n";
			break;
		case '\r':
			out += "\\r";
			break;
		case '\t':
			out += "\\t";
			break;
		default:
			if (c < 0x20) {
				char buf[8];
				snprintf(buf, sizeof(buf), "\\u%04x", c);
				out += buf;
			} else {
				out += (char)c;
			}
		}
	}
	out += '"';
}

JsonWriter &JsonWriter::key(const char *k)
{
	comma();
	append_escaped(out_, k);
	out_ += ':';
	return *this;
}

JsonWriter &JsonWriter::value(const std::string &v)
{
	return value(v.c_str());
}

JsonWriter &JsonWriter::value(const char *v)
{
	comma();
	append_escaped(out_, v ? v : "");
	need_comma_ = true;
	return *this;
}

JsonWriter &JsonWriter::value(int64_t v)
{
	comma();
	char buf[32];
	snprintf(buf, sizeof(buf), "%" PRId64, v);
	out_ += buf;
	need_comma_ = true;
	return *this;
}

JsonWriter &JsonWriter::value(uint64_t v)
{
	comma();
	char buf[32];
	snprintf(buf, sizeof(buf), "%" PRIu64, v);
	out_ += buf;
	need_comma_ = true;
	return *this;
}

JsonWriter &JsonWriter::value(bool v)
{
	comma();
	out_ += v ? "true" : "false";
	need_comma_ = true;
	return *this;
}

JsonWriter &JsonWriter::value(double v)
{
	comma();
	char buf[40];
	snprintf(buf, sizeof(buf), "%.9g", v);
	out_ += buf;
	need_comma_ = true;
	return *this;
}

JsonWriter &JsonWriter::raw(const std::string &json)
{
	comma();
	out_ += json;
	need_comma_ = true;
	return *this;
}

} // namespace gamecap
