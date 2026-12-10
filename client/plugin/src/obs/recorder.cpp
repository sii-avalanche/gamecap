#include "recorder.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <ctime>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <obs-frontend-api.h>
#include <obs-module.h>
#include <util/config-file.h>
#include <util/dstr.h>
#include <util/platform.h>

#include "../core/session_writer.h"
#include "../core/util.h"
#include "../win/input_capture.h"
#include "version.h"

#define LOG(level, fmt, ...) blog(level, "[gamecap] " fmt, ##__VA_ARGS__)

namespace gamecap {

namespace {

struct Target {
	std::string exe;
	std::string title;
	std::string cls;
};

std::string to_lower(std::string s)
{
	for (char &c : s)
		if (c >= 'A' && c <= 'Z')
			c = (char)(c - 'A' + 'a');
	return s;
}

std::string make_session_id()
{
	const time_t now = time(nullptr);
	struct tm tm_local {};
	localtime_s(&tm_local, &now);
	char stamp[32];
	strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &tm_local);
	char *uuid = os_generate_uuid();
	std::string id = std::string(stamp) + "-" + std::string(uuid ? uuid : "00000000").substr(0, 8);
	bfree(uuid);
	return id;
}

class Session {
public:
	Session(const Config &cfg, obs_output_t *output)
		: cfg_(cfg),
		  session_id_(make_session_id()),
		  weak_output_(obs_output_get_weak_output(output)),
		  output_ptr_(output)
	{
	}

	~Session()
	{
		finish(-1);
		obs_weak_output_release(weak_output_);
	}

	bool start()
	{
		started_unix_ms_ = (int64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
					   std::chrono::system_clock::now().time_since_epoch())
					   .count();
		started_clock_ns_ = os_gettime_ns();

		SessionConfig sc;
		sc.session_id = session_id_;
		sc.session_dir = session_dir();
		sc.meta_json = build_meta();
		writer_ = std::make_unique<SessionWriter>(sc);
		if (!writer_->start()) {
			LOG(LOG_ERROR, "cannot create session directory '%s'", sc.session_dir.c_str());
			return false;
		}

		SessionWriter *writer = writer_.get();
		capture_ = std::make_unique<InputCapture>(
			[]() { return os_gettime_ns(); }, [writer](const Event &e) { writer->push_event(e); },
			[](const std::string &msg) { LOG(LOG_WARNING, "%s", msg.c_str()); });
		if (!capture_->start())
			LOG(LOG_ERROR, "input capture could not start; recording video timing only");

		LOG(LOG_INFO, "session %s armed, segment length %d s", session_id_.c_str(), cfg_.segment_seconds);
		return true;
	}

	bool owns(obs_output_t *output) const { return output == output_ptr_; }
	std::string session_dir() const { return cfg_.sessions_dir() + "/" + session_id_; }

	// Output thread: one packet is about to be written to the file.
	void on_packet(obs_output_t *output, struct encoder_packet *pkt, struct encoder_packet_time *pkt_time)
	{
		if (finished_.load() || pkt->type != OBS_ENCODER_VIDEO || pkt->track_idx != 0)
			return;

		if (!got_packet_.load()) {
			tb_num_ = pkt->timebase_num > 0 ? pkt->timebase_num : 1;
			tb_den_ = pkt->timebase_den > 0 ? pkt->timebase_den : 60;
			frame_ns_ = (uint64_t)(tb_num_ * 1000000000LL / tb_den_);

			obs_data_t *settings = obs_output_get_settings(output);
			const std::string path = obs_data_get_string(settings, "path");
			obs_data_release(settings);
			writer_->push_video_start(path, tb_num_, tb_den_);

			capture_video_info(output, path);
			writer_->write_meta(build_meta());
			got_packet_.store(true);
			LOG(LOG_INFO, "session %s recording to '%s' (%s)", session_id_.c_str(), path.c_str(),
			    encoder_codec_.c_str());
			if (cfg_.video_codec == "hevc" && !encoder_codec_.empty() && encoder_codec_ != "hevc")
				LOG(LOG_WARNING, "this recording is %s, not HEVC; if the encoder was just changed, "
						 "it takes effect after OBS is restarted",
				    encoder_codec_.c_str());
			if (path.compare(0, session_dir().size(), session_dir()) != 0)
				LOG(LOG_WARNING, "the video is not being written into the session folder; its "
						 "location is recorded per segment instead");
		}

		// Once a stop was requested the muxer discards every packet whose
		// timestamp is past the request; those never reach the file.
		const int64_t stop_us = stop_us_.load();
		if (stop_us && pkt->sys_dts_usec >= stop_us)
			return;

		const bool has_time = pkt_time && pkt_time->cts != 0;
		const uint64_t cts = has_time ? pkt_time->cts : 0;
		writer_->push_frame(pkt->pts, cts, pkt->keyframe, has_time);

		if (pkt->keyframe) {
			last_key_pts_ = pkt->pts;
			last_key_cts_ = cts;
		}
		if (!cts)
			return;
		if (!seg_start_cts_)
			seg_start_cts_ = cts;

		// Ask for a split once the segment is long enough; the muxer performs
		// it at the next keyframe (possibly this very packet).
		const uint64_t want_ns = (uint64_t)cfg_.segment_seconds * 1000000000ULL;
		if (!split_requested_ && cts > seg_start_cts_ && cts - seg_start_cts_ + frame_ns_ / 2 >= want_ns) {
			split_requested_ = true;
			calldata_t cd = {0};
			const bool called = proc_handler_call(obs_output_get_proc_handler(output), "split_file", &cd);
			const bool enabled = called && calldata_bool(&cd, "split_file_enabled");
			calldata_free(&cd);
			if (!enabled && !split_warned_) {
				split_warned_ = true;
				LOG(LOG_WARNING, "this recording output cannot split files; the session will be one "
						 "segment and is uploaded when recording stops");
			}
		}
	}

