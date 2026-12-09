#include "input_capture.h"

#include <algorithm>

namespace gamecap {

namespace {

const wchar_t *kWindowClass = L"GamecapRawInputSink";
const UINT kMsgQuit = WM_APP + 1;
const UINT_PTR kFocusTimer = 1;

// The WinEvent callback has no user pointer; one capture runs per thread.
thread_local InputCapture *t_self = nullptr;

uint32_t key_id(USHORT make_code, bool e0, bool e1)
{
	return (uint32_t)make_code | (e0 ? (uint32_t)EVF_E0 << 16 : 0) | (e1 ? (uint32_t)EVF_E1 << 16 : 0);
}

std::string narrow_lower(const wchar_t *w)
{
	std::wstring lower(w);
	CharLowerBuffW(&lower[0], (DWORD)lower.size());
	const int n = WideCharToMultiByte(CP_UTF8, 0, lower.c_str(), (int)lower.size(), nullptr, 0, nullptr, nullptr);
	std::string out((size_t)n, '\0');
	if (n > 0)
		WideCharToMultiByte(CP_UTF8, 0, lower.c_str(), (int)lower.size(), &out[0], n, nullptr, nullptr);
	return out;
}

} // namespace

std::string window_exe_name(HWND hwnd, DWORD *pid_out)
{
	DWORD pid = 0;
	GetWindowThreadProcessId(hwnd, &pid);
	if (pid_out)
		*pid_out = pid;
	if (!pid)
		return {};
	HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
	if (!proc)
		return {};
	wchar_t path[MAX_PATH * 2];
	DWORD len = (DWORD)(sizeof(path) / sizeof(path[0]));
	std::string name;
	if (QueryFullProcessImageNameW(proc, 0, path, &len)) {
		const wchar_t *base = wcsrchr(path, L'\\');
		name = narrow_lower(base ? base + 1 : path);
	}
	CloseHandle(proc);
	return name;
}

InputCapture::InputCapture(Clock clock, Sink sink, Log log)
	: clock_(clock),
	  sink_(std::move(sink)),
	  log_(std::move(log))
{
}

InputCapture::~InputCapture()
{
	stop();
}

bool InputCapture::start()
{
	if (running_.load())
		return true;
	ready_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	start_ok_ = false;
	running_.store(true);
	thread_ = std::thread([this] { thread_main(); });
	WaitForSingleObject(ready_event_, INFINITE);
	CloseHandle(ready_event_);
	ready_event_ = nullptr;
	if (!start_ok_) {
		thread_.join();
		running_.store(false);
	}
	return start_ok_;
}

void InputCapture::stop()
{
	if (!running_.exchange(false))
		return;
	const HWND hwnd = hwnd_.load();
	if (hwnd)
		PostMessageW(hwnd, kMsgQuit, 0, 0);
	if (thread_.joinable())
		thread_.join();
	focused_.store(false);
}

void InputCapture::set_targets(const std::vector<std::string> &exe_names)
{
	std::lock_guard<std::mutex> lock(targets_mu_);
	if (exe_names == targets_)
		return;
	targets_ = exe_names;
	targets_gen_.fetch_add(1);
}

void InputCapture::emit(uint64_t t, uint16_t type, uint16_t flags, int32_t a, int32_t b)
{
	Event e{};
	e.t_ns = t;
	e.type = type;
	e.flags = flags;
	e.a = a;
	e.b = b;
	sink_(e);
}

LRESULT CALLBACK InputCapture::wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
	InputCapture *self = t_self;
	switch (msg) {
	case WM_INPUT:
		if (self)
			self->on_raw_input((HRAWINPUT)lp);
		break; // DefWindowProc must still run to release the input buffer
	case WM_TIMER:
		if (self && wp == kFocusTimer)
			self->evaluate_focus();
		return 0;
	default:
		if (msg == kMsgQuit) {
			DestroyWindow(hwnd);
			return 0;
		}
		if (msg == WM_DESTROY) {
			PostQuitMessage(0);
			return 0;
		}
	}
	return DefWindowProcW(hwnd, msg, wp, lp);
}

