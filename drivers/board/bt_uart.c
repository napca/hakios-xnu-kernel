/*
 * Qualcomm Bluetooth on a QUP GENI UART: power, the UART, H4 identification and, a level further, the controller
 * handed to Darwin (board/bt_host.c: bluetoothd's service, nodes, Skywalk channel and kernel control), H4
 * packets either way through the UART. Before it is handed over it is given the firmware bluetooth { } names, the
 * phone's own patch and configuration (board/bt_qca.h); without them it runs what its ROM has.
 * Wiring and resource names come from bluetooth { } and the SoC file. Register layouts and HCI
 * framing: Linux drivers/tty/serial/qcom_geni_serial.c, drivers/soc/qcom/qcom-geni-se.c,
 * drivers/pinctrl/qcom/pinctrl-spmi-gpio.c and drivers/bluetooth/btqca.{c,h}.
 * Inspect before powering; refuse a non-UART SE, a busy engine, or an unsupported PMIC arbiter.
 */
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <sys/board/bt.h>
#include <sys/board/input.h>
#include <sys/errno.h>

#include "kernel.h"
#include "board.h"
#include "mmio.h"
#include "time.h"
#include "log.h"
#include "cmd_db.h"
#include "spmi.h"
#include "bt_hci.h"
#include "bt_qca.h"
#include "qcom_cc.h"

static vm_offset_t se, gcc, tlmm, wrapper, db, rsc_base, enable_read, enable_write;
static bool returning, enable_changed, uart_changed, pins_changed, rcg_changed;
static uint32_t rail[8], rf_clock, saved_rcg[5], saved_pins[5];
static struct hakios_cc gcc_cc = { .name = "gcc" };
static struct hakios_cc_journal gcc_votes;      /* the votes clocks_on() added: dropped at cleanup */
static unsigned rails_added;
static bool rf_added;
static unsigned uart_sampling;
static uint32_t uart_source = 7372800, uart_level, saved_selector;
static bool se6_dfs, selector_changed;
static bool wcn_poco_se6(void);
static bool wcn_powered;
#define W (&hakios_board()->bluetooth)
#define HAKIOS_TLMM tlmm
#include "tlmm.h"

/* RPMh's shared polling helper must spin, never sleep, when the other cores have been stopped. */
static void
bt_wait_us(uint32_t us)
{
	if (returning) {
		spin_us(us);
	} else {
		sleep_us(us);
	}
}
#define sleep_us bt_wait_us
#include "rpmh.h"
#undef sleep_us

#define SE(r) (se + (r))
#define RCG(r) (gcc + W->clock_source + (r))
#define VOTE (gcc + W->vote_register)
#define START (1u << 27)
#define UART_RFR_OPEN (1u << 7)
#define UART_CTS_MASK (1u << 1)
#define M_DONE 1u
#define M_ERRORS 0x3300002eu  /* command failure, overrun, illegal command, command abort */
#define M_CANCELLED (1u << 4)
#define M_ABORTED (1u << 5)
#define S_ERRORS 0x3300002eu

static bool
rpmh_write(const uint32_t *address, const uint32_t *data, unsigned count)
{
	const char *problem;

	if (!returning) {
		hakios_rpmh_lock();
	}
	problem = hakios_rpmh_send_rsc(rsc_base, hakios_board()->rpmh.tcs_offset, address, data, count);
	if (!returning) {
		hakios_rpmh_unlock();
	}
	if (problem) {
		hakios_say("bt-uart: RPMh: %s\n", problem);
	}
	return problem == NULL;
}

static bool
pmic_write(uint8_t reg, uint8_t value)
{
	const char *problem;

	if (!returning) {
		hakios_spmi_lock();
	}
	problem = hakios_spmi_write(enable_write, reg, value);
	if (!returning) {
		hakios_spmi_unlock();
	}
	if (problem) {
		hakios_say("bt-uart: enable GPIO write %#x: %s\n", reg, problem);
	}
	return problem == NULL;
}

/* Every resource is resolved and type-checked before the first regulator vote. */
static bool
resources(void)
{
	const struct cmd_db_header *header = (const struct cmd_db_header *)db;

	if (!hakios_cmd_db_valid(header)) {
		hakios_say("bt-uart: invalid command database\n");
		return false;
	}
	const unsigned count = (W->rf_clock != NULL && W->rf_clock[0] != 0) ? W->supply_count + 1 : W->supply_count;

	for (unsigned i = 0; i < count; i++) {
		const char *name = i == W->supply_count ? W->rf_clock : W->supplies[i];
		uint32_t address = hakios_cmd_db_address(header, hakios_board()->rpmh.cmd_db_size, name);

		hakios_say("bt-uart: resource %s at %#x\n", name, address);
		if (!address || ((address >> 16) & 15) != 4) {
			hakios_say("bt-uart: resource is not VRM; stopping\n");
			return false;
		}
		if (i == W->supply_count) {
			rf_clock = address;
		} else {
			rail[i] = address;
		}
	}
	return true;
}

/* The engine's three clocks running (the halt registers bluetooth { } names: bit 31 is set while a clock is off) */
static bool
engine_clocked(void)
{
	for (unsigned i = 0; i < 3; i++) {
		if (rd(gcc + W->clocks[i]) & (1u << 31)) {
			return false;
		}
	}
	return true;
}

static bool engine_looked_at;

/* The engine's own registers, read only while it is clocked (a read of a block whose clock is off can hang the bus):
 * a UART's, at rest */
static bool
engine_ready(void)
{
	uint32_t revision = rd(SE(0x68));

	engine_looked_at = true;
	hakios_say("bt-uart: GENI_FW_REVISION_RO %#x (protocol %u), QUP HW version %#x\n",
	    revision, (revision >> 8) & 0xff, rd(wrapper + 4));
	if (((revision >> 8) & 0xff) != 2) {
		hakios_say("bt-uart: SE protocol is not UART (2); stopping\n");
		return false;
	}
	if ((rd(SE(0x40)) & 0x1001) || (rd(SE(0x64)) & 1) || (rd(SE(0x800)) & 0xfffffff)) {
		hakios_say("bt-uart: SE busy, TX FIFO not empty or FIFO interface disabled; stopping\n");
		return false;
	}
	return true;
}

static bool
inspect(void)
{
	struct hakios_spmi arb = { 0 };         /* (all of it set by hakios_spmi_map; a compiler that cannot see so is told) */
	bool mapped = hakios_spmi_map(&arb);
	static const uint8_t regs[] = { 0x05, 0x40, 0x41, 0x42, 0x44, 0x45, 0x46 };

	const unsigned pin_count = W->enable_ppid ? 5 : 4;

	hakios_say("bt-uart: GCC votes %#x, halt %#x %#x %#x; RCG cmd %#x cfg %#x\n", rd(VOTE),
	    rd(gcc + W->clocks[0]), rd(gcc + W->clocks[1]), rd(gcc + W->clocks[2]), rd(RCG(0)), rd(RCG(4)));
	for (unsigned i = 0; i < pin_count; i++) {
		unsigned pin = i == 4 ? W->sw_ctrl : W->uart_pins[i];

		saved_pins[i] = rd(GPIO_CFG(pin));
		hakios_say("bt-uart: gpio%u cfg %#x level %u\n", pin, saved_pins[i], gpio_get(pin));
	}
	if (!engine_clocked()) {
		hakios_say("bt-uart: the serial engine's clocks are off: its registers are read once they are on, not before\n");
	} else if (!engine_ready()) {
		return false;
	}
	if (!W->enable_ppid) {
		return resources();
	}
	if (!mapped) {
		hakios_say("bt-uart: unsupported SPMI arbiter version %#x; stopping\n", arb.version);
		return false;
	}
	for (unsigned n = 0; n < arb.channels; n++) {
		if (SPMI_ID_OF(hakios_spmi_channel_map(&arb, n)) == W->enable_ppid &&
		    hakios_spmi_channel_owner(&arb, n) == arb.system) {
			enable_read = hakios_spmi_observer(&arb, n);
			enable_write = hakios_spmi_map_write(&arb, n);
			break;
		}
	}
	if (!enable_read || !enable_write) {
		hakios_say("bt-uart: no owned enable GPIO channel for PPID %#x\n", W->enable_ppid);
		return false;
	}
	for (unsigned i = 0; i < sizeof(regs); i++) {
		uint8_t value = 0;
		const char *problem;

		hakios_spmi_lock();
		problem = hakios_spmi_read(enable_read, regs[i], &value, 1);
		hakios_spmi_unlock();
		if (problem) {
			hakios_say("bt-uart: enable GPIO read: %s\n", problem);
			return false;
		}
		hakios_say("bt-uart: enable GPIO reg %#x = %#x\n", regs[i], value);
		/* Linux pinctrl-spmi-gpio: LV/MV GPIO subtypes 0x10..0x13. */
		if (i == 0 && (value < 0x10 || value > 0x13)) {
			hakios_say("bt-uart: enable GPIO is not LV/MV; stopping\n");
			return false;
		}
	}
	return resources();
}