	// Output thread: the muxer switched to a new file starting at the most
	// recent keyframe.
	void on_file_changed(const char *next_file)
	{
		if (finished_.load() || !got_packet_.load())
			return;
		writer_->push_split(next_file ? next_file : "", last_key_pts_);
		seg_start_cts_ = last_key_cts_;
		split_requested_ = false;
		segments_++;
	}

	// The output was asked to stop. OBS reads the clock right after this
	// signal and the muxer drops packets stamped at or after that reading.
	void on_stopping() { stop_us_.store((int64_t)(os_gettime_ns() / 1000)); }

	void on_pause(bool paused)
	{
		if (finished_.load())
			return;
		Event e{};
		e.t_ns = os_gettime_ns();
		e.type = EV_PAUSE;
		e.flags = paused ? EVF_DOWN : 0;
		writer_->push_event(e);
	}

	// Graphics thread, once per rendered frame.
	void on_tick()
	{
		if (finished_.load())
			return;

		if (tick_count_++ % 30 == 0)
			update_targets();
		capture_->sample_cursor();

		const uint32_t lagged = obs_get_lagged_frames();
		const uint32_t skipped = video_output_get_skipped_frames(obs_get_video());
		if (!lag_init_ || lagged != last_lagged_ || skipped != last_skipped_) {
			lag_init_ = true;
			last_lagged_ = lagged;
			last_skipped_ = skipped;
			Event e{};
			e.t_ns = os_gettime_ns();
			e.type = EV_LAG;
			e.a = (int32_t)lagged;
			e.b = (int32_t)skipped;
			writer_->push_event(e);
		}
	}

	// True when recording never actually started (the output failed to
	// start), so the armed session should be discarded.
	bool expired() const
	{
		if (got_packet_.load() || finished_.load())
			return false;
		if (os_gettime_ns() - started_clock_ns_ < 20000000000ULL)
			return false;
		obs_output_t *output = obs_weak_output_get_output(weak_output_);
		const bool active = output && obs_output_active(output);
		obs_output_release(output);
		return !active;
	}

