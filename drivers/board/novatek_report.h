/*
 * Novatek NT36xxx (NT36672A) I2C touch report and parameter decoding, following Linux
 * drivers/input/touchscreen/novatek-nvt-ts.c. For board/novatek_ts.c and host tests.
 */
#ifndef HAKIOS_NOVATEK_REPORT_H
#define HAKIOS_NOVATEK_REPORT_H

#include <stdbool.h>
#include <stdint.h>

#define NVT_TS_CONTACTS         10
#define NVT_TS_SLOT_BYTES       6
#define NVT_TS_TOUCH_START      0x00
#define NVT_TS_PARAMS_START     0x78
#define NVT_TS_PARAMS_SIZE      0x0f
#define NVT_TS_COORDINATE_MAX   0xfff

#define NVT_TS_PARAMS_WIDTH     0x04
#define NVT_TS_PARAMS_HEIGHT    0x06
#define NVT_TS_PARAMS_MAX_TOUCH 0x09
#define NVT_TS_PARAMS_IRQ_TYPE  0x0b
#define NVT_TS_PARAMS_CHIP_ID   0x0e

#define NVT_TS_CHIP_ID_NT36672A 0x08

#define NVT_TS_TOUCH_INVALID    0xff
#define NVT_TS_TOUCH_SLOT_SHIFT 3
#define NVT_TS_TOUCH_TYPE_MASK  0x07
#define NVT_TS_TOUCH_NEW        1
#define NVT_TS_TOUCH_UPDATE     2
#define NVT_TS_TOUCH_RELEASE    3

struct novatek_params {
	uint16_t width;
	uint16_t height;
	uint8_t max_touches;
	uint8_t irq_type;
	uint8_t chip_id;
};

struct novatek_frame {
	uint16_t active;
	uint16_t x[NVT_TS_CONTACTS];
	uint16_t y[NVT_TS_CONTACTS];
};

static inline void
novatek_params_decode(const uint8_t *buf, struct novatek_params *out)
{
	out->width = (uint16_t)(((uint16_t)buf[NVT_TS_PARAMS_WIDTH] << 8) | buf[NVT_TS_PARAMS_WIDTH + 1]);
	out->height = (uint16_t)(((uint16_t)buf[NVT_TS_PARAMS_HEIGHT] << 8) | buf[NVT_TS_PARAMS_HEIGHT + 1]);
	out->max_touches = buf[NVT_TS_PARAMS_MAX_TOUCH];
	out->irq_type = buf[NVT_TS_PARAMS_IRQ_TYPE];
	out->chip_id = buf[NVT_TS_PARAMS_CHIP_ID];
}

/*
 * Decode `contacts' 6-byte slots read from NVT_TS_TOUCH_START into `frame`. Returns false
 * without modifying `frame` if a report carries a duplicate slot, an out-of-range slot, or
 * coordinates outside `max_x` x `max_y`.
 */
static inline bool
novatek_decode(const uint8_t *points, unsigned contacts, uint32_t max_x, uint32_t max_y,
    struct novatek_frame *frame)
{
	struct novatek_frame result = { 0 };
	uint16_t said = 0;

	if (contacts == 0 || contacts > NVT_TS_CONTACTS) {
		return false;
	}
	for (unsigned i = 0; i < contacts; i++) {
		const uint8_t *slot = points + NVT_TS_SLOT_BYTES * i;
		unsigned id, type;
		uint16_t x, y;

		if (slot[0] == NVT_TS_TOUCH_INVALID) {
			continue;
		}
		id = slot[0] >> NVT_TS_TOUCH_SLOT_SHIFT;
		type = slot[0] & NVT_TS_TOUCH_TYPE_MASK;
		if (id == 0 || id > contacts) {
			return false;
		}
		id--;
		if (said & (1u << id)) {
			return false;
		}
		said |= (uint16_t)(1u << id);
		if (type == NVT_TS_TOUCH_RELEASE) {
			continue;
		}
		if (type != NVT_TS_TOUCH_NEW && type != NVT_TS_TOUCH_UPDATE) {
			return false;
		}
		x = (uint16_t)(((uint16_t)slot[1] << 4) | (slot[3] >> 4));
		y = (uint16_t)(((uint16_t)slot[2] << 4) | (slot[3] & 0x0f));
		if (x > max_x || y > max_y) {
			return false;
		}
		result.x[id] = x;
		result.y[id] = y;
		result.active |= (uint16_t)(1u << id);
	}
	*frame = result;
	return true;
}

#endif /* HAKIOS_NOVATEK_REPORT_H */
