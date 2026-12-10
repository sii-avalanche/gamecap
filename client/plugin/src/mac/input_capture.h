// Keyboard / mouse capture on macOS through a listen-only event tap, gated
// on the game being the frontmost application. Nothing typed outside the
// game is ever passed on. Same interface as win/input_capture.h.
//
// The process needs the user's permission under System Settings > Privacy &
// Security > Input Monitoring; without it no keyboard events arrive.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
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

	// Programs that count as "the game": bundle identifiers or executable
	// names, lower case. Thread safe.
	void set_targets(const std::vector<std::string> &names);

	// The part of the screen the recording shows, in global display points
	// (origin top left). Cursor positions are reported relative to it.
	// Thread safe.
	void set_region(double x, double y, double w, double h);

	bool focused() const;

	// Emits cursor / region changes. Call once per video frame from any
	// single thread; does nothing while the game is not in front.
	void sample_cursor();

private:
	struct Impl;
	std::unique_ptr<Impl> impl_;
};

} // namespace gamecap
