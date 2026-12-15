/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 yanei */
/* Count-only observer of iOS PCM. No playback buffers or hardware operations. */
#ifdef MI8_AUDIO_SINK_HOST_TEST
#include "sink-host.h"
#else
#include <sys/board/audio.h>
#include <sys/systm.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
extern kern_return_t thread_terminate(thread_t thread);
#endif
#include "mi8_audio_sink.h"
#include "mi8_audio_ring.h"
#include "peripheral.h"

/* cdev writes are serialized by audio_lock and offer at most 1024 frames.
 * Every shared scalar is atomic, including the sequence: a bounded reader
 * remains safe if a writer is parked halfway through publishing at panic. */
#define PCM_FIELDS(F) F(calls) F(frames) F(min_frames) F(max_frames) F(zero) F(nonzero) \
    F(peak_l) F(peak_r) F(first_us) F(last_us) F(max_gap_us) F(invalid) F(clipped_samples)
#define VOL_FIELDS(F) F(generation) F(below) F(muted) F(changes) F(sample_us) F(seen)
#define FIELD(n) uint64_t n;
struct pcm_counts { PCM_FIELDS(FIELD) };
struct volume_counts { VOL_FIELDS(FIELD) };
#undef FIELD
static struct pcm_counts pcm;
static struct volume_counts volume;
static uint64_t pcm_sequence, volume_sequence;
static unsigned installed, stopping;
static bool session_profile; /* Set before publishing the sink. */
/* Long-play test clip handoff and counters; see ring_sink. */
static unsigned hal_busy, clip_owner, clip_state; /* 0 off, 1 waiting, 2 playing, 3 done, 4 refused */
static uint64_t clip_ignored, clip_sent, clip_loops;
#ifndef MI8_AUDIO_SINK_HOST_TEST
static uint64_t clip_seconds;
#endif
#define LOAD(p) __atomic_load_n((p), __ATOMIC_SEQ_CST)
#define STORE(p,v) __atomic_store_n((p), (v), __ATOMIC_SEQ_CST)
_Static_assert(__atomic_always_lock_free(8, 0), "count snapshots require lock-free 64-bit loads");

static uint64_t sink_now(void)
{
	uint64_t ns;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000;
}

static uint32_t count_sink(const int16_t *frames, uint32_t count)
{
	if (LOAD(&stopping)) return count;
	uint64_t sequence = LOAD(&pcm_sequence);
	STORE(&pcm_sequence, sequence + 1);
	if (!frames || !count || count > 1024) {
		STORE(&pcm.invalid, LOAD(&pcm.invalid) + 1);
		STORE(&pcm_sequence, sequence + 2);
		return 0;
	}
	uint64_t zero = 0, left = 0, right = 0, clipped = 0, now = sink_now();
	for (uint32_t i = 0; i < count; i++) {
		int32_t l = frames[2*i], r = frames[2*i+1];
		uint32_t a = (uint32_t)(l < 0 ? -l : l), b = (uint32_t)(r < 0 ? -r : r);
		if (a > left) left = a;
		if (b > right) right = b;
		zero += !a && !b;
		clipped += (a>=32767) + (b>=32767);
	}
	uint64_t calls = LOAD(&pcm.calls), last = LOAD(&pcm.last_us);
	if (!calls) { STORE(&pcm.first_us, now); STORE(&pcm.min_frames, count); }
	else if (now >= last && now - last > LOAD(&pcm.max_gap_us)) STORE(&pcm.max_gap_us, now - last);
	if (count < LOAD(&pcm.min_frames)) STORE(&pcm.min_frames, count);
	if (count > LOAD(&pcm.max_frames)) STORE(&pcm.max_frames, count);
	if (left > LOAD(&pcm.peak_l)) STORE(&pcm.peak_l, left);
	if (right > LOAD(&pcm.peak_r)) STORE(&pcm.peak_r, right);
	if(session_profile){STORE(&pcm.clipped_samples, LOAD(&pcm.clipped_samples)+clipped);mi8_audio_ring_write_time(now);}
	STORE(&pcm.calls, calls + 1);
	STORE(&pcm.frames, LOAD(&pcm.frames) + count);
	STORE(&pcm.zero, LOAD(&pcm.zero) + zero);
	STORE(&pcm.nonzero, LOAD(&pcm.nonzero) + count - zero);
	STORE(&pcm.last_us, now);
	STORE(&pcm_sequence, sequence + 2);
	return count;
}

/* Only the statistics worker reads the volume API (which takes audio_lock).
 * changes counts generation increments, including settings between samples;
 * below/muted are the latest sampled values, not a history of those settings. */
