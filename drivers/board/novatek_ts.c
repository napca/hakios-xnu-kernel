/*
 * Novatek NT36xxx (NT36672A) I2C touch screen controller on two of the SoC's pins as I2C, for
 * /dev/hakios-touch (sys/board/input.h). Started only with boot-arg touchscreen=1 (or
 * touchscreen=-1 to look only), on a board that lists "touch-novatek" and wires touch-i2c { }.
 *
 * Protocol follows Linux drivers/input/touchscreen/novatek-nvt-ts.c:
 *   - 0x01 (touch-i2c address): firmware I2C address carrying parameters at 0x78 (15 bytes) and
 *     touch slots at 0x00 (6 bytes per finger).
 *   - 0x62 (bootloader I2C address): accepts [0x00, 0x69] to trigger nvt_bootloader_reset when the
 *     chip needs a soft reset to start running from flash.
 *
 * Bring-up steps (nvt_steps=N stops after step N):
 *   1  map the pins and look at their configuration as the boot loader left them
 *   2  record the pins, switch on optional supplies and configure INT/RESET
 *   3  pulse hardware reset (and bootloader reset if needed)
 *   4  read the 15-byte firmware parameter block at 0x78
 *   5  poll for touches and post them to /dev/hakios-touch
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/board/input.h>
#include <sys/systm.h>

#include "kernel.h"
#include "board.h"
#include "log.h"
#include "time.h"
#include "novatek_report.h"

HAKIOS_DEFINE_SAY(true)

#define HAKIOS_MMIO_SYNC
#include "mmio.h"

static vm_offset_t tlmm, rsc, cmd_db;
#define HAKIOS_TLMM tlmm
#include "tlmm.h"

static bool leaving;
static bool busy;
static bool on_bus;

static void
wait_ms(uint32_t ms)
{
	hakios_wait_ms(ms, __atomic_load_n(&leaving, __ATOMIC_SEQ_CST));
}

static void __attribute__((unused))
nvt_wait_us(uint32_t us)
{
	if (__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
		spin_us(us);
	} else {
		sleep_us(us);
	}
}

#define TLMM_PHYS               (hakios_board()->pins.tlmm)
#define WIRED                   (&hakios_board()->touch_i2c)
#define PIN_SDA                 (WIRED->sda)
#define PIN_SCL                 (WIRED->scl)
#define PIN_INT                 (WIRED->interrupt)
#define PIN_RESET               (WIRED->reset)
#define HAS_AVDD                (WIRED->analog_enable >= 0)
#define PIN_AVDD                ((unsigned)WIRED->analog_enable)

#define NVT_BLDR_ADDR           0x62
#define IO_MILLIVOLTS           1800
#define SUPPLY_SETTLE_MS        10
#define RESET_LOW_MS            10
#define RESET_WAIT_MS           50
#define IDENTITY_TRIES          5
#define IDENTITY_GAP_MS         50
#define POLL_MS                 8
#define IDLE_LOOKS              8
#define LIFT_US                 250000ULL
#define TROUBLE_LOOKS           25
#define TROUBLE_RESETS          3
#define TROUBLE_FORGOTTEN_US    (10ULL * 1000 * 1000)

/* ---- optional RPMh supplies ------------------------------------------------------------------- */

#define CMD_DB_PHYS             (hakios_board()->rpmh.cmd_db)
#define CMD_DB_SIZE             (hakios_board()->rpmh.cmd_db_size)
#define RSC_PHYS                (hakios_board()->rpmh.rsc)
#define RSC_SIZE                0x10000UL
#define sleep_us                nvt_wait_us
#include "rpmh.h"
#undef sleep_us

#define VRM_VOLTAGE             0
#define VRM_ENABLE              4
#define VRM_MODE                8
#define VRM_MODE_LDO_HPM        7

#include "cmd_db.h"

static uint32_t io_supply_at, analog_supply_at;