static bool
power_on(void)
{
	for (unsigned i = 0; i < W->supply_count; i++) {
		uint32_t address[] = { rail[i], rail[i] + 8, rail[i] + 4 };
		uint32_t value[] = { W->supply_mv[i], 7, 1 };

		hakios_say("bt-uart: supply %s %u mV on\n", W->supplies[i], W->supply_mv[i]);
		/* Remember even an unacknowledged request: it may have reached the resource. */
		rails_added = i + 1;
		/* SDM845 command-database names are lowercase; newer boards also
		 * use uppercase LDO names. Both need voltage, HPM, then enable. */
		if (W->supplies[i][0] == 'L' || W->supplies[i][0] == 'l') {
			if (!rpmh_write(&address[0], &value[0], 1) || !rpmh_write(&address[1], &value[1], 1) ||
			    !rpmh_write(&address[2], &value[2], 1)) {
				return false;
			}
		} else {
			if (!rpmh_write(&address[0], &value[0], 1) || !rpmh_write(&address[2], &value[2], 1)) {
				return false;
			}
		}
		sleep_ms(1);
	}
	if (rf_clock != 0) {
		uint32_t address = rf_clock + 4, value = 1;

		rf_added = true;
		hakios_say("bt-uart: RF clock %s on\n", W->rf_clock);
		if (!rpmh_write(&address, &value, 1)) {
			return false;
		}
	}
	if (!W->enable_ppid) {
		sleep_ms(5);
		pins_changed = true;
		return true;
	}
	/* Controller power/reset timing from the vendor Bluetooth power sequence. */
	sleep_ms(5);
	enable_changed = true;
	hakios_say("bt-uart: BT_EN low for 10 ms\n");
	if (!pmic_write(0x44, 0) || !pmic_write(0x40, 1) || !pmic_write(0x46, 0x80)) {
		return false;
	}
	sleep_ms(10);
	if (!pmic_write(0x44, 0x80)) {
		return false;
	}
	hakios_say("bt-uart: BT_EN high\n");
	pins_changed = true;
	gpio_configure(W->sw_ctrl, 0, PULL_NONE, 2, false);
	for (unsigned i = 0; i < 200 && !gpio_get(W->sw_ctrl); i++) {
		sleep_ms(1);
	}
	hakios_say("bt-uart: sw-ctrl %s after wait (200 ms maximum)\n", gpio_get(W->sw_ctrl) ? "high" : "low");
	sleep_ms(100);
	return true;
}

static bool
wait_clear(vm_offset_t address, uint32_t mask, unsigned tries)
{
	for (unsigned i = 0; i < tries; i++) {
		if (!(rd(address) & mask)) {
			return true;
		}
		bt_wait_us(10);
	}
	return false;
}

/* SDM845 gcc_parent_map_0, clk-rcg2.c. Only accept exact integral Hz;
 * a truncated quotient must not qualify a preset for the power pulses. */
static uint32_t
se6_source(uint32_t cfg, uint32_t m, uint32_t encoded_n)
{
	static const uint32_t parent[] = { 19200000, 600000000, 0, 0, 0, 0, 300000000, 0 };
	uint64_t num = parent[(cfg >> 8) & 7], den = 1;
	uint32_t hid = cfg & 31, mode = (cfg >> 12) & 3;
	if (hid) {
		num *= 2;
		den = hid + 1;
	}
	if (mode) {
		m &= 0xffff;
		uint32_t n = (~encoded_n & 0xffff) + m;
		if (mode != 2 || !m || n > 0xffff || n <= m) return 0;
		num *= m;
		den *= n;
	}
	return num % den == 0 ? (uint32_t)(num / den) : 0;
}

static uint32_t
se6_preset(unsigned level)
{
	return se6_source(rd(RCG(0x1c + 4 * level)), rd(RCG(0x5c + 4 * level)), rd(RCG(0x9c + 4 * level)));
}

static bool
clocks_on(void)
{
	uint32_t mask = 0;

	for (unsigned i = 0; i < 5; i++) {
		mask |= 1u << W->votes[i];
	}
	gcc_cc.base = gcc;
	(void)hakios_cc_votes_on(&gcc_votes, &gcc_cc, W->vote_register, mask, "qup");
	for (unsigned i = 0; i < 3; i++) {
		if (!wait_clear(gcc + W->clocks[i], 1u << 31, 1000)) {
			hakios_say("bt-uart: GCC clock %u stays off\n", i);
			return false;
		}
	}
	if (!wait_clear(RCG(0), 1, 500)) {
		hakios_say("bt-uart: RCG already busy\n");
		return false;
	}
	if (wcn_poco_se6()) {
		if (W->clock_source != 0x17754) return false;
		uint32_t dfsr = rd(RCG(0x14));
		se6_dfs = (dfsr & 1) != 0;
		uart_level = 0;
		uart_source = 7372800;
		hakios_say("bt-uart: SE6 DFSR %#x\n", dfsr);
		if (se6_dfs) {
			/* GENI's three-bit selector controls the rate here, not CFG/M/N/D.
			 * Require an exact 115200 divisor and room for 2400 at both sampling rates. */
			uint32_t best = 0;
			for (unsigned l = 0; l < 8; l++) {
				uint32_t hz = se6_preset(l);
				hakios_say("bt-uart: SE6 preset %u: %u Hz\n", l, hz);
				if (hz && !(hz % (115200 * 32)) && hz / (2400 * 16) <= 4095 && (!best || hz < best)) {
					best = hz;
					uart_level = l;
				}
			}
			if (!best) {
				hakios_say("bt-uart: no exact SE6 preset; UART withheld\n");
				return false;
			}
			uart_source = best;
			return true;
		}
	}
	for (unsigned i = 0; i < 5; i++) {
		saved_rcg[i] = rd(RCG(4 * i));
	}
	rcg_changed = true;
	/* 300 MHz * 384/15625 = 7,372,800 Hz, HID=1 (undivided), dual-edge MND. */
	wr(RCG(8), 384);
	wr(RCG(12), (~(15625u - 384)) & 0xffff);
	wr(RCG(16), (~15625u) & 0xffff);
	wr(RCG(4), 1 | (6 << 8) | (2 << 12));
	wr(RCG(0), rd(RCG(0)) | 1);
	if (!wait_clear(RCG(0), 1, 500)) {
		hakios_say("bt-uart: RCG update timed out\n");
		return false;
	}
	if (wcn_poco_se6() && (se6_source(rd(RCG(4)), rd(RCG(8)), rd(RCG(12))) != uart_source ||
	    (rd(RCG(16)) & 0xffff) != (~15625u & 0xffff))) {
		hakios_say("bt-uart: SE6 static source readback mismatch\n");
		return false;
	}
	hakios_say("bt-uart: GCC clocks on, SE source 7372800 Hz\n");
	return true;
}

