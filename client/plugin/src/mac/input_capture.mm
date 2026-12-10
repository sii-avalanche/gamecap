#include "input_capture.h"

#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>
#include <IOKit/hidsystem/IOLLEvent.h>

#include <atomic>
#include <cmath>
#include <condition_variable>
#include <map>
#include <mutex>
#include <thread>

#include "../core/mac_keymap.h"

namespace gamecap {

namespace {

const CFTimeInterval kFocusPollSeconds = 0.05;

// kVK_* codes of the modifier keys, which arrive as "flags changed" events
// instead of key down / up.
const uint16_t kVkCapsLock = 0x39;
const uint16_t kVkFunction = 0x3F;

// The bit of the event flags that tells whether this modifier key is down.
uint64_t modifier_mask(uint16_t keycode)
{
	switch (keycode) {
	case 0x38:
		return NX_DEVICELSHIFTKEYMASK;
	case 0x3C:
		return NX_DEVICERSHIFTKEYMASK;
	case 0x3B:
		return NX_DEVICELCTLKEYMASK;
	case 0x3E:
		return NX_DEVICERCTLKEYMASK;
	case 0x3A:
		return NX_DEVICELALTKEYMASK;
	case 0x3D:
		return NX_DEVICERALTKEYMASK;
	case 0x37:
		return NX_DEVICELCMDKEYMASK;
	case 0x36:
		return NX_DEVICERCMDKEYMASK;
	case kVkFunction:
		return kCGEventFlagMaskSecondaryFn;
	default:
		return 0;
	}
}

std::string lower_utf8(NSString *s)
{
	const char *c = s ? [[s lowercaseString] UTF8String] : nullptr;
	return c ? c : "";
}

struct HeldKey {
	uint16_t vk;
	uint16_t mac_keycode;
};

} // namespace

struct InputCapture::Impl {
	Clock clock = nullptr;
	Sink sink;
	Log log;

	std::thread thread;
	std::atomic<bool> running{false};
	std::mutex start_mu;
	std::condition_variable start_cv;
	bool start_done = false;
	bool start_ok = false;
	std::atomic<CFRunLoopRef> run_loop{nullptr};
	CFMachPortRef tap = nullptr;

	std::mutex targets_mu;
	std::vector<std::string> targets;
	std::atomic<uint32_t> targets_gen{0};

	std::mutex region_mu;
	bool have_region = false;
	double region_x = 0, region_y = 0, region_w = 0, region_h = 0;

	// Capture thread only.
	std::map<uint32_t, HeldKey> keys_held; // key id -> key
	uint32_t buttons_held = 0;
	double move_x = 0, move_y = 0;   // fractional motion not yet reported
	double wheel_v = 0, wheel_h = 0; // same for the wheels
	pid_t cached_pid = -1;
	uint32_t cached_gen = 0;
	bool cached_match = false;
	bool have_last_location = false;
	CGPoint last_location = CGPointZero;
	int locked_moves = 0;
	bool logged_timestamps = false;
	bool logged_accelerated = false;

	std::atomic<bool> focused{false};
	std::atomic<bool> sampler_reset{true};
	// The pointer moves but the cursor does not: the game has locked it.
	std::atomic<bool> cursor_locked{false};

	// sample_cursor() caller only.
	bool s_visible = false;
	int32_t s_x = 0, s_y = 0, s_w = 0, s_h = 0;

	void emit(uint64_t t, uint16_t type, uint16_t flags, int32_t a = 0, int32_t b = 0)
	{
		Event e{};
		e.t_ns = t;
		e.type = type;
		e.flags = flags;
		e.a = a;
		e.b = b;
		sink(e);
	}

	static uint32_t key_id(const PcKey &k) { return (uint32_t)k.scan | (k.e0 ? (uint32_t)EVF_E0 << 16 : 0); }

