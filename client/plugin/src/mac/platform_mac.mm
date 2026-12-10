#include "../obs/platform.h"

#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>

#include <dlfcn.h>
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <thread>

#include <obs-frontend-api.h>
#include <obs-module.h>

#include "../core/util.h"

extern char **environ;

#define LOG(level, fmt, ...) blog(level, "[gamecap] " fmt, ##__VA_ARGS__)
#define T(key) obs_module_text("Gamecap.Settings." key)

namespace gamecap {
namespace platform {

namespace {

// The macOS Screen Capture source and the values of its "type" setting.
const char *kScreenCaptureId = "screen_capture";
const int kTypeWindow = 1;
const int kTypeApplication = 2;

std::string utf8(NSString *s)
{
	const char *c = s ? [s UTF8String] : nullptr;
	return c ? c : "";
}

std::string lower(NSString *s)
{
	return utf8([s lowercaseString]);
}

App describe(NSRunningApplication *app)
{
	App out;
	out.exe = lower([[app executableURL] lastPathComponent]);
	out.cls = utf8([app bundleIdentifier]);
	out.title = utf8([app localizedName]);
	out.id = out.cls.empty() ? out.exe : lower([app bundleIdentifier]);
	return out;
}

NSRunningApplication *find_running(const std::string &id)
{
	for (NSRunningApplication *app in [[NSWorkspace sharedWorkspace] runningApplications]) {
		const App a = describe(app);
		if (!id.empty() && (a.id == id || a.exe == id))
			return app;
	}
	return nil;
}

CGRect window_bounds(CGWindowID window)
{
	CGRect bounds = CGRectZero;
	const CGWindowID ids[1] = {window};
	CFArrayRef query = CFArrayCreate(kCFAllocatorDefault, (const void **)ids, 1, nullptr);
	CFArrayRef info = CGWindowListCreateDescriptionFromArray(query);
	if (info && CFArrayGetCount(info) > 0) {
		CFDictionaryRef entry = (CFDictionaryRef)CFArrayGetValueAtIndex(info, 0);
		CFDictionaryRef rect = (CFDictionaryRef)CFDictionaryGetValue(entry, kCGWindowBounds);
		if (rect)
			CGRectMakeWithDictionaryRepresentation(rect, &bounds);
	}
	if (info)
		CFRelease(info);
	CFRelease(query);
	return bounds;
}

CGDirectDisplayID display_from_uuid(const char *uuid)
{
	if (!uuid || !*uuid)
		return CGMainDisplayID();
	CFStringRef text = CFStringCreateWithCString(kCFAllocatorDefault, uuid, kCFStringEncodingUTF8);
	CFUUIDRef ref = text ? CFUUIDCreateFromString(kCFAllocatorDefault, text) : nullptr;
	const CGDirectDisplayID display = ref ? CGDisplayGetDisplayIDFromUUID(ref) : kCGNullDirectDisplay;
	if (ref)
		CFRelease(ref);
	if (text)
		CFRelease(text);
	return display != kCGNullDirectDisplay ? display : CGMainDisplayID();
}

std::string display_uuid(CGDirectDisplayID display)
{
	CFUUIDRef ref = CGDisplayCreateUUIDFromDisplayID(display);
	if (!ref)
		return {};
	CFStringRef text = CFUUIDCreateString(kCFAllocatorDefault, ref);
	char buf[64] = {0};
	if (text)
		CFStringGetCString(text, buf, sizeof(buf), kCFStringEncodingUTF8);
	if (text)
		CFRelease(text);
	CFRelease(ref);
	return buf;
}

// The display that shows most of the program's largest window, or the main
// display when it has none on screen.
CGDirectDisplayID display_of(pid_t pid)
{
	CGRect best = CGRectZero;
	CFArrayRef windows = CGWindowListCopyWindowInfo(
		kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements, kCGNullWindowID);
	if (windows) {
		for (CFIndex i = 0; i < CFArrayGetCount(windows); i++) {
			CFDictionaryRef entry = (CFDictionaryRef)CFArrayGetValueAtIndex(windows, i);
			int owner = 0, layer = 0;
			CFNumberRef n = (CFNumberRef)CFDictionaryGetValue(entry, kCGWindowOwnerPID);
			if (n)
				CFNumberGetValue(n, kCFNumberIntType, &owner);
			n = (CFNumberRef)CFDictionaryGetValue(entry, kCGWindowLayer);
			if (n)
				CFNumberGetValue(n, kCFNumberIntType, &layer);
			CGRect r = CGRectZero;
			CFDictionaryRef rect = (CFDictionaryRef)CFDictionaryGetValue(entry, kCGWindowBounds);
			if (owner != pid || layer != 0 || !rect || !CGRectMakeWithDictionaryRepresentation(rect, &r))
				continue;
			if (r.size.width * r.size.height > best.size.width * best.size.height)
				best = r;
		}
		CFRelease(windows);
	}
	if (CGRectIsEmpty(best))
		return CGMainDisplayID();
	CGDirectDisplayID display = CGMainDisplayID();
	uint32_t count = 0;
	CGGetDisplaysWithRect(best, 1, &display, &count);
	return count ? display : CGMainDisplayID();
}

struct FindSource {
	const char *id;
	obs_source_t *found;
};

bool find_source_by_id(obs_scene_t *, obs_sceneitem_t *item, void *param)
{
	FindSource *find = static_cast<FindSource *>(param);
	obs_source_t *source = obs_sceneitem_get_source(item);
	const char *id = obs_source_get_unversioned_id(source);
	if (id && strcmp(id, find->id) == 0) {
		find->found = source;
		return false; // first one wins
	}
	return true;
}

// Whether ScreenCaptureKit offers a program with this bundle identifier for
// capture: 1 yes, 0 no, -1 could not tell.
int offered_for_capture(const std::string &bundle, bool on_screen_only)
{
	if (@available(macOS 12.3, *)) {
		auto result = std::make_shared<std::atomic<int>>(-1);
		NSString *wanted = [NSString stringWithUTF8String:bundle.c_str()];
		dispatch_semaphore_t done = dispatch_semaphore_create(0);
		[SCShareableContent
			getShareableContentExcludingDesktopWindows:YES
					       onScreenWindowsOnly:on_screen_only
						 completionHandler:^(SCShareableContent *content, NSError *) {
							 if (content) {
								 int found = 0;
								 for (SCRunningApplication *app in content.applications)
									 if ([app.bundleIdentifier isEqualToString:wanted])
										 found = 1;
								 result->store(found);
							 }
							 dispatch_semaphore_signal(done);
						 }];
		dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(3 * NSEC_PER_SEC)));
		return result->load();
	}
	return -1;
}

// Settings that make a Screen Capture source capture one application.
obs_data_t *application_capture_settings(NSRunningApplication *app)
{
	obs_data_t *s = obs_data_create();
	obs_data_set_int(s, "type", kTypeApplication);
	obs_data_set_string(s, "application", utf8([app bundleIdentifier]).c_str());
	obs_data_set_string(s, "display_uuid", display_uuid(display_of([app processIdentifier])).c_str());
	// Without this the source only knows the programs that had a window on
	// screen when it looked. A full-screen game takes its window off the
	// screen whenever it is not in front, which is exactly when the user is
	// in OBS; the source then captures nothing but the cursor.
	obs_data_set_bool(s, "show_hidden_windows", true);
	return s;
}

// Points an existing Screen Capture source at the application.
//
// The source remembers the programs it can capture from when it last
// looked, and matches the application against that list only when its
// capture is (re)started; a game that was started, restarted or hidden since
// then is not found. Its properties refresh the list when the capture method
// changes, and its capture restarts when the application setting changes,
// so: clear the application, refresh the list, set the application.
void retarget(obs_source_t *source, obs_data_t *settings)
{
	obs_data_t *clear = obs_data_create();
	obs_data_set_string(clear, "application", "");
	obs_data_set_bool(clear, "show_hidden_windows", true);
	obs_source_update(source, clear);
	obs_data_release(clear);

	obs_properties_t *props = obs_source_properties(source);
	obs_property_t *type = props ? obs_properties_get(props, "type") : nullptr;
	if (type) {
		obs_data_t *current = obs_source_get_settings(source);
		obs_property_modified(type, current);
		obs_data_release(current);
	}
	if (props)
		obs_properties_destroy(props);

	obs_source_update(source, settings);
}

// Says in the log whether the capture can find the application, which is
// otherwise only visible as a black picture.
void log_capture_availability(const std::string &bundle)
{
	const int any = offered_for_capture(bundle, false);
	if (any == 1) {
		LOG(LOG_INFO, "'%s' is available for screen capture", bundle.c_str());
	} else if (any == 0) {
		LOG(LOG_WARNING,
		    "macOS does not offer '%s' for screen capture, so its picture cannot be recorded this way; add a "
		    "macOS Screen Capture source for the display or the window by hand",
		    bundle.c_str());
	} else {
		LOG(LOG_WARNING, "could not ask macOS which programs can be captured; check that OBS has the Screen "
				 "Recording permission");
	}
}

bool region_of_source(void *param, obs_source_t *source)
{
	Region *region = static_cast<Region *>(param);
	const char *id = obs_source_get_unversioned_id(source);
	if (!id || strcmp(id, kScreenCaptureId) != 0 || !obs_source_active(source))
		return true;

	obs_data_t *s = obs_source_get_settings(source);
	CGRect r = CGRectZero;
	if (obs_data_get_int(s, "type") == kTypeWindow)
		r = window_bounds((CGWindowID)obs_data_get_int(s, "window"));
	if (CGRectIsEmpty(r))
		r = CGDisplayBounds(display_from_uuid(obs_data_get_string(s, "display_uuid")));
	obs_data_release(s);
	*region = Region{r.origin.x, r.origin.y, r.size.width, r.size.height};
	return false; // the first active capture source decides
}

std::string plugin_binary_dir()
{
	Dl_info info;
	if (!dladdr((const void *)&plugin_binary_dir, &info) || !info.dli_fname)
		return {};
	const std::string path = info.dli_fname;
	const size_t slash = path.find_last_of('/');
	return slash == std::string::npos ? std::string() : path.substr(0, slash);
}

std::string preference(CFStringRef key, CFStringRef domain)
{
	std::string out;
	CFPropertyListRef value = CFPreferencesCopyValue(key, domain, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
	if (!value)
		return out;
	if (CFGetTypeID(value) == CFStringGetTypeID()) {
		char buf[256] = {0};
		if (CFStringGetCString((CFStringRef)value, buf, sizeof(buf), kCFStringEncodingUTF8))
			out = buf;
	} else if (CFGetTypeID(value) == CFNumberGetTypeID()) {
		double number = 0;
		CFNumberGetValue((CFNumberRef)value, kCFNumberDoubleType, &number);
		char buf[32];
		snprintf(buf, sizeof(buf), "%g", number);
		out = buf;
	}
	CFRelease(value);
	return out;
}

} // namespace

const char *name()
{
	return "macos";
}

int64_t process_id()
{
	return (int64_t)getpid();
}

void write_input_meta(JsonWriter &j)
{
	// Read from the preferences rather than through the input source API,
	// which may only be used on the main thread.
	const std::string scaling = preference(CFSTR("com.apple.mouse.scaling"), kCFPreferencesAnyApplication);
	const std::string layout =
		preference(CFSTR("AppleCurrentKeyboardLayoutInputSourceID"), CFSTR("com.apple.HIToolbox"));
	const double speed = scaling.empty() ? 0.0 : atof(scaling.c_str());
	// The "tracking speed" slider; a negative value means acceleration is
	// off. Raw mouse counts are recorded either way.
	j.field("mouse_speed", speed);
	j.field("mouse_acceleration", scaling.empty() || speed >= 0);
	j.field("keyboard_layout", layout);
	j.field("game_sensitivity", ""); // not readable; fill in by hand if needed
}

std::vector<App> captured_apps(const Config &cfg)
{
	std::vector<App> out;
	@autoreleasepool {
		for (const std::string &id : cfg.target_exes)
			if (NSRunningApplication *app = find_running(id))
				out.push_back(describe(app));
	}
	return out;
}

std::vector<App> list_apps()
{
	std::vector<App> out;
	@autoreleasepool {
		const pid_t self = getpid();
		for (NSRunningApplication *app in [[NSWorkspace sharedWorkspace] runningApplications]) {
			// Programs with a Dock icon, the kind a user thinks of as running.
			if ([app activationPolicy] != NSApplicationActivationPolicyRegular || [app processIdentifier] == self)
				continue;
			const App a = describe(app);
			if (a.id.empty())
				continue;
			bool known = false;
			for (const App &seen : out)
				known = known || seen.id == a.id;
			if (!known)
				out.push_back(a);
		}
	}
	return out;
}

void point_capture_at(const std::string &id, bool game_audio_only)
{
	@autoreleasepool {
		NSRunningApplication *app = find_running(id);
		if (!app) {
			LOG(LOG_INFO, "'%s' is not running; the capture source was left unchanged", id.c_str());
			return;
		}
		const std::string bundle = utf8([app bundleIdentifier]);
		if (bundle.empty()) {
			LOG(LOG_WARNING,
			    "'%s' has no bundle identifier, so it cannot be captured as an application; add a macOS "
			    "Screen Capture source for its window by hand",
			    id.c_str());
			return;
		}

		obs_source_t *scene_source = obs_frontend_get_current_scene();
		obs_scene_t *scene = scene_source ? obs_scene_from_source(scene_source) : nullptr;
		if (!scene) {
			obs_source_release(scene_source);
			return;
		}

		// Capture by application rather than by window: a window capture is
		// bound to one window id and loses the game when it is restarted.
		// The picture is the whole display with only this program's
		// windows on it.
		obs_data_t *s = application_capture_settings(app);

		FindSource find = {kScreenCaptureId, nullptr};
		obs_scene_enum_items(scene, find_source_by_id, &find);
		if (find.found) {
			retarget(find.found, s);
			obs_source_set_muted(find.found, false);
			LOG(LOG_INFO, "Screen Capture source '%s' now captures %s", obs_source_get_name(find.found),
			    bundle.c_str());
		} else {
			obs_data_set_bool(s, "show_cursor", true);
			obs_source_t *source = obs_source_create(kScreenCaptureId, T("CaptureSourceName"), s, nullptr);
			if (source) {
				obs_sceneitem_t *item = obs_scene_add(scene, source);
				struct obs_video_info ovi = {};
				if (item && obs_get_video_info(&ovi)) {
					// Fill the canvas whatever resolution the display has.
					struct vec2 bounds;
					vec2_set(&bounds, (float)ovi.base_width, (float)ovi.base_height);
					obs_sceneitem_set_bounds_type(item, OBS_BOUNDS_SCALE_INNER);
					obs_sceneitem_set_bounds(item, &bounds);
				}
				LOG(LOG_INFO, "added a Screen Capture source for %s to the current scene", bundle.c_str());
				obs_source_release(source);
			} else {
				LOG(LOG_WARNING, "could not create a macOS Screen Capture source");
			}
		}
		obs_data_release(s);
		log_capture_availability(bundle);

		// The capture source carries the program's own sound. Mute the
		// global desktop / microphone devices so nothing else is recorded;
		// these are ordinary mixer mutes the user can undo at any time.
		if (game_audio_only) {
			for (uint32_t channel = 1; channel <= 6; channel++) {
				obs_source_t *global = obs_get_output_source(channel);
				if (global && !obs_source_muted(global)) {
					obs_source_set_muted(global, true);
					LOG(LOG_INFO, "muted '%s'", obs_source_get_name(global));
				}
				obs_source_release(global);
			}
			LOG(LOG_INFO, "audio is captured from %s only", bundle.c_str());
		}
		obs_source_release(scene_source);
	}
}

namespace {

bool collect_application_captures(void *param, obs_source_t *source)
{
	auto *found = static_cast<std::vector<obs_source_t *> *>(param);
	const char *id = obs_source_get_unversioned_id(source);
	if (id && strcmp(id, kScreenCaptureId) == 0 && obs_source_active(source))
		if (obs_source_t *ref = obs_source_get_ref(source))
			found->push_back(ref);
	return true;
}

} // namespace

void refresh_capture(const Config &cfg)
{
	@autoreleasepool {
		// Collect first: restarting a capture from inside the enumeration
		// would run it under the lock on the list of sources.
		std::vector<obs_source_t *> sources;
		obs_enum_sources(collect_application_captures, &sources);

		int restarted = 0;
		for (obs_source_t *source : sources) {
			obs_data_t *current = obs_source_get_settings(source);
			const bool by_application = obs_data_get_int(current, "type") == kTypeApplication;
			const std::string bundle = obs_data_get_string(current, "application");
			obs_data_release(current);

			// Only sources that show a game chosen in the settings.
			NSRunningApplication *app = nil;
			if (by_application && !bundle.empty()) {
				for (const std::string &target : cfg.target_exes) {
					NSRunningApplication *candidate = find_running(target);
					if (candidate && utf8([candidate bundleIdentifier]) == bundle)
						app = candidate;
				}
			}
			if (app) {
				obs_data_t *s = application_capture_settings(app);
				retarget(source, s);
				obs_data_release(s);
				restarted++;
			}
			obs_source_release(source);
		}
		if (restarted)
			LOG(LOG_INFO, "restarted %d Screen Capture source(s) so they find the game as it runs now",
			    restarted);
	}
}

bool input_allowed()
{
	return CGPreflightListenEventAccess();
}

void request_input_access()
{
	if (!CGPreflightListenEventAccess())
		CGRequestListenEventAccess();
}

void launch_uploader(const Config &cfg)
{
	const std::string dir = plugin_binary_dir();
	const std::string exe = dir + "/gamecap-uploader";
	if (dir.empty() || access(exe.c_str(), X_OK) != 0) {
		LOG(LOG_INFO, "uploader not installed next to the plugin; sessions stay local");
		return;
	}

	// The uploader is a separate process so that network trouble can never
	// affect a recording. It keeps running after OBS exits until its queue
	// is drained; a second instance exits immediately.
	const std::string parent = std::to_string((long long)getpid());
	const char *argv[] = {exe.c_str(), "--config", cfg.config_path.c_str(), "--parent-pid", parent.c_str(), nullptr};
	posix_spawn_file_actions_t actions;
	posix_spawn_file_actions_init(&actions);
	posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
	posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
	posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
	posix_spawnattr_t attr;
	posix_spawnattr_init(&attr);
	// Its own process group, so it is not taken down with OBS, and none of
	// OBS's open files.
	posix_spawnattr_setpgroup(&attr, 0);
	posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_CLOEXEC_DEFAULT);

	pid_t pid = 0;
	const int err = posix_spawn(&pid, exe.c_str(), &actions, &attr, const_cast<char *const *>(argv), environ);
	posix_spawnattr_destroy(&attr);
	posix_spawn_file_actions_destroy(&actions);
	if (err != 0) {
		LOG(LOG_WARNING, "failed to start the uploader: %s", strerror(err));
		return;
	}
	LOG(LOG_INFO, "uploader started (pid %d)", (int)pid);
	// Collect it if it exits while OBS is still running.
	std::thread([pid] {
		int status = 0;
		while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
		}
	}).detach();
}

void open_folder(const std::string &path)
{
	@autoreleasepool {
		NSString *p = [NSString stringWithUTF8String:path.c_str()];
		if (p)
			[[NSWorkspace sharedWorkspace] openURL:[NSURL fileURLWithPath:p isDirectory:YES]];
	}
}

Region capture_region()
{
	const CGRect main = CGDisplayBounds(CGMainDisplayID());
	Region region{main.origin.x, main.origin.y, main.size.width, main.size.height};
	obs_enum_sources(region_of_source, &region);
	return region;
}

} // namespace platform
} // namespace gamecap
