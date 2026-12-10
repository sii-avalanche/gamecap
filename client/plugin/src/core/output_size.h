// The picture size OBS is asked to record at, for a wanted height.
#pragma once

#include <cstdint>

namespace gamecap {

struct PictureSize {
	uint32_t width;
	uint32_t height;
};

// The size that is `height` lines high and has the shape of a canvas of
// base_width x base_height. Never larger than the canvas: scaling a picture
// up adds bytes, not detail. The width is a multiple of 4 and the height of
// 2, like the sizes OBS itself offers, because encoders want even sizes.
PictureSize output_size_for(uint32_t base_width, uint32_t base_height, uint32_t height);

} // namespace gamecap