static uint32_t
rpmh_address(const char *name)
{
	const struct cmd_db_header *db = (const struct cmd_db_header *)cmd_db;

	if (db == NULL || rsc == 0 || !hakios_cmd_db_valid(db)) {
		say("novatek: RPMh or its command database is not usable\n");
		return 0;
	}
	return hakios_cmd_db_address(db, CMD_DB_SIZE, name);
}

static bool
rpmh_write(const uint32_t *address, const uint32_t *data, unsigned count)
{
	bool locking = !__atomic_load_n(&leaving, __ATOMIC_SEQ_CST);
	const char *problem;

	if (locking) {
		hakios_rpmh_lock();
	}
	problem = hakios_rpmh_send_rsc(rsc, hakios_board()->rpmh.tcs_offset, address, data, count);
	if (locking) {
		hakios_rpmh_unlock();
	}
	if (problem != NULL) {
		say("novatek: RPMh: %s\n", problem);
	}
	return problem == NULL;
}

static bool
supply_on(const char *name, uint32_t millivolts, uint32_t *asked)
{
	uint32_t base = rpmh_address(name);
	uint32_t address[3] = { base + VRM_VOLTAGE, base + VRM_ENABLE, base + VRM_MODE };
	uint32_t data[3] = { millivolts, 1, VRM_MODE_LDO_HPM };

	if (base == 0 || (base >> 16 & 0xf) != 4) {
		say("novatek: no RPMh regulator %s (address 0x%x)\n", name, base);
		return false;
	}
	say("novatek: regulator %s at 0x%x: %u mV\n", name, base, millivolts);
	*asked = base;
	return rpmh_write(address, data, 3);
}

static void
supply_off(const char *name, uint32_t *asked)
{
	uint32_t address = *asked + VRM_ENABLE, off = 0;

	if (*asked == 0) {
		return;
	}
	*asked = 0;
	say("novatek: regulator %s: vote withdrawn\n", name);
	(void)rpmh_write(&address, &off, 1);
}

/* ---- bit-banged I2C --------------------------------------------------------------------------- */

#include "i2c_gpio.h"

static struct i2c_gpio i2c_bus;
static const char not_at_rest[] = "the I2C bus is not at rest", not_acknowledged[] = "nobody acknowledged";
static const char *failed = not_acknowledged;
static unsigned refusals_said;
static uint32_t bus_found_cfg[2], bus_found_io[2];
static bool bus_found;
static uint8_t fw_addr = 0x01;

static void
bus_record(void)
{
	if (__atomic_load_n(&bus_found, __ATOMIC_SEQ_CST)) {
		return;
	}
	bus_found_cfg[0] = rd(GPIO_CFG(i2c_bus.sda));
	bus_found_cfg[1] = rd(GPIO_CFG(i2c_bus.scl));
	bus_found_io[0] = rd(GPIO_IO(i2c_bus.sda));
	bus_found_io[1] = rd(GPIO_IO(i2c_bus.scl));
	__atomic_store_n(&bus_found, true, __ATOMIC_SEQ_CST);
}

static void
bus_give_back(void)
{
	for (unsigned i = 0; i < 2; i++) {
		i2c_bus.found_cfg[i] = bus_found_cfg[i];
		i2c_bus.found_io[i] = bus_found_io[i];
	}
	i2c_gpio_give_back(&i2c_bus);
	__atomic_store_n(&on_bus, false, __ATOMIC_SEQ_CST);
}

static bool
bus_take(void)
{
	bus_record();
	__atomic_store_n(&on_bus, true, __ATOMIC_SEQ_CST);
	if (i2c_gpio_take(&i2c_bus)) {
		return true;
	}
	bus_give_back();
	if (refusals_said++ < 4) {
		say("novatek: the I2C bus is not at rest (gpio%u=%u, gpio%u=%u): not touched\n", PIN_SDA,
		    i2c_gpio_level(PIN_SDA), PIN_SCL, i2c_gpio_level(PIN_SCL));
	}
	failed = not_at_rest;
	return false;
}