	void finish(int code)
	{
		if (finished_.exchange(true))
			return;
		if (capture_)
			capture_->stop();
		if (!writer_)
			return;
		writer_->finish(code);
		const SessionWriter::Stats st = writer_->stats();
		if (st.frames == 0) {
			LOG(LOG_INFO, "session %s discarded (no video was recorded)", session_id_.c_str());
			return;
		}
		LOG(LOG_INFO,
		    "session %s finished: %u segments, %llu frames (%llu with estimated time), %llu events, "
		    "%llu late events%s",
		    session_id_.c_str(), st.segments_closed, (unsigned long long)st.frames,
		    (unsigned long long)st.estimated_frames, (unsigned long long)st.events_written,
		    (unsigned long long)st.late_events, st.io_error ? ", WITH I/O ERRORS" : "");
	}

private:
	void capture_video_info(obs_output_t *output, const std::string &path)
	{
		std::lock_guard<std::mutex> lock(meta_mu_);
		have_video_ = true;
		video_path_ = path;
		output_id_ = obs_output_get_id(output) ? obs_output_get_id(output) : "";
		obs_get_video_info(&ovi_);
		out_width_ = obs_output_get_width(output);
		out_height_ = obs_output_get_height(output);

		obs_encoder_t *enc = obs_output_get_video_encoder(output);
		if (enc) {
			encoder_id_ = obs_encoder_get_id(enc) ? obs_encoder_get_id(enc) : "";
			encoder_codec_ = obs_encoder_get_codec(enc) ? obs_encoder_get_codec(enc) : "";
			obs_data_t *es = obs_encoder_get_settings(enc);
			const char *json = es ? obs_data_get_json(es) : nullptr;
			encoder_settings_json_ = json ? json : "{}";
			obs_data_release(es);
		}

		struct obs_audio_info oai {};
		if (obs_get_audio_info(&oai))
			audio_sample_rate_ = oai.samples_per_sec;
	}

	std::string build_meta()
	{
		std::lock_guard<std::mutex> lock(meta_mu_);
		JsonWriter j;
		j.begin_object();
		j.field("format_version", (int64_t)kFormatVersion);
		j.field("session_id", session_id_);
		j.field("client_id", cfg_.client_id);
		j.field("plugin_version", GAMECAP_VERSION);
		j.field("obs_version", obs_get_version_string());
		j.field("obs_pid", (int64_t)GetCurrentProcessId());
		// The same instant on the wall clock and on the event/frame clock.
		j.field("started_unix_ms", started_unix_ms_);
		j.field("started_clock_ns", started_clock_ns_);
		j.field("segment_seconds", (int64_t)cfg_.segment_seconds);

		if (have_video_) {
			j.key("video").begin_object();
			j.field("first_path", video_path_);
			j.field("output_id", output_id_);
			j.field("base_width", (int64_t)ovi_.base_width);
			j.field("base_height", (int64_t)ovi_.base_height);
			j.field("width", (int64_t)out_width_);
			j.field("height", (int64_t)out_height_);
			j.field("fps_num", (int64_t)ovi_.fps_num);
			j.field("fps_den", (int64_t)ovi_.fps_den);
			j.field("timebase_num", tb_num_);
			j.field("timebase_den", tb_den_);
			j.field("encoder_id", encoder_id_);
			j.field("codec", encoder_codec_);
			j.key("encoder_settings").raw(encoder_settings_json_.empty() ? "{}" : encoder_settings_json_);
			j.end_object();
			j.key("audio").begin_object();
			j.field("sample_rate", (int64_t)audio_sample_rate_);
			j.end_object();
		}

		// System input settings that change what raw mouse counts mean.
		int mouse_speed = 0;
		int mouse_params[3] = {0, 0, 0};
		SystemParametersInfoW(SPI_GETMOUSESPEED, 0, &mouse_speed, 0);
		SystemParametersInfoW(SPI_GETMOUSE, 0, mouse_params, 0);
		char layout[KL_NAMELENGTH] = {0};
		GetKeyboardLayoutNameA(layout);
		j.key("input").begin_object();
		j.field("mouse_speed", (int64_t)mouse_speed);
		j.field("mouse_acceleration", mouse_params[2] != 0);
		j.field("keyboard_layout", layout);
		j.field("game_sensitivity", ""); // not readable; fill in by hand if needed
		j.end_object();

		j.key("targets").begin_array();
		for (const Target &t : targets_seen_) {
			j.begin_object();
			j.field("exe", t.exe);
			j.field("title", t.title);
			j.field("class", t.cls);
			j.end_object();
		}
		j.end_array();
		j.end_object();
		return j.str();
	}

	static bool enum_source(void *param, obs_source_t *source)
	{
		auto *found = static_cast<std::vector<Target> *>(param);
		// Only game capture counts: a window capture may point at any
		// application, and its keystrokes must not be logged implicitly.
		const char *id = obs_source_get_unversioned_id(source);
		if (!id || strcmp(id, "game_capture") != 0 || !obs_source_active(source))
			return true;

		calldata_t cd = {0};
		if (proc_handler_call(obs_source_get_proc_handler(source), "get_hooked", &cd) &&
		    calldata_bool(&cd, "hooked")) {
			const char *exe = calldata_string(&cd, "executable");
			const char *title = calldata_string(&cd, "title");
			const char *cls = calldata_string(&cd, "class");
			if (exe && *exe)
				found->push_back(Target{to_lower(exe), title ? title : "", cls ? cls : ""});
		}
		calldata_free(&cd);
		return true;
	}