static bool
uart_rate(unsigned baud)
{
	if ((baud != 2400 && baud != 115200) || (uart_sampling != 16 && uart_sampling != 32)) return false;
	unsigned unit = baud * uart_sampling, div = uart_source / unit;
	if (!div || div > 4095 || uart_source % unit) return false;
	uint32_t clk = (div << 4) | 1;
	wr(SE(0x48), clk);
	wr(SE(0x4c), clk);
	if (!wcn_poco_se6()) return true;
	for (unsigned i = 0; i < 100; i++) {
		uint32_t dfsr = rd(RCG(0x14));
		if ((dfsr & 1) == (unsigned)se6_dfs && (!se6_dfs || ((dfsr >> 1) & 15) == uart_level) &&
		    (rd(SE(0x7c)) & 7) == uart_level && rd(SE(0x48)) == clk && rd(SE(0x4c)) == clk) {
			uint32_t hz = se6_dfs ? se6_preset(uart_level) : se6_source(rd(RCG(4)), rd(RCG(8)), rd(RCG(12)));
			if (hz != uart_source) break;
			hakios_say("bt-uart: SE6 DFSR %#x selector %u source %u divider %u baud %u\n", dfsr, uart_level, hz, div, baud);
			return true;
		}
		bt_wait_us(10);
	}
	hakios_say("bt-uart: SE6 clock unconfirmed: DFSR %#x selector %#x M %#x S %#x\n",
	    rd(RCG(0x14)), rd(SE(0x7c)), rd(SE(0x48)), rd(SE(0x4c)));
	return false;
}

static bool
wcn_se6_wiring(void)
{
	return !W->enable_ppid && W->serial_engine == 0x00898000u &&
	    W->uart_pins[0] == 45 && W->uart_pins[1] == 46 && W->uart_pins[2] == 47 && W->uart_pins[3] == 48;
}

static bool
uart_init(unsigned sampling, bool flow)
{
	if (sampling != 16 && sampling != 32) {
		hakios_say("bt-uart: unsupported UART sampling rate\n");
		return false;
	}
	uint32_t depth = (rd(SE(0xe24)) >> 16) & 0x3f;
	unsigned div = uart_source / (115200 * sampling);

	/* A cancelled/aborted TX may still be active. Do not reprogram its
	 * clock, framing or pins for the next identification attempt. */
	if (rd(SE(0x40)) & 1u) {
		hakios_say("bt-uart: TX still active; no UART reconfiguration\n");
		return false;
	}
	if (depth < 4 || ((rd(SE(0xe24)) >> 24) & 0x3f) != 32) {
		hakios_say("bt-uart: unsupported TX FIFO geometry %#x\n", rd(SE(0xe24)));
		return false;
	}
	uint32_t rx_depth = (rd(SE(0xe28)) >> 16) & 0x3f;

	if (rx_depth < 4) {
		hakios_say("bt-uart: unsupported RX FIFO geometry\n");
		return false;
	}
	/* Beryllium's qup_uart6_4pin (sdm845.dtsi) biases the inputs:
	 * CTS down and RX idle high while the controller TX is undriven.
	 * Keep the former output biases on other boards with the same pins. */
	const bool output_bias = wcn_se6_wiring() && !wcn_poco_se6();
	for (unsigned i = 0; i < 4; i++) {
		uint32_t pull = !W->enable_ppid ? (i == 0 ? PULL_DOWN : i == 3 ? PULL_UP : PULL_NONE) : PULL_NONE;
		if (output_bias) {
			pull = i == 1 ? PULL_DOWN : i == 2 ? PULL_UP : PULL_NONE;
		}
		gpio_configure(W->uart_pins[i], W->uart_function, pull, 2, false);
	}
	uart_changed = true;
	uart_sampling = sampling;
	wr(SE(0xe18), 0);                 /* GSI events off, FIFO mode */
	wr(SE(0x618), 0xffffffff);
	wr(SE(0x648), 0xffffffff);
	wr(SE(0xc44), 0xffffffff);
	wr(SE(0xd44), 0xffffffff);
	wr(SE(0x28), rd(SE(0x28)) | 0x7f);
	wr(SE(0xe30), rd(SE(0xe30)) | 0xf);
	wr(SE(0x24), 0x7f);
	wr(SE(0x20), 1);
	wr(SE(0x258), rd(SE(0x258)) & ~1u);
	wr(SE(0x810), !W->enable_ppid ? 2 : (rx_depth - 3));
	wr(SE(0x814), rx_depth - 2);
	wr(SE(0x80c), !W->enable_ppid ? 2 : 0); /* TX watermark */
	wr(SE(0xe1c), 0xf);
	wr(SE(0x614), 0x7fc0007f);
	wr(SE(0x644), 0x7fc0007f);
	wr(SE(0x22c), 0);
	wr(SE(0x25c), flow ? 0 : 2);      /* UART_CTS_MASK clear: hardware flow control; set: CTS ignored */
	wr(SE(0x268), 8);
	wr(SE(0x26c), 0);
	wr(SE(0x280), 0);
	wr(SE(0x28c), 8);
	wr(SE(0x294), 160);
	wr(SE(0x2a4), 0);
	wr(SE(0x2a8), 0);
	wr(SE(0x2ac), 0);
	/* Linux packing: start bits 0,8,16,24; direction=0 (LSB first), length=7, stop on entry 3. */
	wr(SE(0x260), 0x4380e);
	wr(SE(0x264), 0xc3e0e);
	wr(SE(0x284), 0x4380e);
	wr(SE(0x288), 0xc3e0e);
	wr(SE(0x254), 0);
	if (wcn_poco_se6() && !selector_changed) {
		saved_selector = rd(SE(0x7c));
		selector_changed = true;
	}
	wr(SE(0x7c), uart_level);
	if (!uart_rate(115200)) return false;
	wr(SE(0x630), START);             /* UART_START_READ, once for both commands */
	hakios_say("bt-uart: UART 115200 8N1, %s, sampling %u divider %u, RX started\n", flow ? "CTS/RTS" : "no flow control",
	    sampling, div);
	return true;
}

static void uart_state(const char *when);

/*
 * A transmit that went wrong part way (the FIFO stayed full, an error, no done): the engine's command cancelled, or
 * aborted when it will not cancel, and its interrupts taken, so that the next command starts on an engine at rest --
 * not on one still busy with this one, whose words would go out as the rest of it. false.
 */
static bool
transmit_failed(void)
{
	/* Cancel clears the evidence that distinguishes CTS blocking from a
	 * running/empty engine. Read only status/configuration, never RX data. */
	uart_state("before TX cancel");
	wr(SE(0x604), 1u << 2);                 /* M_GENI_CMD_CTRL: cancel */
	for (unsigned i = 0; i < 100 &&
	    (!(rd(SE(0x610)) & M_CANCELLED) || (rd(SE(0x40)) & 1u)); i++) {
		bt_wait_us(10);
	}
	if (!(rd(SE(0x610)) & M_CANCELLED) || (rd(SE(0x40)) & 1u)) {
		wr(SE(0x604), 1u << 1);         /* abort */
		for (unsigned i = 0; i < 100 &&
		    (!(rd(SE(0x610)) & M_ABORTED) || (rd(SE(0x40)) & 1u)); i++) {
			bt_wait_us(10);
		}
	}
	if (rd(SE(0x40)) & 1u) {
		hakios_say("bt-uart: TX cancel/abort left command active; no further TX\n");
	}
	wr(SE(0x618), 0xffffffff);
	return false;
}

