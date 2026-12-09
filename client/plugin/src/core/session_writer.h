// Turns the live streams (input events, video packets, file splits) into the
// on-disk session layout: per-segment .frames / .events / .json files plus a
// manifest. Platform independent; see docs/data-format.md.
#pragma once

#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "format.h"
#include "input_state.h"

namespace gamecap {

struct SessionConfig {
	std::string session_dir; // created by start()
	std::string session_id;
	std::string meta_json; // optional initial meta.json content
	// false: no background thread; the owner calls process() (tests).
	bool threaded = true;
};

class SessionWriter {
public:
	struct Stats {
		uint32_t segments_closed = 0;
		uint64_t frames = 0;
		uint64_t events_written = 0;
		uint64_t late_events = 0;
		uint64_t estimated_frames = 0;
		bool io_error = false;
	};

	explicit SessionWriter(SessionConfig cfg);
	~SessionWriter();

	SessionWriter(const SessionWriter &) = delete;
	SessionWriter &operator=(const SessionWriter &) = delete;

	// Creates the session directory and starts the writer thread.
	bool start();

	// (Re)writes meta.json atomically. Safe to call from any thread.
	bool write_meta(const std::string &meta_json);

	// Producers. Safe to call from any thread.
	void push_event(const Event &e);
	// Path of the first video file and the encoder timebase: pts advances
	// by timebase_num per frame and there are timebase_den pts units per
	// second. Must be pushed before the first frame.
	void push_video_start(const std::string &video_path, int64_t timebase_num, int64_t timebase_den);
	// One video packet, in the order the output writes them. cts_ns is
	// ignored when has_time is false.
	void push_frame(int64_t pts, uint64_t cts_ns, bool keyframe, bool has_time);
	// The output switched to a new file whose first packet is the keyframe
	// with pts == first_pts (already pushed).
	void push_split(const std::string &next_video_path, int64_t first_pts);

	// Flushes everything, closes the last segment and writes manifest.json.
	// If no frame was ever pushed the session directory is removed.
	void finish(int stop_code);

	// Drains the queues. Called by the writer thread, or by the owner when
	// threaded == false.
	void process();

	Stats stats();
	const std::string &session_dir() const { return cfg_.session_dir; }

private:
	struct OutItem {
		enum Kind { VideoStart, Frame, Split, End } kind;
		FrameRecord frame{};
		std::string path;
		int64_t first_pts = 0;
		int64_t timebase_num = 0;
		int64_t timebase_den = 0;
		int stop_code = 0;
	};

	struct Segment {
		uint32_t index = 0;
		std::string video_path;
		int64_t first_pts = 0;
		uint64_t first_cts = 0;
		bool start_known = false; // first_cts is valid and events are open
		std::vector<FrameRecord> frames;
		bool frames_dirty = false; // file must be rewritten from `frames`
		FILE *frames_f = nullptr;
		FILE *events_f = nullptr;
		uint64_t event_count = 0;
		uint64_t late_events = 0;
	};

	void thread_main();
	void handle_frame(const OutItem &item);
	void handle_split(const OutItem &item);
	void handle_end(const OutItem &item);

	void open_segment(uint32_t index, const std::string &video_path, int64_t first_pts);
	void begin_events(uint64_t start_cts);
	void close_segment(uint64_t end_cts, bool final);
	void ensure_start_known();
	void flush_events_before(uint64_t t_ns);
	void write_event(const Event &e);
	void rewrite_frames_file();
	void write_manifest(int stop_code);

	int64_t ns_per_frame() const;
	uint64_t estimate_cts(int64_t pts) const;
	std::string seg_path(uint32_t index, const char *ext) const;

	SessionConfig cfg_;

	// Shared with producers.
	std::mutex mu_;
	std::condition_variable cv_;
	std::vector<Event> in_events_;
	std::vector<OutItem> in_items_;
	bool wake_ = false;
	Stats stats_;

	std::thread thread_;
	bool started_ = false;
	bool finished_ = false;

	// Writer-side state (writer thread only, or the owner when unthreaded).
	std::vector<Event> events_; // pending, sorted by t_ns
	InputState state_;
	Segment cur_;
	bool seg_open_ = false;
	std::string first_video_path_;
	int64_t timebase_num_ = 1;
	int64_t timebase_den_ = 60;
	std::mutex meta_mu_;
	bool have_timed_ = false;
	int64_t last_timed_pts_ = 0;
	uint64_t last_timed_cts_ = 0;
	uint64_t last_key_cts_ = 0;
	std::vector<std::string> segment_jsons_;
	uint64_t total_frames_ = 0;
	bool done_ = false;
};

} // namespace gamecap