	void update_targets()
	{
		std::vector<Target> found;
		obs_enum_sources(enum_source, &found);

		std::vector<std::string> exes = cfg_.target_exes;
		bool new_target = false;
		{
			std::lock_guard<std::mutex> lock(meta_mu_);
			for (const Target &t : found) {
				exes.push_back(t.exe);
				bool known = false;
				for (const Target &seen : targets_seen_)
					known = known || seen.exe == t.exe;
				if (!known) {
					targets_seen_.push_back(t);
					new_target = true;
				}
			}
		}
		capture_->set_targets(exes);
		if (new_target) {
			writer_->write_meta(build_meta());
			LOG(LOG_INFO, "tracking input for '%s'", found.back().exe.c_str());
		}
	}

	Config cfg_;
	std::string session_id_;
	obs_weak_output_t *weak_output_;
	obs_output_t *output_ptr_; // identity only, never dereferenced
	std::unique_ptr<SessionWriter> writer_;
	std::unique_ptr<InputCapture> capture_;
	std::atomic<bool> finished_{false};
	std::atomic<bool> got_packet_{false};
	std::atomic<int64_t> stop_us_{0};
	int64_t started_unix_ms_ = 0;
	uint64_t started_clock_ns_ = 0;

	// Output thread.
	int64_t tb_num_ = 1;
	int64_t tb_den_ = 60;
	uint64_t frame_ns_ = 16666666;
	int64_t last_key_pts_ = 0;
	uint64_t last_key_cts_ = 0;
	uint64_t seg_start_cts_ = 0;
	bool split_requested_ = false;
	bool split_warned_ = false;
	uint32_t segments_ = 1;

	// Graphics thread.
	uint32_t tick_count_ = 0;
	bool lag_init_ = false;
	uint32_t last_lagged_ = 0;
	uint32_t last_skipped_ = 0;

