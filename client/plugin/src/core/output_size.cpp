#include "output_size.h"

namespace gamecap {

PictureSize output_size_for(uint32_t base_width, uint32_t base_height, uint32_t height)
{
	if (!base_width || !base_height || !height || height >= base_height)
		return PictureSize{base_width, base_height};
	const uint64_t width = ((uint64_t)base_width * height + base_height / 2) / base_height;
	PictureSize size{(uint32_t)width & ~3u, height & ~1u};
	if (size.width < 4)
		size.width = 4;
	if (size.height < 2)
		size.height = 2;
	return size;
}

} // namespace gamecap
