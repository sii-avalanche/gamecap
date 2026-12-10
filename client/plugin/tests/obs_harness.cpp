// Headless integration test: drives the installed libobs (no OBS UI, no user
// profile) through a short recording with file splitting while the real
// plugin DLL is loaded, so the frame log and segment bookkeeping can be
// checked against the video files that OBS actually wrote.
//
// Windows: must run with the OBS "bin/64bit" directory as working directory;
// see run-obs-harness.ps1 / run-obs-harness.sh. macOS: obs_dir is the
// OBS.app; see run-obs-harness-mac.sh.
//
//   obs_harness <obs_dir> <plugin_dll> <plugin_data_dir> <work_dir>
//               <output_id> <extension> <record_seconds> <segment_seconds>
//               [encoder_id] [media_file]
//
// encoder_id defaults to obs_x264; NVENC encoders are run at CQP 23, the way
// OBS's simple output mode configures them, VideoToolbox ones with their
// defaults. With media_file, that video is played as the scene (1080p
// canvas) instead of a black frame.
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <thread>

#include <obs.h>
#include <util/platform.h>
#include <util/threading.h>

static os_event_t *g_stopped;

static void log_handler(int level, const char *fmt, va_list args, void *)
{
	if (level > LOG_INFO)
		return;
	char buf[2048];
	vsnprintf(buf, sizeof(buf), fmt, args);
	printf("[obs %d] %s\n", level, buf);
	fflush(stdout);
}

static void on_stop(void *, calldata_t *cd)
{
	printf("[harness] output stopped, code %lld\n", calldata_int(cd, "code"));
	os_event_signal(g_stopped);
}

static obs_module_t *load_module(const std::string &bin, const std::string &data)
{
	obs_module_t *module = nullptr;
	const int code = obs_open_module(&module, bin.c_str(), data.c_str());
	if (code != MODULE_SUCCESS || !module) {
		printf("[harness] failed to open %s (code %d)\n", bin.c_str(), code);
		return nullptr;
	}
	if (!obs_init_module(module)) {
		printf("[harness] failed to init %s\n", bin.c_str());
		return nullptr;
	}
	return module;
}

// Plays the uploader for the settings window: once settings with the test
// token have been saved, it reports, for exactly those settings, that the
// server does not know the token and two sessions are waiting.
static void fake_uploader(std::string config_path)
{
	for (int i = 0; i < 100; i++) {
		os_sleep_ms(50);
		obs_data_t *cfg = obs_data_create_from_json_file(config_path.c_str());
		if (!cfg)
			continue;
		const long long stamp = obs_data_get_int(cfg, "settings_stamp");
		const bool ours = strcmp(obs_data_get_string(cfg, "token"), "gc_harness") == 0;
		std::string dir = obs_data_get_string(cfg, "data_dir");
		obs_data_release(cfg);
		if (!stamp || !ours)
			continue;
		if (dir.empty())
			dir = config_path.substr(0, config_path.find_last_of("/\\"));
		obs_data_t *status = obs_data_create();
		obs_data_set_int(status, "updated_unix", (long long)time(nullptr));
		obs_data_set_string(status, "state", "rejected");
		obs_data_set_string(status, "code", "token_unknown");
		obs_data_set_string(status, "message", "server returned 401");
		obs_data_set_int(status, "pending_sessions", 2);
		obs_data_set_int(status, "settings_stamp", stamp);
		obs_data_save_json_safe(status, (dir + "/uploader_status.json").c_str(), "tmp", nullptr);
		obs_data_release(status);
		return;
	}
}

