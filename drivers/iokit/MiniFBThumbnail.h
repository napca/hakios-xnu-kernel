/* Bounded RGB332 diagnostic sampling; no allocation, writes or MMIO access. */
#ifndef HAKIOS_MINI_FB_THUMBNAIL_H
#define HAKIOS_MINI_FB_THUMBNAIL_H

#define MINI_FB_THUMB_WIDTH 96u
#define MINI_FB_THUMB_HEIGHT 200u

static inline bool
MiniFBThumbnailRow(const uint8_t *pixels, uint64_t size, uint32_t width,
    uint32_t height, uint32_t stride, uint32_t row, char *hex, uint32_t capacity)
{
	static const char digits[] = "0123456789abcdef";
	if (pixels == NULL || hex == NULL || width == 0 || height == 0 ||
	    width > 8192 || height > 8192 || stride < (uint64_t)width * 4 ||
	    row >= MINI_FB_THUMB_HEIGHT || capacity < MINI_FB_THUMB_WIDTH * 2 + 1 ||
	    (uint64_t)(height - 1) * stride + (uint64_t)width * 4 > size) {
		return false;
	}
	uint64_t y = (uint64_t)row * height / MINI_FB_THUMB_HEIGHT;
	for (uint32_t x = 0; x < MINI_FB_THUMB_WIDTH; x++) {
		uint64_t sx = (uint64_t)x * width / MINI_FB_THUMB_WIDTH;
		const uint8_t *p = pixels + y * stride + sx * 4;
		uint8_t rgb = (p[2] & 0xe0) | ((p[1] >> 3) & 0x1c) | (p[0] >> 6);
		hex[x * 2] = digits[rgb >> 4];
		hex[x * 2 + 1] = digits[rgb & 15];
	}
	hex[MINI_FB_THUMB_WIDTH * 2] = 0;
	return true;
}

#endif