void CALLBACK InputCapture::win_event_proc(HWINEVENTHOOK, DWORD, HWND, LONG, LONG, DWORD, DWORD)
{
	if (t_self)
		t_self->evaluate_focus();
}

void InputCapture::thread_main()
{
	t_self = this;
	SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);

	const HINSTANCE inst = GetModuleHandleW(nullptr);
	WNDCLASSEXW wc{};
	wc.cbSize = sizeof(wc);
	wc.lpfnWndProc = wnd_proc;
	wc.hInstance = inst;
	wc.lpszClassName = kWindowClass;
	RegisterClassExW(&wc); // fails harmlessly if already registered

	const HWND hwnd = CreateWindowExW(0, kWindowClass, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, inst, nullptr);
	bool ok = hwnd != nullptr;
	if (!ok)
		log_("failed to create the raw input window");

	if (ok) {
		// Raw Input allows one sink per device class per process. Refuse to
		// take over a registration that belongs to someone else.
		UINT count = 0;
		GetRegisteredRawInputDevices(nullptr, &count, sizeof(RAWINPUTDEVICE));
		std::vector<RAWINPUTDEVICE> existing(count);
		if (count && GetRegisteredRawInputDevices(existing.data(), &count, sizeof(RAWINPUTDEVICE)) != (UINT)-1) {
			for (UINT i = 0; i < count; i++) {
				const RAWINPUTDEVICE &d = existing[i];
				if (d.usUsagePage == 0x01 && (d.usUsage == 0x02 || d.usUsage == 0x06)) {
					log_("another component of this process already uses Raw Input for the mouse or "
					     "keyboard; input capture is disabled");
					ok = false;
				}
			}
		}
	}

	if (ok) {
		RAWINPUTDEVICE rid[2]{};
		rid[0].usUsagePage = 0x01;
		rid[0].usUsage = 0x02; // mouse
		rid[0].dwFlags = RIDEV_INPUTSINK;
		rid[0].hwndTarget = hwnd;
		rid[1].usUsagePage = 0x01;
		rid[1].usUsage = 0x06; // keyboard
		rid[1].dwFlags = RIDEV_INPUTSINK;
		rid[1].hwndTarget = hwnd;
		if (!RegisterRawInputDevices(rid, 2, sizeof(RAWINPUTDEVICE))) {
			log_("RegisterRawInputDevices failed, error " + std::to_string(GetLastError()));
			ok = false;
		}
	}

	HWINEVENTHOOK hook = nullptr;
	if (ok) {
		hook = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr, win_event_proc, 0, 0,
				       WINEVENT_OUTOFCONTEXT);
		SetTimer(hwnd, kFocusTimer, 250, nullptr);
		hwnd_.store(hwnd);
	}

	start_ok_ = ok;
	SetEvent(ready_event_);

	if (ok) {
		evaluate_focus();
		MSG msg;
		while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
			TranslateMessage(&msg);
			DispatchMessageW(&msg);
		}

		RAWINPUTDEVICE rid[2]{};
		rid[0].usUsagePage = 0x01;
		rid[0].usUsage = 0x02;
		rid[0].dwFlags = RIDEV_REMOVE;
		rid[1].usUsagePage = 0x01;
		rid[1].usUsage = 0x06;
		rid[1].dwFlags = RIDEV_REMOVE;
		RegisterRawInputDevices(rid, 2, sizeof(RAWINPUTDEVICE));
	} else if (hwnd) {
		DestroyWindow(hwnd);
	}

	if (hook)
		UnhookWinEvent(hook);
	hwnd_.store(nullptr);
	if (focused_.exchange(false))
		emit(clock_(), EV_FOCUS, 0);
	t_self = nullptr;
}

bool InputCapture::is_target(HWND hwnd)
{
	if (!hwnd)
		return false;
	DWORD pid = 0;
	GetWindowThreadProcessId(hwnd, &pid);
	const uint32_t gen = targets_gen_.load();
	if (hwnd == cached_hwnd_ && pid == cached_pid_ && gen == cached_gen_)
		return cached_match_;

	const std::string exe = window_exe_name(hwnd);
	bool match = false;
	if (!exe.empty()) {
		std::lock_guard<std::mutex> lock(targets_mu_);
		match = std::find(targets_.begin(), targets_.end(), exe) != targets_.end();
	}
	cached_hwnd_ = hwnd;
	cached_pid_ = pid;
	cached_gen_ = gen;
	cached_match_ = match;
	return match;
}

