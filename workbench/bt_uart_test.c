/* Run the actual driver against GENI/H4, GCC, RPMh, TLMM and SPMI models; one scenario per process.
 * These are register-traffic checks, not evidence that a physical controller has answered. */
#include <unistd.h>
#include "fakekernel.h"
#include "board/board.h"
#include "board/time.h"
#include "spmi_model.h"
#include "rsc_model.h"
#include "tlmm_model.h"
#include "cmd_db_image.h"

static const struct hakios_board *b;
static struct spmi_peripheral en;
/* "second_bus": the enable GPIO on the second bus of a version 7 arbiter, and a GPIO at its address on the first */
static bool on_second_bus;
static struct spmi_peripheral namesake;
static unsigned namesake_reads;
static uint32_t engine[0x1000], clocks[0x60000 / 4];
static unsigned touches, mappings, unexpected, pmic_reads, tx_commands, read_starts, rpmh_count;
static unsigned loopbacks, rx_cancels;
static unsigned rpmh_locks, spmi_locks, lock_at_return, power_steps;
static bool in_return, silent, wrong_protocol, stuck_clock, stuck_tx, bad_reset, short_version, cc_version, garbled;
/* the engine's clocks off until the driver votes for them, and its registers read meanwhile (none is to be: such a read
 * can hang the bus); the engine's command cancelled or aborted, and started */
static bool clocks_off_until_voted;
static unsigned se_reads_off, m_cancels, m_aborts, tx_starts;
static bool rcg_stuck, rx_error, coalesced, sw_low, not_an_event, darwins_turn;
static bool shortest_version, short_complete, other_first, last_word_four;
static unsigned malformed_rx_words, malformed_rx_reads;
static vm_offset_t unmapped;    /* a block ml_io_map() gives nothing for */

/*
 * The controller's firmware, as the RAM disks have it (hakios_image_file below) and as the model takes it: the files
 * in the order they are to come, each a TLV file of its type and download mode; what came of each; the segment the
 * model refuses (-1: none).
 */
static struct { const char *name; uint8_t type, mode; uint32_t size; uint8_t file[1200], came[1200]; uint32_t got; bool there; } fw[2] = {
	{ "msbtfw11.tlv", 1, 3, 1000, { 0 }, { 0 }, 0, true }, { "msnv11.bin", 2, 0, 500, { 0 }, { 0 }, 0, true },
};

/* each file: its TLV header word, a patch's download mode where its header has it, and bytes of its own */
static void
firmware_files(void)
{
	for (unsigned i = 0; i < 2; i++) {
		uint32_t length = fw[i].size - 4;

		for (uint32_t k = 0; k < fw[i].size; k++) {
			fw[i].file[k] = (uint8_t)(k * 7 + i * 3 + 1);
		}
		fw[i].file[0] = fw[i].type;
		fw[i].file[1] = (uint8_t)length;
		fw[i].file[2] = (uint8_t)(length >> 8);
		fw[i].file[3] = 0;
		if (fw[i].type == 1) {
			fw[i].file[4 + 10] = fw[i].mode;
		}
	}
}
static unsigned fw_now, segments_seen, answers_given;
static int refuse_segment = -1;
static bool firmware_done, reset_unanswered;
static bool download_stale_complete, download_vendor_missing;
static bool wcn_model;
static unsigned cts_blocked, cts_polls;
static bool poco_reopen, reopen_inactive, reopen_open, reopen_dma, rfr_held, fifo_ready;
/* GPIO45..48 before mux selection, common to both successes and fastnc. */
static const uint32_t inherited_se6[] = { 1, 1, 3, 1 };
static const char *id_case;
static bool id_cts_high, id_restore_failed;
static unsigned id_masks;
static bool dfs_stuck, div_stuck, selector_stuck;
static unsigned preset_writes, rcg_writes;
static unsigned uart_sampling; /* production state, defined by included driver below */
static uint32_t uart_source;
static bool rx_cancel_stuck, rx_abort_stuck;
static unsigned rx_aborts;
static unsigned pulse_count, h4_count;
static uint64_t off_tx_us, on_tx_us, cleanup_tx_us;
static int pulse_fail = -1;
static bool reopen_stuck;
static bool tx_cancel_stuck, tx_abort_stuck, tx_ack_busy;
static bool require_tx_snapshot;
static bool loopback_test, loopback_short;

static uint8_t tx[1100], rx[2048];
static unsigned tx_size, rx_size, rx_pos, fifo_words, done_after;
static struct { uint32_t address, value; } votes[128];
static int failures;
extern char log_text[];
#define CHECK(c, ...) do { if (!(c)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #c); \
	fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

void hakios_rpmh_lock(void) { rpmh_locks++; lock_at_return += in_return; }
void hakios_rpmh_unlock(void) { CHECK(rpmh_locks > 0, "RPMh lock balanced"); rpmh_locks--; }
void hakios_spmi_lock(void) { spmi_locks++; lock_at_return += in_return; }
void hakios_spmi_unlock(void) { CHECK(spmi_locks > 0, "SPMI lock balanced"); spmi_locks--; }

static void
pmic_looked(struct spmi_peripheral *p __unused, uint8_t reg)
{
	static const uint8_t regs[] = { 5, 0x40, 0x41, 0x42, 0x44, 0x45, 0x46 };
	for (unsigned i = 0; i < sizeof(regs); i++) {
		if (reg == regs[i]) {
			pmic_reads |= 1u << i;
		}
	}
}

static void
pmic_written(struct spmi_peripheral *p, uint8_t reg, uint8_t value)
{
	CHECK(pmic_reads == 0x7f, "all seven GPIO registers inspected before writes");
	CHECK(in_return || spmi_locks == 1, "SPMI write serialized");
	CHECK(reg == 0x44 || reg == 0x40 || reg == 0x46, "only GPIO output/mode/enable written: %#x", reg);
	CHECK(reg != 0x44 || value == 0 || value == 0x80, "valid output source");
	CHECK(power_steps == 7, "six supplies then RF clock before enable (%u)", power_steps);
	p->reg[reg] = value;
}

/* the first bus's GPIO at the enable GPIO's address: nothing of it is the driver's to ask or to change */
static void
namesake_looked(struct spmi_peripheral *p __unused, uint8_t reg __unused)
{
	namesake_reads++;
}

