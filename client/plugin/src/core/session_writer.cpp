#include "session_writer.h"

#include <algorithm>
#include <chrono>
#include <cinttypes>

#include "util.h"

namespace gamecap {

namespace {

bool event_before(const Event &a, const Event &b)
{
	return a.t_ns < b.t_ns;
}

bool write_header(FILE *f, uint32_t magic, uint32_t record_size, uint32_t index)
{
	FileHeader h{magic, kFormatVersion, record_size, index};
	return fwrite(&h, sizeof(h), 1, f) == 1;
}

} // namespace

SessionWriter::SessionWriter(SessionConfig cfg) : cfg_(std::move(cfg)) {}

SessionWriter::~SessionWriter()
{
	if (started_ && !finished_)
		finish(-1);
}

bool SessionWriter::start()
{
	if (started_)
		return true;
	if (!make_dirs(cfg_.session_dir))
		return false;
	if (!cfg_.meta_json.empty() && !write_meta(cfg_.meta_json))
		return false;
	started_ = true;
	if (cfg_.threaded)
		thread_ = std::thread([this] { thread_main(); });
	return true;
}

bool SessionWriter::write_meta(const std::string &meta_json)
{
	std::lock_guard<std::mutex> lock(meta_mu_);
	return write_file_atomic(path_join(cfg_.session_dir, "meta.json"), meta_json);
}

void SessionWriter::push_event(const Event &e)
{
	std::lock_guard<std::mutex> lock(mu_);
	in_events_.push_back(e);
}

void SessionWriter::push_video_start(const std::string &video_path, int64_t timebase_num, int64_t timebase_den)
{
	OutItem item;
	item.kind = OutItem::VideoStart;
	item.path = video_path;
	item.timebase_num = timebase_num;
	item.timebase_den = timebase_den;
	std::lock_guard<std::mutex> lock(mu_);
	in_items_.push_back(std::move(item));
}

void SessionWriter::push_frame(int64_t pts, uint64_t cts_ns, bool keyframe, bool has_time)
{
	OutItem item;
	item.kind = OutItem::Frame;
	item.frame.pts = pts;
	item.frame.cts_ns = has_time ? cts_ns : 0;
	item.frame.flags = (keyframe ? (uint32_t)FRF_KEYFRAME : 0u) | (has_time ? 0u : (uint32_t)FRF_ESTIMATED_TIME);
	std::lock_guard<std::mutex> lock(mu_);
	in_items_.push_back(std::move(item));
}

void SessionWriter::push_split(const std::string &next_video_path, int64_t first_pts)
{
	OutItem item;
	item.kind = OutItem::Split;
	item.path = next_video_path;
	item.first_pts = first_pts;
	std::lock_guard<std::mutex> lock(mu_);
	in_items_.push_back(std::move(item));
}

void SessionWriter::finish(int stop_code)
{
	if (!started_ || finished_)
		return;
	finished_ = true;
	{
		OutItem item;
		item.kind = OutItem::End;
		item.stop_code = stop_code;
		std::lock_guard<std::mutex> lock(mu_);
		in_items_.push_back(std::move(item));
		wake_ = true;
	}
	cv_.notify_all();
	if (thread_.joinable())
		thread_.join();
	else
		process();
}

SessionWriter::Stats SessionWriter::stats()
{
	std::lock_guard<std::mutex> lock(mu_);
	return stats_;
}

void SessionWriter::thread_main()
{
	while (!done_) {
		{
			std::unique_lock<std::mutex> lock(mu_);
			cv_.wait_for(lock, std::chrono::milliseconds(100), [this] { return wake_; });
			wake_ = false;
		}
		process();
	}
}

void SessionWriter::process()
{
	if (done_)
		return;

	std::vector<Event> new_events;
	std::vector<OutItem> items;
	{
		std::lock_guard<std::mutex> lock(mu_);
		new_events.swap(in_events_);
		items.swap(in_items_);
	}

	if (!new_events.empty()) {
		// Events come from several threads, each in order; merge by time.
		std::stable_sort(new_events.begin(), new_events.end(), event_before);
		const size_t mid = events_.size();
		events_.insert(events_.end(), new_events.begin(), new_events.end());
		std::inplace_merge(events_.begin(), events_.begin() + (ptrdiff_t)mid, events_.end(), event_before);
	}

	for (const OutItem &item : items) {
		switch (item.kind) {
		case OutItem::VideoStart:
			first_video_path_ = item.path;
			if (item.timebase_num > 0 && item.timebase_den > 0) {
				timebase_num_ = item.timebase_num;
				timebase_den_ = item.timebase_den;
			}
			break;
		case OutItem::Frame:
			handle_frame(item);
			break;
		case OutItem::Split:
			handle_split(item);
			break;
		case OutItem::End:
			handle_end(item);
			break;
		}
		if (done_)
			break;
	}

	if (done_)
		return;

	if (seg_open_) {
		// A split always lands on a keyframe that has already been seen, so
		// everything older than the newest keyframe belongs to this segment.
		if (cur_.start_known && last_key_cts_ > cur_.first_cts)
			flush_events_before(last_key_cts_);
		if (cur_.frames_dirty)
			rewrite_frames_file();
		if (cur_.frames_f)
			fflush(cur_.frames_f);
		if (cur_.events_f)
			fflush(cur_.events_f);
	}
}

int64_t SessionWriter::ns_per_frame() const
{
	return timebase_num_ * 1000000000LL / timebase_den_;
}

uint64_t SessionWriter::estimate_cts(int64_t pts) const
{
	if (!have_timed_)
		return 0;
	const int64_t delta_ns = (pts - last_timed_pts_) * 1000000000LL / timebase_den_;
	const int64_t est = (int64_t)last_timed_cts_ + delta_ns;
	return est > 0 ? (uint64_t)est : 0;
}

std::string SessionWriter::seg_path(uint32_t index, const char *ext) const
{
	char name[40];
	snprintf(name, sizeof(name), "seg_%05u.%s", index, ext);
	return path_join(cfg_.session_dir, name);
}

void SessionWriter::open_segment(uint32_t index, const std::string &video_path, int64_t first_pts)
{
	cur_ = Segment{};
	cur_.index = index;
	cur_.video_path = video_path;
	cur_.first_pts = first_pts;
	cur_.frames_f = fopen_utf8(seg_path(index, "frames"), "wb");
	if (!cur_.frames_f || !write_header(cur_.frames_f, kFramesMagic, sizeof(FrameRecord), index)) {
		std::lock_guard<std::mutex> lock(mu_);
		stats_.io_error = true;
	}
	seg_open_ = true;
}

void SessionWriter::begin_events(uint64_t start_cts)
{
	cur_.first_cts = start_cts;
	cur_.start_known = true;

	if (cur_.index == 0) {
		// Input from before the first frame is not part of the recording, but
		// it decides what is held when the recording starts.
		size_t n = 0;
		while (n < events_.size() && events_[n].t_ns < start_cts) {
			state_.apply(events_[n]);
			n++;
		}
		events_.erase(events_.begin(), events_.begin() + (ptrdiff_t)n);
	}

	cur_.events_f = fopen_utf8(seg_path(cur_.index, "events"), "wb");
	if (!cur_.events_f || !write_header(cur_.events_f, kEventsMagic, sizeof(Event), cur_.index)) {
		std::lock_guard<std::mutex> lock(mu_);
		stats_.io_error = true;
	}

	std::vector<Event> snap;
	state_.snapshot(start_cts, snap);
	for (const Event &e : snap)
		write_event(e);
}

void SessionWriter::ensure_start_known()
{
	if (!seg_open_ || cur_.start_known)
		return;
	// No packet carried timing so far. Fall back to the oldest pending
	// event (or zero) so the segment is still well formed.
	uint64_t start = 0;
	for (const FrameRecord &f : cur_.frames) {
		if (f.cts_ns) {
			start = f.cts_ns;
			break;
		}
	}
	if (!start && !events_.empty())
		start = events_.front().t_ns;
	begin_events(start);
}

void SessionWriter::write_event(const Event &e)
{
	if (!cur_.events_f)
		return;
	if (fwrite(&e, sizeof(e), 1, cur_.events_f) != 1) {
		std::lock_guard<std::mutex> lock(mu_);
		stats_.io_error = true;
		return;
	}
	cur_.event_count++;
}

void SessionWriter::flush_events_before(uint64_t t_ns)
{
	if (!seg_open_ || !cur_.start_known)
		return;

	size_t n = 0;
	uint64_t written = 0;
	uint64_t late = 0;
	while (n < events_.size() && events_[n].t_ns < t_ns) {
		const Event &e = events_[n++];
		state_.apply(e);
		if (e.t_ns < cur_.first_cts) {
			if (cur_.index == 0)
				continue; // before the recording started
			// Arrived after its segment was closed; keep it rather than
			// lose it, and count it.
			late++;
		}
		write_event(e);
		written++;
	}
	if (n == 0)
		return;
	events_.erase(events_.begin(), events_.begin() + (ptrdiff_t)n);
	cur_.late_events += late;

	std::lock_guard<std::mutex> lock(mu_);
	stats_.events_written += written;
	stats_.late_events += late;
}

void SessionWriter::rewrite_frames_file()
{
	if (cur_.frames_f)
		fclose(cur_.frames_f);
	cur_.frames_f = fopen_utf8(seg_path(cur_.index, "frames"), "wb");
	bool ok = cur_.frames_f && write_header(cur_.frames_f, kFramesMagic, sizeof(FrameRecord), cur_.index);
	if (ok && !cur_.frames.empty())
		ok = fwrite(cur_.frames.data(), sizeof(FrameRecord), cur_.frames.size(), cur_.frames_f) ==
		     cur_.frames.size();
	if (!ok) {
		std::lock_guard<std::mutex> lock(mu_);
		stats_.io_error = true;
	}
	cur_.frames_dirty = false;
}

void SessionWriter::handle_frame(const OutItem &item)
{
	FrameRecord r = item.frame;

	if (!seg_open_)
		open_segment(0, first_video_path_, r.pts);

	if (!(r.flags & FRF_ESTIMATED_TIME)) {
		// Back-fill earlier packets that had no timing of their own.
		for (FrameRecord &f : cur_.frames) {
			if ((f.flags & FRF_ESTIMATED_TIME) && f.cts_ns == 0) {
				const int64_t delta_ns = (r.pts - f.pts) * 1000000000LL / timebase_den_;
				const int64_t est = (int64_t)r.cts_ns - delta_ns;
				f.cts_ns = est > 0 ? (uint64_t)est : 0;
				cur_.frames_dirty = true;
			}
		}
		have_timed_ = true;
		last_timed_pts_ = r.pts;
		last_timed_cts_ = r.cts_ns;
	} else {
		r.cts_ns = estimate_cts(r.pts);
	}

	cur_.frames.push_back(r);
	if (!cur_.frames_dirty && cur_.frames_f) {
		if (fwrite(&r, sizeof(r), 1, cur_.frames_f) != 1) {
			std::lock_guard<std::mutex> lock(mu_);
			stats_.io_error = true;
		}
	}
	total_frames_++;

	if (!cur_.start_known && cur_.frames.front().cts_ns != 0)
		begin_events(cur_.frames.front().cts_ns);

	if ((r.flags & FRF_KEYFRAME) && r.cts_ns > last_key_cts_)
		last_key_cts_ = r.cts_ns;

	std::lock_guard<std::mutex> lock(mu_);
	stats_.frames++;
	if (r.flags & FRF_ESTIMATED_TIME)
		stats_.estimated_frames++;
}

void SessionWriter::handle_split(const OutItem &item)
{
	if (!seg_open_) {
		// Split before any frame: the new file is simply the first one.
		first_video_path_ = item.path;
		return;
	}

	// Find the keyframe the new file starts with. It is recent, so search
	// from the back.
	ptrdiff_t key = -1;
	for (ptrdiff_t i = (ptrdiff_t)cur_.frames.size() - 1; i >= 0; i--) {
		if (cur_.frames[(size_t)i].pts == item.first_pts) {
			key = i;
			break;
		}
	}

	std::vector<FrameRecord> kept;
	std::vector<FrameRecord> moved;
	uint64_t boundary = 0;
	if (key < 0) {
		// Should not happen; keep every packet in the old segment and start
		// the new one just after its last frame.
		kept = cur_.frames;
		uint64_t last = 0;
		for (const FrameRecord &f : kept)
			last = std::max(last, f.cts_ns);
		boundary = last ? last + (uint64_t)ns_per_frame() : estimate_cts(item.first_pts);
	} else {
		// The muxer moves the keyframe and every later packet that is not
		// displayed before it into the new file.
		kept.assign(cur_.frames.begin(), cur_.frames.begin() + key);
		for (size_t i = (size_t)key; i < cur_.frames.size(); i++) {
			if (cur_.frames[i].pts >= item.first_pts)
				moved.push_back(cur_.frames[i]);
			else
				kept.push_back(cur_.frames[i]);
		}
		boundary = cur_.frames[(size_t)key].cts_ns;
		if (!boundary)
			boundary = estimate_cts(item.first_pts);
	}

	ensure_start_known();
	flush_events_before(boundary);

	cur_.frames.swap(kept);
	cur_.frames_dirty = true;
	close_segment(boundary, false);

	open_segment(cur_.index + 1, item.path, item.first_pts);
	cur_.frames.swap(moved);
	cur_.frames_dirty = true;
	rewrite_frames_file();
	begin_events(boundary);
}

void SessionWriter::handle_end(const OutItem &item)
{
	done_ = true;

	if (!seg_open_) {
		// Nothing was recorded.
		remove_tree(cfg_.session_dir);
		return;
	}

	ensure_start_known();

	uint64_t last = cur_.first_cts;
	for (const FrameRecord &f : cur_.frames)
		last = std::max(last, f.cts_ns);
	const uint64_t end = last + (uint64_t)ns_per_frame();
	// The recording ends with its last frame. What happens between that
	// frame and the moment the output reports that it stopped is no more
	// part of it than the input from before the first frame.
	flush_events_before(end);
	events_.clear();
	close_segment(end, true);
	write_manifest(item.stop_code);
}

void SessionWriter::close_segment(uint64_t end_cts, bool final)
{
	if (cur_.frames_dirty)
		rewrite_frames_file();
	if (cur_.frames_f) {
		fclose(cur_.frames_f);
		cur_.frames_f = nullptr;
	}
	if (cur_.events_f) {
		fclose(cur_.events_f);
		cur_.events_f = nullptr;
	}

	uint64_t estimated = 0;
	for (const FrameRecord &f : cur_.frames)
		if (f.flags & FRF_ESTIMATED_TIME)
			estimated++;

	JsonWriter j;
	j.begin_object();
	j.field("index", (int64_t)cur_.index);
	j.field("video_path", cur_.video_path);
	j.field("video_file", path_basename(cur_.video_path));
	j.field("frames_file", path_basename(seg_path(cur_.index, "frames")));
	j.field("events_file", path_basename(seg_path(cur_.index, "events")));
	j.field("first_pts", cur_.first_pts);
	j.field("first_frame", cur_.first_pts / timebase_num_);
	j.field("first_cts_ns", cur_.first_cts);
	j.field("end_cts_ns", end_cts);
	j.field("frame_count", (uint64_t)cur_.frames.size());
	j.field("estimated_frames", estimated);
	j.field("event_count", cur_.event_count);
	j.field("late_events", cur_.late_events);
	j.field("final", final);
	j.end_object();

	// Written last and atomically: its presence tells the uploader that the
	// segment's sidecar files are complete.
	if (!write_file_atomic(seg_path(cur_.index, "json"), j.str())) {
		std::lock_guard<std::mutex> lock(mu_);
		stats_.io_error = true;
	}
	segment_jsons_.push_back(j.str());
	seg_open_ = false;

	std::lock_guard<std::mutex> lock(mu_);
	stats_.segments_closed++;
}

void SessionWriter::write_manifest(int stop_code)
{
	JsonWriter j;
	j.begin_object();
	j.field("session_id", cfg_.session_id);
	j.field("format_version", (int64_t)kFormatVersion);
	j.field("stop_code", (int64_t)stop_code);
	j.field("segment_count", (uint64_t)segment_jsons_.size());
	j.field("total_frames", total_frames_);
	j.key("segments").begin_array();
	for (const std::string &s : segment_jsons_)
		j.raw(s);
	j.end_array();
	j.end_object();

	if (!write_file_atomic(path_join(cfg_.session_dir, "manifest.json"), j.str())) {
		std::lock_guard<std::mutex> lock(mu_);
		stats_.io_error = true;
	}
}

} // namespace gamecap