static bool
transmit(const uint8_t *bytes, unsigned length)
{
	uint32_t depth = (rd(SE(0xe24)) >> 16) & 0x3f;  /* (at least four words: uart_init() refused fewer) */

	if (rd(SE(0x40)) & 1u) {
		hakios_say("bt-uart: TX still active; no new command\n");
		return false;
	}
	wr(SE(0x618), 0xffffffff);
	wr(SE(0x270), length);
	/* SE6 timing reference: the same five-byte loopback and GETVER each
	 * occupy about 434 us at 115200. Bound the short polling phase; report
	 * elapsed time and the first observed loss of CTS only after the TX. */
	bool probe = wcn_poco_se6() && length == 5 && (rd(SE(0x22c)) ||
	    (bytes[0] == 1 && bytes[1] == 0 && bytes[2] == 0xfc && bytes[3] == 1 && bytes[4] == 0x19));
	uint64_t start = probe ? now_us() : 0;
	int blocked = -1;
	wr(SE(0x600), START);
	/* A word at a time, each once the FIFO has room for it: a packet of Darwin's is longer than the FIFO. */
	for (unsigned i = 0; i < length; i += 4) {
		uint32_t word = 0;

		for (unsigned j = 0; j < 4 && i + j < length; j++) {
			word |= (uint32_t)bytes[i + j] << (8 * j);
		}
		for (unsigned tries = 0; (rd(SE(0x800)) & 0xfffffff) >= depth; tries++) {
			if (tries >= 1000) {
				hakios_say("bt-uart: TX FIFO stays full\n");
				return transmit_failed();
			}
			bt_wait_us(100);
		}
		wr(SE(0x700), word);
	}
	/* (at 115200 baud a byte takes 87 us: the longest packet's last word leaves in about 90 ms) */
	for (unsigned i = 0, spins = 0; i < 1000 + length;) {
		uint32_t status = rd(SE(0x610));
		uint64_t elapsed = probe ? now_us() - start : 0;
		if (probe && blocked < 0 && (rd(SE(0x908)) & 2)) blocked = (int)elapsed;

		if (status & M_ERRORS) {
			hakios_say("bt-uart: TX error %#x\n", status);
			return transmit_failed();
		}
		if (status & M_DONE) {
			wr(SE(0x618), status);
			if (probe) hakios_say("bt-uart: SE6 five-byte TX done after %llu us, first CTS high %d us\n", (unsigned long long)elapsed, blocked);
			return true;
		}
		if (probe && elapsed < 1000 && spins++ < 500) {
			spin_us(2);
			continue;
		}
		bt_wait_us(100);
		i++;
	}
	if (probe) hakios_say("bt-uart: SE6 five-byte TX incomplete after %llu us, first CTS high %d us\n", (unsigned long long)(now_us() - start), blocked);
	hakios_say("bt-uart: TX timed out\n");
	return transmit_failed();
}

/* Keep unused bytes of a FIFO word, including when two H4 events share that word. */
static uint32_t rx_word;
static unsigned rx_left;

/*
 * A byte from the controller: one the FIFO's last word still holds whatever the time, else one that comes before
 * DEADLINE. (The deadline is the wait's measure: a count of tries was, and gave up after half a second whatever the
 * deadline said. The tries left are a backstop for a clock that does not move.)
 */
static bool
receive_byte(uint8_t *byte, uint64_t deadline)
{
	static unsigned said;
	unsigned errors = 0;

	for (unsigned tries = 0; tries < 1000000; tries++) {
		uint32_t irq;

		if (rx_left) {
			*byte = (uint8_t)rx_word;
			rx_word >>= 8;
			rx_left--;
			return true;
		}
		irq = rd(SE(0x640));

		if (irq) {
			wr(SE(0x648), irq);
			if (irq & S_ERRORS) {
				/* A stuck error used to bypass the deadline and sleep below,
				 * flooding the oops log for a million MMIO iterations. Bound
				 * diagnostics and honor the same receive deadline on errors. */
				if (errors++ < 4) hakios_say("bt-uart: RX error %#x\n", irq);
				if (!W->enable_ppid) {
					if (now_us() >= deadline) return false;
					bt_wait_us(100);
					continue;
				}
				return false;
			}
		}
		if (!rx_left) {
			uint32_t status = rd(SE(0x804)), words = status & 0x1ffffff;

			if (words) {
				rx_left = 4;
				if (words == 1 && (status & (1u << 31))) {
					unsigned valid = (status >> 28) & 7;

					if (valid > 4) {
						/* (taken out all the same: left in the FIFO, it would stop every read after it) */
						(void)rd(SE(0x780));
						rx_left = 0;
						if (said++ < 4) {
							hakios_say("bt-uart: the RX FIFO's last word said to hold %u bytes of 4: thrown away\n",
							    valid);
						}
						/* A continuously malformed FIFO must not bypass the
						 * caller's deadline or busy-spin through the backstop. */
						if (now_us() >= deadline) return false;
						bt_wait_us(100);
						continue;
					}
					rx_left = valid ? valid : 4;
				}
				rx_word = rd(SE(0x780));
				continue;
			}
		}
		if (now_us() >= deadline) {
			return false;
		}
		sleep_us(100);
	}
	return false;
}

/* What the engine and its lines say, for a log read afterwards. */
static void
uart_state(const char *when)
{
	hakios_say("bt-uart: %s: M_IRQ %#x S_IRQ %#x TX FIFO %#x RX FIFO %#x status %#x; RCG cfg %#x m %#x n %#x d %#x; "
	    "lines CTS %u RFR %u TX %u RX %u\n", when, rd(SE(0x610)), rd(SE(0x640)), rd(SE(0x800)), rd(SE(0x804)),
	    rd(SE(0x40)), rd(RCG(4)), rd(RCG(8)), rd(RCG(12)), rd(RCG(16)), gpio_get(W->uart_pins[0]),
	    gpio_get(W->uart_pins[1]), gpio_get(W->uart_pins[2]), gpio_get(W->uart_pins[3]));
	hakios_say("bt-uart: %s: M_CMD %#x S_CMD %#x TX_CFG %#x RFR %#x M_CLK %#x S_CLK %#x loop %#x\n",
	    when, rd(SE(0x600)), rd(SE(0x630)), rd(SE(0x25c)), rd(SE(0x2ac)), rd(SE(0x48)), rd(SE(0x4c)), rd(SE(0x22c)));
	hakios_say("bt-uart: %s: UART pin cfg CTS %#x RFR %#x TX %#x RX %#x\n", when,
	    rd(GPIO_CFG(W->uart_pins[0])), rd(GPIO_CFG(W->uart_pins[1])),
	    rd(GPIO_CFG(W->uart_pins[2])), rd(GPIO_CFG(W->uart_pins[3])));
	hakios_say("bt-uart: %s: IO output %#x macro %#x IOS %#x CGC %#x DMA %#x\n", when,
	    rd(SE(0x24)), rd(SE(0x240)), rd(SE(0x908)), rd(SE(0x28)), rd(SE(0x258)));
}

/* Stop the read command and empty the receive FIFO, so the next configuration starts clean. */
static bool
uart_stop_rx_mode(bool restarting)
{
	/* Do not issue another read while the previous S command is still active.
	 * Linux qcom_geni_serial_stop_rx_fifo cancels, then aborts on timeout. */
	if (rd(SE(0x40)) & (1u << 12)) {
		wr(SE(0x648), 0xffffffff);
		wr(SE(0x634), 1u << 2);
		if (!wait_clear(SE(0x40), 1u << 12, 1000)) {
			wr(SE(0x634), 1u << 1);
			if (!wait_clear(SE(0x40), 1u << 12, 1000)) {
				hakios_say("bt-uart: RX cancel and abort timed out; no restart\n");
				return false;
			}
			wr(SE(0x20), 1);       /* FORCE_DEFAULT after abort */
		}
	}
	/* Observe only words this stop already discards, after confirmed idle.
	 * Raw status preserves partial/malformed-word information without treating
	 * boot noise as H4 or extending the existing 64-word drain budget. */
	if (!W->enable_ppid && rx_left) {
		hakios_say("bt-uart: RX discard: cached %u bytes word %#x\n", rx_left, rx_word);
	}
	for (unsigned i = 0; i < 64; i++) {
		uint32_t status = rd(SE(0x804));
		if (!(status & 0x1ffffff)) break;
		uint32_t word = rd(SE(0x780));
		if (!W->enable_ppid && i < 4) {
			hakios_say("bt-uart: RX discard +%u: status %#x word %#x\n", i, status, word);
		}
	}
	wr(SE(0x648), 0xffffffff);
	rx_word = 0;
	rx_left = 0;
	/* A confirmed stop is enough for power-off, but stale bytes must
	 * never become the next command's response. Do not extend the drain. */
	if (restarting && (rd(SE(0x804)) & 0x1ffffff)) {
		hakios_say("bt-uart: RX FIFO still occupied after discard; no restart\n");
		return false;
	}
	return true;
}