static void sample_volume(void)
{
	uint32_t below, generation; bool muted;
	bool seen = hakios_audio_volume(&below, &muted, &generation);
	uint64_t sequence = LOAD(&volume_sequence);
	STORE(&volume_sequence, sequence + 1);
	STORE(&volume.changes, LOAD(&volume.changes) + (uint32_t)(generation - (uint32_t)LOAD(&volume.generation)));
	STORE(&volume.generation, generation);
	STORE(&volume.below, below);
	STORE(&volume.muted, muted);
	STORE(&volume.seen, seen);
	STORE(&volume.sample_us, sink_now());
	STORE(&volume_sequence, sequence + 2);
}

static bool snapshot(struct pcm_counts *p, struct volume_counts *v)
{
	bool pcm_ok = false, volume_ok = false;
	for (unsigned i = 0; i < 3; i++) {
		uint64_t before = LOAD(&pcm_sequence);
#define COPY(n) p->n = LOAD(&pcm.n);
		PCM_FIELDS(COPY)
#undef COPY
		if (!(before & 1) && before == LOAD(&pcm_sequence)) { pcm_ok = true; break; }
	}
	for (unsigned i = 0; i < 3; i++) {
		uint64_t before = LOAD(&volume_sequence);
#define COPY(n) v->n = LOAD(&volume.n);
		VOL_FIELDS(COPY)
#undef COPY
		if (!(before & 1) && before == LOAD(&volume_sequence)) { volume_ok = true; break; }
	}
	return pcm_ok && volume_ok;
}

static unsigned format_counts(char *out, unsigned capacity, const char *kind,
    const struct pcm_counts *p, const struct volume_counts *v, bool stable)
{
	if (!capacity) return 0;
#define U(n) ((unsigned long long)(n))
	int n = snprintf(out, capacity,
	    "audio: %s snapshot=%s calls=%llu frames=%llu chunk=%llu..%llu zero=%llu nonzero=%llu peak_l=%llu peak_r=%llu first_us=%llu last_us=%llu max_gap_us=%llu invalid=%llu volume_gen=%llu below=%llu muted=%llu volume_changes=%llu volume_seen=%llu volume_sample_us=%llu\n",
	    kind, stable ? "stable" : "partial", U(p->calls), U(p->frames), U(p->min_frames), U(p->max_frames),
	    U(p->zero), U(p->nonzero), U(p->peak_l), U(p->peak_r), U(p->first_us), U(p->last_us), U(p->max_gap_us),
	    U(p->invalid), U(v->generation), U(v->below), U(v->muted), U(v->changes), U(v->seen), U(v->sample_us));
#undef U
	unsigned used=n < 0 ? 0 : (unsigned)n < capacity ? (unsigned)n : capacity - 1;
 if(session_profile && used<capacity-1){
  n=snprintf(out+used,capacity-used,"audio: LIVE HAL_max_gap_us=%llu source_clipped_samples=%llu\n",
   (unsigned long long)mi8_audio_ring_live_gap(),(unsigned long long)p->clipped_samples);
  if(n>0)used+=(unsigned)n<capacity-used?(unsigned)n:capacity-used-1;
 }
 unsigned state=LOAD(&clip_state);
 if(state && used<capacity-1){
  static const char *const names[]={"off","waiting","playing","played","refused"};
  n=snprintf(out+used,capacity-used,"audio: test_clip=%s sent_s=%llu loops=%llu hal_ignored_frames=%llu\n",state<5?names[state]:"?",
   (unsigned long long)(LOAD(&clip_sent)/48000),(unsigned long long)LOAD(&clip_loops),(unsigned long long)LOAD(&clip_ignored));
  if(n>0)used+=(unsigned)n<capacity-used?(unsigned)n:capacity-used-1;
 }
 return used;
}

static bool report_changed(struct pcm_counts *previous, struct volume_counts *last_volume, unsigned *lines)
{
	struct pcm_counts p; struct volume_counts v;
	if (*lines >= 58 || !snapshot(&p, &v)) return false;
	if (p.calls == previous->calls && p.invalid == previous->invalid && v.changes == last_volume->changes) return false;
	char line[768];
	format_counts(line, sizeof(line), "count", &p, &v, true);
	printf("%s", line);
	*previous = p; *last_volume = v; (*lines)++;
	return true;
}

