// On-disk record formats shared by the plugin and every reader.
// All integers are little-endian. See docs/data-format.md.
#pragma once

#include <cstdint>

namespace gamecap {

constexpr uint32_t kEventsMagic = 0x56454347; // bytes "GCEV"
constexpr uint32_t kFramesMagic = 0x52464347; // bytes "GCFR"
constexpr uint32_t kFormatVersion = 1;

#pragma pack(push, 1)
struct FileHeader {
	uint32_t magic;
	uint32_t version;
	uint32_t record_size;
	uint32_t segment_index;
};

// One input or state event. t_ns is os_gettime_ns() (QPC), the same clock as
// FrameRecord::cts_ns.
struct Event {
	uint64_t t_ns;
	uint16_t type;
	uint16_t flags;
	int32_t a;
	int32_t b;
	int32_t c;
};

// One video packet written to the segment's video file, in arrival (decode)
// order. Sort by pts to get display order.
struct FrameRecord {
	int64_t pts;     // session-continuous, in encoder timebase units
	uint64_t cts_ns; // composition time of the frame
	uint32_t flags;
	uint32_t reserved;
};
#pragma pack(pop)

static_assert(sizeof(FileHeader) == 16, "FileHeader layout");
static_assert(sizeof(Event) == 24, "Event layout");
static_assert(sizeof(FrameRecord) == 24, "FrameRecord layout");

enum EventType : uint16_t {
	EV_KEY = 1,          // a = scan code (make code), b = virtual key
	EV_MOUSE_MOVE = 2,   // a = dx, b = dy (raw device counts)
	EV_MOUSE_BUTTON = 3, // a = button (MouseButton)
	EV_MOUSE_WHEEL = 4,  // a = delta (120 per notch)
	EV_FOCUS = 5,        // game window gained / lost focus
	EV_CURSOR = 6,       // a = x, b = y in client pixels of the game window
	EV_WINDOW = 7,       // a = client width, b = client height
	EV_LAG = 8,          // a = OBS lagged frames total, b = skipped frames total
	EV_PAUSE = 9,        // recording paused / resumed
};

enum EventFlags : uint16_t {
	// EV_KEY / EV_MOUSE_BUTTON: pressed. EV_FOCUS: gained. EV_CURSOR: visible.
	// EV_PAUSE: paused.
	EVF_DOWN = 0x0001,
	EVF_E0 = 0x0002,         // EV_KEY: extended key (E0 prefix)
	EVF_E1 = 0x0004,         // EV_KEY: E1 prefix
	EVF_HORIZONTAL = 0x0002, // EV_MOUSE_WHEEL: horizontal wheel
	EVF_ABSOLUTE = 0x0002,   // EV_MOUSE_MOVE: derived from an absolute device
	// EV_MOUSE_MOVE: the system's pointer acceleration is included (macOS,
	// when the device reports no raw motion).
	EVF_ACCELERATED = 0x0004,
	// State record, not an input transition: written at the start of every
	// segment and whenever focus is gained.
	EVF_SNAPSHOT = 0x8000,
};

enum MouseButton : int32_t {
	MBTN_LEFT = 0,
	MBTN_RIGHT = 1,
	MBTN_MIDDLE = 2,
	MBTN_X1 = 3,
	MBTN_X2 = 4,
};

enum FrameFlags : uint32_t {
	FRF_KEYFRAME = 0x1,
	FRF_ESTIMATED_TIME = 0x2, // OBS gave no timing for this packet; cts_ns was extrapolated
};

} // namespace gamecap