static void
peer(void)
{
	static const uint8_t reset_cmd[] = { 1, 3, 0x0c, 0 };
	static const uint8_t ver_cmd[] = { 1, 0, 0xfc, 1, 0x19 };
	static const uint8_t reset_evt[] = { 4, 0x0e, 4, 1, 3, 0x0c, 0 };
	static const uint8_t version[] = { 4, 0xff, 14, 0, 2, 0x50, 0x77, 0, 0, 0x34, 0x12, 0x78, 0x56, 0x44, 0x33, 0x22, 0x11 };
	static const uint8_t complete[] = { 4, 0x0e, 16, 1, 0, 0xfc, 0, 0x50, 0x77, 0, 0, 0x34, 0x12, 0x78, 0x56, 0x44, 0x33, 0x22, 0x11 };
	bool loopback = (engine[0x22c / 4] & 1) != 0;
	if (loopback_test && loopback) {
		CHECK(rx_pos == rx_size && rx_cancels == 1 && read_starts == 2,
		    "stale hardware/software RX cleared before fresh internal probe");
		memcpy(rx, tx, tx_size);
		rx_size = silent ? 0 : tx_size - loopback_short;
		rx_pos = 0;
		if (garbled) rx[0] ^= 1;
		engine[0x610 / 4] = stuck_tx ? 0 : 1;
		return;
	}
	if (id_case && pulse_count == 2 && tx_size != 1) {
		if (!h4_count) {
			/* Both POCO captures: 0xa, patch 1, ROM 0x201, SoC 0x40010214. */
			static const uint8_t answer[] = { 4, 0xff, 14, 0, 2, 10, 0, 0, 0, 1, 0, 1, 2, 0x14, 2, 1, 0x40 };
			CHECK(tx_size == sizeof(ver_cmd) && !memcmp(tx, ver_cmd, sizeof(ver_cmd)), "only GETVER before identification");
			CHECK(fifo_ready && rx_pos == rx_size && engine[0x630 / 4] == 0x8000000 && !engine[0x2ac / 4],
			    "boot bytes discarded and FIFO backpressure established before GETVER");
			h4_count++;
			/* CTS rises during TX. Without a mask there is no DONE or reply. */
			id_cts_high = true;
			if (!(engine[0x25c / 4] & 2) || !strcmp(id_case, "stuck")) {
				engine[0x40 / 4] |= 1; /* active until cancelled */
				return;
			}
			memcpy(rx, answer, sizeof(answer));
			rx_size = sizeof(answer);
			rx_pos = 0;
			if (!fifo_ready || !strcmp(id_case, "silent")) rx_size = 0;
			if (!strcmp(id_case, "wrong")) rx[13] ^= 1;
			if (!strcmp(id_case, "short")) { rx_size = 5; rx[2] = 2; }
			engine[0x610 / 4] = 1;
			done_after = 1;
			return;
		}
		CHECK(!engine[0x25c / 4] && engine[0x630 / 4] == 1u << 27 && !id_cts_high,
		    "hardware CTS and FIFO backpressure for every firmware, reset and Darwin packet");
	} else if (wcn_model) {
		if (tx_size == 1) {
			/* Timestamp the byte arriving at the peer, before signalling TX done. */
			uint64_t at = now_us();
			CHECK(tx[0] == (pulse_count == 1 ? 0xfc : 0xc0), "unexpected power pulse %u: %#x", pulse_count, tx[0]);
			if (pulse_count == 0) {
				off_tx_us = at;
			} else if (pulse_count == 1) {
				on_tx_us = at;
				uint64_t gap = on_tx_us - off_tx_us;
				CHECK(poco_reopen ? (gap >= 300000 && gap <= 330000) : gap < 50000,
				    "%s off-to-on gap %llu us", b->name, (unsigned long long)gap);
			} else {
				cleanup_tx_us = at;
			}
			unsigned div = uart_source / ((tx[0] == 0xc0 ? 2400 : 115200) * uart_sampling);
			CHECK(engine[0x25c / 4] == 2, "CTS ignored for power pulse");
			CHECK(engine[0x2ac / 4] == ((1u << 31) | (1u << 1)), "host RFR not-ready during pulse");
			CHECK(engine[0x48 / 4] == (div << 4 | 1) && engine[0x4c / 4] == engine[0x48 / 4], "pulse baud");
			if (poco_reopen) {
				CHECK(!(engine[0x40 / 4] & (1u << 12)), "POCO RX stopped during pulse %#x", tx[0]);
			} else if (tx[0] == 0xfc) {
				CHECK(engine[0x40 / 4] & (1u << 12), "RX runs before power-on releases RFR for boot");
				CHECK(engine[0x630 / 4] & (1u << 7), "startup receiver advertises RFR_OPEN");
			}
			if (tx[0] == 0xfc) {
				/* Even residual FIFO data on a stopped port must be drained before H4. */
				rx[0] = 0; rx[1] = 0xfd; rx_size = 2; rx_pos = 0;
				if (reopen_stuck) rx_cancel_stuck = rx_abort_stuck = true;
			}
			engine[0x610 / 4] = (int)pulse_count++ == pulse_fail ? 0 : 1;
		} else {
			CHECK(tx_size >= 4 && tx[0] == 1, "H4 only after NVM disables IBS");
			CHECK(rx_pos == rx_size, "boot bytes discarded before H4 handoff");
			h4_count++;
			engine[0x610 / 4] = stuck_tx ? 0 : 1;
		}
		return;
	}
	if (tx_size >= 6 && tx[0] == 1 && tx[1] == 0x00 && tx[2] == 0xfc && tx[4] == 0x1e) {
		/* a segment of the firmware: kept as the file it is part of, answered when the file's mode or its end says */
		unsigned length = tx[5];

		CHECK(fw_now < 2 && tx[3] == 2 + length && tx_size == 6u + length && length <= 243, "a segment as the controller takes it");
		if (fw_now < 2) {
			bool last;

			CHECK(fw[fw_now].got + length <= fw[fw_now].size, "no more than the file");
			memcpy(fw[fw_now].came + fw[fw_now].got, tx + 6, length);
			fw[fw_now].got += length;
			last = fw[fw_now].got >= fw[fw_now].size;
			rx_size = 0;
			if ((int)segments_seen == refuse_segment) {
				static const uint8_t no[] = { 4, 0xff, 3, 0x00, 0x04, 0x05 };

				memcpy(rx, no, sizeof(no));
				rx_size = sizeof(no);
			} else if (last || fw[fw_now].mode == 0 || fw[fw_now].mode == 2) {
				static const uint8_t yes[] = { 4, 0xff, 3, 0x00, 0x04, 0x00 };

				memcpy(rx, yes, sizeof(yes));
				rx_size = sizeof(yes);
				answers_given++;
			}
			if (download_stale_complete || download_vendor_missing) {
				static const uint8_t complete[] = { 4, 0x0e, 4, 1, 0, 0xfc, 0 };
				if (download_vendor_missing) rx_size = 0;
				memmove(rx + sizeof(complete), rx, rx_size);
				memcpy(rx, complete, sizeof(complete));
				rx_size += sizeof(complete);
			}
			rx_pos = 0;
			segments_seen++;
			fw_now += last;
			firmware_done = fw_now == 2 || (fw_now == 1 && !fw[1].there);
		}
		engine[0x610 / 4] = 1;
		return;
	}
	if (firmware_done && tx_size == sizeof(reset_cmd) && memcmp(tx, reset_cmd, sizeof(reset_cmd)) == 0) {
		memcpy(rx, reset_evt, sizeof(reset_evt));      /* (the reset after the firmware) */
		rx_size = reset_unanswered ? 0 : sizeof(reset_evt);
		rx_pos = 0;
		firmware_done = false;
		engine[0x610 / 4] = 1;
		return;
	}
	if (darwins_turn) {
		/* (Darwin's packets: kept in tx for the scenario to look at; done once each byte has had a look's time to leave --
		 * or never, stuck_tx) */
		engine[0x610 / 4] = stuck_tx ? 0 : 1;
		done_after = tx_size;
		return;
	}
	if (loopback) {
		static const uint8_t probe[] = { 0x55, 0xa5, 0x0f, 0xf0, 0x3c };
		loopbacks++;
		CHECK(tx_size == sizeof(probe) && !memcmp(tx, probe, sizeof(probe)), "exact internal loopback probe");
		CHECK(engine[0x22c / 4] == 3, "TX/RX and RFR/CTS loopback enabled");
	}
	CHECK(loopbacks >= 1 && loopbacks <= 4, "one probe per UART configuration");
	CHECK(read_starts == 2 * loopbacks - loopback, "RX setup and loopback restart before TX (%u)", read_starts);
	CHECK(rx_cancels == 2 * loopbacks - 1 - loopback, "RX cancelled after probe and between configurations (%u)", rx_cancels);
	CHECK(engine[0x25c / 4] == (loopbacks % 2 ? 0u : 2u) && engine[0x2ac / 4] == 0,
	    "CTS/RTS enabled in first/third configuration, CTS ignored in second/fourth");
	CHECK(engine[0x48 / 4] == (loopbacks <= 2 ? 0x21u : 0x41u) && engine[0x4c / 4] == engine[0x48 / 4],
	    "32x sampling first, then 16x");
	CHECK(engine[0x268 / 4] == 8 && engine[0x28c / 4] == 8 && !engine[0x26c / 4] &&
	    !engine[0x280 / 4] && !engine[0x2a4 / 4] && !engine[0x2a8 / 4] &&
	    (loopback || !engine[0x22c / 4]) && engine[0x294 / 4] == 160, "UART 8N1, loopback disabled for HCI, stale count");
	CHECK(!(engine[0x258 / 4] & 1) && !engine[0xe18 / 4] && engine[0x810 / 4] == ((engine[0xe28 / 4] >> 16) & 0x3f) - 3 &&
	    engine[0x814 / 4] == ((engine[0xe28 / 4] >> 16) & 0x3f) - 2 && !engine[0x80c / 4], "FIFO mode/watermarks");
	for (unsigned i = 0; i < 4; i++) {
		CHECK(model.cfg[b->bluetooth.uart_pins[i]] == (uint32_t)b->bluetooth.uart_function << 2, "board UART pin function");
	}
	if (loopback) {
		/* Internal engine loopback works even when the external controller is silent. */
		memcpy(rx, tx, tx_size);
		rx[2] ^= garbled ? 0xff : 0;    /* (loopback_garbled: a byte comes back changed) */
		rx_size = tx_size;
		rx_pos = 0;
		engine[0x610 / 4] = stuck_tx ? 0 : 1;
		return;
	}
	if (++tx_commands == loopbacks) {
		CHECK(tx_size == sizeof(reset_cmd) && !memcmp(tx, reset_cmd, sizeof(reset_cmd)), "exact H4 reset");
		memcpy(rx, reset_evt, sizeof(reset_evt));
		rx_size = sizeof(reset_evt);
		if (bad_reset) {
			rx[6] = 1;
		}
		if (not_an_event) {
			rx[0] = 2;              /* (an ACL data packet's type where the reset's event was to come) */
		}
	} else {
		CHECK(tx_size == sizeof(ver_cmd) && !memcmp(tx, ver_cmd, sizeof(ver_cmd)), "exact H4 EDL_PATCH_GETVER");
		rx_size = cc_version ? sizeof(complete) : sizeof(version);
		memcpy(rx, cc_version ? complete : version, rx_size);
		if (short_version) {
			rx_size = 7;
			rx[2] = 4;
		}
		if (shortest_version) {
			rx_size = 5;            /* (a vendor event with its response type and nothing after) */
			rx[2] = 2;
		}
		if (short_complete) {
			memcpy(rx, complete, 7);        /* (a Command Complete of 0xfc00 with its status and nothing after) */
			rx[2] = 4;
			rx_size = 7;
		}
		if (other_first) {
			/* (another command's Command Complete before it, as long as one of 0xfc00 cut short) */
			static const uint8_t other[] = { 4, 0x0e, 4, 1, 0x05, 0x10, 0 };

			memmove(rx + sizeof(other), rx, rx_size);
			memcpy(rx, other, sizeof(other));
			rx_size += sizeof(other);
		}
		if (coalesced) {
			memmove(rx + sizeof(reset_evt), rx, rx_size);
			memcpy(rx, reset_evt, sizeof(reset_evt));
			rx_size += sizeof(reset_evt);
		}
	}
	rx_pos = 0;
	if (silent) {
		rx_size = 0;
	}
	engine[0x610 / 4] = stuck_tx ? 0 : 1;
}

/* the driver's votes for the engine's clocks are all in the GCC's vote register */
static bool
voted(void)
{
	uint32_t mask = 0;

	for (unsigned i = 0; i < 5; i++) {
		mask |= 1u << b->bluetooth.votes[i];
	}
	return (clocks[b->bluetooth.vote_register / 4] & mask) == mask;
}

uint32_t
hakios_test_rd(vm_offset_t address)
{
	touches++;
	if (clocks_off_until_voted && !voted() && ((address >= b->bluetooth.serial_engine &&
	    address < b->bluetooth.serial_engine + 0x4000) || address == b->bluetooth.wrapper + 4)) {
		se_reads_off++;
	}
	if (address >= b->bluetooth.serial_engine && address < b->bluetooth.serial_engine + 0x4000) {
		unsigned reg = (unsigned)(address - b->bluetooth.serial_engine);
		if (reg == 0x908 && id_case && pulse_count == 2 && fifo_ready) {
			if (!h4_count && !strcmp(id_case, "late") && cts_polls++ >= 2) return 3;
			return id_cts_high ? 3 : 1;
		}
		if (reg == 0x908 && fifo_ready && !engine[0x2ac / 4] && pulse_count == 2) {
			return cts_polls++ < cts_blocked ? 3u : 1u;
		}
		if (reg == 0x68) {
			return wrong_protocol ? 0x100 : 0x200;
		}
		if (reg == 0x804) {
			if (malformed_rx_words) return 1u | (1u << 31) | (7u << 28);
			unsigned left = rx_size - rx_pos;
			/* (the last word's valid bytes: 1 to 3, and for a whole word 0 -- or 4, as an engine may say it) */
			unsigned valid = left % 4 != 0 ? left % 4 : last_word_four ? 4 : 0;

			return left ? (left + 3) / 4 | (1u << 31) | (valid << 28) : 0;
		}
		if (reg == 0x780) {
			if (id_case && h4_count && !id_restore_failed && !segments_seen) {
				CHECK(!engine[0x25c / 4], "hardware CTS restored before reading the version event");
				id_cts_high = !strcmp(id_case, "held");
			}
			if (malformed_rx_words) {
				malformed_rx_words--;
				malformed_rx_reads++;
				return 0xdeadbeef;
			}
			uint32_t word = 0;
			for (unsigned j = 0; j < 4 && rx_pos < rx_size; j++) {
				word |= (uint32_t)rx[rx_pos++] << (8 * j);
			}
			return word;
		}
		if (reg == 0x640 && rx_error) {
			return 1u << 24;
		}
		if (reg == 0x800) {
			/* the TX FIFO: the words written and not yet gone, a byte going for each look (a word for four) */
			static unsigned looks;
			unsigned words = fifo_words;

			fifo_words -= fifo_words > 0 && ++looks % 4 == 0;
			return words;
		}
		if (reg == 0x610 && done_after > 0) {
			done_after--;           /* (at 115200 baud a byte takes 87 us: about one of the driver's looks) */
			return 0;
		}
		return engine[reg / 4];
	}
	if (address == b->bluetooth.wrapper + 4) {
		return sw_low ? 0x20040000 : 0x20050000;
	}
	if (address >= b->clocks.gcc && address < b->clocks.gcc + 0x60000) {
		unsigned reg = (unsigned)(address - b->clocks.gcc);
		if (stuck_clock && reg == b->bluetooth.clocks[2]) {
			return 1u << 31;
		}
		if (clocks_off_until_voted && !voted() &&
		    (reg == b->bluetooth.clocks[0] || reg == b->bluetooth.clocks[1] || reg == b->bluetooth.clocks[2])) {
			return 1u << 31;        /* (the halt register: off) */
		}
		return clocks[reg / 4];
	}
	if (address >= model.base && address < model.base + 0x100000) {
		return tlmm_model_rd(address);
	}
	if (address == b->rpmh.rsc) {
		return 0x00020000;      /* RSC_DRV_ID: a version 2 sequencer, as the model's slot set is laid out */
	}
	if (address >= rsc.base && address < rsc.base + 0x2a0) {
		return rsc_model_rd(address);
	}
	return spmi_model_rd(address);
}