	// Events carry the time the system received them, on the clock OBS
	// uses. Fall back to the time of this call if that ever stops holding.
	uint64_t event_time(CGEventRef event)
	{
		const uint64_t now = clock();
		const uint64_t stamp = CGEventGetTimestamp(event);
		const bool usable = stamp && stamp <= now && now - stamp < 1000000000ULL;
		if (!logged_timestamps) {
			logged_timestamps = true;
			if (usable)
				log("input events are stamped by the system (" + std::to_string((now - stamp) / 1000) +
				    " us before delivery)");
			else
				log("input events carry no usable system time; using the time of delivery");
		}
		return usable ? stamp : now;
	}

	bool frontmost_is_target()
	{
		@autoreleasepool {
			NSRunningApplication *app = [[NSWorkspace sharedWorkspace] frontmostApplication];
			if (!app)
				return false;
			const pid_t pid = [app processIdentifier];
			const uint32_t gen = targets_gen.load();
			if (pid == cached_pid && gen == cached_gen)
				return cached_match;

			const std::string bundle = lower_utf8([app bundleIdentifier]);
			const std::string exe = lower_utf8([[app executableURL] lastPathComponent]);
			bool match = false;
			{
				std::lock_guard<std::mutex> lock(targets_mu);
				for (const std::string &t : targets)
					match = match || (!t.empty() && (t == bundle || t == exe));
			}
			cached_pid = pid;
			cached_gen = gen;
			cached_match = match;
			return match;
		}
	}

	void evaluate_focus()
	{
		const bool match = frontmost_is_target();
		const bool was = focused.load();
		if (match && !was) {
			const uint64_t t = clock();
			focused.store(true);
			sampler_reset.store(true);
			emit(t, EV_FOCUS, EVF_DOWN);

			// Report what is already held. Drop entries whose release was
			// never seen (secure input fields, the lock screen).
			for (auto it = keys_held.begin(); it != keys_held.end();) {
				if (!CGEventSourceKeyState(kCGEventSourceStateCombinedSessionState, it->second.mac_keycode)) {
					it = keys_held.erase(it);
					continue;
				}
				const uint16_t prefix = (uint16_t)((it->first >> 16) & (EVF_E0 | EVF_E1));
				emit(t, EV_KEY, (uint16_t)(EVF_DOWN | EVF_SNAPSHOT | prefix), (int32_t)(it->first & 0xFFFF),
				     it->second.vk);
				++it;
			}
			for (int32_t b = 0; b < 5; b++) {
				if (buttons_held & (1u << b))
					emit(t, EV_MOUSE_BUTTON, EVF_DOWN | EVF_SNAPSHOT, b);
			}
		} else if (!match && was) {
			focused.store(false);
			emit(clock(), EV_FOCUS, 0);
		}
	}

	void on_key(uint16_t mac_keycode, bool down, uint64_t t)
	{
		const PcKey key = mac_key_to_pc(mac_keycode);
		const uint32_t id = key_id(key);

		// The held set is tracked even while unfocused so that the snapshot
		// on focus gain is right.
		if (down) {
			if (keys_held.count(id))
				return; // auto-repeat
			keys_held[id] = HeldKey{key.vk, mac_keycode};
		} else {
			keys_held.erase(id);
		}
		if (!focused.load())
			return;
		emit(t, EV_KEY, (uint16_t)((down ? EVF_DOWN : 0) | (key.e0 ? EVF_E0 : 0)), key.scan, key.vk);
	}

	void on_flags_changed(CGEventRef event, uint64_t t)
	{
		const uint16_t code = (uint16_t)CGEventGetIntegerValueField(event, kCGKeyboardEventKeycode);
		if (code == kVkCapsLock) {
			// Caps lock reports its toggle state, not the key: one event
			// per press. Record it as a press and release.
			on_key(code, true, t);
			on_key(code, false, t);
			return;
		}
		const uint64_t mask = modifier_mask(code);
		if (!mask)
			return;
		on_key(code, (CGEventGetFlags(event) & mask) != 0, t);
	}

