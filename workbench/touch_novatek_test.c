/*
 * Host test for Novatek NT36xxx (NT36672A) report/parameter decoding and driver behavior
 * (drivers/board/novatek_report.h and drivers/board/novatek_ts.c).
 */
#include <stdio.h>
#include <string.h>

#include "fakekernel.h"
#include "board/novatek_report.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

static void
decode_params(void)
{
	uint8_t raw[NVT_TS_PARAMS_SIZE] = { 0 };
	struct novatek_params p;

	raw[NVT_TS_PARAMS_WIDTH] = 0x04;
	raw[NVT_TS_PARAMS_WIDTH + 1] = 0x38;    /* 1080 */
	raw[NVT_TS_PARAMS_HEIGHT] = 0x08;
	raw[NVT_TS_PARAMS_HEIGHT + 1] = 0xc6;   /* 2246 */
	raw[NVT_TS_PARAMS_MAX_TOUCH] = 10;
	raw[NVT_TS_PARAMS_IRQ_TYPE] = 0;
	raw[NVT_TS_PARAMS_CHIP_ID] = NVT_TS_CHIP_ID_NT36672A;

	novatek_params_decode(raw, &p);
	CHECK(p.width == 1080 && p.height == 2246, "size %u x %u", p.width, p.height);
	CHECK(p.max_touches == 10 && p.irq_type == 0 && p.chip_id == 0x08, "id=0x%02x", p.chip_id);
}

static void
decode_touches(void)
{
	uint8_t buf[NVT_TS_CONTACTS * NVT_TS_SLOT_BYTES];
	struct novatek_frame frame;

	memset(buf, 0xff, sizeof(buf));
	/* slot 1 (id=1 -> index 0), NEW (1), x=540 (0x21c), y=1123 (0x463) */
	buf[0] = (1 << 3) | NVT_TS_TOUCH_NEW;
	buf[1] = 0x21;
	buf[2] = 0x46;
	buf[3] = (0xc << 4) | 0x3;
	/* slot 2 (id=2 -> index 1), RELEASE (3) */
	buf[6] = (2 << 3) | NVT_TS_TOUCH_RELEASE;

	CHECK(novatek_decode(buf, 10, 1080, 2246, &frame), "valid frame");
	CHECK(frame.active == 1u, "only finger 0 active: 0x%x", frame.active);
	CHECK(frame.x[0] == 540 && frame.y[0] == 1123, "pos %u,%u", frame.x[0], frame.y[0]);

	/* out-of-range coordinate fails cleanly without clobbering frame */
	buf[1] = 0xff;
	buf[3] = 0xf0;
	CHECK(!novatek_decode(buf, 10, 1080, 2246, &frame), "out of bounds rejected");
	CHECK(frame.x[0] == 540 && frame.y[0] == 1123, "frame preserved on error");
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "decode_params", decode_params },
		{ "decode_touches", decode_touches },
	};

	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].run();
			fprintf(stderr, "%-24s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	return 2;
}
