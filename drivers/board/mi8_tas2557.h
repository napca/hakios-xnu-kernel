/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 yanei */
#ifndef MI8_TAS2557_H
#define MI8_TAS2557_H
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* Borrowed immutable firmware bytes; no allocation or hardware access in parse. */
struct mi8_tas_block {
	const uint8_t *commands;
	uint32_t offset, words, type;
	uint8_t p_present, p_crc, y_present, y_crc;
};
struct mi8_tas_firmware { struct mi8_tas_block program, pll, pre, coeff; };
typedef bool (*mi8_tas_visit)(void *, const struct mi8_tas_block *, uint32_t,
    uint8_t, uint8_t, uint8_t, const uint8_t *, unsigned, unsigned);
bool mi8_tas2557_parse(const uint8_t *, size_t, struct mi8_tas_firmware *, mi8_tas_visit, void *);

/* Addresses are physical; the native adapter owns permanent MMIO mappings. */
struct mi8_tas_io {
	void *ctx;
	uint32_t (*read)(void *, uint32_t);
	void (*write)(void *, uint32_t, uint32_t);
	uint64_t (*now)(void *);
	void (*delay)(void *, unsigned);
	void (*log)(void *, const char *, ...);
};
struct mi8_tas_result {
	const char *stage, *error;
	unsigned commands, transfers, nacks, arbitration, timeouts, blocks;
	bool ok, pins_restored, clocks_restored, se_restored, reset_low, bb_stop_idle;
};
bool mi8_tas2557_run(const struct mi8_tas_io *, const uint8_t *, size_t,
    uint64_t, struct mi8_tas_result *);
/* Single play-worker ownership from hold through stop; callbacks are idempotent
 * after a failed download and never retry touching that amplifier. */
bool mi8_tas2557_hold(const struct mi8_tas_io *,const uint8_t *,size_t,uint64_t);
bool mi8_tas2557_hold_tone(const struct mi8_tas_io *,const uint8_t *,size_t,uint64_t);
bool mi8_tas2557_audible(void);
bool mi8_tas2557_hold_clip(const struct mi8_tas_io *,const uint8_t *,size_t,uint64_t);
int mi8_tas2557_clip_warmup(uint64_t deadline);
bool mi8_tas2557_clip_audible(void);
bool mi8_tas2557_clip_clean(void);
void mi8_tas2557_clip_status(char *,size_t);
void mi8_tas2557_tone_count(unsigned peak,unsigned blocks);
bool mi8_tas2557_held(void);
bool mi8_tas2557_tick(uint64_t elapsed,uint64_t deadline);
void mi8_tas2557_stop(void);
void mi8_tas2557_report(const char *cleanup);
/* Session control is the sole I2C owner. Feeder calls only atomic accessors. */
enum mi8_amp_state { MI8_AMP_OFF_READY, MI8_AMP_WARMING, MI8_AMP_LIVE,
 MI8_AMP_MUTING, MI8_AMP_LATCHED_OFF, MI8_AMP_PREPARING };
struct mi8_amp_snapshot {
 unsigned state, request, wakes, mutes, checks, checks_ok, peak, blocks, reason;
 uint64_t live_start, live_total, max_warmup;
 uint64_t startup_us,wait_us,health_us,unmute_us;
 unsigned idle_wakes; bool write_trigger;
 bool done, clean, reset_low;
 uint8_t int1, int2, puf; /* Latest health sample; racy-benign bytes. */
};
void mi8_tas_session_snapshot(struct mi8_amp_snapshot *);
void mi8_tas_session_seconds(unsigned seconds);
void mi8_tas_session_wake(unsigned peak);
void mi8_tas_session_mute(uint64_t now_us);
void mi8_tas_session_zero(void);
void mi8_tas_session_count(unsigned peak,bool nonzero);
void mi8_tas_session_stop_request(void);
void mi8_tas_session_fault(void);
bool mi8_tas_session_held(void);
/* These two entry points run exclusively on the control thread. */
bool mi8_tas_session_prepare(const struct mi8_tas_io *,const uint8_t *,size_t,uint64_t);
bool mi8_tas_session_tick(void);
void mi8_tas_session_expired(void);
void mi8_tas_session_report(char *,size_t);
#ifndef MI8_TAS_HOST_TEST
void mi8_tas2557_prepare(uint64_t deadline);
void mi8_tas2557_prepare_tone(uint64_t deadline);
void mi8_tas2557_prepare_clip(uint64_t deadline);
void mi8_tas2557_probe(uint64_t deadline);
bool mi8_tas_session_start(uint64_t deadline);
void mi8_tas_session_panic_tick(uint64_t now_us);
bool mi8_tas_session_join(void);
#endif
#endif
