// Unit tests for the platform-independent core. Build and run with
// tests/run-core-tests.sh (any C++17 compiler).
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "../src/core/format.h"
#include "../src/core/input_state.h"
#include "../src/core/mac_keymap.h"
#include "../src/core/output_size.h"
#include "../src/core/upload_status.h"
#include "../src/core/session_writer.h"
#include "../src/core/util.h"

using namespace gamecap;
namespace fs = std::filesystem;

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond) \
	do { \
		g_checks++; \
		if (!(cond)) { \
			g_failures++; \
			printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
		} \
	} while (0)

#define CHECK_EQ(a, b) \
	do { \
		g_checks++; \
		const long long va = (long long)(a); \
		const long long vb = (long long)(b); \
		if (va != vb) { \
			g_failures++; \
			printf("  FAIL %s:%d: %s == %s (%lld vs %lld)\n", __FILE__, __LINE__, #a, #b, va, vb); \
		} \
	} while (0)

static const uint64_t kFrameNs = 16666666;
static const uint64_t kT0 = 1000000000000ULL; // arbitrary clock origin

static uint64_t frame_time(int64_t n)
{
	return kT0 + (uint64_t)n * kFrameNs;
}

static std::string temp_dir(const char *name)
{
	fs::path p = fs::temp_directory_path() / "gamecap-tests" / name;
	fs::remove_all(p);
	return p.string();
}

static std::string read_text(const std::string &path)
{
	std::ifstream f(path, std::ios::binary);
	std::stringstream ss;
	ss << f.rdbuf();
	return ss.str();
}

template<typename T> static std::vector<T> read_records(const std::string &path, uint32_t magic)
{
	std::vector<T> out;
	FILE *f = fopen(path.c_str(), "rb");
	if (!f) {
		CHECK(!"file missing");
		return out;
	}
	FileHeader h{};
	CHECK(fread(&h, sizeof(h), 1, f) == 1);
	CHECK_EQ(h.magic, magic);
	CHECK_EQ(h.version, kFormatVersion);
	CHECK_EQ(h.record_size, sizeof(T));
	T rec;
	while (fread(&rec, sizeof(rec), 1, f) == 1)
		out.push_back(rec);
	fclose(f);
	return out;
}

// Extracts an integer field from flat JSON; enough for these tests.
static long long json_int(const std::string &json, const char *key)
{
	const std::string needle = std::string("\"") + key + "\":";
	const size_t pos = json.find(needle);
	if (pos == std::string::npos)
		return -999999;
	return atoll(json.c_str() + pos + needle.size());
}

static Event ev(uint64_t t, uint16_t type, uint16_t flags, int32_t a = 0, int32_t b = 0)
{
	Event e{};
	e.t_ns = t;
	e.type = type;
	e.flags = flags;
	e.a = a;
	e.b = b;
	return e;
}

static SessionConfig config(const std::string &dir)
{
	SessionConfig cfg;
	cfg.session_dir = dir;
	cfg.session_id = "test-session";
	cfg.meta_json = "{\"session_id\":\"test-session\"}";
	cfg.threaded = false;
	return cfg;
}

static void test_input_state()
{
	printf("test_input_state\n");
	InputState s;
	std::vector<Event> snap;

	s.snapshot(5, snap);
	CHECK_EQ(snap.size(), 1);
	CHECK_EQ(snap[0].type, EV_FOCUS);
	CHECK_EQ(snap[0].flags, EVF_SNAPSHOT);

	s.apply(ev(10, EV_FOCUS, EVF_DOWN));
	s.apply(ev(11, EV_WINDOW, 0, 1920, 1080));
	s.apply(ev(12, EV_CURSOR, EVF_DOWN, 100, 200));
	s.apply(ev(13, EV_KEY, EVF_DOWN, 0x11, 'W'));
	s.apply(ev(14, EV_KEY, EVF_DOWN | EVF_E0, 0x1D, 0xA3)); // right ctrl
	s.apply(ev(15, EV_KEY, EVF_DOWN, 0x1D, 0xA2));          // left ctrl: distinct key
	s.apply(ev(16, EV_MOUSE_BUTTON, EVF_DOWN, MBTN_LEFT));
	s.apply(ev(17, EV_KEY, 0, 0x1D, 0xA2)); // left ctrl up
	CHECK_EQ(s.keys_down(), 2);

	snap.clear();
	s.snapshot(20, snap);
	// focus, window, cursor, 2 keys, 1 button
	CHECK_EQ(snap.size(), 6);
	for (const Event &e : snap) {
		CHECK(e.flags & EVF_SNAPSHOT);
		CHECK_EQ(e.t_ns, 20);
	}
	bool saw_rctrl = false;
	for (const Event &e : snap)
		if (e.type == EV_KEY && e.a == 0x1D)
			saw_rctrl = (e.flags & EVF_E0) != 0 && e.b == 0xA3;
	CHECK(saw_rctrl);

	// Losing focus releases everything.
	s.apply(ev(30, EV_FOCUS, 0));
	CHECK_EQ(s.keys_down(), 0);
	CHECK_EQ(s.buttons_down(), 0);
	snap.clear();
	s.snapshot(31, snap);
	CHECK_EQ(snap.size(), 1);
}

// Three segments; a key held across the first boundary; events pushed in
// small batches the way the live threads deliver them.
static void test_segments()
{
	printf("test_segments\n");
	const std::string dir = temp_dir("segments");
	SessionWriter w(config(dir));
	CHECK(w.start());

	// Input before the recording starts: focus + W held. Must not be
	// written, but must show up in the first snapshot.
	w.push_event(ev(frame_time(0) - 500, EV_FOCUS, EVF_DOWN));
	w.push_event(ev(frame_time(0) - 400, EV_KEY, EVF_DOWN, 0x11, 'W'));
	w.push_event(ev(frame_time(0) - 300, EV_KEY, EVF_DOWN, 0x1E, 'A'));
	w.push_event(ev(frame_time(0) - 200, EV_KEY, 0, 0x1E, 'A'));
	w.process();

	w.push_video_start("/videos/a.mkv", 1, 60);

	const int kGop = 30;        // keyframe every 30 frames
	const int kSegFrames = 120; // split every 120 frames
	const int kTotal = 300;     // 120 + 120 + 60
	for (int n = 0; n < kTotal; n++) {
		const bool key = n % kGop == 0;
		w.push_frame(n, frame_time(n), key, true);
		// One mouse move in the middle of every frame interval.
		w.push_event(ev(frame_time(n) + kFrameNs / 2, EV_MOUSE_MOVE, 0, 1, -1));
		if (n == 130) // released in segment 1
			w.push_event(ev(frame_time(n) + 1000, EV_KEY, 0, 0x11, 'W'));
		if (n > 0 && n % kSegFrames == 0) {
			// The split is announced a few packets after its keyframe.
			w.push_frame(n + 1, frame_time(n + 1), false, true);
			w.push_event(ev(frame_time(n + 1) + kFrameNs / 2, EV_MOUSE_MOVE, 0, 1, -1));
			w.push_split(n == 120 ? "/videos/b.mkv" : "/videos/c.mkv", n);
			n++;
		}
		if (n % 7 == 0)
			w.process();
	}
	w.finish(0);

	SessionWriter::Stats st = w.stats();
	CHECK_EQ(st.segments_closed, 3);
	CHECK_EQ(st.frames, kTotal);
	CHECK_EQ(st.late_events, 0);
	CHECK(!st.io_error);

	const int expect_frames[3] = {120, 120, 60};
	int64_t next_pts = 0;
	for (int s = 0; s < 3; s++) {
		char name[64];
		snprintf(name, sizeof(name), "seg_%05d", s);
		const std::string base = path_join(dir, name);
		const std::string json = read_text(base + ".json");
		CHECK_EQ(json_int(json, "index"), s);
		CHECK_EQ(json_int(json, "frame_count"), expect_frames[s]);
		CHECK_EQ(json_int(json, "first_pts"), next_pts);
		CHECK_EQ(json_int(json, "first_cts_ns"), frame_time(next_pts));
		CHECK_EQ(json_int(json, "late_events"), 0);
		CHECK(json.find(s == 2 ? "\"final\":true" : "\"final\":false") != std::string::npos);

		auto frames = read_records<FrameRecord>(base + ".frames", kFramesMagic);
		CHECK_EQ(frames.size(), expect_frames[s]);
		if (!frames.empty()) {
			CHECK_EQ(frames.front().pts, next_pts);
			CHECK(frames.front().flags & FRF_KEYFRAME);
			CHECK_EQ(frames.back().pts, next_pts + expect_frames[s] - 1);
		}

		auto events = read_records<Event>(base + ".events", kEventsMagic);
		CHECK_EQ(events.size(), json_int(json, "event_count"));
		const uint64_t start = frame_time(next_pts);
		const uint64_t end = (uint64_t)json_int(json, "end_cts_ns");
		CHECK_EQ(end, frame_time(next_pts + expect_frames[s]));

		// Leading snapshot: focus + held keys, stamped at the boundary.
		CHECK(events.size() >= 1);
		size_t i = 0;
		int snap_keys = 0;
		bool snap_focused = false;
		while (i < events.size() && (events[i].flags & EVF_SNAPSHOT)) {
			CHECK_EQ(events[i].t_ns, start);
			if (events[i].type == EV_FOCUS)
				snap_focused = (events[i].flags & EVF_DOWN) != 0;
			if (events[i].type == EV_KEY) {
				snap_keys++;
				CHECK_EQ(events[i].a, 0x11);
			}
			i++;
		}
		CHECK(snap_focused);
		CHECK_EQ(snap_keys, s <= 1 ? 1 : 0); // W held into segment 1, released there

		// Everything else lies inside [start, end), in order.
		int moves = 0;
		uint64_t prev = 0;
		for (; i < events.size(); i++) {
			CHECK(!(events[i].flags & EVF_SNAPSHOT));
			CHECK(events[i].t_ns >= start && events[i].t_ns < end);
			CHECK(events[i].t_ns >= prev);
			prev = events[i].t_ns;
			if (events[i].type == EV_MOUSE_MOVE)
				moves++;
		}
		CHECK_EQ(moves, expect_frames[s]);
		next_pts += expect_frames[s];
	}

	const std::string manifest = read_text(path_join(dir, "manifest.json"));
	CHECK_EQ(json_int(manifest, "segment_count"), 3);
	CHECK_EQ(json_int(manifest, "total_frames"), kTotal);
	CHECK(read_text(path_join(dir, "meta.json")).find("test-session") != std::string::npos);
}

// B-frames: packets arrive in decode order, and a packet that is displayed
// before the split keyframe but arrives after it stays in the old file.
static void test_reordered_split()
{
	printf("test_reordered_split\n");
	const std::string dir = temp_dir("reorder");
	SessionWriter w(config(dir));
	CHECK(w.start());
	w.push_video_start("/v/0.mkv", 1, 60);

	// decode order: 0(K) 2 1 4 3 6(K) 5 8 7
	const int order[] = {0, 2, 1, 4, 3, 6, 5, 8, 7};
	for (int pts : order)
		w.push_frame(pts, frame_time(pts), pts == 0 || pts == 6, true);
	w.push_split("/v/1.mkv", 6);
	w.finish(0);

	auto f0 = read_records<FrameRecord>(path_join(dir, "seg_00000.frames"), kFramesMagic);
	auto f1 = read_records<FrameRecord>(path_join(dir, "seg_00001.frames"), kFramesMagic);
	CHECK_EQ(f0.size(), 6); // 0..5, including 5 which arrived after the keyframe
	CHECK_EQ(f1.size(), 3); // 6, 8, 7
	bool has5 = false;
	for (const FrameRecord &f : f0) {
		CHECK(f.pts < 6);
		if (f.pts == 5)
			has5 = true;
	}
	CHECK(has5);
	if (!f1.empty())
		CHECK_EQ(f1.front().pts, 6);
	const std::string j1 = read_text(path_join(dir, "seg_00001.json"));
	CHECK_EQ(json_int(j1, "first_cts_ns"), frame_time(6));
}

// Packets without timing are extrapolated, both forwards and backwards.
static void test_untimed_frames()
{
	printf("test_untimed_frames\n");
	const std::string dir = temp_dir("untimed");
	SessionWriter w(config(dir));
	CHECK(w.start());
	w.push_video_start("/v/0.mkv", 1, 60);

	w.push_event(ev(frame_time(0) + 10, EV_FOCUS, EVF_DOWN));
	w.push_frame(0, 0, true, false); // first packet has no timing
	w.push_frame(1, 0, false, false);
	w.process();
	w.push_frame(2, frame_time(2), false, true); // back-fills 0 and 1
	w.push_frame(3, 0, false, false);            // forward estimate
	w.finish(0);

	auto f = read_records<FrameRecord>(path_join(dir, "seg_00000.frames"), kFramesMagic);
	CHECK_EQ(f.size(), 4);
	if (f.size() == 4) {
		for (int i = 0; i < 4; i++) {
			const long long diff = (long long)f[i].cts_ns - (long long)frame_time(i);
			CHECK(diff >= -2 && diff <= 2); // integer rounding only
		}
		CHECK(f[0].flags & FRF_ESTIMATED_TIME);
		CHECK(!(f[2].flags & FRF_ESTIMATED_TIME));
		CHECK(f[3].flags & FRF_ESTIMATED_TIME);
	}
	const std::string j = read_text(path_join(dir, "seg_00000.json"));
	CHECK_EQ(json_int(j, "estimated_frames"), 3);
	auto e = read_records<Event>(path_join(dir, "seg_00000.events"), kEventsMagic);
	// snapshot (unfocused) + the focus event
	CHECK_EQ(e.size(), 2);
}

// An event that shows up after its segment was closed is kept and counted.
static void test_late_event()
{
	printf("test_late_event\n");
	const std::string dir = temp_dir("late");
	SessionWriter w(config(dir));
	CHECK(w.start());
	w.push_video_start("/v/0.mkv", 1, 60);
	for (int n = 0; n <= 60; n++)
		w.push_frame(n, frame_time(n), n % 30 == 0, true);
	w.push_split("/v/1.mkv", 60);
	w.process();
	w.push_event(ev(frame_time(59), EV_MOUSE_MOVE, 0, 5, 5)); // belongs to segment 0
	w.finish(0);

	CHECK_EQ(w.stats().late_events, 1);
	const std::string j1 = read_text(path_join(dir, "seg_00001.json"));
	CHECK_EQ(json_int(j1, "late_events"), 1);
}

static void test_events_after_the_last_frame()
{
	printf("test_events_after_the_last_frame\n");
	const std::string dir = temp_dir("after-end");
	SessionWriter w(config(dir));
	CHECK(w.start());
	w.push_video_start("/v/0.mkv", 1, 60);
	for (int n = 0; n < 30; n++)
		w.push_frame(n, frame_time(n), n == 0, true);
	w.push_event(ev(frame_time(29) + 5, EV_MOUSE_MOVE, 0, 1, 1)); // during the last frame
	w.push_event(ev(frame_time(30), EV_MOUSE_MOVE, 0, 2, 2));     // the recording is over
	w.push_event(ev(frame_time(40), EV_LAG, 0, 3, 0));
	w.finish(0);

	const std::string j0 = read_text(path_join(dir, "seg_00000.json"));
	const long long end = json_int(j0, "end_cts_ns");
	CHECK_EQ(end, frame_time(30));
	const std::vector<Event> events = read_records<Event>(path_join(dir, "seg_00000.events"), kEventsMagic);
	CHECK_EQ(json_int(j0, "event_count"), events.size());
	int moves = 0;
	for (const Event &e : events) {
		CHECK((e.flags & EVF_SNAPSHOT) || (long long)e.t_ns < end);
		if (e.type == EV_MOUSE_MOVE)
			moves++;
	}
	CHECK_EQ(moves, 1);
}

static void test_empty_session()
{
	printf("test_empty_session\n");
	const std::string dir = temp_dir("empty");
	{
		SessionWriter w(config(dir));
		CHECK(w.start());
		CHECK(fs::exists(dir));
		w.push_event(ev(1, EV_FOCUS, EVF_DOWN));
		w.finish(0);
	}
	CHECK(!fs::exists(dir)); // nothing recorded: no leftovers
}

// Same flow as test_segments but through the background thread.
static void test_threaded()
{
	printf("test_threaded\n");
	const std::string dir = temp_dir("threaded");
	SessionConfig cfg = config(dir);
	cfg.threaded = true;
	SessionWriter w(cfg);
	CHECK(w.start());
	w.push_video_start("/v/0.mkv", 1, 60);
	for (int n = 0; n < 200; n++) {
		w.push_frame(n, frame_time(n), n % 50 == 0, true);
		w.push_event(ev(frame_time(n) + 100, EV_MOUSE_MOVE, 0, 1, 1));
		if (n == 100)
			w.push_split("/v/1.mkv", 100);
	}
	w.finish(0);
	CHECK_EQ(w.stats().segments_closed, 2);
	auto e0 = read_records<Event>(path_join(dir, "seg_00000.events"), kEventsMagic);
	auto e1 = read_records<Event>(path_join(dir, "seg_00001.events"), kEventsMagic);
	// 1 snapshot record each (unfocused) + 100 moves each
	CHECK_EQ(e0.size(), 101);
	CHECK_EQ(e1.size(), 101);
}

static void test_json_writer()
{
	printf("test_json_writer\n");
	JsonWriter j;
	j.begin_object();
	j.field("path", "C:\\a \"b\"\n");
	j.field("n", (int64_t)-5);
	j.field("ok", true);
	j.key("list").begin_array().value((int64_t)1).value((int64_t)2).end_array();
	j.key("obj").begin_object().field("x", 1.5).end_object();
	j.end_object();
	CHECK(j.str() == "{\"path\":\"C:\\\\a \\\"b\\\"\\n\",\"n\":-5,\"ok\":true,\"list\":[1,2],\"obj\":{\"x\":1.5}}");
}

static void test_mac_keymap()
{
	printf("test_mac_keymap\n");
	// W, left and right shift, right control, an arrow key.
	PcKey k = mac_key_to_pc(0x0D);
	CHECK(k.scan == 0x11 && !k.e0 && k.vk == 'W');
	k = mac_key_to_pc(0x38);
	CHECK(k.scan == 0x2A && !k.e0 && k.vk == 0x10);
	k = mac_key_to_pc(0x3C);
	CHECK(k.scan == 0x36 && !k.e0 && k.vk == 0x10);
	k = mac_key_to_pc(0x3E);
	CHECK(k.scan == 0x1D && k.e0 && k.vk == 0x11);
	k = mac_key_to_pc(0x7E);
	CHECK(k.scan == 0x48 && k.e0 && k.vk == 0x26);
	// Fn has no PC counterpart and must not collide with a real key.
	k = mac_key_to_pc(0x3F);
	CHECK(k.scan == 0x13F && !k.e0 && k.vk == 0);

	// Every key code maps to its own key identity (scan code + prefix).
	std::set<uint32_t> seen;
	for (uint16_t code = 0; code < 0x80; code++) {
		k = mac_key_to_pc(code);
		CHECK(seen.insert((uint32_t)k.scan | (k.e0 ? 0x10000u : 0u)).second);
	}
}

static void test_output_size()
{
	printf("test_output_size\n");
	auto is = [](PictureSize s, uint32_t w, uint32_t h) { return s.width == w && s.height == h; };
	CHECK(is(output_size_for(2560, 1440, 1080), 1920, 1080));
	CHECK(is(output_size_for(3840, 2160, 1080), 1920, 1080));
	CHECK(is(output_size_for(1920, 1080, 720), 1280, 720));
	// Other shapes keep their shape; the width lands on a multiple of 4.
	CHECK(is(output_size_for(3440, 1440, 1080), 2580, 1080));
	CHECK(is(output_size_for(1920, 1200, 1080), 1728, 1080));
	CHECK(is(output_size_for(1366, 768, 720), 1280, 720));
	// Never above the canvas.
	CHECK(is(output_size_for(1920, 1080, 1080), 1920, 1080));
	CHECK(is(output_size_for(1280, 720, 1080), 1280, 720));
	CHECK(is(output_size_for(1280, 720, 2160), 1280, 720));
	// Nothing to go by: the canvas as it is.
	CHECK(is(output_size_for(1920, 1080, 0), 1920, 1080));
	CHECK(is(output_size_for(0, 0, 1080), 0, 0));
}

static void test_upload_status()
{
	printf("test_upload_status\n");
	// The key itself, with a marker where a value goes.
	auto text = [](const char *key) { return std::string("<") + key + ":%1>"; };
	auto says = [&](const UploadReport &r, const char *want, bool ok) {
		const UploadStatusText got = describe_upload(r, text);
		if (got.text != want)
			printf("  got %s\n", got.text.c_str());
		return got.text == want && got.ok == ok;
	};
	UploadReport r;
	CHECK(says(r, "<Unknown:%1>", false));
	r.state = "no_server";
	CHECK(says(r, "<NoServer:%1>", true));

	r.state = "ok";
	CHECK(says(r, "<Ok:%1>", true));
	r.nickname = "ann"; // a server without tokens shows no name: nobody checked it
	CHECK(says(r, "<Ok:%1>", true));
	r.tokens_required = true;
	CHECK(says(r, "<OkAs:ann>", true));
	r.pending = 3;
	CHECK(says(r, "<OkAs:ann><Pending:3>", true));

	r.state = "rejected";
	r.message = "server returned 401: {...}";
	r.code = "token_unknown";
	CHECK(says(r, "<TokenUnknown:%1><Kept:3>", false));
	r.pending = 0;
	r.code = "token_required";
	CHECK(says(r, "<TokenRequired:%1>", false));
	r.code = "token_disabled";
	CHECK(says(r, "<TokenDisabled:%1>", false));
	r.code = "nickname_required";
	CHECK(says(r, "<NicknameRequired:%1>", false));
	r.code = "something new";
	CHECK(says(r, "<Refused:server returned 401: {...}>", false));

	r.state = "unreachable";
	r.message = "dial tcp: connection refused";
	r.pending = 1;
	CHECK(says(r, "<Unreachable:dial tcp: connection refused><Kept:1>", false));
	r.state = "error";
	CHECK(says(r, "<Error:dial tcp: connection refused><Kept:1>", false));

	auto says_update = [&](const UploadReport &rep, const char *want, bool ok) {
		const UploadStatusText got = describe_update(rep, "0.3.0", text);
		if (got.text != want)
			printf("  got %s\n", got.text.c_str());
		return got.text == want && got.ok == ok;
	};
	UploadReport u;
	CHECK(says_update(u, "v0.3.0", true));
	u.update_state = "ready";
	u.update_version = "0.4.0";
	CHECK(says_update(u, "v0.3.0 — <Ready:0.4.0>", true));
	u.update_state = "permission_denied";
	CHECK(says_update(u, "v0.3.0 — <PermissionDenied:0.4.0>", false));
}

int main()
{
	test_upload_status();
	test_output_size();
	test_mac_keymap();
	test_json_writer();
	test_input_state();
	test_segments();
	test_reordered_split();
	test_untimed_frames();
	test_late_event();
	test_events_after_the_last_frame();
	test_empty_session();
	test_threaded();
	printf("%d checks, %d failures\n", g_checks, g_failures);
	return g_failures ? 1 : 0;
}