	// True when the point lies on the border of its display, where the
	// cursor stops although the mouse keeps moving.
	static bool at_display_edge(CGPoint p)
	{
		CGDirectDisplayID display = 0;
		uint32_t count = 0;
		if (CGGetDisplaysWithPoint(p, 1, &display, &count) != kCGErrorSuccess || count == 0)
			return true;
		const CGRect b = CGDisplayBounds(display);
		return p.x <= CGRectGetMinX(b) + 1 || p.x >= CGRectGetMaxX(b) - 2 || p.y <= CGRectGetMinY(b) + 1 ||
		       p.y >= CGRectGetMaxY(b) - 2;
	}

	void on_mouse_move(CGEventRef event, uint64_t t)
	{
		double dx = CGEventGetDoubleValueField(event, kCGEventUnacceleratedPointerMovementX);
		double dy = CGEventGetDoubleValueField(event, kCGEventUnacceleratedPointerMovementY);
		uint16_t flags = 0;
		if (dx == 0 && dy == 0) {
			dx = (double)CGEventGetIntegerValueField(event, kCGMouseEventDeltaX);
			dy = (double)CGEventGetIntegerValueField(event, kCGMouseEventDeltaY);
			if (dx != 0 || dy != 0) {
				flags = EVF_ACCELERATED;
				if (!logged_accelerated) {
					logged_accelerated = true;
					log("a pointing device reports no raw motion; its movement is recorded with the "
					    "system's pointer acceleration applied");
				}
			}
		}

		// A locked cursor stays where it is while the mouse moves.
		const CGPoint location = CGEventGetLocation(event);
		if (dx != 0 || dy != 0) {
			const bool still = have_last_location && location.x == last_location.x &&
					   location.y == last_location.y;
			locked_moves = still && !at_display_edge(location) ? locked_moves + 1 : 0;
			cursor_locked.store(locked_moves >= 3);
		}
		have_last_location = true;
		last_location = location;

		if (!focused.load()) {
			move_x = move_y = 0;
			return;
		}
		move_x += dx;
		move_y += dy;
		const int32_t ix = (int32_t)std::trunc(move_x);
		const int32_t iy = (int32_t)std::trunc(move_y);
		move_x -= ix;
		move_y -= iy;
		if (ix || iy)
			emit(t, EV_MOUSE_MOVE, flags, ix, iy);
	}

	void on_mouse_button(CGEventRef event, bool down, uint64_t t)
	{
		const int64_t number = CGEventGetIntegerValueField(event, kCGMouseEventButtonNumber);
		if (number < 0 || number > 4)
			return;
		// Same numbering as the format: left, right, middle, two side buttons.
		const int32_t button = (int32_t)number;
		if (down)
			buttons_held |= 1u << button;
		else
			buttons_held &= ~(1u << button);
		if (focused.load())
			emit(t, EV_MOUSE_BUTTON, down ? EVF_DOWN : 0, button);
	}

	void on_scroll(CGEventRef event, uint64_t t)
	{
		if (!focused.load()) {
			wheel_v = wheel_h = 0;
			return;
		}
		// Lines scrolled; one notch of a wheel is one line, 120 units.
		wheel_v += CGEventGetDoubleValueField(event, kCGScrollWheelEventFixedPtDeltaAxis1) * 120.0;
		// Positive is "to the left" here and "to the right" in the format.
		wheel_h -= CGEventGetDoubleValueField(event, kCGScrollWheelEventFixedPtDeltaAxis2) * 120.0;
		const int32_t v = (int32_t)std::trunc(wheel_v);
		const int32_t h = (int32_t)std::trunc(wheel_h);
		wheel_v -= v;
		wheel_h -= h;
		if (v)
			emit(t, EV_MOUSE_WHEEL, 0, v);
		if (h)
			emit(t, EV_MOUSE_WHEEL, EVF_HORIZONTAL, h);
	}

