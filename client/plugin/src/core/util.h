// Small portable helpers: UTF-8 file access and a minimal JSON emitter.
#pragma once

#include <cstdint>
#include <cstdio>
#include <string>

namespace gamecap {

// fopen() that accepts UTF-8 paths on Windows too.
FILE *fopen_utf8(const std::string &path, const char *mode);

bool make_dirs(const std::string &path);
bool remove_tree(const std::string &path);

// Writes `content` to `path` via a temporary file and a rename, so readers
// never observe a partially written file.
bool write_file_atomic(const std::string &path, const std::string &content);

std::string path_join(const std::string &a, const std::string &b);
std::string path_basename(const std::string &path);

// Append-only JSON builder. The caller is responsible for well-formed
// nesting; commas are inserted automatically.
class JsonWriter {
public:
	JsonWriter &begin_object();
	JsonWriter &end_object();
	JsonWriter &begin_array();
	JsonWriter &end_array();
	JsonWriter &key(const char *k);
	JsonWriter &value(const std::string &v);
	JsonWriter &value(const char *v);
	JsonWriter &value(int64_t v);
	JsonWriter &value(uint64_t v);
	JsonWriter &value(int v) { return value((int64_t)v); }
	JsonWriter &value(bool v);
	JsonWriter &value(double v);
	JsonWriter &raw(const std::string &json); // pre-encoded JSON value

	template<typename T> JsonWriter &field(const char *k, const T &v)
	{
		key(k);
		return value(v);
	}

	const std::string &str() const { return out_; }

private:
	void comma();

	std::string out_;
	bool need_comma_ = false;
};

} // namespace gamecap
