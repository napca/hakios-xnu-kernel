/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 yanei */
/* Bounded PCM protocol exerciser; the caller owns AFE, pins and DSP lifetime. */
#ifndef MI8_AUDIO_PCM_H
#define MI8_AUDIO_PCM_H
#include "mi8_audio.h"
#include "mi8_audio_smmu.h"
#include "mi8_audio_ring.h"
struct mi8_amp_snapshot;
#define MI8_PCM_PERIOD 3840u
#define MI8_PCM_PERIODS 150u
#define MI8_PCM_ADDRESS (MI8_AS_IOVA | 1ull << 32)
/* Register 64 KiB with ASM, but map only the first 32 KiB in the SMMU.
 * The canary at +32 KiB must pass ASM bounds checking before it can test DMA
 * translation. All ordinary PCM periods stay within the mapped 32 KiB. */
#define MI8_PCM_MAP_BYTES 65536u
struct mi8_pcm_memory {
	void *buffer;
	uint64_t address, pages[8];
	unsigned slot, bank;
};
struct mi8_pcm_ops {
	void *ctx;
	uint64_t (*now)(void *);
	void (*sleep)(void *, uint32_t);
	int (*exchange)(void *, const uint8_t *, size_t, struct mi8_apr_pending *, bool, uint64_t, bool *);
	int (*send)(void *, const uint8_t *, size_t, uint64_t);
	int (*poll)(void *);
	void (*log)(void *, const char *);
	bool (*begin)(void *, struct mi8_pcm_memory *);
	void (*cache)(void *, size_t, size_t);
	bool (*fault)(void *, struct mi8_smmu_fault *);
	bool (*clear)(void *, uint32_t);
	bool (*end)(void *, bool);
};
struct mi8_pcm_job { uint64_t address; uint32_t token, handle, status; bool active, canary; };
struct mi8_pcm_result {
	bool proven, completed, dsp_safe, retained, unsupported, deferred;
	uint32_t failed_opcode, dsp_status, submitted, done, errors, underflow, rejected;
	unsigned lines;
};
/* One optional hard-muted check, owned by the serialized play worker. */
struct mi8_pcm_amp {
	bool (*held)(void);
	bool (*tick)(uint64_t elapsed,uint64_t deadline);
	void (*stop)(void);
	bool (*audible)(void);
	void (*tone_count)(unsigned peak,unsigned blocks);
};
struct mi8_pcm_state;
/* One optional clip, separate from the diagnostic tone's callbacks/state. */
struct mi8_pcm_clip_ops {
 bool (*held)(void);
 int (*warmup)(uint64_t deadline); /* 0 waiting, 1 healthy/unmuted, -1 failed */
 bool (*audible)(void);
 bool (*muted)(void);
 void (*stop)(void);
 bool (*clean)(void);
};
struct mi8_pcm_clip_result {
 bool triggered, live, finished, failed;
 unsigned periods, blocks, peak, trigger_peak;
 uint64_t trigger_us, warmup_us, first_us;
};
const struct mi8_pcm_clip_result *mi8_pcm_clip_result(void);
void mi8_pcm_clip_reset(void);
bool mi8_pcm_run_clip(struct mi8_pcm_state *,const struct mi8_pcm_ops *,uint64_t,const struct mi8_pcm_clip_ops *);
struct mi8_pcm_session_stats { uint64_t done_gap_us,late_us,underflow_periods,zero_frames,saturated_samples,wake_flush_frames;unsigned late_period;
 int cpu_max_mc;unsigned cpu_max_s,therm_lines;bool cpu_seen; };
bool mi8_pcm_session_seconds(unsigned seconds);
void mi8_pcm_session_stop_request(void);
const struct mi8_pcm_session_stats *mi8_pcm_session_stats(void);
bool mi8_pcm_session_level(int);
unsigned mi8_pcm_session_limit(void);
struct mi8_pcm_session_ops {
 void (*snapshot)(struct mi8_amp_snapshot *);
 void (*wake)(unsigned);
 void (*mute)(uint64_t);
 void (*zero)(void);
 void (*count)(unsigned,bool);
 void (*stop)(void);
 bool (*join)(void);
 bool (*muted)(void);
 bool (*held)(void);
 void (*fault)(void);
 void (*panic_tick)(uint64_t);
 bool (*cpu_temp)(int *); /* Optional, read-only: latest CPU temperature in millicelsius. */
};
bool mi8_pcm_run_session(struct mi8_pcm_state *,const struct mi8_pcm_ops *,uint64_t,const struct mi8_pcm_session_ops *);
struct mi8_pcm_state {
	const struct mi8_pcm_ops *io;
	const struct mi8_pcm_clip_ops *clip;
	const struct mi8_pcm_session_ops *session;
	struct mi8_pcm_memory memory;
	struct mi8_pcm_job jobs[10];
	struct mi8_pcm_result result;
	uint64_t deadline, run_start;
	bool zero, tone;
	unsigned period, periods, tone_blocks, tone_peak;
	const struct mi8_pcm_amp *amp;
	uint32_t token, handle;
	uint16_t copp;
	unsigned phase;
	bool mapped, stream_attempted, map_attempted, adm_attempted, canary_phase, finished;
};
/* All payloads are independently encoded from the pinned APR definitions. */
enum mi8_pcm_command { MI8_PCM_OPEN=1, MI8_PCM_MAP, MI8_PCM_ADM_OPEN,
    MI8_PCM_ROUTE, MI8_PCM_FORMAT, MI8_PCM_RUN, MI8_PCM_CLOSE, MI8_PCM_UNMAP, MI8_PCM_ADM_CLOSE };
int mi8_pcm_encode(unsigned, uint32_t, uint32_t, uint16_t, uint8_t *, size_t, size_t *);
bool mi8_pcm_receive(struct mi8_pcm_state *, const void *, size_t);
int mi8_pcm_canary_verdict(uint64_t, const struct mi8_smmu_fault *, const struct mi8_smmu_fault *);
bool mi8_pcm_run(struct mi8_pcm_state *, const struct mi8_pcm_ops *, uint64_t, bool canary);
bool mi8_pcm_run_muted(struct mi8_pcm_state *,const struct mi8_pcm_ops *,uint64_t,const struct mi8_pcm_amp *);
bool mi8_pcm_run_tone(struct mi8_pcm_state *,const struct mi8_pcm_ops *,uint64_t,const struct mi8_pcm_amp *);
/* audio=2: a longer all-zero stream, the amp untouched (1..MI8_PCM_ZERO_MAX periods of 20 ms). */
#define MI8_PCM_ZERO_MAX 6000u
bool mi8_pcm_run_zero(struct mi8_pcm_state *,const struct mi8_pcm_ops *,uint64_t,unsigned periods);
/* Called after AFE stop/clock off/pin restore; pass true only after PAS reset.
 * Without confirmed close+unmap or PAS success, leaves the mapping untouched. */
bool mi8_pcm_run_ring(struct mi8_pcm_state *,const struct mi8_pcm_ops *,uint64_t);
bool mi8_pcm_finish(struct mi8_pcm_state *, bool pas_shutdown);
#endif