void InputCapture::evaluate_focus()
{
	const HWND fg = GetForegroundWindow();
	const bool match = is_target(fg);
	const bool was = focused_.load();

	if (match) {
		focused_hwnd_.store(fg);
		if (!was) {
			const uint64_t t = clock_();
			focused_.store(true);
			sampler_reset_.store(true);
			emit(t, EV_FOCUS, EVF_DOWN);

			// Report what is already held. Drop entries whose release was
			// never seen (lock screen, elevated windows).
			for (auto it = keys_held_.begin(); it != keys_held_.end();) {
				if (it->second && !(GetAsyncKeyState(it->second) & 0x8000)) {
					it = keys_held_.erase(it);
					continue;
				}
				const uint16_t prefix = (uint16_t)((it->first >> 16) & (EVF_E0 | EVF_E1));
				emit(t, EV_KEY, (uint16_t)(EVF_DOWN | EVF_SNAPSHOT | prefix), (int32_t)(it->first & 0xFFFF),
				     it->second);
				++it;
			}
			for (int32_t b = 0; b < 5; b++) {
				if (buttons_held_ & (1u << b))
					emit(t, EV_MOUSE_BUTTON, EVF_DOWN | EVF_SNAPSHOT, b);
			}
		}
	} else if (was) {
		focused_.store(false);
		emit(clock_(), EV_FOCUS, 0);
	}
}

void InputCapture::on_raw_input(HRAWINPUT handle)
{
	UINT size = 0;
	if (GetRawInputData(handle, RID_INPUT, nullptr, &size, sizeof(RAWINPUTHEADER)) != 0 || size == 0)
		return;
	if (raw_buf_.size() < size)
		raw_buf_.resize(size);
	if (GetRawInputData(handle, RID_INPUT, raw_buf_.data(), &size, sizeof(RAWINPUTHEADER)) != size)
		return;

	const uint64_t t = clock_();
	const RAWINPUT *raw = (const RAWINPUT *)raw_buf_.data();
	if (raw->header.dwType == RIM_TYPEKEYBOARD)
		on_keyboard(raw->data.keyboard, t);
	else if (raw->header.dwType == RIM_TYPEMOUSE)
		on_mouse(raw->data.mouse, t);
}

void InputCapture::on_keyboard(const RAWKEYBOARD &kb, uint64_t t)
{
	// 0xFF marks an overrun or a fake key that is part of an escape sequence.
	if (kb.VKey == 0xFF || kb.MakeCode == KEYBOARD_OVERRUN_MAKE_CODE)
		return;

	const bool up = (kb.Flags & RI_KEY_BREAK) != 0;
	const bool e0 = (kb.Flags & RI_KEY_E0) != 0;
	const bool e1 = (kb.Flags & RI_KEY_E1) != 0;
	const uint32_t id = key_id(kb.MakeCode, e0, e1);

	// The held set is tracked even while unfocused so that the snapshot on
	// focus gain is right.
	if (up) {
		keys_held_.erase(id);
	} else {
		if (keys_held_.count(id))
			return; // typematic repeat
		keys_held_[id] = kb.VKey;
	}

	if (!focused_.load())
		return;
	const uint16_t flags = (uint16_t)((up ? 0 : EVF_DOWN) | (e0 ? EVF_E0 : 0) | (e1 ? EVF_E1 : 0));
	emit(t, EV_KEY, flags, kb.MakeCode, kb.VKey);
}