static bool
uart_stop_rx(void)
{
	return uart_stop_rx_mode(true);
}

static bool receive_byte(uint8_t *byte, uint64_t deadline);

/* WCN3990 decodes these UART pulses outside HCI. Keep CTS masked until the
 * byte has left the shift register, not merely the FIFO (hci_qca.c/Fajita).
 * The same helper is used before clock rollback, including panic return. */
static bool
wcn_pulse(uint8_t byte, unsigned baud, unsigned after_us)
{
	/* In particular, a failed H4 command must not have its remaining bytes
	 * emitted at the power-pulse baud rate. */
	if (rd(SE(0x40)) & 1u) {
		hakios_say("bt-uart: TX still active; no power pulse or baud change\n");
		return false;
	}
	/* hci_uart_set_flow_control(true): mask CTS and deassert host RTS.
	 * Do not invite controller bytes while the baud/power state changes. */
	wr(SE(0x2ac), (1u << 31) | (1u << 1));
	wr(SE(0x25c), 2);
	if (!uart_rate(baud)) return false;
	if (!transmit(&byte, 1)) {
		hakios_say("bt-uart: WCN3990 pulse %#x at %u baud failed\n", byte, baud);
		return false;
	}
	bt_wait_us(10000 * 2400 / baud + 2000);
	/* Normally return RFR to the UART before the delay. POCO has no
	 * receiver during power-on: keep not-ready until FIFO RX is verified. */
	if (byte != 0xfc || !wcn_poco_se6()) wr(SE(0x2ac), 0);
	wr(SE(0x25c), 0);
	bt_wait_us(after_us);
	return true;
}

static bool
wcn_poco_se6(void)
{
	const struct hakios_board *b = hakios_board();
	return b->name && !strcmp(b->name, "beryllium") && wcn_se6_wiring();
}

/* qcom_geni_serial_get_mctrl uses GENI_IOS.IO2_DATA_IN, active low.
 * Check the input that actually gates the sequencer, not just the pad.
 * RX must be running when we advertise ready after the port reopen. */
static bool
wcn_wait_cts(const char *timeout)
{
	for (unsigned i = 0; i <= 500; i++) {
		if (!(rd(SE(0x40)) & (1u << 12))) {
			hakios_say("bt-uart: SE6 receiver inactive after reopen\n");
			return false;
		}
		if (!(rd(SE(0x908)) & (1u << 1))) {
			hakios_say("bt-uart: SE6 CTS asserted at poll %u\n", i);
			return true;
		}
		if (i < 500) bt_wait_us(1000);
	}
	uart_state(timeout);
	return false;
}

static bool
wcn_rx_started(void)
{
	for (unsigned i = 0; !(rd(SE(0x40)) & (1u << 12)); i++) {
		if (i == 100) return false;
		bt_wait_us(10);
	}
	return true;
}

static bool
wcn_power_on(bool flow)
{
	const bool poco = wcn_poco_se6();

	if (!uart_stop_rx()) {
		return false;
	}
	uart_state("before power-off pulse");
	const uint64_t off_start = now_us();
	hakios_say("bt-uart: WCN3990 boot-mode pulse 0xc0 at 2400 baud\n");
	/* POCO GETVER succeeded at 254 and 333 ms between pulse starts.
	 * Allow a full 300 ms off after TX drain, only on SE6 startup. */
	if (!wcn_pulse(0xc0, 2400, poco ? 300000 : 10000)) {
		return false;
	}
	wcn_powered = false;
	uart_state("after power-off pulse");
	/* The successful POCO probes kept S stopped across both pulses and
	 * the full 150 ms startup delay. Other boards listen during boot. */
	if (!uart_rate(115200)) return false;
	if (poco) {
		hakios_say("bt-uart: SE6 boot pulse interval %llu us, RX stopped through startup\n", (unsigned long long)(now_us() - off_start));
	} else {
		wr(SE(0x630), START | UART_RFR_OPEN);
	}
	hakios_say("bt-uart: WCN3990 power-on pulse 0xfc at 115200 baud\n");
	/* A timeout can still have emitted the byte; cleanup must try power-off. */
	wcn_powered = true;
	if (!wcn_pulse(0xfc, 115200, 150000)) {
		return false;
	}
	uart_state("after power-on delay, before RX discard");
	/* Confirm idle and drain any stale data even on the stopped SE6. */
	if (!uart_stop_rx()) {
		return false;
	}
	if (poco) bt_wait_us(100); /* at least one 8N1 character at 115200 */
	if (!uart_rate(115200)) return false;
	/* Reopen SE6 as a FIFO receiver before advertising ready for GETVER.
	 * qcom_geni_serial_start_rx_fifo uses zero parameters; RFR_OPEN is
	 * used by start_rx_dma. An active S command alone doesn't verify this. */
	wr(SE(0x630), poco ? START : START | UART_RFR_OPEN);
	wr(SE(0x25c), flow ? 0 : 2);
	if (poco && (!wcn_rx_started() || rd(SE(0x630)) != START || (rd(SE(0x258)) & 1))) {
		hakios_say("bt-uart: SE6 reopen failed; keeping RFR not-ready\n");
		return false;
	}
	wr(SE(0x2ac), 0);                /* RX running before RFR becomes ready */
	if (poco) {
		if (!wcn_wait_cts("SE6 CTS did not assert; GETVER withheld")) return false;
	} else {
		for (unsigned cw = 0; cw < 50 && gpio_get(W->uart_pins[0]) != 0; cw++) {
			bt_wait_us(10000);
		}
	}
	uart_state("after power-on RX reopen");
	return true;
}

/* SE6 can withdraw CTS one character (~95 us) into GETVER even after
 * a 319 ms pulse interval. Admit on live CTS, then send just this fixed
 * five-byte ROM query without per-character gating. Never retry a prefix. */
static bool
send_getver(void)
{
	static const uint8_t getver[] = { 1, 0, 0xfc, 1, 0x19 };

	hakios_say("bt-uart: sending Qualcomm EDL_PATCH_GETVER\n");
	if (!wcn_poco_se6()) return transmit(getver, sizeof(getver));

	const uint32_t cfg = rd(SE(0x25c));
	if ((cfg & UART_CTS_MASK) || (rd(SE(0x40)) & 0x1001) != 0x1000 || (rd(SE(0x908)) & 2)) {
		hakios_say("bt-uart: SE6 no longer ready; GETVER withheld\n");
		return false;
	}
	wr(SE(0x25c), cfg | UART_CTS_MASK);
	const bool masked = rd(SE(0x25c)) == (cfg | UART_CTS_MASK);
	const bool sent = masked && transmit(getver, sizeof(getver));
	wr(SE(0x25c), cfg);
	if (rd(SE(0x25c)) != cfg) {
		hakios_say("bt-uart: SE6 GETVER CTS restore unconfirmed\n");
		return false;
	}
	hakios_say("bt-uart: SE6 GETVER only: CTS mask %s, TX %s, hardware flow restored\n",
	    masked ? "confirmed" : "unconfirmed", sent ? "done" : "failed");
	return sent;
}

/* GETVER is small and bounded; subsequent traffic must regain FIFO-based
 * backpressure. An uncertain stop must not become a firmware/handoff success. */