int main(int argc, char **argv)
{
	if (argc < 9) {
		printf("usage: obs_harness <obs_dir> <plugin_dll> <plugin_data_dir> <work_dir> <output_id> "
		       "<extension> <record_seconds> <segment_seconds>\n");
		return 2;
	}
	const std::string obs_dir = argv[1];
	const std::string plugin_dll = argv[2];
	const std::string plugin_data = argv[3];
	const std::string work_dir = argv[4];
	const char *output_id = argv[5];
	const std::string ext = argv[6];
	const int record_seconds = atoi(argv[7]);
	const int segment_seconds = atoi(argv[8]);
	const std::string encoder_id = argc > 9 && argv[9][0] ? argv[9] : "obs_x264";
	const std::string media_file = argc > 10 ? argv[10] : "";

#ifdef _WIN32
	// libobs restricts DLL lookup to the application directory, which for
	// this test is not the OBS directory; add it explicitly.
	std::string bin_dir = obs_dir + "/bin/64bit";
	for (char &c : bin_dir)
		if (c == '/')
			c = '\\';
	wchar_t wbin[MAX_PATH * 2] = {0};
	MultiByteToWideChar(CP_UTF8, 0, bin_dir.c_str(), -1, wbin, MAX_PATH * 2);
	AddDllDirectory(wbin);
	// Releases before 33 do not use that list; they find what a plugin
	// depends on along PATH.
	std::wstring path(32767, L'\0');
	path.resize(GetEnvironmentVariableW(L"PATH", &path[0], (DWORD)path.size()));
	SetEnvironmentVariableW(L"PATH", (std::wstring(wbin) + L";" + path).c_str());
	const std::string graphics_module = obs_dir + "/bin/64bit/libobs-d3d11.dll";
#else
	const std::string graphics_module = obs_dir + "/Contents/Frameworks/libobs-opengl.dylib";
#endif

	os_event_init(&g_stopped, OS_EVENT_TYPE_MANUAL);
	base_set_log_handler(log_handler, nullptr);

	const std::string config_dir = work_dir + "/obs-config";
	if (!obs_startup("en-US", config_dir.c_str(), nullptr)) {
		printf("[harness] obs_startup failed\n");
		return 1;
	}

	struct obs_video_info ovi = {};
	ovi.graphics_module = graphics_module.c_str();
	ovi.fps_num = 60;
	ovi.fps_den = 1;
	ovi.base_width = media_file.empty() ? 640 : 1920;
	ovi.base_height = media_file.empty() ? 360 : 1080;
	ovi.output_width = ovi.base_width;
	ovi.output_height = ovi.base_height;
	ovi.output_format = VIDEO_FORMAT_NV12;
	ovi.colorspace = VIDEO_CS_709;
	ovi.range = VIDEO_RANGE_PARTIAL;
	ovi.adapter = 0;
	ovi.gpu_conversion = true;
	ovi.scale_type = OBS_SCALE_BICUBIC;
	const int vr = obs_reset_video(&ovi);
	if (vr != OBS_VIDEO_SUCCESS) {
		printf("[harness] obs_reset_video failed: %d\n", vr);
		return 1;
	}
	struct obs_audio_info oai = {};
	oai.samples_per_sec = 48000;
	oai.speakers = SPEAKERS_STEREO;
	if (!obs_reset_audio(&oai)) {
		printf("[harness] obs_reset_audio failed\n");
		return 1;
	}

	for (const char *name : {"obs-ffmpeg", "obs-x264", "obs-outputs", "obs-nvenc", "mac-videotoolbox"}) {
		if (std::string(name) == "obs-nvenc" && encoder_id.find("nvenc") == std::string::npos)
			continue;
		if (std::string(name) == "mac-videotoolbox" && encoder_id.find("videotoolbox") == std::string::npos)
			continue;
#ifdef _WIN32
		// OBS 33 keeps each built-in plugin in core/<name>; earlier releases
		// have the DLLs in obs-plugins/64bit and the data under data/.
		std::string bin = obs_dir + "/core/" + name + "/" + name + ".dll";
		std::string data = obs_dir + "/core/" + name + "/data";
		if (!os_file_exists(bin.c_str())) {
			bin = obs_dir + "/obs-plugins/64bit/" + name + ".dll";
			data = obs_dir + "/data/obs-plugins/" + name;
		}
		if (!load_module(bin, data))
			return 1;
#else
		const std::string dir = obs_dir + "/Contents/PlugIns/" + name + ".plugin/Contents";
		if (!load_module(dir + "/MacOS/" + name, dir + "/Resources"))
			return 1;
#endif
	}
	obs_module_t *plugin = load_module(plugin_dll, plugin_data);
	if (!plugin)
		return 1;
	obs_post_load_modules();

	// The settings window is the properties of a hidden source; exercise
	// everything short of the dialog itself.
	{
		obs_source_t *ss = obs_source_create_private("gamecap_settings", "settings", nullptr);
		obs_properties_t *props = ss ? obs_source_properties(ss) : nullptr;
		bool ok = props && obs_properties_get(props, "segment_seconds") &&
			  obs_properties_get(props, "data_dir") && obs_properties_get(props, "server_url") &&
			  obs_properties_get(props, "token") && obs_properties_get(props, "nickname") &&
			  obs_properties_get(props, "upload_status");

		// "Save and check upload": the token typed into the window is
		// saved, and what the uploader then reports shows in the window.
		obs_property_t *check = props ? obs_properties_get(props, "check_upload") : nullptr;
		if (ok && check) {
			obs_data_t *typed = obs_source_get_settings(ss);
			obs_data_set_string(typed, "token", " gc_harness ");
			obs_data_set_string(typed, "nickname", "harness");
			char *config_path = obs_module_get_config_path(plugin, "config.json");
			std::thread uploader(fake_uploader, std::string(config_path));
			bfree(config_path);
			const bool rebuild = obs_property_button_clicked(check, ss);
			uploader.join();
			const std::string shown = obs_data_get_string(typed, "upload_status");
			obs_data_release(typed);
			printf("[harness] upload status: %s\n", shown.c_str());
			ok = rebuild && shown.find("does not know this token") != std::string::npos &&
			     shown.find("2 session") != std::string::npos;
		} else {
			ok = false;
		}
		obs_properties_destroy(props);
		obs_data_t *ns = obs_data_create();
		obs_data_set_int(ns, "segment_seconds", 30);
		obs_data_set_string(ns, "server_url", "http://example.test:8080");
		obs_data_set_string(ns, "target_exes", "Game.EXE; other.exe");
		if (ss)
			obs_source_update(ss, ns);
		obs_data_release(ns);
		obs_source_release(ss);
		printf("[harness] settings source %s\n", ok ? "ok" : "FAILED");
		if (!ok)
			return 1;
	}

	obs_source_t *media = nullptr;
	if (!media_file.empty()) {
		obs_data_t *ms = obs_data_create();
		obs_data_set_bool(ms, "is_local_file", true);
		obs_data_set_string(ms, "local_file", media_file.c_str());
		obs_data_set_bool(ms, "looping", false);
		media = obs_source_create("ffmpeg_source", "harness_media", ms, nullptr);
		obs_data_release(ms);
		if (!media) {
			printf("[harness] failed to create the media source\n");
			return 1;
		}
		obs_set_output_source(0, media);
	}

	obs_data_t *vs = obs_data_create();
	if (encoder_id == "obs_x264") {
		obs_data_set_string(vs, "rate_control", "CRF");
		obs_data_set_int(vs, "crf", 30);
		obs_data_set_int(vs, "keyint_sec", 1);
		obs_data_set_string(vs, "preset", "veryfast"); // keeps B-frames, so packets are reordered
	} else if (encoder_id.find("videotoolbox") != std::string::npos) {
		obs_data_set_int(vs, "keyint_sec", 1);
		obs_data_set_bool(vs, "bframes", true); // so packets are reordered here too
	} else {
		obs_data_set_string(vs, "rate_control", "CQP");
		obs_data_set_int(vs, "cqp", 23);
		obs_data_set_string(vs, "profile", encoder_id.find("h264") != std::string::npos ? "high" : "main");
	}
	obs_encoder_t *venc = obs_video_encoder_create(encoder_id.c_str(), "harness_video", vs, nullptr);
	obs_data_release(vs);
	obs_encoder_t *aenc = obs_audio_encoder_create("ffmpeg_aac", "harness_audio", nullptr, 0, nullptr);
	if (!venc || !aenc) {
		printf("[harness] failed to create encoders\n");
		return 1;
	}
	obs_encoder_set_video(venc, obs_get_video());
	obs_encoder_set_audio(aenc, obs_get_audio());

	// What the OBS frontend would pass for a recording.
	const std::string video_dir = work_dir + "/video";
	obs_data_t *os = obs_data_create();
	obs_data_set_string(os, "path", (video_dir + "/first." + ext).c_str());
	obs_data_set_string(os, "directory", video_dir.c_str());
	obs_data_set_string(os, "format", "seg %CCYY-%MM-%DD %hh-%mm-%ss");
	obs_data_set_string(os, "extension", ext.c_str());
	obs_data_set_bool(os, "allow_spaces", true);
	obs_data_set_bool(os, "split_file", true);
	obs_data_set_int(os, "max_time_sec", 0);
	obs_data_set_int(os, "max_size_mb", 0);
	obs_output_t *output = obs_output_create(output_id, "harness_rec", os, nullptr);
	obs_data_release(os);
	if (!output) {
		printf("[harness] failed to create output %s\n", output_id);
		return 1;
	}
	obs_output_set_video_encoder(output, venc);
	obs_output_set_audio_encoder(output, aenc, 0);
	signal_handler_connect(obs_output_get_signal_handler(output), "stop", on_stop, nullptr);

	typedef bool (*arm_fn)(obs_output_t *, const char *, int);
	arm_fn arm = (arm_fn)os_dlsym(obs_get_module_lib(plugin), "gamecap_test_arm");
	if (!arm || !arm(output, (work_dir + "/data").c_str(), segment_seconds)) {
		printf("[harness] gamecap_test_arm failed\n");
		return 1;
	}

	// The plugin makes OBS record into the session folder; do what the
	// frontend does after that redirection.
	typedef size_t (*dir_fn)(char *, size_t);
	dir_fn session_dir_fn = (dir_fn)os_dlsym(obs_get_module_lib(plugin), "gamecap_test_session_dir");
	char session_dir[1024] = {0};
	if (!session_dir_fn || !session_dir_fn(session_dir, sizeof(session_dir))) {
		printf("[harness] no session directory\n");
		return 1;
	}
	obs_data_t *redirect = obs_data_create();
	obs_data_set_string(redirect, "path", (std::string(session_dir) + "/first." + ext).c_str());
	obs_data_set_string(redirect, "directory", session_dir);
	obs_output_update(output, redirect);
	obs_data_release(redirect);
	if (!obs_output_start(output)) {
		const char *err = obs_output_get_last_error(output);
		printf("[harness] obs_output_start failed: %s\n", err ? err : "(no message)");
		return 1;
	}
	printf("[harness] recording for %d s\n", record_seconds);
	os_sleep_ms((uint32_t)record_seconds * 1000);

	obs_output_stop(output);
	if (os_event_timedwait(g_stopped, 20000) != 0)
		printf("[harness] timed out waiting for the output to stop\n");

	if (media) {
		obs_set_output_source(0, nullptr);
		obs_source_release(media);
	}
	obs_output_release(output);
	obs_encoder_release(venc);
	obs_encoder_release(aenc);
	obs_shutdown();
	printf("[harness] done\n");
	return 0;
}