	std::mutex meta_mu_;
	bool have_video_ = false;
	std::string video_path_;
	std::string output_id_;
	struct obs_video_info ovi_ {};
	uint32_t out_width_ = 0;
	uint32_t out_height_ = 0;
	std::string encoder_id_;
	std::string encoder_codec_;
	std::string encoder_settings_json_;
	uint32_t audio_sample_rate_ = 0;
	std::vector<Target> targets_seen_;
};

std::mutex g_mu;
std::shared_ptr<Session> g_session;
obs_weak_output_t *g_hooked = nullptr; // output our callbacks are attached to
bool g_initialized = false;

std::shared_ptr<Session> current_session()
{
	std::lock_guard<std::mutex> lock(g_mu);
	return g_session;
}

void end_session(int code)
{
	std::shared_ptr<Session> s;
	{
		std::lock_guard<std::mutex> lock(g_mu);
		s.swap(g_session);
	}
	if (s)
		s->finish(code);
}

void packet_cb(obs_output_t *output, struct encoder_packet *pkt, struct encoder_packet_time *pkt_time, void *)
{
	if (std::shared_ptr<Session> s = current_session())
		if (s->owns(output))
			s->on_packet(output, pkt, pkt_time);
}

void on_file_changed(void *, calldata_t *cd)
{
	if (std::shared_ptr<Session> s = current_session())
		s->on_file_changed(calldata_string(cd, "next_file"));
}

void on_stop(void *, calldata_t *cd)
{
	end_session((int)calldata_int(cd, "code"));
}

void on_stopping(void *, calldata_t *)
{
	if (std::shared_ptr<Session> s = current_session())
		s->on_stopping();
}

void on_pause(void *, calldata_t *)
{
	if (std::shared_ptr<Session> s = current_session())
		s->on_pause(true);
}

void on_unpause(void *, calldata_t *)
{
	if (std::shared_ptr<Session> s = current_session())
		s->on_pause(false);
}

void restore_if_overdue();

void tick_cb(void *, float)
{
	restore_if_overdue();
	std::shared_ptr<Session> s = current_session();
	if (!s)
		return;
	if (s->expired()) {
		end_session(-2);
		return;
	}
	s->on_tick();
}

void on_starting(void *, calldata_t *);

void unhook_output()
{
	if (!g_hooked)
		return;
	obs_output_t *output = obs_weak_output_get_output(g_hooked);
	if (output) {
		obs_output_remove_packet_callback(output, packet_cb, nullptr);
		signal_handler_t *sh = obs_output_get_signal_handler(output);
		signal_handler_disconnect(sh, "file_changed", on_file_changed, nullptr);
		signal_handler_disconnect(sh, "stop", on_stop, nullptr);
		signal_handler_disconnect(sh, "stopping", on_stopping, nullptr);
		signal_handler_disconnect(sh, "starting", on_starting, nullptr);
		signal_handler_disconnect(sh, "pause", on_pause, nullptr);
		signal_handler_disconnect(sh, "unpause", on_unpause, nullptr);
		obs_output_release(output);
	}
	obs_weak_output_release(g_hooked);
	g_hooked = nullptr;
}

void hook_output(obs_output_t *output)
{
	if (g_hooked) {
		obs_output_t *old = obs_weak_output_get_output(g_hooked);
		const bool same = old == output;
		obs_output_release(old);
		if (same)
			return;
		unhook_output();
	}
	obs_output_add_packet_callback(output, packet_cb, nullptr);
	signal_handler_t *sh = obs_output_get_signal_handler(output);
	signal_handler_connect(sh, "file_changed", on_file_changed, nullptr);
	signal_handler_connect(sh, "stop", on_stop, nullptr);
	signal_handler_connect(sh, "stopping", on_stopping, nullptr);
	signal_handler_connect(sh, "starting", on_starting, nullptr);
	signal_handler_connect(sh, "pause", on_pause, nullptr);
	signal_handler_connect(sh, "unpause", on_unpause, nullptr);
	g_hooked = obs_output_get_weak_output(output);
}

bool supports_split(const char *id)
{
	return id && (strcmp(id, "ffmpeg_muxer") == 0 || strcmp(id, "mp4_output") == 0 || strcmp(id, "mov_output") == 0);
}

// Mirrors the frontend's GetFormatExt().
std::string format_extension(const char *container)
{
	const std::string c = container ? container : "";
	if (c == "fragmented_mp4" || c == "hybrid_mp4")
		return "mp4";
	if (c == "fragmented_mov" || c == "hybrid_mov")
		return "mov";
	if (c == "hls")
		return "m3u8";
	if (c == "mpegts")
		return "ts";
	return c;
}

// The frontend only passes the settings needed for file splitting when the
// user enabled OBS's own splitting. Supply them ourselves so a split can
// always be requested, with later segments going into the session folder;
// when the user did enable it, the frontend overwrites these right before
// starting, using the (redirected) recording path.
void apply_split_settings(obs_output_t *output, const std::string &session_dir)
{
	obs_data_t *s = obs_data_create();
	obs_data_set_bool(s, "split_file", true);
	obs_data_set_int(s, "max_time_sec", 0);
	obs_data_set_int(s, "max_size_mb", 0);

	config_t *profile = obs_frontend_get_profile_config();
	if (profile) {
		const char *mode = config_get_string(profile, "Output", "Mode");
		const bool adv = mode && astrcmpi(mode, "Advanced") == 0;
		const char *section = adv ? "AdvOut" : "SimpleOutput";
		const char *container = config_get_string(profile, section, "RecFormat2");
		const char *name_format = config_get_string(profile, "Output", "FilenameFormatting");
		const bool no_space =
			config_get_bool(profile, section, adv ? "RecFileNameWithoutSpace" : "FileNameWithoutSpace");
		const bool overwrite = config_get_bool(profile, "Output", "OverwriteIfExists");

		obs_data_set_string(s, "directory", session_dir.c_str());
		obs_data_set_string(s, "format", name_format ? name_format : "%CCYY-%MM-%DD %hh-%mm-%ss");
		obs_data_set_string(s, "extension", format_extension(container).c_str());
		obs_data_set_bool(s, "allow_spaces", !no_space);
		obs_data_set_bool(s, "allow_overwrite", overwrite);
	}
	obs_output_update(output, s);
	obs_data_release(s);
}

struct PathRestore {
	std::string section;
	std::string key;
	std::string value;
	bool had_user_value;
	uint64_t set_ns;
};

std::mutex g_restore_mu;
std::unique_ptr<PathRestore> g_restore;

// Puts the user's recording path back. Safe to call at any time, from any
// thread, any number of times.
void restore_recording_path()
{
	std::unique_ptr<PathRestore> r;
	{
		std::lock_guard<std::mutex> lock(g_restore_mu);
		r.swap(g_restore);
	}
	if (!r)
		return;
	if (config_t *profile = obs_frontend_get_profile_config()) {
		if (r->had_user_value)
			config_set_string(profile, r->section.c_str(), r->key.c_str(), r->value.c_str());
		else
			config_remove_value(profile, r->section.c_str(), r->key.c_str());
	}
}

// Makes OBS write the recording straight into the session folder. The
// frontend reads its recording path from the profile right after announcing
// that recording is about to start, then starts the output, all in one
// synchronous call on the UI thread. The path is swapped for that read and
// put back as soon as the output reports that it is starting (still inside
// the same call), so the user's setting is never shown or saved changed.
// If the output fails to start, the tick callback restores it shortly after.
void redirect_recording_path(const std::string &session_dir)
{
	restore_recording_path();

	config_t *profile = obs_frontend_get_profile_config();
	if (!profile)
		return;
	const char *mode = config_get_string(profile, "Output", "Mode");
	const bool adv = mode && astrcmpi(mode, "Advanced") == 0;
	const char *section = adv ? "AdvOut" : "SimpleOutput";
	const char *key = adv ? "RecFilePath" : "FilePath";

	const char *current = config_get_string(profile, section, key);
	std::unique_ptr<PathRestore> r(new PathRestore{section, key, current ? current : "",
						       config_has_user_value(profile, section, key),
						       os_gettime_ns()});
	config_set_string(profile, section, key, session_dir.c_str());
	std::lock_guard<std::mutex> lock(g_restore_mu);
	g_restore = std::move(r);
}

void restore_if_overdue()
{
	bool overdue = false;
	{
		std::lock_guard<std::mutex> lock(g_restore_mu);
		overdue = g_restore && os_gettime_ns() - g_restore->set_ns > 3000000000ULL;
	}
	if (overdue)
		restore_recording_path();
}

void on_starting(void *, calldata_t *)
{
	restore_recording_path();
}

} // namespace