void InputCapture::on_mouse(const RAWMOUSE &m, uint64_t t)
{
	const bool focused = focused_.load();

	if (m.usFlags & MOUSE_MOVE_ABSOLUTE) {
		// Tablets, touch and remote sessions report positions normalised to
		// 0..65535; turn them into pixel deltas.
		const bool virt = (m.usFlags & MOUSE_VIRTUAL_DESKTOP) != 0;
		const int w = GetSystemMetrics(virt ? SM_CXVIRTUALSCREEN : SM_CXSCREEN);
		const int h = GetSystemMetrics(virt ? SM_CYVIRTUALSCREEN : SM_CYSCREEN);
		const LONG x = MulDiv(m.lLastX, w, 65535);
		const LONG y = MulDiv(m.lLastY, h, 65535);
		if (have_abs_ && focused && (x != last_abs_x_ || y != last_abs_y_))
			emit(t, EV_MOUSE_MOVE, EVF_ABSOLUTE, x - last_abs_x_, y - last_abs_y_);
		have_abs_ = true;
		last_abs_x_ = x;
		last_abs_y_ = y;
	} else if (focused && (m.lLastX || m.lLastY)) {
		emit(t, EV_MOUSE_MOVE, 0, m.lLastX, m.lLastY);
	}

	const USHORT bf = m.usButtonFlags;
	if (!bf)
		return;

	static const struct {
		USHORT down;
		USHORT up;
		int32_t button;
	} kButtons[] = {
		{RI_MOUSE_BUTTON_1_DOWN, RI_MOUSE_BUTTON_1_UP, MBTN_LEFT},
		{RI_MOUSE_BUTTON_2_DOWN, RI_MOUSE_BUTTON_2_UP, MBTN_RIGHT},
		{RI_MOUSE_BUTTON_3_DOWN, RI_MOUSE_BUTTON_3_UP, MBTN_MIDDLE},
		{RI_MOUSE_BUTTON_4_DOWN, RI_MOUSE_BUTTON_4_UP, MBTN_X1},
		{RI_MOUSE_BUTTON_5_DOWN, RI_MOUSE_BUTTON_5_UP, MBTN_X2},
	};
	for (const auto &b : kButtons) {
		if (bf & b.down) {
			buttons_held_ |= 1u << b.button;
			if (focused)
				emit(t, EV_MOUSE_BUTTON, EVF_DOWN, b.button);
		}
		if (bf & b.up) {
			buttons_held_ &= ~(1u << b.button);
			if (focused)
				emit(t, EV_MOUSE_BUTTON, 0, b.button);
		}
	}

	if (focused && (bf & RI_MOUSE_WHEEL))
		emit(t, EV_MOUSE_WHEEL, 0, (SHORT)m.usButtonData);
	if (focused && (bf & RI_MOUSE_HWHEEL))
		emit(t, EV_MOUSE_WHEEL, EVF_HORIZONTAL, (SHORT)m.usButtonData);
}

void InputCapture::sample_cursor()
{
	if (!focused_.load())
		return;
	const HWND hwnd = focused_hwnd_.load();
	if (!hwnd)
		return;

	RECT rc{};
	CURSORINFO ci{};
	ci.cbSize = sizeof(ci);
	if (!GetClientRect(hwnd, &rc) || !GetCursorInfo(&ci))
		return;
	POINT p = ci.ptScreenPos;
	ScreenToClient(hwnd, &p);

	const int32_t w = rc.right - rc.left;
	const int32_t h = rc.bottom - rc.top;
	// A window that is still being restored from the taskbar has no client
	// area yet and reports nonsense positions; wait for the next frame.
	if (IsIconic(hwnd) || w <= 0 || h <= 0)
		return;

	const bool reset = sampler_reset_.exchange(false);
	const bool visible = (ci.flags & CURSOR_SHOWING) != 0;
	const uint64_t t = clock_();

	if (reset || w != s_w_ || h != s_h_) {
		s_w_ = w;
		s_h_ = h;
		emit(t, EV_WINDOW, 0, w, h);
	}
	// A hidden cursor is usually locked by the game; its position carries no
	// information, so only visibility changes are reported for it.
	const bool moved = visible && (p.x != s_x_ || p.y != s_y_);
	if (reset || visible != s_visible_ || moved) {
		s_visible_ = visible;
		s_x_ = p.x;
		s_y_ = p.y;
		emit(t, EV_CURSOR, visible ? EVF_DOWN : 0, p.x, p.y);
	}
}

} // namespace gamecap