	void on_event(CGEventType type, CGEventRef event)
	{
		if (type == kCGEventTapDisabledByTimeout || type == kCGEventTapDisabledByUserInput) {
			if (tap)
				CGEventTapEnable(tap, true);
			return;
		}
		const uint64_t t = event_time(event);
		switch (type) {
		case kCGEventKeyDown:
		case kCGEventKeyUp:
			if (type == kCGEventKeyDown && CGEventGetIntegerValueField(event, kCGKeyboardEventAutorepeat))
				break;
			on_key((uint16_t)CGEventGetIntegerValueField(event, kCGKeyboardEventKeycode), type == kCGEventKeyDown,
			       t);
			break;
		case kCGEventFlagsChanged:
			on_flags_changed(event, t);
			break;
		case kCGEventMouseMoved:
		case kCGEventLeftMouseDragged:
		case kCGEventRightMouseDragged:
		case kCGEventOtherMouseDragged:
			on_mouse_move(event, t);
			break;
		case kCGEventLeftMouseDown:
		case kCGEventRightMouseDown:
		case kCGEventOtherMouseDown:
			on_mouse_button(event, true, t);
			break;
		case kCGEventLeftMouseUp:
		case kCGEventRightMouseUp:
		case kCGEventOtherMouseUp:
			on_mouse_button(event, false, t);
			break;
		case kCGEventScrollWheel:
			on_scroll(event, t);
			break;
		default:
			break;
		}
	}

	static CGEventRef tap_callback(CGEventTapProxy, CGEventType type, CGEventRef event, void *refcon)
	{
		static_cast<Impl *>(refcon)->on_event(type, event);
		return event;
	}

	static void timer_callback(CFRunLoopTimerRef, void *info) { static_cast<Impl *>(info)->evaluate_focus(); }

	void thread_main()
	{
		[[NSThread currentThread] setName:@"gamecap input"];

		const CGEventMask mask =
			CGEventMaskBit(kCGEventKeyDown) | CGEventMaskBit(kCGEventKeyUp) | CGEventMaskBit(kCGEventFlagsChanged) |
			CGEventMaskBit(kCGEventMouseMoved) | CGEventMaskBit(kCGEventLeftMouseDragged) |
			CGEventMaskBit(kCGEventRightMouseDragged) | CGEventMaskBit(kCGEventOtherMouseDragged) |
			CGEventMaskBit(kCGEventLeftMouseDown) | CGEventMaskBit(kCGEventLeftMouseUp) |
			CGEventMaskBit(kCGEventRightMouseDown) | CGEventMaskBit(kCGEventRightMouseUp) |
			CGEventMaskBit(kCGEventOtherMouseDown) | CGEventMaskBit(kCGEventOtherMouseUp) |
			CGEventMaskBit(kCGEventScrollWheel);
		tap = CGEventTapCreate(kCGSessionEventTap, kCGHeadInsertEventTap, kCGEventTapOptionListenOnly, mask,
				       tap_callback, this);

		CFRunLoopSourceRef source = nullptr;
		CFRunLoopTimerRef timer = nullptr;
		if (tap) {
			source = CFMachPortCreateRunLoopSource(kCFAllocatorDefault, tap, 0);
			CFRunLoopAddSource(CFRunLoopGetCurrent(), source, kCFRunLoopCommonModes);
			CGEventTapEnable(tap, true);

			CFRunLoopTimerContext ctx = {0, this, nullptr, nullptr, nullptr};
			timer = CFRunLoopTimerCreate(kCFAllocatorDefault, CFAbsoluteTimeGetCurrent(), kFocusPollSeconds, 0, 0,
						     timer_callback, &ctx);
			CFRunLoopAddTimer(CFRunLoopGetCurrent(), timer, kCFRunLoopCommonModes);
			run_loop.store(CFRunLoopGetCurrent());
		} else {
			log("the system refused the event tap; allow OBS under System Settings > Privacy & Security > "
			    "Input Monitoring, then restart OBS");
		}

		{
			std::lock_guard<std::mutex> lock(start_mu);
			start_ok = tap != nullptr;
			start_done = true;
		}
		start_cv.notify_all();

		if (tap) {
			while (running.load())
				CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.25, false);

			run_loop.store(nullptr);
			CGEventTapEnable(tap, false);
			CFRunLoopRemoveTimer(CFRunLoopGetCurrent(), timer, kCFRunLoopCommonModes);
			CFRunLoopRemoveSource(CFRunLoopGetCurrent(), source, kCFRunLoopCommonModes);
			CFRelease(timer);
			CFRelease(source);
			CFMachPortInvalidate(tap);
			CFRelease(tap);
			tap = nullptr;
		}
		if (focused.exchange(false))
			emit(clock(), EV_FOCUS, 0);
	}
};