void
hakios_test_wr(vm_offset_t address, uint32_t value)
{
	touches++;
	if (address >= b->bluetooth.serial_engine && address < b->bluetooth.serial_engine + 0x4000) {
		unsigned reg = (unsigned)(address - b->bluetooth.serial_engine);
		static const unsigned allowed[] = { 0x20, 0x24, 0x28, 0x48, 0x4c, 0x7c, 0x22c, 0x254, 0x258,
		    0x25c, 0x260, 0x264, 0x268, 0x26c, 0x270, 0x280, 0x284, 0x288, 0x28c, 0x294,
		    0x2a4, 0x2a8, 0x2ac, 0x600, 0x604, 0x614, 0x618, 0x630, 0x634, 0x644, 0x648,
		    0x700, 0x80c, 0x810, 0x814, 0xc44, 0xd44, 0xe18, 0xe1c, 0xe30 };
		bool known = false;
		for (unsigned i = 0; i < sizeof(allowed) / sizeof(allowed[0]); i++) {
			known |= allowed[i] == reg;
		}
		CHECK(known, "write to defined GENI register %#x", reg);
		if (id_case && reg == 0x25c && pulse_count == 2 && !engine[0x2ac / 4]) {
			if (value & 2) {
				id_masks++;
				if (!strcmp(id_case, "mask")) return;
			} else if (h4_count && !strcmp(id_case, "restore")) {
				id_restore_failed = true;
				return;
			}
		}
		if (reg == 0x7c && selector_stuck) return;
		if (reg == 0x4c && div_stuck && value) return;
		if (reg == 0x7c && !dfs_stuck && (clocks[b->bluetooth.clock_source / 4 + 5] & 1)) {
			clocks[b->bluetooth.clock_source / 4 + 5] = 1 | ((value & 7) << 1);
			preset_writes++;
		}
		if (reg == 0x618) {
			engine[0x610 / 4] &= ~value;
		} else if (reg == 0x648) {
			engine[0x640 / 4] &= ~value;
		} else if (reg == 0x600) {
			CHECK(value == 1u << 27, "UART TX opcode");
			tx_size = 0;
			tx_starts++;
		} else if (reg == 0x604) {
			if (require_tx_snapshot) {
				CHECK(strstr(log_text, "before TX cancel: M_IRQ") &&
				    strstr(log_text, "before TX cancel: M_CMD") &&
				    strstr(log_text, "before TX cancel: UART pin cfg"), "snapshot before destructive cancel");
			}
			CHECK(value == 1u << 2 || value == 1u << 1, "TX cancel or abort");
			m_cancels += value == 1u << 2;
			m_aborts += value == 1u << 1;
			bool stuck = value == 4 ? tx_cancel_stuck : tx_abort_stuck;
			if (!stuck || tx_ack_busy) engine[0x610 / 4] |= value == 4 ? 1u << 4 : 1u << 5;
			if (!stuck) engine[0x40 / 4] &= ~1u;
			fifo_words = 0;
		} else if (reg == 0x630) {
			CHECK(value == 1u << 27 || (wcn_model && value == ((1u << 27) | (1u << 7))), "UART RX opcode/boot parameter");
			read_starts++;
			if (poco_reopen && read_starts == 1) {
				/* SDM845 qup_uart6_4pin: function 1, 2 mA, input biases only. */
				static const uint32_t pins[] = { 5, 4, 4, 7 };
				CHECK(!memcmp(model.cfg + 45, pins, sizeof(pins)), "CTS down, RX idle high before first read");
			}
			CHECK(!(engine[0x40 / 4] & (1u << 12)), "previous RX command stopped before restart");
			CHECK(!poco_reopen || pulse_count != 1, "POCO RX never started between pulses");
			bool reopening = poco_reopen && pulse_count == 2 && !fifo_ready;
			if (reopening) {
				CHECK(now_us() - on_tx_us >= 150000, "POCO RX stayed stopped for the full boot delay");
				CHECK(value == 0x8000000 && rx_pos == rx_size, "first post-boot read uses clean FIFO mode");
				rfr_held = engine[0x2ac / 4] == 0x80000002u;
				CHECK(rfr_held, "RFR held through reopen");
				/* Active S is possible even with incorrect parameter or DMA readback. */
				if (reopen_open) value |= 0x80;
				if (reopen_dma) engine[0x258 / 4] |= 1;
			}
			if (!(reopening && reopen_inactive)) engine[0x40 / 4] |= 1u << 12;
			if (id_case && !strcmp(id_case, "rx") && fifo_ready) engine[0x40 / 4] &= ~(1u << 12);
			engine[reg / 4] = value;
		} else if (reg == 0x634) {
			CHECK(value == 1u << 2 || value == 2, "RX cancel or cleanup abort");
			rx_cancels += value == 1u << 2;
			rx_aborts += value == 2;
			if ((value == 4 && !rx_cancel_stuck) || (value == 2 && !rx_abort_stuck)) engine[0x40 / 4] &= ~(1u << 12);
			engine[reg / 4] = value;
		} else if (reg == 0x2ac) {
			if (wcn_model && pulse_count == 2 && value == 0) {
				CHECK(engine[0x40 / 4] & (1u << 12), "active RX when RFR becomes ready after power-on");
				if (poco_reopen) {
					CHECK(rfr_held, "POCO must not release RFR before FIFO startup");
					fifo_ready = rx_pos == rx_size && !(engine[0x258 / 4] & 1) && engine[0x630 / 4] == 0x8000000;
					CHECK(fifo_ready, "RFR released only after clean FIFO reopen");
				}
			}
			engine[reg / 4] = value;
		} else if (reg == 0x700) {
			CHECK(fifo_words < 16, "a word written to a full TX FIFO");
			fifo_words++;
			for (unsigned i = 0; i < 4 && tx_size < engine[0x270 / 4]; i++) {
				CHECK(tx_size < sizeof(tx), "TX buffer bounds");
				if (tx_size < sizeof(tx)) {
					tx[tx_size++] = (uint8_t)(value >> (8 * i));
				}
			}
			if (tx_size == engine[0x270 / 4]) {
				peer();
			}
		} else {
			engine[reg / 4] = value;
		}
		return;
	}
	if (address >= b->clocks.gcc && address < b->clocks.gcc + 0x60000) {
		unsigned reg = (unsigned)(address - b->clocks.gcc);
		if (reg == b->bluetooth.vote_register || (reg >= b->bluetooth.clock_source && reg <= b->bluetooth.clock_source + 16)) {
			if (reg != b->bluetooth.vote_register) rcg_writes++;
			clocks[reg / 4] = reg == b->bluetooth.clock_source && !rcg_stuck ? value & ~1u : value;
		} else {
			unexpected++;
		}
		return;
	}
	if (address >= model.base && address < model.base + 0x100000) {
		tlmm_model_wr(address, value);
		return;
	}
	if (address >= rsc.base && address < rsc.base + 0x2a0) {
		CHECK(in_return || rpmh_locks == 1, "RPMh serialized");
		if (address == rsc.base + 0x14 && (value & 1u << 24)) {
			for (unsigned i = 0; i < 16; i++) {
				if (!(rsc.enabled & 1u << i)) {
					continue;
				}
				CHECK(rpmh_count < 128, "vote trace fits");
				if (rpmh_count < 128) {
					votes[rpmh_count].address = rsc.address[i];
					votes[rpmh_count++].value = rsc.data[i];
				}
			}
			if (power_steps < 7) {
				static unsigned phase;
				unsigned i = power_steps;
				uint32_t base = 0x40000 + i * 0x100;
				bool ldo = i < 6 && (b->bluetooth.supplies[i][0] == 'L' || b->bluetooth.supplies[i][0] == 'l');
				unsigned off = i == 6 ? 4 : phase == 0 ? 0 : ldo && phase == 1 ? 8 : 4;
				unsigned val = off == 0 ? b->bluetooth.supply_mv[i] : off == 8 ? 7 : 1;
				CHECK(rsc.enabled == 1 && rsc.address[0] == base + off && rsc.data[0] == val,
				    "serialized voltage/HPM/enable order supply %u phase %u", i, phase);
				if (++phase == (i == 6 ? 1u : ldo ? 3u : 2u)) {
					power_steps++;
					phase = 0;
				}
			}
		}
		rsc_model_wr(address, value);
		return;
	}
	spmi_model_wr(address, value);
}

vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size __unused) { mappings++; return phys == unmapped ? 0 : phys; }
vm_offset_t ml_io_map_wcomb(vm_offset_t phys __unused, vm_size_t size __unused) { mappings++; return (vm_offset_t)DB; }

#pragma GCC diagnostic ignored "-Wformat"
#define KERNEL 1
#define HAKIOS_MMIO_TEST 1
#include "board/board.c"
/* Avoid collisions with the model headers' rsc/model variables. */
#include "board/bt_uart.c"

/* the RAM disks' files (board/image.c in the kernel): the model's firmware, in the directory the board names */
const uint8_t *
hakios_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out)
{
	(void)disk_out;
	for (unsigned i = 0; i < 2; i++) {
		if (fw[i].there && strcmp(dir, b->bluetooth.firmware) == 0 && strcmp(name, fw[i].name) == 0) {
			*size = fw[i].size;
			return fw[i].file;
		}
	}
	return NULL;
}

/* the side Darwin talks to (board/bt_host.c): what it was handed, and an error to give back when asked to */
static const struct board_bt_controller *handed;
static int start_error;

int
board_bt_start(const struct board_bt_controller *controller)
{
	if (id_case) CHECK(!engine[0x25c / 4] && engine[0x630 / 4] == START && !id_cts_high, "flow restored at handoff");
	handed = controller;
	return start_error;
}

/* a scenario's resources in the command database: one of them not a regulator's (VRM), or not there at all */
static int odd_resource = -1;
static uint32_t odd_address;
static const char *odd_name;

static void
setup(void)
{
	board = "phone-video";
	b = hakios_board();
	if (on_second_bus) {
		/* the same phone on a chip with the arbiter of workbench/devices/phone-buses: version 7, the second
		 * bus, this system the arbiter's second */
		static struct hakios_board copy;

		copy = *b;
		for (unsigned i = 0; i < hakios_board_count; i++) {
			if (!strcmp(hakios_boards[i].name, "phone-buses")) {
				copy.spmi = hakios_boards[i].spmi;
			}
		}
		CHECK(copy.spmi.bus == 1 && copy.spmi.channels, "the arbiter of the phone with two buses");
		found = b = &copy;
	}
	spmi.core = b->spmi.core;
	spmi.cnfg = b->spmi.cnfg;
	spmi.channels = b->spmi.channels;
	spmi.ee = b->spmi.ee;
	spmi.observer = b->spmi.observer + 0x10000 * spmi.ee;
	en.id = b->bluetooth.enable_ppid;
	en.reg[5] = 0x10;
	en.looked_at = pmic_looked;
	en.written = pmic_written;
	spmi_channel(3, &en, 3);          /* another system's alias first */
	spmi_channel(7, &en, spmi.ee);
	if (on_second_bus) {
		/* 24 channels of the first bus before the second's 40: the arbiter's channels 3 and 7 are the first
		 * bus's, of a GPIO at the same address, the second of them this system's to write as well */
		spmi_version_7(b->spmi.observer, 1, 24, 40);
		namesake = en;
		namesake.bus = 0;
		namesake.looked_at = namesake_looked;
		namesake.written = NULL;
		spmi_channel(3, &namesake, 3);
		spmi_channel(7, &namesake, spmi.ee);
	}
	rsc.base = b->rpmh.rsc + b->rpmh.tcs_offset;
	tlmm_model_at(b->pins.tlmm);
	model.input[b->bluetooth.sw_ctrl] = true;
	static const unsigned dirty[] = { 0x22c, 0x254, 0x25c, 0x26c, 0x280, 0x2a4, 0x2a8, 0x2ac, 0x7c, 0xe18, 0x258 };
	for (unsigned i = 0; i < sizeof(dirty) / sizeof(dirty[0]); i++) {
		engine[dirty[i] / 4] = 1;
	}
	engine[0xe24 / 4] = (32u << 24) | (16u << 16);
	engine[0xe28 / 4] = (32u << 24) | (16u << 16);
	clocks[b->bluetooth.vote_register / 4] = (1u << b->bluetooth.votes[0]) | (1u << 30);
	empty();
	struct resource list[7];
	for (unsigned i = 0; i < 7; i++) {
		list[i] = (struct resource){ i == 6 ? b->bluetooth.rf_clock : b->bluetooth.supplies[i], 0x40000 + 0x100 * i, NULL, 0 };
	}
	if (odd_resource >= 0) {
		list[odd_resource].address = odd_address != 0 ? odd_address : list[odd_resource].address;
		list[odd_resource].name = odd_name != NULL ? odd_name : list[odd_resource].name;
	}
	slave(0, 4, list, 7);
}

