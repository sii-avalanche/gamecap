// Keyboard / mouse capture through Raw Input, gated on the game window being
// in the foreground. Nothing typed outside the game is ever passed on.
#pragma once

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../core/format.h"

namespace gamecap {

class InputCapture {
public:
	using Clock = uint64_t (*)();
	using Sink = std::function<void(const Event &)>;
	using Log = std::function<void(const std::string &)>;

	InputCapture(Clock clock, Sink sink, Log log);
	~InputCapture();

	InputCapture(const InputCapture &) = delete;
	InputCapture &operator=(const InputCapture &) = delete;

	bool start();
	void stop();

	// Executable names (lower case, e.g. "game.exe") whose windows count as
	// "the game". Thread safe.
	void set_targets(const std::vector<std::string> &exe_names);

	bool focused() const { return focused_.load(std::memory_order_relaxed); }

	// Emits cursor / window state changes. Call once per video frame from
	// any single thread; does nothing while the game is not focused.
	void sample_cursor();

private:
	static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
	static void CALLBACK win_event_proc(HWINEVENTHOOK hook, DWORD event, HWND hwnd, LONG id_object, LONG id_child,
					    DWORD thread, DWORD time);

	void thread_main();
	void on_raw_input(HRAWINPUT handle);
	void on_keyboard(const RAWKEYBOARD &kb, uint64_t t);
	void on_mouse(const RAWMOUSE &m, uint64_t t);
	void evaluate_focus();
	bool is_target(HWND hwnd);
	void emit(uint64_t t, uint16_t type, uint16_t flags, int32_t a = 0, int32_t b = 0);

	Clock clock_;
	Sink sink_;
	Log log_;

	std::thread thread_;
	std::atomic<HWND> hwnd_{nullptr};
	std::atomic<bool> running_{false};
	bool start_ok_ = false;
	HANDLE ready_event_ = nullptr;

	std::mutex targets_mu_;
	std::vector<std::string> targets_;
	std::atomic<uint32_t> targets_gen_{0};

	// Capture thread only.
	std::map<uint32_t, uint16_t> keys_held_; // key id -> virtual key
	uint32_t buttons_held_ = 0;
	bool have_abs_ = false;
	LONG last_abs_x_ = 0;
	LONG last_abs_y_ = 0;
	HWND cached_hwnd_ = nullptr;
	DWORD cached_pid_ = 0;
	uint32_t cached_gen_ = 0;
	bool cached_match_ = false;
	std::vector<uint8_t> raw_buf_;

	std::atomic<bool> focused_{false};
	std::atomic<HWND> focused_hwnd_{nullptr};
	std::atomic<bool> sampler_reset_{true};

	// sample_cursor() caller only.
	bool s_visible_ = false;
	int32_t s_x_ = 0;
	int32_t s_y_ = 0;
	int32_t s_w_ = 0;
	int32_t s_h_ = 0;
};

// Lower-cased executable file name of the process that owns `hwnd`, or "".
std::string window_exe_name(HWND hwnd, DWORD *pid_out = nullptr);

} // namespace gamecap