static bool
wcn_end_boot_rx(void)
{
	if (!uart_stop_rx()) return false;
	wr(SE(0x630), START);
	if (wcn_poco_se6() && (!wcn_rx_started() || (rd(SE(0x25c)) & UART_CTS_MASK))) {
		hakios_say("bt-uart: SE6 hardware flow not ready after GETVER\n");
		return false;
	}
	hakios_say("bt-uart: WCN3990 GETVER receiver returned to FIFO flow control\n");
	return true;
}

/* The engine's own loopback (TX to RX, RFR to CTS): whether sending and receiving work at all. */
static bool
uart_loopback(void)
{
	static const uint8_t probe[] = { 0x55, 0xa5, 0x0f, 0xf0, 0x3c };
	uint8_t back[sizeof(probe)];
	uint64_t deadline;
	unsigned got = 0;

	/* WCN3990 can leave a boot/IBS byte in the live receiver. Select
	 * loopback only after a confirmed stop/drain, then start a fresh RX
	 * command with the internal path selected. Otherwise that byte can
	 * displace the probe's first byte and a five-byte count proves nothing. */
	if (!W->enable_ppid) {
		if (!uart_stop_rx()) {
			return false;
		}
		wr(SE(0x22c), 3);
		wr(SE(0x630), START);
	} else {
		wr(SE(0x22c), 3);
	}
	bt_wait_us(1000);
	if (transmit(probe, sizeof(probe))) {
		deadline = now_us() + 100000;
		while (got < sizeof(probe) && receive_byte(&back[got], deadline)) {
			got++;
		}
	}
	wr(SE(0x22c), 0);
	bool same = got == sizeof(probe) && !memcmp(back, probe, sizeof(probe));
	if (same) {
		hakios_say("bt-uart: loopback: %u of %u bytes back, the same\n", got, (unsigned)sizeof(probe));
	} else {
		hakios_say("bt-uart: loopback: %u of %u bytes back (%02x %02x %02x %02x %02x)\n",
		    got, (unsigned)sizeof(probe),
		    got > 0 ? back[0] : 0, got > 1 ? back[1] : 0, got > 2 ? back[2] : 0,
		    got > 3 ? back[3] : 0, got > 4 ? back[4] : 0);
	}
	if (!uart_stop_rx()) {
		return false;
	}
	if (!same) {
		hakios_say("bt-uart: loopback not byte-exact; no controller startup\n");
		return false;
	}
	wr(SE(0x630), START);
	return true;
}

static uint32_t
little32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static bool
version_event(const uint8_t *event, unsigned length)
{
	unsigned offset;

	/* btqca EDL response: command response 0, patch/app version response 0x19/2. */
	if (length >= 5 && event[1] == 0xff && event[3] == 0 && (event[4] == 2 || event[4] == 0x19)) {
		offset = 5;
	} else if (length >= 7 && event[1] == 0x0e && event[4] == 0 && event[5] == 0xfc && event[6] == 0) {
		/* Modern command-complete response: status followed by qca_btsoc_version. */
		offset = 7;
	} else {
		return false;
	}
	if (length < offset + 12) {
		hakios_say("bt-uart: version response too short (%u bytes)\n", length);
		return false;
	}
	const uint8_t *p = event + offset;

	/* Both POCO ROM captures identify the WCN3990 build for crbtfw21.
	 * A well-framed version from a different controller is not a match. */
	if (wcn_poco_se6() && (length != offset + 12 || little32(p) != 0xa ||
	    (p[6] | p[7] << 8) != 0x201 || little32(p + 8) != 0x40010214)) {
		hakios_say("bt-uart: unexpected SE6 WCN3990 version response\n");
		return false;
	}
	hakios_say("bt-uart: product id %#x, patch version %#x, ROM version %#x, SoC id %#x\n",
	    little32(p), p[4] | p[5] << 8, p[6] | p[7] << 8, little32(p + 8));
	return true;
}

/* One H4 event from the controller by DEADLINE, into EVENT (258 bytes), logged when SAID: its length; 0 when none
 * came in time; -1 when what came is not an event. */
static int
receive_event(uint8_t *event, uint64_t deadline, bool said)
{
	unsigned length = 3;

	unsigned skipped = 0;

	for (unsigned i = 0; i < length; i++) {
		if (!receive_byte(&event[i], deadline)) {
			if (said) hakios_say("bt-uart: H4 incomplete: %u of %u event bytes, %u leading bytes skipped\n",
			    i, length, skipped);
			return 0;
		}
		if (i == 0 && event[0] != 4) {
			if (skipped < 16) {
				if (said || skipped == 0) {
					hakios_say("bt-uart: skipping leading byte %#x before H4 event\n", event[0]);
				}
				skipped++;
				i = (unsigned)-1;
				continue;
			}
			hakios_say("bt-uart: unexpected H4 packet type %#x\n", event[0]);
			return -1;
		}
		if (i == 2) {
			length += event[2];
		}
	}
	/* Log bounded chunks so neither log's line buffer can truncate an event. */
	for (unsigned i = 0; said && i < length; i += 16) {
		char line[16 * 3 + 1];
		unsigned at = 0;

		for (unsigned j = i; j < length && j < i + 16; j++) {
			at += (unsigned)snprintf(line + at, sizeof(line) - at, "%02x ", event[j]);
		}
		hakios_say("bt-uart: H4 event +%u: %s\n", i, line);
	}
	return (int)length;
}

static bool
wait_event(bool version)
{
	uint8_t event[258];
	uint64_t deadline = now_us() + 2000000;
	static const uint8_t reset[] = { 4, 0x0e, 4, 1, 3, 0x0c, 0 };

	/* A peer flooding unrelated events cannot extend the deadline or the event budget. */
	for (unsigned n = 0; n < 32; n++) {
		int length = receive_event(event, deadline, true);

		if (length < 0) {
			return false;
		}
		if (length == 0) {
			break;
		}
		if (version ? version_event(event, (unsigned)length) : ((unsigned)length == sizeof(reset) && !memcmp(event, reset, sizeof(reset)))) {
			return true;
		}
	}
	hakios_say("bt-uart: %s response timed out (2000 ms/event budget)\n", version ? "getver" : "reset");
	return false;
}

/* ---- the firmware: the patch to the controller's ROM and its configuration (board/bt_qca.h) ------------------- */

extern const uint8_t *hakios_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);     /* board/image.c */

/* The controller's answer to segment NUMBER: true when it took it. Other events before it are passed over (at most
 * 16, within 2 s: a segment of the patch is written into the controller's RAM before it answers). */
static bool
wait_segment(uint32_t number)
{
	uint8_t event[258];
	uint64_t deadline = now_us() + 2000000;

	for (unsigned n = 0; n < 16; n++) {
		int length = receive_event(event, deadline, false), answer;

		if (length <= 0) {
			break;
		}
		if ((answer = bt_qca_segment_answer(event, (unsigned)length)) != 0) {
			/* WCN3990 acknowledges downloads with a vendor 00 04 result.
			 * A successful 0xfc00 Command Complete can trail the previous
			 * segment; it must not acknowledge this one's data or hide its
			 * later vendor error. Other controller response paths stay intact. */
			if (!W->enable_ppid && event[1] == 0x0e && answer > 0) {
				continue;
			}
			if (answer < 0) {
				hakios_say("bt-uart: segment %u refused (status %#x)\n", number, event[1] == 0xff ? event[5] : event[6]);
			}
			return answer > 0;
		}
	}
	hakios_say("bt-uart: segment %u: no answer within 2 s\n", number);
	return false;
}