static void
run(void)
{
	hakios_bt_uart_init();
	/* Four real two-second response budgets, plus setup/rollback. */
	for (unsigned i = 0; i < 15000 && !logged("bt-uart: done"); i++) {
		usleep(1000);
	}
	CHECK(logged("bt-uart: done"), "worker finished: %s", log_text);
}

static void
quiesce(void)
{
	in_return = true;
	hakios_bt_uart_quiesce();
	in_return = false;
	CHECK(en.reg[0x44] == 0, "enable GPIO low");
	CHECK(clocks[b->bluetooth.vote_register / 4] == ((1u << b->bluetooth.votes[0]) | (1u << 30)), "preserved preexisting GCC votes");
	CHECK(!lock_at_return, "quiesce takes no locks");
	for (unsigned i = 0; i < 4; i++) {
		CHECK(model.cfg[b->bluetooth.uart_pins[i]] == (id_case ? inherited_se6[i] : 0), "UART pin restored");
	}
	CHECK(!model.cfg[b->bluetooth.sw_ctrl], "sw-ctrl pin restored");
	if (!rcg_stuck) {
		for (unsigned i = 0; i < 5; i++) {
			CHECK(!clocks[b->bluetooth.clock_source / 4 + i], "RCG restored");
		}
	}
	unsigned count = touches;
	hakios_bt_uart_quiesce();
	CHECK(count == touches, "quiesce is idempotent");
}

static void
packing_and_clock(void)
{
	uint32_t cfg[2] = { 0, 0 };
	/* Recompute Linux geni_se_config_packing(8, 4, false, true, true):
	 * start index [9:5], direction [4], length-1 [3:1], final vector stop [0]. */
	for (unsigned i = 0; i < 4; i++) {
		uint32_t vector = ((i * 8) << 5) | (7 << 1) | (i == 3);
		cfg[i / 2] |= vector << ((i % 2) * 10);
	}
	CHECK(engine[0x260 / 4] == cfg[0] && engine[0x264 / 4] == cfg[1] &&
	    engine[0x284 / 4] == cfg[0] && engine[0x288 / 4] == cfg[1], "LSB-first 8-bit packing");
	unsigned cmd = b->bluetooth.clock_source / 4;
	CHECK(clocks[cmd + 1] == (1 | 6 << 8 | 2 << 12), "RCG parent/HID/MND");
	CHECK(clocks[cmd + 2] == 384 && clocks[cmd + 3] == ((~(15625u - 384)) & 0xffff) &&
	    clocks[cmd + 4] == ((~15625u) & 0xffff), "16-bit M/N/D");
	CHECK(engine[0x48 / 4] == 0x21u && engine[0x4c / 4] == engine[0x48 / 4], "first configuration uses 32x sampling regardless of wrapper version");
}

/* the firmware: each file whole and in order, answered as its mode says, then the reset; or none at bt_fw=0 */
static void
firmware_checks(const char *scenario)
{
	if (!strcmp(scenario, "firmware_rom")) {
		CHECK(segments_seen == 0 && logged("no firmware downloaded (bt_fw=0)") && handed != NULL, "the ROM, as asked: %s", log_text);
		return;
	}
	for (unsigned i = 0; i < 2; i++) {
		CHECK(fw[i].got == fw[i].size && memcmp(fw[i].came, fw[i].file, fw[i].size) == 0, "%s whole, in order (%u of %u bytes)",
		    fw[i].name, fw[i].got, fw[i].size);
	}
	CHECK(segments_seen == 5 + 3, "five segments of the patch, three of the configuration (%u)", segments_seen);
	/* the TLV patch says its controller answers only its last segment (mode 3); an ELF one is answered for each */
	CHECK(answers_given == (fw[0].mode == 3 ? 1u : 5u) + 3, "%u answers", answers_given);
	CHECK(logged(fw[0].mode == 3 ? "a TLV patch, 1000 bytes in 5 segments (download mode 3" : "an ELF patch, 1000 bytes in 5 segments"),
	    "what was sent, said: %s", log_text);
	CHECK(logged("/fw-bt/msnv11.bin taken") && logged("identification complete; the firmware taken"), "then the reset: %s", log_text);
	{
		const char *reset = strstr(log_text, "sending HCI_Reset after the firmware");

		CHECK(reset != NULL && strstr(reset, "H4 event +0: 04 0e 04 01 03 0c 00") != NULL, "its answer read after it: %s", log_text);
	}
	CHECK(handed != NULL && tx_commands == 2, "then handed to Darwin");
}

/* what the controller is to say next: these bytes in the RX FIFO */
static void
controller_says(const uint8_t *bytes, unsigned length)
{
	memcpy(rx, bytes, length);
	rx_size = length;
	rx_pos = 0;
}

/* bt=2: handed to Darwin's side once it has answered, and its packets through the UART either way */
static void
darwins(void)
{
	static const uint8_t complete[] = { 4, 0x0e, 4, 1, 0x03, 0x0c, 0 };
	uint8_t packet[1100], got[1100];
	int n;

	CHECK(handed != NULL && handed->send != NULL && handed->receive != NULL && logged("the controller is Darwin's from here on"),
	    "handed to Darwin: %s", log_text);
	darwins_turn = true;
	/* a packet longer than the FIFO (16 words): all of it, in order, once there is room */
	packet[0] = 2;
	packet[1] = 0x01;
	packet[2] = 0x20;
	packet[3] = (uint8_t)1016;
	packet[4] = 1016 >> 8;
	for (unsigned i = 5; i < 1021; i++) {
		packet[i] = (uint8_t)(i * 7);
	}
	CHECK(handed->send(packet, 1021) == 0 && tx_size == 1021 && memcmp(tx, packet, 1021) == 0, "a long ACL packet sent whole: %u bytes",
	    tx_size);
	CHECK(handed->send(complete + 0, 4) == 0 && tx_size == 4, "a short one after it");
	/* the controller's packets, one whole one a call, and the FIFO's words split between them */
	memcpy(packet, complete, sizeof(complete));
	packet[7] = 2;
	packet[8] = 0x01;
	packet[9] = 0x20;
	packet[10] = 26;
	packet[11] = 0;
	for (unsigned i = 12; i < 38; i++) {
		packet[i] = (uint8_t)i;
	}
	controller_says(packet, 38);
	CHECK((n = handed->receive(got, sizeof(got), 5)) == 7 && memcmp(got, complete, 7) == 0, "the event: %d bytes", n);
	CHECK((n = handed->receive(got, sizeof(got), 5)) == 31 && memcmp(got, packet + 7, 31) == 0, "then the ACL packet: %d bytes", n);
	CHECK((n = handed->receive(got, sizeof(got), 5)) == 0, "then nothing: %d", n);
	/* out of step: a byte no packet begins with; a packet cut short; one longer than the room for it */
	/* an event without parameters, an ISO packet: each its own length, from the header each has */
	controller_says((const uint8_t[]){ 4, 0x10, 0, 5, 0x01, 0x00, 4, 0, 9, 8, 7, 6, 4, 0x0e, 4, 1, 0x03, 0x0c, 0 }, 19);
	CHECK((n = handed->receive(got, 4, 5)) == 0, "no room for a header: nothing read (%d)", n);
	CHECK((n = handed->receive(got, 5, 5)) == 3 && got[1] == 0x10, "room for a header to the byte: an event of three bytes: %d", n);
	CHECK((n = handed->receive(got, 9, 5)) == 9 && got[0] == 5 && got[8] == 6, "an ISO packet, room for it to the byte: %d", n);
	CHECK((n = handed->receive(got, sizeof(got), 5)) == 7 && memcmp(got, complete, 7) == 0, "and the event after them: %d", n);
	controller_says((const uint8_t[]){ 0x07, 1, 2, 3, 4, 5, 6, 7, 8 }, 9);
	CHECK(handed->receive(got, sizeof(got), 5) == -1 && logged("where a packet was to begin: out of step") &&
	    logged("8 more bytes thrown away to be in step again"), "a stray byte, and what came with it: %s", log_text);
	controller_says(complete, sizeof(complete));
	CHECK((n = handed->receive(got, sizeof(got), 5)) == 7 && memcmp(got, complete, 7) == 0, "in step again after it: %d bytes", n);
	controller_says((const uint8_t[]){ 4, 0x0e, 10, 1 }, 4);
	CHECK(handed->receive(got, sizeof(got), 5) == -1 && logged("cut short after 4 bytes"), "a packet cut short: %s", log_text);
	controller_says((const uint8_t[]){ 4, 0x3e, 200, 1 }, 4);
	CHECK(handed->receive(got, 100, 5) == -1 && logged("a packet of 203 bytes from the controller, room for 100"), "too long: %s",
	    log_text);
	/* a packet that does not go out whole (the engine never says done): the engine's command cancelled, and the
	 * controller, out of step with whatever would follow, sent nothing more -- however the engine is after it */
	{
		unsigned starts;

		stuck_tx = true;
		starts = tx_starts;
		CHECK(handed->send(complete + 0, 4) == EIO && m_cancels >= 1 && tx_starts == starts + 1, "not sent: cancelled (%u)",
		    m_cancels);
		CHECK(logged("went out in part, or not at all: the controller is out of step"), "said: %s", log_text);
		stuck_tx = false;
		CHECK(handed->send(complete + 0, 4) == EIO && tx_starts == starts + 1, "nothing more sent (%u starts)", tx_starts - starts);
	}
	rx_size = rx_pos = 0;
	darwins_turn = false;
}

/* Only startup gets the long wait. Measure from the third byte, excluding
 * the boot delay, CTS polling and any intervening H4 traffic. */
static void
se6_cleanup(const char *scenario)
{
	unsigned before = pulse_count;
	bt_cleanup();
	if (before == 2) {
		uint64_t tail = now_us() - cleanup_tx_us;
		CHECK(pulse_count == 3 && tail < 50000, "%s: expected prompt power-off, %u pulses, %llu us",
		    scenario, pulse_count, (unsigned long long)tail);
		fprintf(stderr, "%s: off-to-on %llu us, cleanup TX to return %llu us\n", scenario,
		    (unsigned long long)(on_tx_us - off_tx_us), (unsigned long long)tail);
	}
}