std::string recorder_session_dir()
{
	std::shared_ptr<Session> s = current_session();
	return s ? s->session_dir() : std::string();
}

bool recorder_arm(obs_output_t *output, const Config &cfg)
{
	if (!output || !g_initialized)
		return false;

	end_session(-3); // a previous session that never saw its stop signal

	const char *id = obs_output_get_id(output);
	if (!(obs_output_get_flags(output) & OBS_OUTPUT_ENCODED)) {
		LOG(LOG_WARNING,
		    "recording output '%s' is not supported (use the standard recording type, not Custom Output "
		    "(FFmpeg)); nothing will be captured",
		    id ? id : "?");
		return false;
	}
	if (!supports_split(id))
		LOG(LOG_WARNING, "recording output '%s' may not support file splitting", id ? id : "?");
	// Before OBS 33 the hybrid MP4 / MOV writer leaves the last video packet
	// out of every file it finishes, so each segment's video ends up one
	// frame short of its frame log.
	if (id && (strcmp(id, "mp4_output") == 0 || strcmp(id, "mov_output") == 0) &&
	    obs_get_version() < MAKE_SEMANTIC_VERSION(33, 0, 0))
		LOG(LOG_WARNING,
		    "this OBS version drops the last frame of every hybrid MP4 / MOV file; set the recording format to "
		    "MKV, or update OBS to 33 or newer");

	hook_output(output);

	auto session = std::make_shared<Session>(cfg, output);
	if (!session->start())
		return false;

	std::lock_guard<std::mutex> lock(g_mu);
	g_session = std::move(session);
	return true;
}

void recorder_on_recording_starting()
{
	const Config cfg = load_config();
	if (!cfg.enabled) {
		end_session(-3);
		return;
	}
	obs_output_t *output = obs_frontend_get_recording_output();
	if (!output) {
		LOG(LOG_WARNING, "no recording output available");
		return;
	}
	if (recorder_arm(output, cfg)) {
		const std::string dir = recorder_session_dir();
		apply_split_settings(output, dir);
		redirect_recording_path(dir);
	}
	obs_output_release(output);
}

void recorder_init()
{
	if (g_initialized)
		return;
	g_initialized = true;
	obs_add_tick_callback(tick_cb, nullptr);
}

void recorder_shutdown()
{
	if (!g_initialized)
		return;
	g_initialized = false;
	end_session(-1);
	unhook_output();
	restore_recording_path();
	obs_remove_tick_callback(tick_cb, nullptr);
}

} // namespace gamecap