InputCapture::InputCapture(Clock clock, Sink sink, Log log) : impl_(new Impl)
{
	impl_->clock = clock;
	impl_->sink = std::move(sink);
	impl_->log = std::move(log);
}

InputCapture::~InputCapture()
{
	stop();
}

bool InputCapture::start()
{
	Impl &d = *impl_;
	if (d.running.load())
		return true;

	if (!CGPreflightListenEventAccess())
		d.log("this process is not allowed to monitor input, so keyboard input cannot be recorded. Allow OBS "
		      "under System Settings > Privacy & Security > Input Monitoring, then restart OBS");

	d.start_done = false;
	d.start_ok = false;
	d.running.store(true);
	d.thread = std::thread([&d] { d.thread_main(); });
	{
		std::unique_lock<std::mutex> lock(d.start_mu);
		d.start_cv.wait(lock, [&d] { return d.start_done; });
	}
	if (!d.start_ok) {
		d.running.store(false);
		d.thread.join();
	}
	return d.start_ok;
}

void InputCapture::stop()
{
	Impl &d = *impl_;
	if (!d.running.exchange(false))
		return;
	if (CFRunLoopRef loop = d.run_loop.load())
		CFRunLoopStop(loop);
	if (d.thread.joinable())
		d.thread.join();
	d.focused.store(false);
}

void InputCapture::set_targets(const std::vector<std::string> &names)
{
	std::lock_guard<std::mutex> lock(impl_->targets_mu);
	if (names == impl_->targets)
		return;
	impl_->targets = names;
	impl_->targets_gen.fetch_add(1);
}

void InputCapture::set_region(double x, double y, double w, double h)
{
	std::lock_guard<std::mutex> lock(impl_->region_mu);
	impl_->have_region = w > 0 && h > 0;
	impl_->region_x = x;
	impl_->region_y = y;
	impl_->region_w = w;
	impl_->region_h = h;
}

bool InputCapture::focused() const
{
	return impl_->focused.load(std::memory_order_relaxed);
}

void InputCapture::sample_cursor()
{
	Impl &d = *impl_;
	if (!d.focused.load())
		return;

	CGRect region;
	{
		std::lock_guard<std::mutex> lock(d.region_mu);
		region = d.have_region ? CGRectMake(d.region_x, d.region_y, d.region_w, d.region_h)
				       : CGDisplayBounds(CGMainDisplayID());
	}
	const int32_t w = (int32_t)std::lround(region.size.width);
	const int32_t h = (int32_t)std::lround(region.size.height);
	if (w <= 0 || h <= 0)
		return;

	CGEventRef probe = CGEventCreate(nullptr);
	if (!probe)
		return;
	const CGPoint p = CGEventGetLocation(probe);
	CFRelease(probe);
	const int32_t x = (int32_t)std::lround(p.x - region.origin.x);
	const int32_t y = (int32_t)std::lround(p.y - region.origin.y);

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
	// Deprecated without a replacement, and still the only way to ask.
	const bool shown = CGCursorIsVisible();
#pragma clang diagnostic pop
	const bool visible = shown && !d.cursor_locked.load();

	const bool reset = d.sampler_reset.exchange(false);
	const uint64_t t = d.clock();
	if (reset || w != d.s_w || h != d.s_h) {
		d.s_w = w;
		d.s_h = h;
		d.emit(t, EV_WINDOW, 0, w, h);
	}
	// A hidden or locked cursor carries no position; only the change of
	// visibility is reported for it.
	const bool moved = visible && (x != d.s_x || y != d.s_y);
	if (reset || visible != d.s_visible || moved) {
		d.s_visible = visible;
		d.s_x = x;
		d.s_y = y;
		d.emit(t, EV_CURSOR, visible ? EVF_DOWN : 0, x, y);
	}
}

} // namespace gamecap