/* The file NAME of the board's firmware directory sent to the controller, in segments: true when all were taken */
static bool
download(const char *name)
{
	const char *directory = W->firmware != NULL ? W->firmware : "fw";
	uint64_t size = 0;
	const uint8_t *file_data = hakios_image_file(directory, name, &size, NULL);
	const uint8_t *data = file_data;
	static uint8_t patched_nvm[16384];
	static uint8_t command[BT_QCA_COMMAND_MOST];
	struct bt_qca_file f;
	uint32_t count;

	if (data == NULL) {
		hakios_say("bt-uart: no /%s/%s in the RAM disks: the controller's firmware is taken from the phone's own "
		    "vendor/firmware (bluetooth { } names it)\n", directory, name);
		return false;
	}
	/* WCN3990: the polled transport implements neither IBS nor deep sleep. */
	if (!W->enable_ppid && W->nvm != NULL && strcmp(name, W->nvm) == 0) {
		if (size > sizeof(patched_nvm)) {
			hakios_say("bt-uart: NVM too large for the transport-settings copy\n");
			return false;
		}
		memcpy(patched_nvm, file_data, (size_t)size);
		if (!bt_qca_nvm_polled(patched_nvm, (uint32_t)size)) {
			hakios_say("bt-uart: malformed WCN3990 NVM: not sent\n");
			return false;
		}
		hakios_say("bt-uart: WCN3990 NVM: 115200 baud, in-band and deep sleep off\n");
		data = patched_nvm;
	}
	f = bt_qca_identify(data, size > 0xffffffffu ? 0 : (uint32_t)size);
	if (f.kind == BT_QCA_NOT_ONE) {
		hakios_say("bt-uart: /%s/%s (%llu bytes) is neither a TLV file nor an ELF one\n", directory, name, (unsigned long long)size);
		return false;
	}
	count = bt_qca_segments((uint32_t)size);
	hakios_say("bt-uart: sending /%s/%s: %s, %llu bytes in %u segments (download mode %u, product %#x, ROM build %#x, "
	    "patch %#x)\n", directory, name, f.kind == BT_QCA_PATCH ? "a TLV patch" : f.kind == BT_QCA_NVM ? "a TLV configuration" :
	    "an ELF patch", (unsigned long long)size, count, f.mode, f.product, f.rom_build, f.patch_version);
	for (uint32_t i = 0; i < count; i++) {
		unsigned n = bt_qca_segment(command, sizeof(command), data, (uint32_t)size, i);

		if (n == 0 || !transmit(command, n)) {
			hakios_say("bt-uart: segment %u of /%s/%s not sent\n", i, directory, name);
			return false;
		}
		if (bt_qca_answered(f.mode, (uint32_t)size, i) && !wait_segment(i)) {
			return false;
		}
	}
	hakios_say("bt-uart: /%s/%s taken\n", directory, name);
	return true;
}

/* The patch, then the configuration, then HCI_Reset, after which the controller runs what it was given */
static bool
firmware(void)
{
	static const uint8_t reset[] = { 1, 3, 0x0c, 0 };

	if (!download(W->rampatch)) {
		return false;
	}
	/* The patch's acknowledgement precedes NVM readiness (btqca.c). */
	bt_wait_us(10000);
	if (W->nvm != NULL && !download(W->nvm)) {
		return false;
	}
	hakios_say("bt-uart: sending HCI_Reset after the firmware\n");
	return transmit(reset, sizeof(reset)) && wait_event(false);
}

/* Shared rollback: locks and sleeping are bypassed only at loader return. */
static void
bt_cleanup(void)
{
	if (wcn_powered && uart_changed) {
		if (!uart_stop_rx_mode(false)) {
			hakios_say("bt-uart: UART RX did not stop; power state retained at quiesce\n");
			return;
		}
		hakios_say("bt-uart: WCN3990 power-off pulse 0xc0 at 2400 baud\n");
		if (!wcn_pulse(0xc0, 2400, 10000)) {
			hakios_say("bt-uart: WCN3990 power-off was not confirmed; state retained\n");
			return;
		}
		wcn_powered = false;
	}
	if (enable_changed) {
		(void)pmic_write(0x44, 0);
		enable_changed = false;
		hakios_say("bt-uart: BT_EN low at quiesce\n");
	}
	if (uart_changed) {
		wr(SE(0x604), 2);            /* abort M and S commands; bounded acknowledgement wait */
		wr(SE(0x634), 2);
		if (!wait_clear(SE(0x40), 0x1001, 1000)) {
			hakios_say("bt-uart: UART abort timed out at cleanup; clocks and state retained\n");
			return;
		}
		wr(SE(0x614), 0);
		wr(SE(0x644), 0);
		wr(SE(0xe1c), 0);
		wr(SE(0x48), 0);
		wr(SE(0x4c), 0);
		if (selector_changed) {
			wr(SE(0x7c), saved_selector);
			if (rd(SE(0x7c)) != saved_selector) {
				hakios_say("bt-uart: SE6 selector restore unconfirmed; votes retained\n");
				return;
			}
			selector_changed = false;
		}
		uart_changed = false;
	}
	if (rcg_changed) {
		for (unsigned i = 1; i < 5; i++) {
			wr(RCG(4 * i), saved_rcg[i]);
		}
		wr(RCG(0), saved_rcg[0] | 1);
		if (!wait_clear(RCG(0), 1, 500)) {
			hakios_say("bt-uart: RCG restore timed out at cleanup\n");
		}
		rcg_changed = false;
	}
	if (pins_changed) {
		const unsigned pin_count = W->enable_ppid ? 5 : 4;
		for (unsigned i = 0; i < pin_count; i++) {
			wr(GPIO_CFG(i == 4 ? W->sw_ctrl : W->uart_pins[i]), saved_pins[i]);
		}
		pins_changed = false;
	}
	if (gcc_votes.count != 0) {
		hakios_say("bt-uart: dropping GCC votes %#x\n", gcc_votes.entry[0].bit);
		(void)hakios_cc_undo(&gcc_votes);
	}
	if (rf_added) {
		uint32_t address = rf_clock + 4, zero = 0;

		hakios_say("bt-uart: RF clock vote off\n");
		(void)rpmh_write(&address, &zero, 1);
		rf_added = false;
	}
	while (rails_added) {
		uint32_t address = rail[--rails_added] + 4, zero = 0;

		hakios_say("bt-uart: supply %s enable vote off\n", W->supplies[rails_added]);
		(void)rpmh_write(&address, &zero, 1);
	}
}

/* ---- bt=2: the controller, once it has answered, Darwin's (board/bt_host.c carries the packets) ------------- */

/*
 * Once a packet has gone out in part, the controller takes what comes next for the rest of it: its framing is lost, and
 * nothing more is sent to it (Bluetooth stops until a restart) rather than commands it would read wrong.
 */
static bool tx_lost;

static int
controller_send(const uint8_t *h4, unsigned length)
{
	if (tx_lost) {
		return EIO;
	}
	/* NVM disables IBS: the stream contains H4 packets only, no wake bytes. */
	if (!transmit(h4, length)) {
		tx_lost = true;
		hakios_say("bt-uart: a packet of %u bytes went out in part, or not at all: the controller is out of step with "
		    "what would follow, and is sent nothing more\n", length);
		return EIO;
	}
	return 0;
}

/*
 * Out of step with the controller: what is left of the FIFO's word and what comes until the line has been quiet for
 * 5 ms is thrown away, so that the next byte read is, as like as not, the start of a packet -- for 50 ms at most: a
 * controller that does not pause (a scan's reports back to back) would otherwise keep bluetoothd's packets waiting for
 * seconds, and the next look tries again. -1.
 */
static int
out_of_step(void)
{
	unsigned dropped = rx_left;
	uint64_t until = now_us() + 50000;
	uint8_t byte;

	rx_left = 0;
	while (dropped < 65536 && now_us() < until && receive_byte(&byte, now_us() + 5000 < until ? now_us() + 5000 : until)) {
		dropped++;
	}
	hakios_say("bt-uart: %u more bytes thrown away to be in step again\n", dropped);
	return -1;
}