static bool
addr_probe(uint8_t addr)
{
	bool ack;

	if (!bus_take()) {
		return false;
	}
	i2c_gpio_start(&i2c_bus);
	ack = i2c_gpio_write(&i2c_bus, (uint8_t)(addr << 1));
	i2c_gpio_stop(&i2c_bus);
	bus_give_back();
	if (!ack) {
		failed = not_acknowledged;
	}
	return ack;
}

static bool
regs_read_addr(uint8_t addr, uint8_t reg, uint8_t *values, unsigned count)
{
	bool answered;

	if (!bus_take()) {
		return false;
	}
	i2c_gpio_start(&i2c_bus);
	answered = i2c_gpio_write(&i2c_bus, (uint8_t)(addr << 1)) && i2c_gpio_write(&i2c_bus, reg);
	if (answered) {
		i2c_gpio_start(&i2c_bus);
		answered = i2c_gpio_write(&i2c_bus, (uint8_t)(addr << 1 | 1));
		for (unsigned i = 0; answered && i < count; i++) {
			values[i] = i2c_gpio_read(&i2c_bus, i + 1 < count);
		}
	}
	i2c_gpio_stop(&i2c_bus);
	bus_give_back();
	if (!answered) {
		failed = not_acknowledged;
	}
	return answered;
}

static bool
regs_write_addr(uint8_t addr, uint8_t reg, uint8_t value)
{
	bool answered;

	if (!bus_take()) {
		return false;
	}
	i2c_gpio_start(&i2c_bus);
	answered = i2c_gpio_write(&i2c_bus, (uint8_t)(addr << 1)) &&
	    i2c_gpio_write(&i2c_bus, reg) &&
	    i2c_gpio_write(&i2c_bus, value);
	i2c_gpio_stop(&i2c_bus);
	bus_give_back();
	if (!answered) {
		failed = not_acknowledged;
	}
	return answered;
}

/* ---- touch state and posting ------------------------------------------------------------------ */

static struct { bool down; uint32_t x, y; } contact[NVT_TS_CONTACTS];
static unsigned contacts = NVT_TS_CONTACTS;
static uint32_t flip, trace, steps = 5;
static uint32_t panel_x, panel_y;
static bool looking_only;
static bool int_active_low;
static struct { uint32_t looks, reports, bad, reads_failed, positions; } seen;

static unsigned
fingers_down(void)
{
	unsigned down = 0;

	for (unsigned id = 0; id < contacts; id++) {
		down += contact[id].down;
	}
	return down;
}

static void
report(const struct novatek_frame *frame)
{
	for (uint32_t id = 0; id < contacts; id++) {
		uint32_t x, y;

		if (!(frame->active & (1u << id))) {
			if (contact[id].down) {
				hakios_touch_post(HAKIOS_TOUCH_UP, id, contact[id].x, contact[id].y);
				contact[id].down = false;
			}
			continue;
		}
		x = (uint32_t)frame->x[id] * 65535 / panel_x;
		y = (uint32_t)frame->y[id] * 65535 / panel_y;
		if (flip & 1) {
			x = 65535 - x;
		}
		if (flip & 2) {
			y = 65535 - y;
		}
		if (!contact[id].down) {
			if (trace && seen.positions < 40) {
				say("novatek: finger %u down at %u, %u (of %u x %u)\n", id,
				    frame->x[id], frame->y[id], panel_x, panel_y);
			}
			hakios_touch_post(HAKIOS_TOUCH_DOWN, id, x, y);
		} else if (contact[id].x != x || contact[id].y != y) {
			hakios_touch_post(HAKIOS_TOUCH_MOVE, id, x, y);
		}
		contact[id].down = true;
		contact[id].x = x;
		contact[id].y = y;
		seen.positions++;
	}
}

static void
release(void)
{
	const struct novatek_frame nobody = { 0 };

	report(&nobody);
}

/* ---- pins, reset and identification ----------------------------------------------------------- */

