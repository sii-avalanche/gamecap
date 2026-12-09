#include "input_state.h"

namespace gamecap {

uint32_t InputState::key_id(const Event &e)
{
	return (uint32_t)(e.a & 0xFFFF) | ((uint32_t)(e.flags & (EVF_E0 | EVF_E1)) << 16);
}

void InputState::apply(const Event &e)
{
	const bool down = (e.flags & EVF_DOWN) != 0;

	switch (e.type) {
	case EV_KEY:
		if (down)
			keys_[key_id(e)] = e.b;
		else
			keys_.erase(key_id(e));
		break;
	case EV_MOUSE_BUTTON:
		if (e.a >= 0 && e.a < 32) {
			if (down)
				buttons_ |= 1u << e.a;
			else
				buttons_ &= ~(1u << e.a);
		}
		break;
	case EV_FOCUS:
		focused_ = down;
		if (!down) {
			// Nothing is logged while unfocused, so nothing is held.
			keys_.clear();
			buttons_ = 0;
			have_cursor_ = false;
			have_window_ = false;
		}
		break;
	case EV_CURSOR:
		have_cursor_ = true;
		cursor_visible_ = down;
		cursor_x_ = e.a;
		cursor_y_ = e.b;
		break;
	case EV_WINDOW:
		have_window_ = true;
		window_w_ = e.a;
		window_h_ = e.b;
		break;
	default:
		break;
	}
}

void InputState::snapshot(uint64_t t_ns, std::vector<Event> &out) const
{
	Event e{};
	e.t_ns = t_ns;

	e.type = EV_FOCUS;
	e.flags = (uint16_t)(EVF_SNAPSHOT | (focused_ ? EVF_DOWN : 0));
	out.push_back(e);
	if (!focused_)
		return;

	if (have_window_) {
		e = Event{};
		e.t_ns = t_ns;
		e.type = EV_WINDOW;
		e.flags = EVF_SNAPSHOT;
		e.a = window_w_;
		e.b = window_h_;
		out.push_back(e);
	}
	if (have_cursor_) {
		e = Event{};
		e.t_ns = t_ns;
		e.type = EV_CURSOR;
		e.flags = (uint16_t)(EVF_SNAPSHOT | (cursor_visible_ ? EVF_DOWN : 0));
		e.a = cursor_x_;
		e.b = cursor_y_;
		out.push_back(e);
	}
	for (const auto &kv : keys_) {
		e = Event{};
		e.t_ns = t_ns;
		e.type = EV_KEY;
		e.flags = (uint16_t)(EVF_SNAPSHOT | EVF_DOWN | ((kv.first >> 16) & (EVF_E0 | EVF_E1)));
		e.a = (int32_t)(kv.first & 0xFFFF);
		e.b = kv.second;
		out.push_back(e);
	}
	for (int32_t b = 0; b < 32; b++) {
		if (buttons_ & (1u << b)) {
			e = Event{};
			e.t_ns = t_ns;
			e.type = EV_MOUSE_BUTTON;
			e.flags = (uint16_t)(EVF_SNAPSHOT | EVF_DOWN);
			e.a = b;
			out.push_back(e);
		}
	}
}

} // namespace gamecap