/* A whole H4 packet from the controller: its type within WAIT_MS, the rest within 200 ms of it; -1: out of step */
static int
controller_receive(uint8_t *h4, unsigned room, unsigned wait_ms)
{
	uint64_t deadline = now_us() + wait_ms * 1000ull;
	unsigned have = 0, length = 0, header;

	for (;;) {
		if (room < 5 || !receive_byte(&h4[0], deadline)) {
			return 0;
		}
		if (!W->enable_ppid && (h4[0] == 0xfc || h4[0] == 0xfd || h4[0] == 0xfe)) {
			if (h4[0] == 0xfd) {
				static const uint8_t ack = 0xfc;
				(void)transmit(&ack, 1);
			}
			continue;
		}
		break;
	}
	have = 1;
	/* (what a controller sends: ACL 2, SCO 3, an event 4, ISO 5; its header has the length) */
	header = h4[0] == BT_H4_EVENT ? 3 : h4[0] == BT_H4_SCO ? 4 : h4[0] == BT_H4_ACL || h4[0] == BT_H4_ISO ? 5 : 0;
	if (header == 0) {
		hakios_say("bt-uart: a byte %#x from the controller where a packet was to begin: out of step\n", h4[0]);
		return out_of_step();
	}
	deadline = now_us() + 200000;
	while (have < header || have < (length = bt_h4_length(h4, have))) {
		if (length > room) {
			hakios_say("bt-uart: a packet of %u bytes from the controller, room for %u: out of step\n", length, room);
			return out_of_step();
		}
		if (!receive_byte(&h4[have], deadline)) {
			hakios_say("bt-uart: a packet from the controller cut short after %u bytes\n", have);
			return out_of_step();
		}
		have++;
	}
	return (int)have;
}

static const struct board_bt_controller qualcomm_uart = {
	.name = "the Qualcomm controller on the UART", .send = controller_send, .receive = controller_receive,
};

void
hakios_bt_uart_quiesce(void)
{
	returning = true;
	bt_cleanup();
	returning = false;
}

static void
bt_thread(__unused void *arg, __unused wait_result_t result)
{
	const struct hakios_board *b = hakios_board();
	int mode = 0, fw = 1;
	static const uint8_t reset[] = { 1, 3, 0x0c, 0 };

	PE_parse_boot_argn("bt", &mode, sizeof(mode));
	/* bt_fw=0: at bt=2, the controller handed over as its ROM runs, without the firmware bluetooth { } names */
	PE_parse_boot_argn("bt_fw", &fw, sizeof(fw));
	/* SDM845 TLMM places SE6 UART (pins 45..48) in EAST tile (0x03500000), while touch-i2c uses NORTH (0x03900000). */
	const uint32_t tlmm_phys = (b->pins.tlmm == 0x03900000u && W->uart_pins[0] >= 44 && W->uart_pins[0] <= 48)
	    ? 0x03500000u : b->pins.tlmm;
	se = ml_io_map(W->serial_engine, 0x4000);
	wrapper = ml_io_map(W->wrapper, 0x1000);
	gcc = ml_io_map(b->clocks.gcc, 0x60000);
	tlmm = ml_io_map(tlmm_phys, TLMM_SIZE);
	db = ml_io_map_wcomb(b->rpmh.cmd_db, b->rpmh.cmd_db_size);
	rsc_base = ml_io_map(b->rpmh.rsc, 0x10000);
	if (!se || !wrapper || !gcc || !tlmm || !db || !rsc_base) {
		hakios_say("bt-uart: mapping failed\n");
		goto done;
	}
	if (!inspect() || mode == -1) {
		goto done;
	}
	if (!power_on() || !clocks_on() || (!engine_looked_at && !engine_ready())) {
		goto failed;
	}
	/* The engine's oversampling (16 from QUP 2.5, 32 before) and the controller's CTS are what the first
	 * answer depends on; each way is tried in turn, the engine's own loopback first. */
	{
		static const struct { unsigned sampling; bool flow; } ways[] = { { 32, true }, { 32, false }, { 16, true }, { 16, false } };
		bool answered = false;

		/* POCO: one attempt at the documented sampling with CTS admission. Reissuing
		 * power pulses at half baud also corrupts the shutdown pulse. */
		const unsigned attempts = wcn_poco_se6() ? 1 : sizeof(ways) / sizeof(ways[0]);
		hakios_say("bt-uart: QUP HW version %#x\n", rd(wrapper + 4));
		for (unsigned w = 0; w < attempts && !answered; w++) {
			if (w > 0 && !uart_stop_rx()) {
				goto failed;
			}
			/* QUP >=2.5 halves the UART sampling rate (Linux geni_serial_set_rate).
			 * Start WCN3990 with the hardware's rate; wrong-rate power pulses
			 * are not a neutral probe. Keep the other rate only as a fallback. */
			unsigned sampling = ways[w].sampling;
			if (!W->enable_ppid && rd(wrapper + 4) >= 0x20050000u) {
				sampling = sampling == 32 ? 16 : 32;
			}
			if (!uart_init(sampling, W->enable_ppid ? ways[w].flow : false)) {
				goto failed;
			}
			uart_state("after setup");
			if (!uart_loopback()) {
				goto failed;
			}
			if (!W->enable_ppid) {
				if (!wcn_power_on(ways[w].flow)) {
					goto failed;
				}
				answered = send_getver() && wait_event(true);
			} else {
				hakios_say("bt-uart: sending HCI_Reset\n");
				answered = transmit(reset, sizeof(reset)) && wait_event(false);
			}
			uart_state(answered ? "answered" : "no answer");
		}
		if (!answered) {
			goto failed;
		}
	}
	if (!W->enable_ppid && !wcn_end_boot_rx()) {
		goto failed;
	}
	if (W->enable_ppid && (!send_getver() || !wait_event(true))) {
		goto failed;
	}
	/* A reply alone need not mean the peer is ready for the next TX. */
	if (mode == 2 && wcn_poco_se6() && !wcn_wait_cts("SE6 CTS did not return after GETVER")) {
		goto failed;
	}
	if (mode == 2 && W->rampatch != NULL && fw) {
		if (!firmware()) {
			hakios_say("bt-uart: the firmware was not taken\n");
			goto failed;
		}
		hakios_say("bt-uart: identification complete; the firmware taken\n");
	} else {
		hakios_say("bt-uart: identification complete; no firmware downloaded%s\n", mode != 2 ? "" : W->rampatch == NULL ?
		    " (bluetooth { } names none: the controller runs its ROM)" : " (bt_fw=0)");
	}
	if (mode == 2) {
		int error = board_bt_start(&qualcomm_uart);

		if (error != 0) {
			hakios_say("bt-uart: not handed to Darwin (%d)\n", error);
			goto failed;
		}
		hakios_say("bt-uart: the controller is Darwin's from here on\n");
	}
	goto done;
 failed:
	hakios_say("bt-uart: bring-up stopped; powering down\n");
	bt_cleanup();
 done:
	hakios_say("bt-uart: done\n");
	thread_terminate(current_thread());
}

void
hakios_bt_uart_init(void)
{
	int mode = 0;
	thread_t thread;

	/* boot-arg bt=-1: read and log only; bt=1: power, UART and HCI identification; bt=2: then the controller
	 * Darwin's (bluetoothd's); bt=0/absent: off. */
	if (!PE_parse_boot_argn("bt", &mode, sizeof(mode)) || (mode != -1 && mode != 1 && mode != 2)) {
		return;
	}
	if (!hakios_board_has(HAKIOS_HAS_BLUETOOTH_WCN_UART)) {
		hakios_say("bt-uart: board.dts lists no \"bluetooth-wcn-uart\" feature\n");
		return;
	}
	const struct hakios_board *b = hakios_board();

	if (!W->serial_engine || !W->wrapper || !W->supply_count || W->supply_count > 8 ||
	    !b->clocks.gcc || !b->pins.tlmm || !b->rpmh.rsc || !b->rpmh.cmd_db ||
	    (W->enable_ppid && !b->spmi.channels)) {
		hakios_say("bt-uart: incomplete bluetooth { }, clocks { }, pins { }, rpmh { } or spmi { }\n");
		return;
	}
	if (kernel_thread_start(bt_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