#define KEPT_PINS               3
static unsigned pin_number[KEPT_PINS];
static uint32_t pin_found_cfg[KEPT_PINS], pin_found_io[KEPT_PINS];
static unsigned pins_kept;
static bool powered;

static void
show_pins(void)
{
	uint32_t sc = rd(GPIO_CFG(PIN_SDA)), si = rd(GPIO_IO(PIN_SDA));
	uint32_t cc = rd(GPIO_CFG(PIN_SCL)), ci = rd(GPIO_IO(PIN_SCL));
	uint32_t ic = rd(GPIO_CFG(PIN_INT)), ii = rd(GPIO_IO(PIN_INT));
	uint32_t rc = rd(GPIO_CFG(PIN_RESET)), ri = rd(GPIO_IO(PIN_RESET));

	say("novatek: step 1: pins: sda gpio%u (cfg %#x, in %u), scl gpio%u (cfg %#x, in %u), "
	    "int gpio%u (cfg %#x, in %u), reset gpio%u (cfg %#x, out %u)\n",
	    PIN_SDA, sc, si & 1, PIN_SCL, cc, ci & 1,
	    PIN_INT, ic, ii & 1, PIN_RESET, rc, (ri >> 1) & 1);
}

static void
pins_record(void)
{
	pins_kept = 0;
	pin_number[pins_kept++] = PIN_RESET;
	pin_number[pins_kept++] = PIN_INT;
	if (HAS_AVDD) {
		pin_number[pins_kept++] = PIN_AVDD;
	}
	for (unsigned i = 0; i < pins_kept; i++) {
		pin_found_cfg[i] = rd(GPIO_CFG(pin_number[i]));
		pin_found_io[i] = rd(GPIO_IO(pin_number[i]));
	}
	__atomic_store_n(&powered, true, __ATOMIC_SEQ_CST);
}

static void
power_off(void)
{
	if (!__atomic_load_n(&powered, __ATOMIC_SEQ_CST)) {
		return;
	}
	gpio_output(PIN_RESET, false, PULL_NONE, 2);
	if (WIRED->analog_supply != NULL) {
		supply_off(WIRED->analog_supply, &analog_supply_at);
	}
	if (WIRED->io_supply != NULL) {
		supply_off(WIRED->io_supply, &io_supply_at);
	}
	for (unsigned i = 0; i < pins_kept; i++) {
		if (pin_number[i] != PIN_RESET) {
			wr(GPIO_IO(pin_number[i]), pin_found_io[i] & 2);
		}
		wr(GPIO_CFG(pin_number[i]), pin_found_cfg[i]);
	}
	__atomic_store_n(&powered, false, __ATOMIC_SEQ_CST);
	say("novatek: powered off: in reset, pins restored\n");
}

static void
reset_pulse(void)
{
	gpio_set(PIN_RESET, false);
	wait_ms(RESET_LOW_MS);
	gpio_set(PIN_RESET, true);
	wait_ms(RESET_WAIT_MS);
}

static bool
identify(unsigned tries)
{
	uint8_t raw[NVT_TS_PARAMS_SIZE];
	struct novatek_params p;
	bool answered = false;

	for (unsigned attempt = 0; attempt < tries && !answered && !__atomic_load_n(&leaving, __ATOMIC_SEQ_CST); attempt++) {
		if (attempt != 0) {
			wait_ms(IDENTITY_GAP_MS);
		}
		answered = regs_read_addr(fw_addr, NVT_TS_PARAMS_START, raw, sizeof(raw));
	}
	if (!answered) {
		say("novatek: no response at 0x%02x (%s); bootloader 0x%02x ack=%s\n",
		    fw_addr, failed, NVT_BLDR_ADDR, addr_probe(NVT_BLDR_ADDR) ? "yes" : "no");
		return false;
	}
	novatek_params_decode(raw, &p);
	say("novatek: params at 0x%02x: %u x %u, max_touches=%u, irq_type=%u, chip_id=0x%02x\n",
	    fw_addr, p.width, p.height, p.max_touches, p.irq_type, p.chip_id);
	if (p.chip_id == 0x00 || p.chip_id == 0xff) {
		say("novatek: chip_id 0x%02x looks invalid (no firmware running)\n", p.chip_id);
		return false;
	}
	if (p.width > 0 && p.width <= NVT_TS_COORDINATE_MAX && p.height > 0 && p.height <= NVT_TS_COORDINATE_MAX) {
		panel_x = p.width;
		panel_y = p.height;
	}
	if (p.max_touches > 0 && p.max_touches <= NVT_TS_CONTACTS && p.max_touches < contacts) {
		contacts = p.max_touches;
	}
	int_active_low = (p.irq_type == 1 || p.irq_type == 3);
	return true;
}

