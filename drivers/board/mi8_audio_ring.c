/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 yanei */
#include "mi8_audio_ring.h"
/* SPSC: cdev holds audio_mutex across each sink call (including multiple
 * writers); the PCM worker is the sole consumer/open/close owner. Neither
 * side takes the other's lock. Release/acquire transfers sample ownership. */
static int16_t ring_samples[MI8_AUDIO_RING_FRAMES * 2];
static uint64_t ring_head, ring_tail;
static unsigned ring_ready, ring_gate, ring_started;
/* gate bit 0 admits writes; bit 1 is one producer publishing. Close clears
 * bit 0 atomically and cannot discard until bit 1 clears. No producer waits. */
static struct mi8_audio_ring_counts ring_counts;
#define RLOAD(p) __atomic_load_n((p), __ATOMIC_ACQUIRE)
#define RSTORE(p,v) __atomic_store_n((p),(v),__ATOMIC_RELEASE)
#define RADD(p,v) __atomic_fetch_add((p),(v),__ATOMIC_RELAXED)
_Static_assert(__atomic_always_lock_free(8,0), "ring counters must be lock-free");
void mi8_audio_ring_ready(void) { RSTORE(&ring_ready,1); }
bool mi8_audio_ring_open(void)
{
	if (!RLOAD(&ring_ready) || ring_started) return false;
	ring_started=1; RSTORE(&ring_gate,1); return true;
}
uint32_t mi8_audio_ring_put(const int16_t *p, uint32_t count)
{
	if (!p || !count || count>1024) return 0;
	unsigned expected=1;
	if (!__atomic_compare_exchange_n(&ring_gate,&expected,3,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) {
		RADD(&ring_counts.outside,count); return count;
	}
	uint64_t head=RLOAD(&ring_head),tail=RLOAD(&ring_tail);
	uint32_t space=MI8_AUDIO_RING_FRAMES-(uint32_t)(head-tail);
	uint32_t n=count<space?count:space;
	for (uint32_t i=0;i<n;i++) {
		unsigned at=(unsigned)(head+i)&(MI8_AUDIO_RING_FRAMES-1);
		ring_samples[2*at]=p[2*i];ring_samples[2*at+1]=p[2*i+1];
	}
	RADD(&ring_counts.accepted,n); RADD(&ring_counts.dropped,count-n);
	RSTORE(&ring_head,head+n);
	__atomic_fetch_and(&ring_gate,~2u,__ATOMIC_RELEASE);
	return n;
}
uint32_t mi8_audio_ring_take(int16_t *out, uint32_t count)
{
	if (!out || count>960) return 0;
	uint64_t tail=RLOAD(&ring_tail),head=RLOAD(&ring_head);
	uint32_t n=(uint32_t)(head-tail); if (n>count) n=count;
	uint64_t nonzero=0,lmax=RLOAD(&ring_counts.peak_l),rmax=RLOAD(&ring_counts.peak_r);
	for (uint32_t i=0;i<n;i++) {
		unsigned at=(unsigned)(tail+i)&(MI8_AUDIO_RING_FRAMES-1);
		int32_t l=ring_samples[2*at],r=ring_samples[2*at+1];
		out[2*i]=(int16_t)l;out[2*i+1]=(int16_t)r;
		uint32_t a=(uint32_t)(l<0?-l:l),b=(uint32_t)(r<0?-r:r);
		if (a>lmax) lmax=a;
		if (b>rmax) rmax=b;
		nonzero+=!!(a|b);
	}
	RADD(&ring_counts.consumed,n); RADD(&ring_counts.consumed_nonzero,nonzero);
	RADD(&ring_counts.underflow_frames,count-n);
	RSTORE(&ring_counts.peak_l,lmax); RSTORE(&ring_counts.peak_r,rmax);
	RSTORE(&ring_tail,tail+n); return n;
}
uint32_t mi8_audio_ring_trim(uint32_t keep)
{
 uint64_t tail=RLOAD(&ring_tail),head=RLOAD(&ring_head);
 uint64_t queued=head-tail;
 if(queued<=keep)return 0;
 uint32_t discard=(uint32_t)(queued-keep);
 RADD(&ring_counts.discarded,discard);RSTORE(&ring_tail,tail+discard);
 return discard;
}
bool mi8_audio_ring_close(void)
{
	unsigned gate=__atomic_fetch_and(&ring_gate,~1u,__ATOMIC_ACQ_REL);
	if (gate&2) return false;
	uint64_t head=RLOAD(&ring_head),tail=RLOAD(&ring_tail);
	RADD(&ring_counts.discarded,head-tail); RSTORE(&ring_tail,head);
	return true;
}
void mi8_audio_ring_counts(struct mi8_audio_ring_counts *out)
{
#define COPY(n) out->n=RLOAD(&ring_counts.n)
	COPY(accepted);COPY(consumed);COPY(discarded);COPY(dropped);COPY(outside);
	COPY(underflow_frames);COPY(consumed_nonzero);COPY(peak_l);COPY(peak_r);
#undef COPY
	/* Called only by the consumer. Live producer counts are approximate;
	 * the closed, producer-drained snapshot is exact for conservation. */
	out->queued=RLOAD(&ring_head)-RLOAD(&ring_tail);
}

/* Even generations are inactive. The controller is the sole publisher;
 * last_write fields belong exclusively to the serialized HAL producer. */
static uint64_t live_generation,write_generation,last_write_us,live_gap_us,write_resumes;
static bool write_seen;
void mi8_audio_ring_live(bool active) {
 uint64_t g=RLOAD(&live_generation);
 if((bool)(g&1)!=active)RSTORE(&live_generation,g+1);
}
void mi8_audio_ring_write_time(uint64_t now) {
 if(!write_seen || (now>=last_write_us && now-last_write_us>1000000))RADD(&write_resumes,1);
 write_seen=true;
 uint64_t g=RLOAD(&live_generation);
 if((g&1) && g==write_generation && now>=last_write_us && now-last_write_us>RLOAD(&live_gap_us))
  RSTORE(&live_gap_us,now-last_write_us);
 write_generation=g;last_write_us=now;
}
uint64_t mi8_audio_ring_live_gap(void){return RLOAD(&live_gap_us);}

/* HAL is the sole producer; the feeder consumes each resume generation once. */
uint64_t mi8_audio_ring_write_resumes(void){return RLOAD(&write_resumes);}
bool mi8_audio_ring_admitting(void){return (RLOAD(&ring_gate)&1)!=0;}