static void count_thread(__unused void *parameter, __unused wait_result_t result)
{
	struct pcm_counts previous = {0}; struct volume_counts last_volume = {0}; unsigned lines = 0;
	while (!LOAD(&stopping)) {
		sample_volume();
		delay_for_interval(5, NSEC_PER_SEC);
		if (LOAD(&stopping)) break;
		sample_volume();
		(void)report_changed(&previous, &last_volume, &lines);
	}
	thread_terminate(current_thread());
}

unsigned mi8_audio_sink_summary(char *out, unsigned capacity)
{
	if (!LOAD(&installed)) return 0;
	STORE(&stopping, 1);
	struct pcm_counts p; struct volume_counts v;
	bool stable = snapshot(&p, &v);
	return format_counts(out, capacity, "final count-only", &p, &v, stable);
}

/* A board name is not audio readiness. Checked before either worker starts. */
bool mi8_audio_ring_requested(void)
{
	uint32_t audio=0,step=0,mss=0,owner=0;
	if (!hakios_mi8_audio_startup_ready(hakios_board())) return false;
	PE_parse_boot_argn("audio",&audio,sizeof(audio));
	PE_parse_boot_argn("mi8rp_step",&step,sizeof(step));
	PE_parse_boot_argn("mi8rp_mss",&mss,sizeof(mss));
	if ((audio!=3 && audio!=4 && audio!=5) || step || (mss && audio!=5)) return false;
	static const char *const owners[]={"adsp","adsp_step","sound","virtio_sound"};
	for (unsigned i=0;i<sizeof(owners)/sizeof(*owners);i++) {
		owner=0;PE_parse_boot_argn(owners[i],&owner,sizeof(owner));if (owner) return false;
	}
	return true;
}
/* Long-play test (audio=5 audio_test_clip=1): a kernel clip temporarily
 * replaces the HAL as the ring's single producer, including its write-time
 * bookkeeping. Handoff is a Dekker pair with sequentially consistent
 * accesses: the HAL path raises hal_busy and then reads clip_owner; the
 * injector raises clip_owner and then waits for hal_busy to drop. Both cannot
 * miss each other, so ring_put/write_time never run concurrently. HAL writes
 * seen while the clip owns the ring are counted and accepted as discarded. */
static uint32_t ring_sink(const int16_t *frames,uint32_t count)
{
	STORE(&hal_busy,1);
	if (LOAD(&clip_owner)) { STORE(&clip_ignored,LOAD(&clip_ignored)+count);STORE(&hal_busy,0);return count; }
	uint32_t valid=count_sink(frames,count);
	uint32_t taken=valid ? mi8_audio_ring_put(frames,valid) : 0;
	STORE(&hal_busy,0);
	return taken;
}
#ifndef CLIP_WAIT
#define CLIP_WAIT() delay_for_interval(1, NSEC_PER_MSEC)
#endif
/* Injector side of the handoff; bounded to about 100 ms for a parked HAL write. */
static bool clip_acquire(void)
{
	STORE(&clip_owner,1);
	for (unsigned i=0;LOAD(&hal_busy);i++) {
		if (i>=100) { STORE(&clip_owner,0);return false; }
		CLIP_WAIT();
	}
	return true;
}
static void clip_release(void) { STORE(&clip_owner,0); }
static void clip_put(const int16_t *frames,uint32_t count,uint64_t now)
{
	mi8_audio_ring_write_time(now);
	(void)mi8_audio_ring_put(frames,count);
}
#ifndef MI8_AUDIO_SINK_HOST_TEST
extern const uint8_t *hakios_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);
static void clip_thread(__unused void *parameter, __unused wait_result_t result)
{
	static int16_t chunk[1024*2];
	uint64_t size=0,start=sink_now(),frames,target,pos=0,sent=0,t0;
	const uint8_t *clip;
	while (!mi8_audio_ring_admitting()) {
		if (sink_now()-start>400000000) { STORE(&clip_state,4);printf("audio: test clip refused: stream never opened\n");goto out; }
		delay_for_interval(100, NSEC_PER_MSEC);
	}
	clip=hakios_image_file("audio","test-clip.raw",&size,NULL);
	if (!clip || !size || size%4 || size>32ull*1024*1024) { STORE(&clip_state,4);printf("audio: test clip refused: Boot:/audio/test-clip.raw missing or size %llu invalid\n",(unsigned long long)size);goto out; }
	if (!clip_acquire()) { STORE(&clip_state,4);printf("audio: test clip refused: HAL producer did not yield\n");goto out; }
	frames=size/4;target=LOAD(&clip_seconds)*48000;STORE(&clip_state,2);
	printf("audio: test clip playing: %llu frames looped for %llu s\n",(unsigned long long)frames,(unsigned long long)LOAD(&clip_seconds));
	t0=sink_now();
	while (sent<target && mi8_audio_ring_admitting()) {
		uint64_t n=target-sent;if (n>1024) n=1024;if (n>frames-pos) n=frames-pos;
		memcpy(chunk,clip+pos*4,(size_t)n*4);
		clip_put(chunk,(uint32_t)n,sink_now());
		sent+=n;pos+=n;if (pos==frames) { pos=0;STORE(&clip_loops,LOAD(&clip_loops)+1); }
		STORE(&clip_sent,sent);
		uint64_t due=t0+sent*1000000/48000,now=sink_now(); /* absolute schedule, no drift */
		if (due>now) delay_for_interval((uint32_t)(due-now), NSEC_PER_USEC);
	}
	clip_release();STORE(&clip_state,3);
	printf("audio: test clip done: %llu frames (%llu s) loops=%llu\n",(unsigned long long)sent,(unsigned long long)(sent/48000),(unsigned long long)LOAD(&clip_loops));
out:
	thread_terminate(current_thread());
}
#endif