enum bring_up { READY, NO_CHIP, STEPS_MADE };

static enum bring_up
bring_up(void)
{
	show_pins();
	if (steps < 2) {
		return STEPS_MADE;
	}
	say("novatek: step 2: configuring reset (gpio%u) and int (gpio%u)\n", PIN_RESET, PIN_INT);
	pins_record();
	gpio_output(PIN_RESET, true, PULL_NONE, 2);
	gpio_configure(PIN_INT, 0, PULL_DOWN, 2, false);
	wait_ms(1);
	if (WIRED->io_supply != NULL && !supply_on(WIRED->io_supply, IO_MILLIVOLTS, &io_supply_at)) {
		return NO_CHIP;
	}
	if (WIRED->analog_supply != NULL && !supply_on(WIRED->analog_supply, WIRED->analog_mv, &analog_supply_at)) {
		return NO_CHIP;
	}
	if (HAS_AVDD) {
		gpio_output(PIN_AVDD, true, PULL_NONE, 2);
	}
	if (WIRED->io_supply != NULL || WIRED->analog_supply != NULL || HAS_AVDD) {
		wait_ms(SUPPLY_SETTLE_MS);
	}
	if (steps < 3) {
		return STEPS_MADE;
	}
	say("novatek: step 3: resetting chip (gpio%u)\n", PIN_RESET);
	reset_pulse();
	if (steps < 4) {
		return STEPS_MADE;
	}
	say("novatek: step 4: reading parameters at 0x%02x (gpio%u, gpio%u)\n", fw_addr, PIN_SDA, PIN_SCL);
	if (!identify(2)) {
		say("novatek: trying bootloader reset at 0x%02x\n", NVT_BLDR_ADDR);
		(void)regs_write_addr(NVT_BLDR_ADDR, 0x00, 0x69);
		wait_ms(RESET_WAIT_MS);
		if (!identify(IDENTITY_TRIES)) {
			return NO_CHIP;
		}
	}
	return steps < 5 ? STEPS_MADE : READY;
}

static void
look(void)
{
	say("novatek: touchscreen=-1: looking only\n");
	show_pins();
	say("novatek: step 4: probing 0x%02x (params) and 0x%02x (bootloader) without reset or writes\n",
	    fw_addr, NVT_BLDR_ADDR);
	(void)identify(1);
	say("novatek: touchscreen=-1: nothing powered, configured or written\n");
}

/* ---- thread & polling ------------------------------------------------------------------------- */

static bool
begin(void)
{
	__atomic_store_n(&busy, true, __ATOMIC_SEQ_CST);
	if (__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
		__atomic_store_n(&busy, false, __ATOMIC_SEQ_CST);
		return false;
	}
	return true;
}

static void
done(void)
{
	__atomic_store_n(&busy, false, __ATOMIC_SEQ_CST);
}

static struct { unsigned failures, resets; uint64_t last_good_us, last_failure_us; } trouble;

static void
heard(uint64_t now)
{
	trouble.failures = 0;
	trouble.last_good_us = now;
	if (trouble.resets != 0 && now - trouble.last_failure_us >= TROUBLE_FORGOTTEN_US) {
		trouble.resets = 0;
	}
}