int
main(int argc, char **argv)
{
	static const char *const scenarios[] = { "off", "zero", "no_feature", "invalid_mode", "look", "wrong_protocol", "unsupported_arbiter", "full",
	    "silent", "quiesce", "clock_timeout", "rcg_timeout", "tx_timeout", "bad_reset", "short_version", "cc_version", "rx_error", "coalesced", "old_wrapper",
	    "loopback_garbled", "not_vrm", "missing_resource", "enable_not_ours", "enable_not_gpio", "mv_gpio", "tx_fifo_busy",
	    "not_an_event", "darwins", "not_darwins", "firmware", "firmware_elf", "firmware_refused", "firmware_missing", "firmware_rom",
	    "firmware_junk", "firmware_no_reset",
	    "nvm_download", "nvm_invalid", "nvm_stale_complete", "nvm_stale_refused", "nvm_missing_vendor", "lowercase_power", "wcn_flow", "wcn_no_flow", "wcn_16x", "wcn_rx_abort", "wcn_rx_stuck", "wcn_rx_reopen_stuck", "wcn_off_failure", "wcn_on_failure", "wcn_shutdown_failure", "wcn_rx_error_deadline", "wcn_rx_error_expired",
	    "wcn_boot_flow", "wcn_boot_stop_stuck", "wcn_poco_pins", "wcn_diag_readonly", "wcn_diag_before_cancel",
	    "wcn_se6_ready", "wcn_se6_delay", "wcn_se6_busy", "wcn_se6_inactive", "wcn_se6_other_board",
	    "wcn_se6_stale_open", "wcn_se6_stale_dma",
	    "wcn_se6_id_ok", "wcn_se6_id_late", "wcn_se6_id_stuck", "wcn_se6_id_mask", "wcn_se6_id_restore",
	    "wcn_se6_id_wrong", "wcn_se6_id_short", "wcn_se6_id_held", "wcn_se6_id_silent", "wcn_se6_id_rx",
	    "wcn_se6_clk_static", "wcn_se6_clk_preset", "wcn_se6_clk_none", "wcn_se6_clk_stuck", "wcn_se6_clk_div",
	    "wcn_se6_clk_selector", "wcn_se6_clk_drift", "wcn_se6_clk_cts_loss", "wcn_se6_clk_restore",
	    "wcn_discard_partial", "wcn_discard_cached", "wcn_discard_malformed", "wcn_discard_budget", "wcn_discard_stuck",
	    "wcn_discard_exact", "wcn_discard_cleanup",
	    "wcn_h4_noise", "wcn_h4_partial", "wcn_h4_noise_budget", "wcn_h4_quiet",
	    "wcn_loop_clean", "wcn_loop_stale", "wcn_loop_garbled", "wcn_loop_short", "wcn_loop_silent", "wcn_loop_tx_failed", "wcn_loop_stop_stuck",
	    "wcn_rx_malformed_deadline", "wcn_rx_malformed_expired", "wcn_rx_malformed_recover",
	    "fifo_narrow", "fifo_shallow", "fifo_four", "rx_shallow", "rx_four", "shortest_version", "short_complete", "other_first",
	    "last_word_four", "no_mapping", "clocks_off", "look_clocks_off", "second_bus", "clocks_twice",
	    "tx_cancel_idle", "tx_abort_idle", "tx_abort_active", "tx_ack_active", "tx_active_guards",
	    "cleanup_tx_active", "cleanup_rx_active" };
	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			puts(scenarios[i]);
		}
		return 0;
	}
	const char *scenario = argv[1];
	if (!freopen("/dev/null", "w", stdout)) { return 2; }
	if (!strcmp(scenario, "no_feature")) {
		board = "phone-cmd";
		boot_args = "bt=1";
		hakios_bt_uart_init();
		hakios_bt_uart_quiesce();
		CHECK(!touches && !mappings && logged("lists no \"bluetooth-wcn-uart\""), "feature gate precedes all hardware");
		fprintf(stderr, "%-20s %s\n", scenario, failures ? "FAILED" : "ok");
		return failures ? 1 : 0;
	}
	/* what is refused before anything is written, and what it is said as */
	static const struct { const char *scenario, *said; } refusals[] = {
		{ "not_vrm", "resource is not VRM" }, { "missing_resource", "resource is not VRM" },
		{ "enable_not_ours", "no owned enable GPIO channel" }, { "enable_not_gpio", "enable GPIO is not LV/MV" },
		{ "tx_fifo_busy", "SE busy, TX FIFO not empty" },
	};
	const char *refused = NULL;

	for (unsigned i = 0; i < sizeof(refusals) / sizeof(refusals[0]); i++) {
		refused = !strcmp(scenario, refusals[i].scenario) ? refusals[i].said : refused;
	}
	if (!strcmp(scenario, "not_vrm")) {
		odd_resource = 2;
		odd_address = 0x30200;          /* (an ARC resource's, slave kind 3) */
	} else if (!strcmp(scenario, "missing_resource")) {
		odd_resource = 6;
		odd_name = "nothing.lvl";       /* (the RF clock's name nowhere in the database) */
	}
	on_second_bus = !strcmp(scenario, "second_bus");
	setup();
	if (!strncmp(scenario, "cleanup_", 8)) {
		se = b->bluetooth.serial_engine;
		gcc = b->clocks.gcc;
		tlmm = b->pins.tlmm;
		bool rx_active = !strcmp(scenario, "cleanup_rx_active");
		engine[0x40 / 4] = rx_active ? 1u << 12 : 1;
		engine[0x48 / 4] = engine[0x4c / 4] = 0x21;
		tx_abort_stuck = !rx_active;
		rx_abort_stuck = rx_active;
		uart_changed = rcg_changed = true;
		uint32_t before[sizeof(clocks) / sizeof(clocks[0])];
		memcpy(before, clocks, sizeof(before));
		in_return = true;
		bt_cleanup();
		CHECK(uart_changed && rcg_changed, "uncertain idle retains restoration state");
		CHECK(engine[0x48 / 4] == 0x21 && engine[0x4c / 4] == 0x21 && !memcmp(before, clocks, sizeof(before)),
		    "active sequencer keeps clocks and GCC registers untouched");
		CHECK(logged("clocks and state retained"), "explicit cleanup refusal");
		tx_abort_stuck = rx_abort_stuck = false;
		bt_cleanup();
		CHECK(!uart_changed && !rcg_changed && !engine[0x48 / 4] && !engine[0x4c / 4], "later confirmed stop completes cleanup");
		CHECK(!lock_at_return, "return cleanup remains lock-free");
		unsigned before_retry = touches;
		bt_cleanup();
		CHECK(touches == before_retry, "successful cleanup is idempotent");
		fprintf(stderr, "%s %s\n", scenario, failures ? "FAILED" : "ok");
		return failures ? 1 : 0;
	}
	if (!strncmp(scenario, "tx_cancel_", 10) || !strncmp(scenario, "tx_abort_", 9) ||
	    !strcmp(scenario, "tx_ack_active") || !strcmp(scenario, "tx_active_guards")) {
		se = b->bluetooth.serial_engine;
		gcc = b->clocks.gcc;
		tlmm = b->pins.tlmm;
		uart_sampling = 32;
		engine[0x40 / 4] = 1;
		if (strcmp(scenario, "tx_active_guards")) {
			tx_cancel_stuck = strcmp(scenario, "tx_cancel_idle") != 0;
			tx_abort_stuck = !strcmp(scenario, "tx_abort_active") || !strcmp(scenario, "tx_ack_active");
			tx_ack_busy = !strcmp(scenario, "tx_ack_active");
			CHECK(!transmit_failed(), "failed packet never becomes success");
			CHECK(m_cancels == 1 && m_aborts == (unsigned)tx_cancel_stuck, "abort fallback includes acknowledged-but-active cancel");
			CHECK((engine[0x40 / 4] & 1u) == (unsigned)tx_abort_stuck, "active state is not fabricated");
		}
		if (engine[0x40 / 4] & 1u) {
			static const uint8_t byte = 0xfc;
			unsigned commands = tx_starts;
			uint32_t before[sizeof(engine) / sizeof(engine[0])];
			memcpy(before, engine, sizeof(engine));
			CHECK(!transmit(&byte, 1) && !uart_init(32, false) && !wcn_pulse(byte, 115200, 0),
			    "active TX refuses packet, UART reconfiguration and power-pulse baud change");
			CHECK(tx_starts == commands && !memcmp(before, engine, sizeof(engine)), "no writes while TX remains active");
			CHECK(logged("TX still active"), "explicit refusal diagnostic");
		}
		fprintf(stderr, "%s %s\n", scenario, failures ? "FAILED" : "ok");
		return failures ? 1 : 0;
	}
	if (!strcmp(scenario, "lowercase_power")) {
		static struct hakios_board copy;
		static char names[8][32];
		copy = *b;
		copy.bluetooth.enable_ppid = 0;
		for (unsigned i = 0; i < copy.bluetooth.supply_count; i++) {
			snprintf(names[i], sizeof(names[i]), "%s", copy.bluetooth.supplies[i]);
			if (names[i][0] == 'L') names[i][0] = 'l';
			copy.bluetooth.supplies[i] = names[i];
			rail[i] = 0x40000 + i * 0x100;
		}
		found = b = &copy;
		rsc_base = b->rpmh.rsc;
		rf_clock = 0x40600;
		CHECK(power_on() && power_steps == 7, "lowercase LDO voltage/HPM/enable sequence completes");
		fprintf(stderr, "%s %s\n", scenario, failures ? "FAILED" : "ok");
		return failures ? 1 : 0;
	}
	if (!strncmp(scenario, "wcn_", 4)) {
		static struct hakios_board copy;
		copy = *b;
		copy.bluetooth.enable_ppid = 0;
		bool se6_case = !strncmp(scenario, "wcn_se6_", 8) || !strcmp(scenario, "wcn_poco_pins");
		poco_reopen = se6_case && strcmp(scenario, "wcn_se6_other_board");
		if (poco_reopen) copy.name = "beryllium";
		if (se6_case) {
			copy.bluetooth.serial_engine = 0x00898000;
			copy.bluetooth.clock_source = 0x17754;
			for (unsigned i = 0; i < 4; i++) copy.bluetooth.uart_pins[i] = 45 + i;
		}
		found = b = &copy;
		se = b->bluetooth.serial_engine;
		gcc = b->clocks.gcc;
		tlmm = b->pins.tlmm;
		wcn_model = true;
		if (!strncmp(scenario, "wcn_se6_id_", 11)) {
			id_case = scenario + 11;
			memcpy(model.cfg + 45, inherited_se6, sizeof(inherited_se6));
			bool ok = !strcmp(id_case, "ok"), late = !strcmp(id_case, "late");
			loopback_test = sw_low = true; /* 32x sampling, real worker including loopback */
			firmware_files();
			fw[1].size = 32;
			memcpy(fw[1].file, (uint8_t[32]){ 2, 28, [4] = 17, [6] = 3, [16] = 0xff, [18] = 14,
			    [19] = 27, [21] = 1, [31] = 0xff }, 32);
			boot_args = "bt=2";
			run();
			CHECK(id_masks == !late && h4_count == (!late && strcmp(id_case, "mask") != 0),
			    "one admitted query at most: %s", log_text);
			CHECK((handed != NULL) == ok && segments_seen == (ok ? 6u : 0u), "firmware and handoff gated: %s", log_text);
			if (ok) {
				CHECK(logged("SoC id 0x40010214") && logged("the firmware taken") && pulse_count == 2,
				    "captured version, patch and NVM accepted");
				darwins_turn = true;
				/* Even an identical command from Darwin must obey hardware CTS. */
				CHECK(handed && !handed->send((uint8_t[]){1, 0, 0xfc, 1, 0x19}, 5), "ordinary H4 after handoff");
			} else {
				CHECK(pulse_count == 3 && logged("bring-up stopped"), "failed probe powers off once");
				if (late) CHECK(logged("GETVER withheld"), "CTS lost after admission, before TX");
				if (!strcmp(id_case, "mask")) CHECK(logged("CTS mask unconfirmed"), "unverified mask withholds TX");
				if (!strcmp(id_case, "silent")) CHECK(logged("getver response timed out"), "TX done alone is not identification");
				if (!strcmp(id_case, "rx")) CHECK(logged("hardware flow not ready"), "inactive FIFO receiver prevents handoff");
				if (!strcmp(id_case, "stuck")) CHECK(m_cancels == 1 && logged("five-byte TX incomplete") &&
				    logged("TX failed, hardware flow restored"), "bounded TX cancellation and restore");
				if (!strcmp(id_case, "restore")) CHECK(id_restore_failed && logged("CTS restore unconfirmed"), "fail closed");
				if (!strcmp(id_case, "held")) CHECK(logged("CTS did not return"), "no firmware with CTS held high");
				if (!strcmp(id_case, "wrong")) CHECK(logged("unexpected SE6"), "wrong SoC refused");
				if (!strcmp(id_case, "short")) CHECK(logged("version response too short"), "truncated reply refused");
			}
			quiesce();
			CHECK(pulse_count == 3 && !wcn_powered && !uart_changed && !engine[0x25c / 4], "reversible shutdown");
			fprintf(stderr, "%s %s\n", scenario, failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
		if (!strncmp(scenario, "wcn_se6_clk_", 12)) {
			const char *which = scenario + 12;
			bool dfs = strcmp(which, "static") != 0, none = !strcmp(which, "none");
			uint32_t *rcg = clocks + 0x17754 / 4;
			rcg[5] = dfs ? 3 : 0;
			rcg[7] = 1; /* level zero is XO, unsuitable */
			rcg[7+1] = 0x2601;
			rcg[23+1] = 385;
			rcg[39+1] = ~(15625u - 385);
			if (!none) {
				for (unsigned l = 3; l <= 7; l += 4) {
					rcg[7+l] = 0x2601;
					rcg[23+l] = l == 3 ? 1536 : 768;
					rcg[39+l] = ~(15625u - rcg[23+l]);
				}
			}
			CHECK(!se6_source(0x2701,384,0xc476) && !se6_source(0x2601,0,0) &&
			    !se6_source(0x3601,384,0xc476) && !se6_source(0x2601,384,0xc475), "reject unknown or inaccurate M/N");
			CHECK(clocks_on() == !none && (!dfs || !rcg_writes), "DFS never touches static RCG");
			dfs_stuck = !strcmp(which, "stuck");
			div_stuck = !strcmp(which, "div");
			selector_stuck = !strcmp(which, "selector");
			bool fail = dfs_stuck || div_stuck || selector_stuck;
			if (!none) CHECK(uart_init(32, false) == !fail, "require active preset, selector and both dividers");
			if (fail || none) {
				CHECK(!read_starts && !tx_starts, "unconfirmed source withholds TX and RX");
			} else if (!strcmp(which, "drift")) {
				rcg[23+7]++;
				CHECK(!wcn_power_on(true) && !pulse_count, "changed preset stops before pulse");
			} else {
				CHECK(uart_source == (dfs ? 14745600u : 7372800u) && uart_level == (dfs ? 7u : 0u), "lowest exact rate");
				CHECK(wcn_power_on(true) && engine[0x48/4] == (dfs ? 0x41u : 0x21u), "correct pulse and command rates");
				static const uint8_t ask[] = {1,0,0xfc,1,0x19};
				stuck_tx = !strcmp(which, "cts_loss");
				if (stuck_tx) cts_blocked = 10000;
				CHECK(transmit(ask, sizeof(ask)) == !stuck_tx && h4_count == 1, "TX completion required");
				CHECK(logged(stuck_tx ? "five-byte TX incomplete" : "five-byte TX done"), "bounded TX timing");
				if (!strcmp(which, "restore")) {
					selector_stuck = true;
					se6_cleanup(scenario);
					CHECK(selector_changed && uart_changed && voted(), "retain votes on failed selector restore");
					selector_stuck = false;
				}
			}
			se6_cleanup(scenario);
			CHECK(!selector_changed && !uart_changed && engine[0x7c/4] == 1 && !voted(), "restored selector and votes");
			CHECK(dfs ? !rcg_writes : !preset_writes && rcg_writes == 10, "no cross-mode writes");
			return failures ? 1 : 0;
		}
		if (se6_case) {
			reopen_inactive = !strcmp(scenario, "wcn_se6_inactive");
			reopen_open = !strcmp(scenario, "wcn_se6_stale_open");
			reopen_dma = !strcmp(scenario, "wcn_se6_stale_dma");
			bool bad_rx = reopen_inactive || reopen_open || reopen_dma;
			bool busy = !strcmp(scenario, "wcn_se6_busy");
			cts_blocked = busy ? 1000 : !strcmp(scenario, "wcn_se6_delay") ? 27 : 0;
			model.input[45] = !busy; /* mismatched TLMM must not decide */
			CHECK(clocks_on() && uart_init(32, false), "SE6 init with verified source");
			CHECK(wcn_power_on(true) == (!busy && !bad_rx), "no H4 until FIFO receiver and CTS");
			CHECK(read_starts == (poco_reopen ? 2u : 3u), "only POCO skips the boot receiver");
			CHECK(rfr_held == poco_reopen && pulse_count == 2 && !h4_count, "only POCO resynchronizes RFR");
			if (bad_rx) CHECK(!cts_polls && !fifo_ready && engine[0x2ac/4] == 0x80000002u && logged("SE6 reopen failed"),
			    "unconfirmed RX stays blocked before CTS admission");
			else if (busy) CHECK(logged("GETVER withheld") && cts_polls >= 501 && cts_polls <= 503, "bounded timeout");
			else if (poco_reopen) CHECK(logged("SE6 CTS asserted") && cts_polls == cts_blocked + 2, "wait uses GENI IOS");
			else {
				static const uint32_t pins[] = { 4, 5, 7, 4 };
				CHECK(!memcmp(model.cfg + 45, pins, sizeof(pins)) && engine[0x630 / 4] == 0x8000080,
				    "same wiring on other board retains original bias and RFR_OPEN");
				CHECK(!logged("SE6 CTS") && !cts_polls, "other board unaffected");
				CHECK(send_getver() && h4_count == 1 && !engine[0x25c / 4], "ordinary WCN GETVER keeps CTS enabled");
			}
			se6_cleanup(scenario);
			CHECK(!uart_changed && !wcn_powered && pulse_count == 3, "cleanup at documented sampling");
			return failures ? 1 : 0;
		}
		if (!strncmp(scenario, "wcn_discard_", 12)) {
			bool stuck = !strcmp(scenario, "wcn_discard_stuck");
			bool exact = !strcmp(scenario, "wcn_discard_exact");
			bool cleanup = !strcmp(scenario, "wcn_discard_cleanup");
			bool budget = exact || cleanup || !strcmp(scenario, "wcn_discard_budget");
			bool malformed = !strcmp(scenario, "wcn_discard_malformed");
			engine[0x40 / 4] = 1u << 12;
			rx_cancel_stuck = rx_abort_stuck = stuck;
			memset(rx, 0x81, sizeof(rx));
			rx_size = exact ? 256 : budget ? 260 : 2;
			if (!strcmp(scenario, "wcn_discard_cached")) { rx_word = 0xfc; rx_left = 1; }
			if (malformed) malformed_rx_words = 1;
			bool residual = budget && !exact && !cleanup;
			CHECK((cleanup ? uart_stop_rx_mode(false) : uart_stop_rx()) == (!stuck && !residual),
			    "require empty FIFO for restart but allow cleanup after confirmed idle");
			CHECK(logged("RX FIFO still occupied") == residual, "report residual FIFO before restart");
			CHECK(rx_pos == (stuck ? 0u : budget ? 256u : 2u), "same bounded discard, no extra FIFO reads");
			CHECK(!tx_starts && !read_starts && !pulse_count && !h4_count, "diagnostics do not send/restart/power");
			unsigned lines = 0;
			for (char *at = log_text; (at = strstr(at, "bt-uart: RX discard +")) != NULL; at++) lines++;
			CHECK(lines == (stuck ? 0u : budget ? 4u : malformed ? 2u : 1u), "at most four raw-word diagnostics: %u", lines);
			if (!stuck) {
				CHECK(!rx_left && !rx_word, "software cache reset after confirmed stop");
				if (!budget) CHECK(logged("status 0xa0000001 word 0x8181"), "partial-word status/data retained");
			}
			if (!strcmp(scenario, "wcn_discard_cached")) CHECK(logged("cached 1 bytes word 0xfc"), "cached bytes reported separately");
			if (malformed) CHECK(malformed_rx_reads == 1 && logged("status 0xf0000001 word 0xdeadbeef"), "raw malformed metadata not normalized");
			fprintf(stderr, "%s %s\n", scenario, failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
		if (!strncmp(scenario, "wcn_h4_", 7)) {
			bool budget = !strcmp(scenario, "wcn_h4_noise_budget");
			bool partial = !strcmp(scenario, "wcn_h4_partial");
			bool quiet = !strcmp(scenario, "wcn_h4_quiet");
			static const uint8_t packet[] = { 0x81, 0xfd, 0xfc, 4, 0xff, 2, 0, 2 };
			memcpy(rx, packet, sizeof(packet)); rx_size = partial ? 7 : sizeof(packet);
			if (budget) { memset(rx, 0x81, 20); rx_size = 20; }
			uint8_t event[258];
			int length = receive_event(event, now_us() + 3000, !quiet);
			CHECK(length == (budget ? -1 : partial ? 0 : 5), "framing/deadline/refusal unchanged");
			unsigned lines = 0;
			for (char *at = log_text; (at = strstr(at, "skipping leading byte")) != NULL; at++) lines++;
			CHECK(lines == (budget ? 16u : quiet ? 1u : 3u), "bounded logging of actual skipped bytes: %u", lines);
			if (partial) CHECK(logged("H4 incomplete: 4 of 5 event bytes, 3 leading bytes skipped"), "partial event distinguished from silence");
			if (!budget && !quiet) CHECK(logged("byte 0xfd") && logged("byte 0xfc"), "not only first skipped byte reported");
			CHECK(!tx_starts && !read_starts && !m_cancels && !rx_cancels, "observation never issues a command");
			fprintf(stderr, "%s %s\n", scenario, failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
		if (!strncmp(scenario, "wcn_loop_", 9)) {
			loopback_test = true;
			CHECK(uart_init(32, false), "WCN UART configured");
			if (!strcmp(scenario, "wcn_loop_stale")) {
				rx[0] = 0xfc; rx_size = 1;
				rx_word = 0xff; rx_left = 1;
			}
			garbled = !strcmp(scenario, "wcn_loop_garbled");
			loopback_short = !strcmp(scenario, "wcn_loop_short");
			silent = !strcmp(scenario, "wcn_loop_silent");
			stuck_tx = !strcmp(scenario, "wcn_loop_tx_failed");
			rx_cancel_stuck = rx_abort_stuck = !strcmp(scenario, "wcn_loop_stop_stuck");
			bool same = !(garbled || loopback_short || silent || stuck_tx || rx_abort_stuck);
			CHECK(uart_loopback() == same, "only fresh byte-exact loopback succeeds");
			CHECK(!pulse_count && !h4_count && !segments_seen && !handed,
			    "self-test never powers controller, downloads firmware or publishes service");
			CHECK(!engine[0x22c / 4], "loopback disabled on every exit");
			CHECK(tx_starts == !rx_abort_stuck, "uncertain initial stop refuses probe TX");
			CHECK(read_starts == (rx_abort_stuck ? 1u : same ? 3u : 2u), "RX restarted only after confirmed exact probe");
			if (!rx_abort_stuck) CHECK(logged(same ? "the same" : "loopback not byte-exact"), "explicit result");
			fprintf(stderr, "%s %s\n", scenario, failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
		if (!strcmp(scenario, "wcn_diag_readonly") || !strcmp(scenario, "wcn_diag_before_cancel")) {
			engine[0x40 / 4] = 1u | (1u << 12);
			engine[0x25c / 4] = 2;
			engine[0x2ac / 4] = 0x80000002;
			rx[0] = 0x04; rx_size = 1;
			uint32_t before[sizeof(engine) / sizeof(engine[0])];
			memcpy(before, engine, sizeof(engine));
			unsigned commands = tx_starts, starts = read_starts;
			uart_state("snapshot test");
			CHECK(!memcmp(before, engine, sizeof(engine)) && rx_pos == 0 &&
			    tx_starts == commands && read_starts == starts && !m_cancels && !rx_cancels,
			    "snapshot does not write, drain FIFO or issue commands");
			CHECK(logged("TX_CFG 0x2 RFR 0x80000002") && logged("UART pin cfg") && logged("IO output"), "flow/pin/I/O readbacks logged");
			if (!strcmp(scenario, "wcn_diag_before_cancel")) {
				require_tx_snapshot = true;
				CHECK(!transmit_failed() && m_cancels == 1 && !(engine[0x40 / 4] & 1u), "recovery unchanged");
			}
			fprintf(stderr, "%s %s\n", scenario, failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
		if (!strncmp(scenario, "wcn_rx_malformed_", 17)) {
			const bool recover = !strcmp(scenario, "wcn_rx_malformed_recover");
			const bool expired = !strcmp(scenario, "wcn_rx_malformed_expired");
			malformed_rx_words = recover ? 1 : 1000000;
			if (recover) { rx[0] = 0x04; rx_size = 1; }
			uint8_t byte = 0xa5;
			uint64_t start = now_us();
			unsigned before = touches;
			CHECK(receive_byte(&byte, expired ? start - 1 : start + 3000) == recover,
			    "malformed FIFO honors deadline or recovers to a real byte");
			CHECK(byte == (recover ? 0x04 : 0xa5) && !rx_left, "malformed bytes never delivered");
			CHECK(malformed_rx_reads > 0, "malformed word drained");
			CHECK(now_us() - start < 200000, "malformed FIFO deadline bounded");
			CHECK(touches - before < (expired ? 10u : 1000u), "bounded malformed MMIO: %u", touches - before);
			fprintf(stderr, "%s %s\n", scenario, failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
		if (!strcmp(scenario, "wcn_rx_error_deadline") || !strcmp(scenario, "wcn_rx_error_expired")) {
			rx_error = true;
			uint8_t byte = 0xa5;
			uint64_t start = now_us();
			const bool expired = !strcmp(scenario, "wcn_rx_error_expired");
			uint64_t deadline = expired ? start - 1 : start + 3000;
			unsigned before = touches;
			CHECK(!receive_byte(&byte, deadline), "persistent error returns no byte");
			CHECK(byte == 0xa5 && !rx_left, "no fabricated or buffered byte");
			CHECK(now_us() - start < 200000, "receive deadline honored on error path");
			CHECK(touches - before < (expired ? 10u : 1000u), "bounded error MMIO iterations: %u", touches - before);
			unsigned count = 0;
			for (char *at = log_text; (at = strstr(at, "bt-uart: RX error")) != NULL; at++) count++;
			CHECK(count > 0 && count <= 4, "bounded error diagnostics: %u", count);
			fprintf(stderr, "%s %s\n", scenario, failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
		if (!strcmp(scenario, "wcn_off_failure")) pulse_fail = 0;
		if (!strcmp(scenario, "wcn_on_failure")) pulse_fail = 1;
		bool flow = !strcmp(scenario, "wcn_flow");
		unsigned sampling = !strcmp(scenario, "wcn_16x") ? 16 : 32;
		CHECK(uart_init(sampling, false), "WCN UART configured");
		rx_cancel_stuck = !strcmp(scenario, "wcn_rx_abort") || !strcmp(scenario, "wcn_rx_stuck");
		rx_abort_stuck = !strcmp(scenario, "wcn_rx_stuck");
		reopen_stuck = !strcmp(scenario, "wcn_rx_reopen_stuck");
		bool ok = wcn_power_on(flow);
		CHECK(ok == (pulse_fail < 0 && !rx_abort_stuck), "pulse/RX stop failure propagated");
		CHECK(pulse_count == (rx_abort_stuck && !reopen_stuck ? 0u : pulse_fail == 0 ? 1u : 2u), "stop before pulses if RX cannot stop initially");
		if (rx_cancel_stuck) CHECK(rx_aborts == (!rx_abort_stuck ? 2u : 1u), "each cancel timeout attempts abort");
		if (ok) {
			CHECK(logged("before power-off pulse: IO output") && logged("after power-off pulse: IO output") &&
			    logged("after power-on delay, before RX discard: IO output") && logged("after power-on RX reopen: IO output"),
			    "power sequence boundaries observed without changing command counts");
			CHECK(engine[0x25c / 4] == (flow ? 0u : 2u), "flow restored after shift-register delay");
			CHECK(engine[0x2ac / 4] == 0, "RFR automatic after RX restart");
			CHECK(engine[0x48 / 4] == ((7372800 / (115200 * sampling)) << 4 | 1) && read_starts == 3, "115200 RX active during boot, then reopened");
			CHECK(engine[0x630 / 4] & UART_RFR_OPEN, "RFR_OPEN remains through bounded GETVER");
			if (!strcmp(scenario, "wcn_boot_flow") || !strcmp(scenario, "wcn_boot_stop_stuck")) {
				bool stuck = !strcmp(scenario, "wcn_boot_stop_stuck");
				rx_cancel_stuck = rx_abort_stuck = stuck;
				unsigned starts = read_starts;
				CHECK(wcn_end_boot_rx() == !stuck, "failed stop refuses transition");
				CHECK(read_starts == starts + !stuck, "no restart after uncertain stop");
				if (!stuck) CHECK(engine[0x630 / 4] == START, "FIFO backpressure before firmware/Darwin");
				rx_cancel_stuck = rx_abort_stuck = false;
			}
			static const uint8_t reset[] = { 1, 3, 0x0c, 0 };
			CHECK(controller_send(reset, sizeof(reset)) == 0 && h4_count == 1 && pulse_count == 2,
			    "Darwin H4 transmitted without unsolicited IBS wake");
		}
		if (!strcmp(scenario, "wcn_shutdown_failure")) pulse_fail = 2;
		in_return = true;
		hakios_bt_uart_quiesce();
		in_return = false;
		bool retained = pulse_fail == 2 || reopen_stuck;
		bool uart_retained = retained || rx_abort_stuck;
		CHECK(wcn_powered == retained && uart_changed == uart_retained && !lock_at_return,
		    "bounded lock-free shutdown; uncertain power-off retains state");
		CHECK(pulse_count == (rx_abort_stuck && !reopen_stuck ? 0u : pulse_fail == 0 ? 1u : reopen_stuck ? 2u : 3u),
		    "power off before stopping UART, including failed reopen/uncertain power-on");
		unsigned n = pulse_count;
		if (uart_retained) {
			rx_cancel_stuck = rx_abort_stuck = false;
			CHECK(wcn_powered == retained && uart_changed, "uncertain cleanup keeps power/UART state for retry");
		}
		hakios_bt_uart_quiesce();
		CHECK(pulse_count == (retained ? n + 1 : n) && !wcn_powered && !uart_changed,
		    "idempotent quiesce or successful retry after uncertain power-off");
		n = pulse_count;
		hakios_bt_uart_quiesce();
		CHECK(pulse_count == n, "confirmed cleanup stays idempotent");
		fprintf(stderr, "%s %s\n", scenario, failures ? "FAILED" : "ok");
		return failures ? 1 : 0;
	}
	if (!strncmp(scenario, "nvm_", 4)) {
		/* Exercise the production download path without the unrelated power/clock bring-up.
		 * Its peer handles firmware segments before the legacy UART-startup assertions. */
		static struct hakios_board copy;
		uint8_t original[32], expected[32];
		copy = *b;
		copy.bluetooth.enable_ppid = 0;
		copy.bluetooth.nvm = fw[0].name;
		found = b = &copy;
		se = b->bluetooth.serial_engine;
		download_stale_complete = !strcmp(scenario, "nvm_stale_complete") || !strcmp(scenario, "nvm_stale_refused");
		download_vendor_missing = !strcmp(scenario, "nvm_missing_vendor");
		if (!strcmp(scenario, "nvm_stale_refused")) refuse_segment = 0;
		memset(fw[0].file, 0, sizeof(fw[0].file));
		fw[0].size = 32;
		fw[0].mode = 0;
		fw[0].file[0] = 2; fw[0].file[1] = 28;
		fw[0].file[4] = 17; fw[0].file[6] = 3;
		fw[0].file[16] = 0xff; fw[0].file[18] = 0x0e;
		fw[0].file[19] = 27; fw[0].file[21] = !strcmp(scenario, "nvm_invalid") ? 2 : 1;
		fw[0].file[31] = 0xff;
		memcpy(original, fw[0].file, sizeof(original));
		memcpy(expected, original, sizeof(expected));
		expected[16] = 0x7f; expected[18] = 0; expected[31] = 0xfe;
		if (!strcmp(scenario, "nvm_invalid")) {
			CHECK(!download(fw[0].name) && segments_seen == 0, "malformed NVM never transmitted");
		} else if (refuse_segment == 0 || download_vendor_missing) {
			CHECK(!download(fw[0].name) && segments_seen == 1, "Command Complete alone is not WCN3990 download success");
			CHECK(logged(download_vendor_missing ? "no answer within 2 s" : "refused (status 0x5)"),
			    "vendor result/timeout retained: %s", log_text);
		} else {
			CHECK(download(fw[0].name), "normalized NVM downloaded: %s", log_text);
			CHECK(fw[0].got == sizeof(expected) && !memcmp(fw[0].came, expected, sizeof(expected)),
			    "controller receives edited copy");
		}
		CHECK(!memcmp(fw[0].file, original, sizeof(original)), "RAM disk firmware not modified");
		fprintf(stderr, "%s %s\n", scenario, failures ? "FAILED" : "ok");
		return failures ? 1 : 0;
	}
	boot_args = "bt=1";
	if (!strcmp(scenario, "enable_not_ours")) {
		spmi.map[7] = 0;                /* (only another system's alias of the enable GPIO is left) */
	} else if (!strcmp(scenario, "enable_not_gpio")) {
		en.reg[5] = 0x09;               /* (a subtype that is no LV/MV GPIO's) */
	} else if (!strcmp(scenario, "tx_fifo_busy")) {
		engine[0x64 / 4] = 1;           /* (something still in the TX FIFO, the engine otherwise idle) */
	} else if (!strcmp(scenario, "mv_gpio")) {
		en.reg[5] = 0x13;               /* (the last of the LV/MV subtypes) */
	}
	if (!strcmp(scenario, "off") || !strcmp(scenario, "zero")) {
		boot_args = !strcmp(scenario, "off") ? "" : "bt=0";
		hakios_bt_uart_init();
		hakios_bt_uart_quiesce();
		CHECK(!touches && !mappings && !log_text[0], "off touches/maps/logs nothing");
	} else if (!strcmp(scenario, "invalid_mode")) {
		boot_args = "bt=3";
		hakios_bt_uart_init();
		for (unsigned i = 0; i < 300 && !logged("bt-uart: done"); i++) {
			usleep(1000);           /* (time for a thread started after all to have done something) */
		}
		CHECK(!touches && !mappings && !log_text[0], "unsupported mode does nothing: %s", log_text);
	} else if (!strcmp(scenario, "clocks_twice")) {
		/* the clocks switched on twice before a cleanup: every vote the driver cast is dropped, the firmware's kept */
		gcc = b->clocks.gcc;
		CHECK(clocks_on() && clocks_on(), "on, twice: %s", log_text);
		bt_cleanup();
		CHECK(clocks[b->bluetooth.vote_register / 4] == ((1u << b->bluetooth.votes[0]) | (1u << 30)),
		    "the votes as found: %#x", clocks[b->bluetooth.vote_register / 4]);
	} else {
		wrong_protocol = !strcmp(scenario, "wrong_protocol");
		silent = !strcmp(scenario, "silent");
		stuck_clock = !strcmp(scenario, "clock_timeout");
		rcg_stuck = !strcmp(scenario, "rcg_timeout");
		stuck_tx = !strcmp(scenario, "tx_timeout");
		bad_reset = !strcmp(scenario, "bad_reset");
		garbled = !strcmp(scenario, "loopback_garbled");
		short_version = !strcmp(scenario, "short_version");
		cc_version = !strcmp(scenario, "cc_version");
		rx_error = !strcmp(scenario, "rx_error");
		coalesced = !strcmp(scenario, "coalesced");
		sw_low = !strcmp(scenario, "old_wrapper");
		not_an_event = !strcmp(scenario, "not_an_event");
		shortest_version = !strcmp(scenario, "shortest_version");
		short_complete = !strcmp(scenario, "short_complete");
		last_word_four = !strcmp(scenario, "last_word_four");
		/* (with another event first the version's answer ends on a whole word: 7 + 17 bytes, whose last valid count is 4) */
		other_first = !strcmp(scenario, "other_first") || last_word_four;
		/* the engine's FIFOs: words 32 bits wide, the TX one at least four deep, the RX one too */
		if (!strcmp(scenario, "fifo_narrow")) { engine[0xe24 / 4] = (16u << 24) | (16u << 16); }
		if (!strcmp(scenario, "fifo_shallow")) { engine[0xe24 / 4] = (32u << 24) | (3u << 16); }
		if (!strcmp(scenario, "fifo_four")) { engine[0xe24 / 4] = (32u << 24) | (4u << 16); }
		if (!strcmp(scenario, "rx_shallow")) { engine[0xe28 / 4] = (32u << 24) | (3u << 16); }
		if (!strcmp(scenario, "rx_four")) { engine[0xe28 / 4] = (32u << 24) | (4u << 16); }
		if (!strcmp(scenario, "no_mapping")) { unmapped = b->bluetooth.serial_engine; }
		model.input[b->bluetooth.sw_ctrl] = !sw_low;
		if (!strcmp(scenario, "unsupported_arbiter")) { spmi.version = 0x80000000; }
		if (!strcmp(scenario, "look") || !strcmp(scenario, "look_clocks_off")) { boot_args = "bt=-1"; }
		clocks_off_until_voted = !strcmp(scenario, "clocks_off") || !strcmp(scenario, "look_clocks_off");
		if (!strcmp(scenario, "darwins") || !strcmp(scenario, "not_darwins")) { boot_args = "bt=2 bt_fw=0"; }
		firmware_files();
		if (!strncmp(scenario, "firmware", 8)) {
			boot_args = !strcmp(scenario, "firmware_rom") ? "bt=2 bt_fw=0" : "bt=2";
			refuse_segment = !strcmp(scenario, "firmware_refused") ? 4 : -1;   /* (the patch's last: always answered) */
			fw[1].there = strcmp(scenario, "firmware_missing") != 0;
			reset_unanswered = !strcmp(scenario, "firmware_no_reset");
			if (!strcmp(scenario, "firmware_junk")) {
				fw[0].file[0] = 9;              /* (a type of TLV file there is not) */
			}
			if (!strcmp(scenario, "firmware_elf")) {
				/* an ELF patch (.mbn): sent as it is, every segment answered */
				memcpy(fw[0].file, "\x7f" "ELF\x02\x01\x01", 7);
				fw[0].mode = 0;
			}
		}
		if (!strcmp(scenario, "not_darwins")) { start_error = ENXIO; }
		run();
		if (wrong_protocol || spmi.version == 0x80000000 || !strcmp(scenario, "look") || !strcmp(scenario, "look_clocks_off") ||
		    refused != NULL) {
			CHECK(!en.writes && !rsc.writes && !model.writes && !tx_commands, "inspection/refusal performs no hardware changes");
			if (clocks_off_until_voted) {
				CHECK(logged("the serial engine's clocks are off: its registers are read once they are on") &&
				    !logged("GENI_FW_REVISION_RO"), "clocks off: said, the engine not read: %s", log_text);
			}
			if (wrong_protocol) { CHECK(logged("SE protocol is not UART"), "protocol refusal logged"); }
			if (refused != NULL) { CHECK(logged(refused), "refusal logged: %s", log_text); }
		} else if (!strcmp(scenario, "firmware_refused") || !strcmp(scenario, "firmware_missing") ||
		    !strcmp(scenario, "firmware_junk") || !strcmp(scenario, "firmware_no_reset")) {
			CHECK(logged("the firmware was not taken") && logged("bring-up stopped; powering down") && !en.reg[0x44] && handed == NULL,
			    "firmware not taken: powered down, not handed to Darwin: %s", log_text);
			if (refuse_segment >= 0) {
				CHECK(logged("segment 4 refused (status 0x5)") && segments_seen == 5, "the segment refused, and nothing after it");
			} else if (!strcmp(scenario, "firmware_junk")) {
				CHECK(logged("/fw-bt/msbtfw11.tlv (1000 bytes) is neither a TLV file nor an ELF one") && segments_seen == 0,
				    "a file that is none: nothing of it sent");
			} else if (reset_unanswered) {
				CHECK(segments_seen == 8 && logged("reset response timed out"), "all of it sent, the reset after it unanswered");
			} else {
				CHECK(logged("no /fw-bt/msnv11.bin in the RAM disks") && fw[0].got == fw[0].size, "the patch sent, the configuration missing");
			}
		} else if (start_error != 0) {
			CHECK(logged("not handed to Darwin (6)") && logged("bring-up stopped; powering down") && !en.reg[0x44],
			    "Darwin's side refusing it: the controller powered down: %s", log_text);
		} else if (!strcmp(scenario, "no_mapping")) {
			CHECK(logged("bt-uart: mapping failed") && !en.writes && !rsc.writes && !model.writes && !tx_commands,
			    "a block not mapped: nothing done: %s", log_text);
		} else if (!strcmp(scenario, "fifo_narrow") || !strcmp(scenario, "fifo_shallow") || !strcmp(scenario, "rx_shallow")) {
			CHECK(logged(!strcmp(scenario, "rx_shallow") ? "unsupported RX FIFO geometry" : "unsupported TX FIFO geometry") &&
			    logged("bring-up stopped; powering down") && !en.reg[0x44] && !tx_commands, "a FIFO it cannot use: refused: %s", log_text);
		} else if (shortest_version || short_complete) {
			CHECK(logged(shortest_version ? "version response too short (5 bytes)" : "version response too short (7 bytes)") &&
			    logged("bring-up stopped; powering down") && !en.reg[0x44], "a version answer with no version in it: %s", log_text);
		} else if (silent || stuck_clock || rcg_stuck || stuck_tx || bad_reset || short_version || rx_error || not_an_event || garbled) {
			CHECK(logged("bring-up stopped; powering down") && !logged("identification complete"), "failure is explicit: %s", log_text);
			CHECK(!en.reg[0x44], "failure powers down");
			if (garbled) {
				CHECK(logged("loopback not byte-exact") && !tx_commands && !segments_seen && !handed,
				    "corrupt probe blocks controller startup/firmware/handoff");
			}
			if (silent) {
				CHECK(loopbacks == 4 && tx_commands == 4 && logged("reset response timed out"), "silent controller tries all four configurations without getver");
				CHECK(read_starts == 8 && rx_cancels == 7, "four RX setups, four loopback restarts, seven cancels");
				CHECK(logged("loopback: 5 of 5 bytes back, the same"), "internal loopback succeeds with silent controller");
			}
			if (not_an_event) {
				CHECK(logged("skipping leading byte 0x2 before H4 event"), "non-event leading byte is reported, not accepted as a reset: %s", log_text);
			}
			if (short_version) {
				CHECK(logged("version response too short (7 bytes)"), "how short, said: %s", log_text);
			}
		} else {
			CHECK(logged("product id 0x7750, patch version 0x1234, ROM version 0x5678, SoC id 0x11223344"), "decoded version: %s", log_text);
			CHECK(logged("identification complete") && tx_commands == 2, "both commands completed");
			CHECK(!strncmp(scenario, "firmware", 8) || segments_seen == 0, "no firmware sent but at bt=2 (%u segments)", segments_seen);
			CHECK(!other_first || !logged("too short"), "another command's answer passed over, not taken for the version's: %s", log_text);
			CHECK(loopbacks == 1 && read_starts == 2 && rx_cancels == 1, "first configuration succeeds after loopback RX restart");
			CHECK(logged("loopback: 5 of 5 bytes back, the same"), "all probe bytes echoed intact");
			if (!strncmp(scenario, "firmware", 8)) {
				firmware_checks(scenario);
			}
			if (handed != NULL) {
				darwins();
			}
			CHECK(en.reg[0x44] == 0x80, "enable high until quiesce");
			CHECK(en.reg[0x40] == 1 && en.reg[0x46] == 0x80, "the enable GPIO a digital output, and enabled: mode %#x, enable %#x",
			    en.reg[0x40], en.reg[0x46]);
			CHECK(en.writes == 4 && spmi.writes == 4, "the four writes of the power-up, all to the enable GPIO: %u of %u", en.writes,
			    spmi.writes);
			packing_and_clock();
			unsigned count = rpmh_count;
			quiesce();
			CHECK(rpmh_count == count + 7, "RF and six rail enable votes dropped");
			for (unsigned i = 0; i < 7 && count + i < rpmh_count; i++) {
				CHECK(votes[count + i].address == 0x40004 + (6 - i) * 0x100 && votes[count + i].value == 0, "reverse-order vote release");
			}
		}
		quiesce();
	}
	CHECK(se_reads_off == 0, "no register of the serial engine read while its clocks were off: %u", se_reads_off);
	if (!strcmp(scenario, "clocks_off")) {
		CHECK(logged("the serial engine's clocks are off") && logged("GENI_FW_REVISION_RO 0x200"), "looked at once voted: %s",
		    log_text);
	}
	if (on_second_bus) {
		/* the controller answered (above), so the GPIO the driver inspected and drove is the second bus's; the first
		 * bus's, through the arbiter's channels of the same numbers, was never asked and is as it was */
		CHECK(logged("identification complete") && pmic_reads == 0x7f && en.writes == 5 && spmi.writes == 5,
		    "inspected and driven on the second bus: reads %#x, %u of %u writes", pmic_reads, en.writes, spmi.writes);
		CHECK(!namesake.writes && !namesake_reads && !namesake.reg[0x40] && !namesake.reg[0x44] && !namesake.reg[0x46],
		    "the first bus's GPIO neither read nor written (%u, %u)", namesake_reads, namesake.writes);
		CHECK(!spmi.past_the_table, "%u reads of the first bus's part of the tables", spmi.past_the_table);
	}
	CHECK(!unexpected && !spmi.elsewhere && !model.elsewhere && !rsc.elsewhere, "all traffic inside declared register models");
	CHECK(!rsc.changed_while_sent && !spmi.denied && !rpmh_locks && !spmi_locks && canary_whole(), "shared transports and database intact");
	fprintf(stderr, "%-20s %s\n", scenario, failures ? "FAILED" : "ok");
	return failures ? 1 : 0;
}
