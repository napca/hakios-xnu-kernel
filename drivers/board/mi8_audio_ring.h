/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 yanei */
#ifndef MI8_AUDIO_RING_H
#define MI8_AUDIO_RING_H
#include <stdint.h>
#include <stdbool.h>
#define MI8_AUDIO_RING_FRAMES 16384u
struct mi8_audio_ring_counts {
	uint64_t accepted, consumed, discarded, dropped, outside, queued;
	uint64_t underflow_frames, consumed_nonzero, peak_l, peak_r;
};
/* Init-only ready publication, then one producer and one consumer. */
void mi8_audio_ring_ready(void);
bool mi8_audio_ring_open(void);
uint32_t mi8_audio_ring_put(const int16_t *, uint32_t);
/* Consumer destination is host scratch, never a DMA address. */
uint32_t mi8_audio_ring_take(int16_t *, uint32_t);
/* Sole consumer only: discard oldest queued frames beyond keep. No sample
 * copies or producer index writes; returned count contributes to discarded. */
uint32_t mi8_audio_ring_trim(uint32_t keep);
/* Closes admission immediately; false means an admitted producer is still
 * publishing. The worker retries with its bounded sleep/deadline, no mutex. */
bool mi8_audio_ring_close(void);
void mi8_audio_ring_counts(struct mi8_audio_ring_counts *);
/* Controller publishes LIVE edges; producer timestamps valid HAL writes.
 * Gaps crossing a non-LIVE interval never contribute. */
void mi8_audio_ring_live(bool);
void mi8_audio_ring_write_time(uint64_t);
uint64_t mi8_audio_ring_live_gap(void);
uint64_t mi8_audio_ring_write_resumes(void);
/* True while the consumer admits producer writes (between open and close). */
bool mi8_audio_ring_admitting(void);
#endif