static bool
poll_once(unsigned tick)
{
	uint8_t points[NVT_TS_CONTACTS * NVT_TS_SLOT_BYTES];
	struct novatek_frame frame;
	bool int_asserted = int_active_low ? !gpio_get(PIN_INT) : gpio_get(PIN_INT);
	bool down = fingers_down() != 0, got;
	uint64_t now;

	if (!int_asserted && !down && tick % IDLE_LOOKS != 0) {
		return true;
	}
	seen.looks++;
	got = regs_read_addr(fw_addr, NVT_TS_TOUCH_START, points, contacts * NVT_TS_SLOT_BYTES);
	now = now_us();
	if (got && novatek_decode(points, contacts, panel_x, panel_y, &frame)) {
		heard(now);
		seen.reports++;
		report(&frame);
	} else {
		seen.bad++;
		seen.reads_failed += !got;
		trouble.last_failure_us = now;
		if (seen.bad <= 4) {
			if (got) {
				say("novatek: invalid report (%02x %02x %02x %02x %02x %02x)\n",
				    points[0], points[1], points[2], points[3], points[4], points[5]);
			} else {
				say("novatek: report read failed: %s\n", failed);
			}
		}
		if (down && now - trouble.last_good_us >= LIFT_US) {
			release();
		}
		if (++trouble.failures >= TROUBLE_LOOKS) {
			release();
			if (trouble.resets++ >= TROUBLE_RESETS) {
				return false;
			}
			reset_pulse();
			if (!identify(IDENTITY_TRIES)) {
				return false;
			}
			trouble.failures = 0;
		}
	}
	if (tick % (60 * 1000 / POLL_MS) == 0) {
		say("novatek: so far %u reports in %u looks (%u bad, %u reads failed), %u positions; gpio%u=%s\n",
		    seen.reports, seen.looks, seen.bad, seen.reads_failed, seen.positions,
		    PIN_INT, gpio_get(PIN_INT) ? "high" : "low");
	}
	return true;
}

static void
novatek_thread(__unused void *parameter, __unused wait_result_t result)
{
	bool supplied = WIRED->io_supply != NULL || WIRED->analog_supply != NULL;
	enum bring_up made;

	tlmm = ml_io_map(TLMM_PHYS, TLMM_SIZE);
	if (tlmm == 0) {
		say("novatek: TLMM could not be mapped\n");
		thread_terminate(current_thread());
		return;
	}
	if (looking_only) {
		if (begin()) {
			look();
			done();
		}
		thread_terminate(current_thread());
		return;
	}
	if (supplied) {
		rsc = ml_io_map(RSC_PHYS, RSC_SIZE);
		cmd_db = ml_io_map_wcomb(CMD_DB_PHYS, CMD_DB_SIZE);
	}
	if (!begin()) {
		thread_terminate(current_thread());
		return;
	}
	if (supplied && (rsc == 0 || cmd_db == 0)) {
		say("novatek: RPMh or cmd-db could not be mapped\n");
		made = NO_CHIP;
	} else {
		made = bring_up();
	}
	if (made != READY) {
		if (made == STEPS_MADE) {
			say("novatek: stopping here (nvt_steps=%u)\n", steps);
		} else {
			say("novatek: touch screen unavailable\n");
		}
		power_off();
		done();
		thread_terminate(current_thread());
		return;
	}
	done();
	say("novatek: step 5: touch screen ready, %u x %u, %u fingers (int gpio%u, %u ms)\n",
	    panel_x, panel_y, contacts, PIN_INT, POLL_MS);
	trouble.last_good_us = now_us();
	for (unsigned tick = 1; begin(); tick++) {
		if (!poll_once(tick)) {
			release();
			say("novatek: stopped: chip did not recover\n");
			power_off();
			done();
			break;
		}
		done();
		wait_ms(POLL_MS);
	}
	thread_terminate(current_thread());
}

static bool started;