void mi8_audio_sink_init(void)
{
	uint32_t enabled = 0, step = 0, owner = 0;
	if (!hakios_mi8_audio_startup_ready(hakios_board())) return;
	if (!PE_parse_boot_argn("audio", &enabled, sizeof(enabled)) || !enabled) return;
	if (enabled != 1 && enabled != 2 && enabled != 3 && enabled != 4 && enabled != 5) { printf("audio: refused unsupported audio value\n"); return; }
	if ((enabled==3 || enabled==4 || enabled==5) && !mi8_audio_ring_requested()) { printf("audio: refused ring platform/step/mss/owner conflict\n"); return; }
	PE_parse_boot_argn("mi8rp_step", &step, sizeof(step));
	if (step >= 9) { printf("audio: refused conflict with mi8rp_step>=9; diagnostic unchanged\n"); return; }
	/* These upstream backends may install a sink asynchronously. Refuse their
	 * explicit selectors as well as checking the actual owner under audio_lock. */
	static const char *const owners[] = {"adsp", "adsp_step", "sound", "virtio_sound"};
	for (unsigned i = 0; i < sizeof(owners)/sizeof(*owners); i++) {
		owner = 0; PE_parse_boot_argn(owners[i], &owner, sizeof(owner));
		if (owner) { printf("audio: refused another sink selector\n"); return; }
	}
	if (LOAD(&installed)) return;
	session_profile=enabled==5;
	extern bool redwood_audio_claim_sink(hakios_audio_sink_t sink);
	if (!redwood_audio_claim_sink((enabled==3 || enabled==4 || enabled==5)?ring_sink:count_sink)) { printf("audio: refused existing sink owner\n"); return; }
	thread_t thread;
	if (kernel_thread_start(count_thread, NULL, &thread) != KERN_SUCCESS) {
		hakios_audio_set_sink("nothing (count worker unavailable)", NULL);
		printf("audio: refused count worker unavailable\n"); return;
	}
	thread_deallocate(thread);
	STORE(&installed, 1);
#ifndef MI8_AUDIO_SINK_HOST_TEST
	uint32_t test_clip=0,test_seconds=600;
	PE_parse_boot_argn("audio_test_clip",&test_clip,sizeof(test_clip));
	PE_parse_boot_argn("audio_test_seconds",&test_seconds,sizeof(test_seconds));
	if (enabled==5 && test_clip==1) {
		thread_t clip;
		if (!test_seconds || test_seconds>900) { STORE(&clip_state,4);printf("audio: test clip refused: audio_test_seconds must be 1..900\n"); }
		else if (kernel_thread_start(clip_thread,NULL,&clip)==KERN_SUCCESS) { STORE(&clip_seconds,test_seconds);STORE(&clip_state,1);thread_deallocate(clip); }
		else { STORE(&clip_state,4);printf("audio: test clip refused: thread unavailable\n"); }
	}
#endif
	if ((enabled==3 || enabled==4 || enabled==5)) { mi8_audio_ring_ready();printf(enabled==5?"audio: ring sink installed (bounded session)\n":enabled==4?"audio: ring sink installed (one bounded clip)\n":"audio: ring sink installed (DSP output forced zero, amp untouched)\n");return; }
	printf(enabled == 2 ? "audio: count sink installed (iOS PCM counted only; the DSP gets zeros, amp untouched)\n" :
	    "audio: count-only sink installed (no DSP, no amp)\n");
}
