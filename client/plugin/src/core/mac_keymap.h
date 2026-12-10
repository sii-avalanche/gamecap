// macOS virtual key codes translated into the PC key identity the data
// format uses (docs/data-format.md): set-1 scan code, E0 prefix and Windows
// virtual key. Plain tables, so it builds and is tested on every platform.
#pragma once

#include <cstdint>

namespace gamecap {

struct PcKey {
	uint16_t scan; // make code
	bool e0;       // extended key
	uint16_t vk;   // Windows virtual key, US layout
};

// macOS key codes name physical positions, so the result is the key at that
// position on a US keyboard, whatever layout is active. A key with no PC
// counterpart (Fn, ...) gets scan code 0x100 + key code and virtual key 0,
// which keeps it distinct from every real scan code.
PcKey mac_key_to_pc(uint16_t mac_keycode);

} // namespace gamecap