void
hakios_novatek_init(void)
{
	const struct hakios_board *b = hakios_board();
	int32_t enabled = 0;
	thread_t thread;

	if (!PE_parse_boot_argn("touchscreen", &enabled, sizeof(enabled)) || !enabled) {
		return;
	}
	looking_only = enabled == -1;
	if (b == NULL || b->pins.tlmm == 0) {
		say("novatek: disabled: SoC file has no pins { }\n");
		return;
	}
	if (WIRED->sda == WIRED->scl || WIRED->address == 0 || WIRED->interrupt == WIRED->reset) {
		say("novatek: disabled: invalid touch-i2c { } wiring\n");
		return;
	}
	if ((WIRED->io_supply != NULL || WIRED->analog_supply != NULL) && (b->rpmh.cmd_db == 0 || b->rpmh.rsc == 0)) {
		say("novatek: disabled: touch-i2c { } names a supply, and SoC file has no rpmh { }\n");
		return;
	}
	if (WIRED->analog_supply != NULL && WIRED->analog_mv == 0) {
		say("novatek: disabled: analog supply missing analog-millivolts\n");
		return;
	}
	contacts = WIRED->contacts;
	panel_x = WIRED->max_x;
	panel_y = WIRED->max_y;
	if (contacts == 0 || contacts > NVT_TS_CONTACTS || panel_x == 0 || panel_y == 0 ||
	    panel_x > NVT_TS_COORDINATE_MAX || panel_y > NVT_TS_COORDINATE_MAX) {
		say("novatek: disabled: invalid contacts=%u or coordinates=%ux%u\n", contacts, panel_x, panel_y);
		return;
	}
	fw_addr = (WIRED->address == NVT_BLDR_ADDR) ? 0x01 : (uint8_t)WIRED->address;
	i2c_bus.sda = PIN_SDA;
	i2c_bus.scl = PIN_SCL;
	PE_parse_boot_argn("touch_flip", &flip, sizeof(flip));
	PE_parse_boot_argn("nvt_trace", &trace, sizeof(trace));
	PE_parse_boot_argn("nvt_steps", &steps, sizeof(steps));
	if (steps == 0) {
		say("novatek: nvt_steps=0: nothing is done\n");
		return;
	}
	__atomic_store_n(&started, true, __ATOMIC_SEQ_CST);
	if (kernel_thread_start(novatek_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		__atomic_store_n(&started, false, __ATOMIC_SEQ_CST);
		say("novatek: cannot start touch thread\n");
	}
}

void
hakios_novatek_quiesce(void)
{
	unsigned clocks = 0;

	if (!__atomic_load_n(&started, __ATOMIC_SEQ_CST)) {
		return;
	}
	__atomic_store_n(&leaving, true, __ATOMIC_SEQ_CST);
	for (unsigned i = 0; i < 100 && __atomic_load_n(&busy, __ATOMIC_SEQ_CST); i++) {
		spin_us(1000);
	}
	if (tlmm == 0) {
		return;
	}
	if (__atomic_load_n(&on_bus, __ATOMIC_SEQ_CST)) {
		i2c_gpio_stop(&i2c_bus);
		bus_give_back();
		if (!i2c_gpio_level(PIN_SDA) || !i2c_gpio_level(PIN_SCL)) {
			bool came_back = i2c_gpio_unwedge(&i2c_bus, &clocks);

			bus_give_back();
			if (came_back) {
				say("novatek: quiesce: bus unwedged after %u clocks\n", clocks);
			} else {
				say("novatek: quiesce: I2C bus stuck (gpio%u=%u, gpio%u=%u)\n",
				    PIN_SDA, i2c_gpio_level(PIN_SDA), PIN_SCL, i2c_gpio_level(PIN_SCL));
			}
		}
	}
	if (__atomic_load_n(&powered, __ATOMIC_SEQ_CST)) {
		say("novatek: quiesce: %u reports in %u looks\n", seen.reports, seen.looks);
	}
	power_off();
}
