// Replays the logged event stream to know what is held / visible at any
// point, so every segment can start with a state snapshot.
#pragma once

#include <cstdint>
#include <map>
#include <vector>

#include "format.h"

namespace gamecap {

class InputState {
public:
	void apply(const Event &e);

	// Appends records (flagged EVF_SNAPSHOT, stamped t_ns) describing the
	// current state.
	void snapshot(uint64_t t_ns, std::vector<Event> &out) const;

	bool focused() const { return focused_; }
	size_t keys_down() const { return keys_.size(); }
	uint32_t buttons_down() const { return buttons_; }

private:
	static uint32_t key_id(const Event &e);

	bool focused_ = false;
	std::map<uint32_t, int32_t> keys_; // key id -> virtual key
	uint32_t buttons_ = 0;             // bit per MouseButton
	bool have_cursor_ = false;
	bool cursor_visible_ = false;
	int32_t cursor_x_ = 0;
	int32_t cursor_y_ = 0;
	bool have_window_ = false;
	int32_t window_w_ = 0;
	int32_t window_h_ = 0;
};

} // namespace gamecap
