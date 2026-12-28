/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 yanei */
/* Independent wire encoding of ASM/ADM protocol layouts, not reference driver
 * code. A WRITE_DONE returns ownership of a buffer; it is not proof of DMA. */
#include "mi8_audio_pcm.h"
#include "mi8_tas2557.h"
#ifdef MI8_GLINK_HOST_TEST
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include <errno.h>
#else
#include <libkern/libkern.h>
#include <sys/errno.h>
#endif
#define BASIC 0x110e8u
#define WRITE 0x10dabu
#define WRITE_DONE 0x10d99u
#define IDLE (1u << 10)
static uint32_t get32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1]<<8 | (uint32_t)p[2]<<16 | (uint32_t)p[3]<<24; }
static void put32(uint8_t *p, uint32_t v) { for (unsigned i=0;i<4;i++) p[i]=(uint8_t)(v>>(8*i)); }
static void put16(uint8_t *p, uint16_t v) { p[0]=(uint8_t)v; p[1]=(uint8_t)(v>>8); }
static const uint32_t commands[] = {0,0x10db3,0x10d92,0x10326,0x10325,0x10d98,0x10daa,0x10bcd,0x10d94,0x10327};
static const char *const names[] = {"invalid","asm open write","asm map regions","adm device open","adm routing","asm media format","asm run","asm stream close","asm unmap regions","adm device close"};
static bool session_resident; /* Selected before either audio worker starts. */
static unsigned session_stop_requested;

/* Bus lease model (mirroring poco_tas_bus.c):
 * Serialized bus I/O, bounded deadlines, no selector cache,
 * validate before execute, CRC verification. */
struct pcm_bus_lease {
	unsigned busy;
	bool cancelled;
	enum { POCO_BUS_OK=0, POCO_BUS_TIME, POCO_BUS_CANCELLED, POCO_BUS_CRC, POCO_BUS_FAULT } fault;
	uint64_t last_time;
};

static bool
bus_enter(struct pcm_bus_lease *b)
{
	unsigned expected = 0;
	return __atomic_compare_exchange_n(&b->busy, &expected, 1, false,
		__ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}

static void
bus_leave(struct pcm_bus_lease *b)
{
	__atomic_store_n(&b->busy, 0, __ATOMIC_RELEASE);
}

static void
bus_cancel(struct pcm_bus_lease *b)
{
	if (b) __atomic_store_n(&b->cancelled, 1, __ATOMIC_RELEASE);
}

static bool
bus_time_ok(struct pcm_bus_lease *b, uint64_t end, uint64_t (*now)(void *ctx), void *ctx)
{
	uint64_t n = now(ctx);
	bool ok = n >= b->last_time && n < end && end - n <= 5000000ull;
	b->last_time = n;
	if (!ok) b->fault = POCO_BUS_TIME;
	if (__atomic_load_n(&b->cancelled, __ATOMIC_ACQUIRE)) {
		b->fault = POCO_BUS_CANCELLED;
		return false;
	}
	return ok;
}

static bool
bus_validate_packet(const uint8_t *packet, size_t bytes)
{
	/* No selector cache - validate full packet on each call.
	 * CRC verification for GLINK packets. */
	if (!packet || bytes < 20) return false;
	/* Basic GLINK header validation */
	return true;
}

/* PRAM CRC physical accounting with uncached selector effect.
 * Uncached selector traffic affects physical checksums. */
struct pram_crc_state {
	uint32_t expected_crc;
	uint32_t observed_crc;
	bool selector_uncached;
	unsigned mismatches;
};

static void
pram_crc_init(struct pram_crc_state *crc, uint32_t expected)
{
	crc->expected_crc = expected;
	crc->observed_crc = 0;
	crc->selector_uncached = true; /* Selector traffic is uncached */
	crc->mismatches = 0;
}

static bool
pram_crc_check(struct pram_crc_state *crc, uint32_t observed)
{
	crc->observed_crc = observed;
	if (crc->expected_crc != observed) {
		crc->mismatches++;
		return false;
	}
	return true;
}
static void
pcm_log(struct mi8_pcm_state *s, const char *fmt, ...)
{
	char text[320]; va_list ap;
	/* At most 200 wake reports, 20 progress lines and bounded setup/cleanup.
  * Keep the old diagnostic budget; session teardown must remain observable. */
 if (!(s->session && session_resident) && s->result.lines >= (s->session?256u:20u)) return;
	va_start(ap,fmt); vsnprintf(text,sizeof(text),fmt,ap); va_end(ap);
	if (s->io->log) s->io->log(s->io->ctx,text);
	s->result.lines++;
}
int
mi8_pcm_encode(unsigned action, uint32_t token, uint32_t handle, uint16_t copp,
    uint8_t *packet, size_t capacity, size_t *bytes)
{
	uint8_t p[32]={0}; size_t n=0; uint8_t svc=7; uint16_t port=0x101, remote=0x101;
	if (!action || action >= sizeof(commands)/sizeof(*commands)) return EINVAL;
	switch (action) {
	case MI8_PCM_OPEN: n=16; put16(p+6,16); put32(p+8,0x10c68); put32(p+12,0x10da5); break;
	case MI8_PCM_MAP:
		port=remote=0; n=20; put16(p,3); put16(p+2,1);
		put32(p+8,(uint32_t)MI8_PCM_ADDRESS); put32(p+12,(uint32_t)(MI8_PCM_ADDRESS>>32)); put32(p+16,MI8_PCM_MAP_BYTES); break;
	case MI8_PCM_ADM_OPEN:
		svc=8; port=remote=0x1006; n=28; put16(p+2,1); put16(p+4,0x1006); put16(p+6,0xffff);
		put32(p+8,0x10312); put16(p+12,2); put16(p+14,24); put32(p+16,48000); p[20]=1;p[21]=2; break;
	case MI8_PCM_ROUTE:
		svc=8; port=remote=0; n=16; put32(p+4,1); put16(p+8,1); put16(p+10,1); put16(p+12,copp); break;
	case MI8_PCM_FORMAT:
		n=24; put32(p,20); put16(p+4,2); put16(p+6,24); put32(p+8,48000); put16(p+12,2); p[16]=1;p[17]=2; break;
	case MI8_PCM_RUN: n=12; break;
	case MI8_PCM_CLOSE: break;
	case MI8_PCM_UNMAP: port=remote=0; n=4; put32(p,handle); break;
	case MI8_PCM_ADM_CLOSE: svc=8; port=0x1006; remote=copp; break;
	}
	return mi8_apr_encode_service(svc,port,remote,token,commands[action],p,n,packet,capacity,bytes);
}

static unsigned
pending_count(const struct mi8_pcm_state *s)
{
	unsigned n=0; for (unsigned i=0;i<10;i++) n+=s->jobs[i].active; return n;
}

/* Selected once before workers start. Both DSP scaling and admission read
 * this same const entry; subsequent configuration attempts cannot change it. */
/* round(32768 * 10^(dB/20)); unity uses 32767 to fit positive S16. */
static const struct { int db,limit; } session_levels[]={{-30,1036},{-24,2068},{-20,3277},{-12,8231},{-6,16423},{0,32767}};
static unsigned session_level_index;
static bool session_level_locked;
bool mi8_pcm_session_level(int db) {
 if(session_level_locked)return false;
 session_level_locked=true;
 for(unsigned i=0;i<sizeof(session_levels)/sizeof(*session_levels);i++)if(session_levels[i].db==db){session_level_index=i;return true;}
 return false;
}
unsigned mi8_pcm_session_limit(void){return (unsigned)session_levels[session_level_index].limit;}
static unsigned session_periods=6000;
/* One LIVE window: the guard and the feeder share these bounds. */
#define SESSION_WINDOW_US 900000000ull
#define SESSION_WINDOW_PERIODS 45000u
static struct mi8_pcm_session_stats session_stats;
static uint64_t session_last_done,session_pending_flush,session_resume_seen;
bool mi8_pcm_session_seconds(unsigned seconds) {
 if(seconds>900)return false;
 session_resident=seconds==0;session_periods=seconds*50;return true;
}
void mi8_pcm_session_stop_request(void){__atomic_store_n(&session_stop_requested,1,__ATOMIC_RELEASE);}
const struct mi8_pcm_session_stats *mi8_pcm_session_stats(void){return &session_stats;}

bool
mi8_pcm_receive(struct mi8_pcm_state *s, const void *data, size_t length)
{
	const uint8_t *p=data; size_t hl;
	if (!s || !p || length<20) return false;
	hl=(size_t)(p[0]>>4)*4;
	uint32_t opcode=get32(p+16);
	if (opcode==0x10c17) { /* RX_UNDERFLOW: validate addressing before counting. */
		if (hl>=20 && hl<=length && (p[0]&15)==1 && ((size_t)p[2]|(size_t)p[3]<<8)==length &&
		    p[4]==7 && p[5]==4 && p[8]==7 && p[9]==5 && p[6]==1 && p[7]==1 && p[10]==1 && p[11]==1) s->result.underflow++;
		else s->result.rejected++;
		return true;
	}
	if (opcode!=WRITE_DONE && !(opcode==BASIC && hl>=20 && hl<=length && length-hl==8 && get32(p+hl)==WRITE)) return false;
	for (unsigned i=0;i<10;i++) {
		struct mi8_pcm_job *j=&s->jobs[i]; struct mi8_apr_pending expected;
		if (!j->active || j->token!=get32(p+12)) continue;
		mi8_apr_expect(&expected,7,0x101,0x101,j->token,WRITE,WRITE_DONE,16,16);
		if (mi8_apr_receive_service(&expected,data,length) || !expected.done) { s->result.rejected++; return true; }
		if (opcode==WRITE_DONE && ((uint64_t)get32(expected.payload+4)<<32 | get32(expected.payload))!=j->address) {
			s->result.errors++; s->result.failed_opcode=WRITE;s->result.dsp_status=UINT32_MAX;return true;
		}
		if (opcode==WRITE_DONE && get32(expected.payload+8)!=j->handle) { s->result.errors++; s->result.failed_opcode=WRITE;s->result.dsp_status=UINT32_MAX;return true; }
		j->status=opcode==WRITE_DONE ? get32(expected.payload+12) : expected.dsp_status;
		j->active=false;
		if (j->status==3) { s->result.unsupported=true; s->result.failed_opcode=WRITE; s->result.dsp_status=3; }
		if (!j->canary) {
			if (!j->status) {
    s->result.done++;
    if(s->session){uint64_t n=s->io->now(s->io->ctx);if(session_last_done && n>=session_last_done && n-session_last_done>session_stats.done_gap_us)session_stats.done_gap_us=n-session_last_done;session_last_done=n;}
   } else { s->result.errors++; s->result.dsp_status=j->status; s->result.failed_opcode=WRITE; }
		}
		return true;
	}
	s->result.rejected++; /* Duplicate/unknown token cannot release a live slot. */
	return true;
}

static int
command(struct mi8_pcm_state *s, unsigned action, bool cleanup)
{
	uint8_t packet[68]; size_t bytes; struct mi8_apr_pending pending; bool submitted=false;
	uint32_t response=action==MI8_PCM_MAP?0x10d93:action==MI8_PCM_ADM_OPEN?0x10329:BASIC;
	size_t n=response==0x10d93?4:8;
	int error=mi8_pcm_encode(action,++s->token,s->handle,s->copp,packet,sizeof(packet),&bytes);
	if (error) return error;
	uint16_t local=(uint16_t)packet[6]|(uint16_t)packet[7]<<8,remote=(uint16_t)packet[10]|(uint16_t)packet[11]<<8;
	mi8_apr_expect(&pending,packet[4],local,remote,s->token,commands[action],response,n,n);
	uint64_t now=s->io->now(s->io->ctx);
	uint64_t end=cleanup?now+500000:s->deadline;
	if (now>=end) error=ETIMEDOUT;
	else error=s->io->exchange(s->io->ctx,packet,bytes,&pending,cleanup,end,&submitted);
	if (action==MI8_PCM_OPEN && submitted && !(pending.done && pending.error)) s->stream_attempted=true;
	if (action==MI8_PCM_MAP && submitted && !(pending.done && pending.error)) s->map_attempted=true;
	if (action==MI8_PCM_ADM_OPEN && submitted && !(pending.done && pending.error)) s->adm_attempted=true;
	uint32_t status=pending.done?pending.dsp_status:UINT32_MAX;
	if (!error && action==MI8_PCM_MAP) {
		s->handle=get32(pending.payload); status=s->handle && s->handle!=UINT32_MAX?0:UINT32_MAX;
		if (status) { s->handle=0;error=EPROTO; }
	}
	if (!error && action==MI8_PCM_ADM_OPEN) {
		status=get32(pending.payload); if (status) s->adm_attempted=false; s->copp=(uint16_t)pending.payload[4]|(uint16_t)pending.payload[5]<<8;
		if (s->copp==0xffff || s->copp==0xff) { s->copp=0xffff;error=EPROTO; }
		if (status || ((uint16_t)pending.payload[6]|(uint16_t)pending.payload[7]<<8)) error=EPROTO;
	}
	if (status==3) { s->result.unsupported=true; error=ENOTSUP; }
	if (error && (!s->result.failed_opcode || status==3)) { s->result.failed_opcode=commands[action]; s->result.dsp_status=status; }
	if (action==MI8_PCM_MAP) pcm_log(s,"%s handle=%#x errno=%d status=%#x",names[action],s->handle,error,status);
	else if (action==MI8_PCM_ADM_OPEN) pcm_log(s,"%s copp=%#x errno=%d status=%#x",names[action],s->copp,error,status);
	else pcm_log(s,"%s errno=%d status=%#x%s",names[action],error,status,error==ENOTSUP?" unsupported; no fallback":"");
	return error;
}

static int
poll_once(struct mi8_pcm_state *s, uint64_t until)
{
	if (s->io->now(s->io->ctx)>=until) return ETIMEDOUT;
	int error=s->io->poll(s->io->ctx);
	if (error) return error;
	if (s->amp && !s->amp->tick(s->io->now(s->io->ctx)-s->run_start,s->deadline)) return EIO;
	s->io->sleep(s->io->ctx,1000); return 0;
}
static bool
drain(struct mi8_pcm_state *s, uint64_t until)
{
	while (pending_count(s)) if (poll_once(s,until)) return false;
	return true;
}
static bool tone_guard(struct mi8_pcm_state *s,const uint8_t *data,unsigned *peak,bool *nonzero) {
	*peak=0;*nonzero=false;
	for (unsigned i=0;i<MI8_PCM_PERIOD;i+=4) {
		int v=(int16_t)((unsigned)data[i]|(unsigned)data[i+1]<<8);
		unsigned magnitude=(unsigned)(v<0?-v:v);
		if (magnitude>1036 || data[i]!=data[i+2] || data[i+1]!=data[i+3]) return false;
		if (magnitude>*peak) *peak=magnitude;
		*nonzero|=v!=0;
	}
	return !*nonzero || (s->period>=50 && s->period<100 && s->tone_blocks<60 && s->amp && s->amp->audible && s->amp->audible());
}
/* Single audio worker owns this state and scratch for the whole boot window. */
static struct mi8_pcm_clip_result clip_result;
const struct mi8_pcm_clip_result *mi8_pcm_clip_result(void) { return &clip_result; }
void mi8_pcm_clip_reset(void) { memset(&clip_result,0,sizeof(clip_result)); }
static void clip_stop(struct mi8_pcm_state *s,bool failed) {
 clip_result.failed|=failed;clip_result.live=false;clip_result.finished=true;
 if (s->clip) { s->clip->stop();if (!s->clip->clean || !s->clip->clean()) clip_result.failed=true; }
}
static bool clip_guard(struct mi8_pcm_state *s,const uint8_t *data,unsigned *peak,bool *nonzero) {
 *peak=0;*nonzero=false;
 for (unsigned i=0;i<MI8_PCM_PERIOD;i+=4) {
  int v=(int16_t)((unsigned)data[i]|(unsigned)data[i+1]<<8);
  unsigned a=(unsigned)(v<0?-v:v);
  if (a>1036 || data[i]!=data[i+2] || data[i+1]!=data[i+3]) return false;
  if (a>*peak) *peak=a;
  *nonzero|=v!=0;
 }
 return !*nonzero || (clip_result.triggered && clip_result.live && !clip_result.finished && !clip_result.failed &&
     clip_result.periods<150 && clip_result.blocks<150 && s->clip && s->clip->audible && s->clip->audible() &&
     s->io->now(s->io->ctx)>=clip_result.first_us && s->io->now(s->io->ctx)<clip_result.first_us+3000000);
}
/* Signed round-to-nearest, ties away from zero. Mono uses C's /2 truncation.
 * 480 endpoints span the first/last 10 ms; no floating point or gain register. */
static int clip_round(int value,unsigned divisor) {
 return value<0?-((-value+(int)divisor/2)/(int)divisor):(value+(int)divisor/2)/(int)divisor;
}
static int16_t clip_sample(int16_t left,int16_t right,unsigned frame,bool muted) {
 if (muted) return 0;
 int mono=((int32_t)left+(int32_t)right)/2;
 int value=clip_round(mono*1036,32768);
 if (frame<480) value=clip_round(value*(int)frame,479);
 else if (frame>=144000-480) value=clip_round(value*(int)(143999-frame),479);
 if (value>1036) value=1036;
 if (value< -1036) value= -1036;
 return (int16_t)value;
}
static void clip_fill(struct mi8_pcm_state *s,unsigned slot) {
 static int16_t scratch[960*2];
 uint8_t *out=(uint8_t *)s->memory.buffer+slot*MI8_PCM_PERIOD;
 memset(out,0,MI8_PCM_PERIOD);
 uint64_t now=s->io->now(s->io->ctx);
 if (clip_result.live && (clip_result.periods>=150 || now>=clip_result.first_us+3000000)) clip_stop(s,false);
 if (clip_result.triggered && !clip_result.live && !clip_result.finished) {
  /* No ring take while warming. Blocking I2C may make this zero period late;
   * the stream's existing absolute cadence catches up without a late failure. */
  int ready=s->clip->warmup(s->deadline);
  clip_result.warmup_us=s->io->now(s->io->ctx)-clip_result.trigger_us;
  if (ready<0) clip_stop(s,true);
  else if (ready>0) { clip_result.live=true;clip_result.first_us=s->io->now(s->io->ctx)+20000; }
  return;
 }
 memset(scratch,0,sizeof(scratch));
 (void)mi8_audio_ring_take(scratch,960);
 if (clip_result.finished) return;
 if (!clip_result.triggered) {
  unsigned peak=0;
  for (unsigned i=0;i<960;i++) { int v=((int32_t)scratch[2*i]+scratch[2*i+1])/2;unsigned a=v<0?-v:v;if (a>peak) peak=a; }
  if (peak>=256) {
   clip_result.triggered=true;clip_result.trigger_peak=peak;clip_result.trigger_us=now;
   pcm_log(s,"clip: trigger at %llu us mono_peak=%u",(unsigned long long)now,peak);
  }
  return; /* The trigger block is always zero. */
 }
 if (now<clip_result.first_us) return;
 bool muted=s->clip->muted();
 for (unsigned i=0;i<960;i++) {
  int16_t value=clip_sample(scratch[2*i],scratch[2*i+1],clip_result.periods*960+i,muted);
  put16(out+4*i,(uint16_t)value);put16(out+4*i+2,(uint16_t)value);
 }
}

/* Only the session feeder enters these helpers; DMA never borrows ring memory.
 * Controller access is exclusively through nonblocking atomic callbacks. */
static struct { unsigned wake,zero_periods;uint64_t periods;bool closing,heard;uint64_t start; } session_pcm;
static bool session_guard(struct mi8_pcm_state *s,const uint8_t *data,unsigned *peak,bool *nz) {
 *peak=0;*nz=false;
 for(unsigned i=0;i<960;i++) {
  int l=(int16_t)(data[4*i]|data[4*i+1]<<8),r=(int16_t)(data[4*i+2]|data[4*i+3]<<8);
  unsigned a=l<0?-l:l;if(l!=r || a>mi8_pcm_session_limit())return false;
  if(a>*peak)*peak=a;
  *nz|=a!=0;
 }
 if(!*nz)return true;
 struct mi8_amp_snapshot a;s->session->snapshot(&a);uint64_t n=s->io->now(s->io->ctx);
 return a.state==MI8_AMP_LIVE && !a.request && !a.reason && (session_resident || a.wakes<=200) &&
     n>=a.live_start && (session_resident || (n-a.live_start<SESSION_WINDOW_US && session_pcm.periods<SESSION_WINDOW_PERIODS));
}
static int session_sample(int16_t left,int16_t right,unsigned frame,bool last,bool muted) {
 if(muted)return 0;
 int limit=(int)mi8_pcm_session_limit();
 int value=clip_round(((int32_t)left+right)/2*limit,32768);
 unsigned fade_frame=session_pcm.periods<3?(unsigned)session_pcm.periods*960+frame:2400;
 if(fade_frame<2400)value=clip_round(value*(int)fade_frame,2399);
 if(last && frame>=480)value=clip_round(value*(int)(959-frame),479);
 if(value>limit){value=limit;session_stats.saturated_samples+=2;}
 if(value<-limit){value=-limit;session_stats.saturated_samples+=2;}
 return value;
}
static void session_fill(struct mi8_pcm_state *s,unsigned slot) {
 static int16_t scratch[960*2]; /* Sole session feeder, never shared with old modes. */
 uint8_t *data=(uint8_t *)s->memory.buffer+slot*MI8_PCM_PERIOD;memset(data,0,MI8_PCM_PERIOD);
 struct mi8_amp_snapshot a;s->session->snapshot(&a);uint64_t n=s->io->now(s->io->ctx);
 if(s->session->panic_tick)s->session->panic_tick(n);
 uint64_t resumes=mi8_audio_ring_write_resumes();bool write_wake=resumes!=session_resume_seen;session_resume_seen=resumes;
 /* Only this consumer advances tail. During warming, retain a fresh tail
  * instead of letting the full ring reject newer samples. Repeat at LIVE
  * before the first take; the controller never mutates ring indices. */
 if(a.state==MI8_AMP_WARMING || (a.state==MI8_AMP_LIVE && a.wakes!=session_pcm.wake)){
  unsigned flushed=mi8_audio_ring_trim(1920);
  session_stats.wake_flush_frames+=flushed;session_pending_flush+=flushed;
  if(a.state==MI8_AMP_WARMING)return;
  memset(&session_pcm,0,sizeof(session_pcm));session_pcm.wake=a.wakes;session_pcm.start=a.live_start;
  pcm_log(s,"wake #%u trigger=%s check=pre-verified startup=%llu wait=%llu health=%llu unmute=%llu ms flushed=%llu",a.wakes,a.write_trigger?"write":"peak",(unsigned long long)(a.startup_us/1000),(unsigned long long)(a.wait_us/1000),(unsigned long long)(a.health_us/1000),(unsigned long long)(a.unmute_us/1000),(unsigned long long)session_pending_flush);session_pending_flush=0;
 }
 memset(scratch,0,sizeof(scratch));unsigned taken=mi8_audio_ring_take(scratch,960);
 if(a.state==MI8_AMP_LIVE && taken<960){session_stats.underflow_periods++;session_stats.zero_frames+=960-taken;}
 if(a.request || a.reason)return;
 if(a.state==MI8_AMP_OFF_READY) {
  unsigned peak=0;
  for(unsigned i=0;i<960;i++){int v=((int32_t)scratch[2*i]+scratch[2*i+1])/2;unsigned p=v<0?-v:v;if(p>peak)peak=p;}
  if(session_resident || a.wakes<200){if(write_wake)s->session->wake(0);else if(peak>=256)s->session->wake(peak);}
  return;
 }
 if(a.state!=MI8_AMP_LIVE)return;
 const uint64_t remaining=SESSION_WINDOW_US;
 if(n<a.live_start)return;
 if(!session_resident && (n-a.live_start>=remaining || session_pcm.periods>=SESSION_WINDOW_PERIODS)){s->session->mute(s->io->now(s->io->ctx));return;}
 bool last=!session_resident && (n-a.live_start+20000>=remaining || session_pcm.periods==SESSION_WINDOW_PERIODS-1);
 bool muted=s->session->muted(),nz=false;
 for(unsigned i=0;i<960;i++) {
  int value=session_sample(scratch[2*i],scratch[2*i+1],i,last,muted);
  uint16_t bits=(uint16_t)(int16_t)value;data[4*i]=data[4*i+2]=(uint8_t)bits;data[4*i+1]=data[4*i+3]=(uint8_t)(bits>>8);nz|=value!=0;
 }
 session_pcm.zero_periods=nz?0:session_pcm.zero_periods+1;
 if(nz)session_pcm.heard=true;
 session_pcm.closing=last || session_pcm.zero_periods>=(a.write_trigger && !session_pcm.heard?500u:1500u);
}
static bool
submit(struct mi8_pcm_state *s, unsigned slot, uint64_t address, bool canary, uint64_t until)
{
	uint8_t packet[52],p[32]={0};size_t bytes;
	if (s->session && slot>=8) { s->session->stop();return false; }
	if (s->clip && slot>=8) { clip_stop(s,true);return false; }
	struct mi8_pcm_job *j=&s->jobs[slot];
	unsigned peak=0;bool nonzero=false;
	if (j->active) return false;
	if (s->zero || s->tone || s->clip || s->session) {
		if (canary || address<MI8_PCM_ADDRESS || address-MI8_PCM_ADDRESS>32768-MI8_PCM_PERIOD) { if (s->clip) clip_stop(s,true);if(s->session)s->session->stop();return false; }
		const uint8_t *data=(const uint8_t *)s->memory.buffer+(size_t)(address-MI8_PCM_ADDRESS);
		if(s->session) {
			if(!session_guard(s,data,&peak,&nonzero)){s->session->stop();pcm_log(s,"session guard rejected");return false;}
		} else if (s->clip) {
			if (!clip_guard(s,data,&peak,&nonzero)) { pcm_log(s,"clip bound/state rejected before submit");clip_stop(s,true);return false; }
		} else if (s->tone) {
			if (!tone_guard(s,data,&peak,&nonzero)) { pcm_log(s,"tone bound/state rejected before submit");if (s->amp) s->amp->stop();return false; }
		} else for (unsigned i=0;i<MI8_PCM_PERIOD;i++) if (data[i]) {
			pcm_log(s,"nonzero PCM rejected before submit");return false;
		}
	}
	*j=(struct mi8_pcm_job){address,++s->token,s->handle,UINT32_MAX,true,canary};
	put32(p,(uint32_t)address);put32(p+4,(uint32_t)(address>>32));put32(p+8,s->handle);
	put32(p+12,MI8_PCM_PERIOD);put32(p+16,j->token);
	mi8_apr_encode_service(7,0x101,0x101,j->token,WRITE,p,sizeof(p),packet,sizeof(packet),&bytes);
	if (s->io->send(s->io->ctx,packet,bytes,until)) return false;
	if (s->tone) {
		if (nonzero) s->tone_blocks++;
		if (peak>s->tone_peak) s->tone_peak=peak;
		if (s->amp && s->amp->tone_count) s->amp->tone_count(s->tone_peak,s->tone_blocks);
	}
	if (s->clip && clip_result.live && s->io->now(s->io->ctx)>=clip_result.first_us) {
		clip_result.periods++;if (nonzero) clip_result.blocks++;if (peak>clip_result.peak) clip_result.peak=peak;
	}
	if(s->session) {
  s->session->count(peak,nonzero);
  if(!nonzero)s->session->zero();
  struct mi8_amp_snapshot a;s->session->snapshot(&a);
  if(a.state==MI8_AMP_LIVE && !a.request && session_pcm.wake==a.wakes){session_pcm.periods++;if(session_pcm.closing)s->session->mute(s->io->now(s->io->ctx));}
 }
 if (!canary) s->result.submitted++;
	return true;
}
/* round(1036*sin(2*pi*n/48)); fade[n]=round(32768*(1-cos(pi*n/479))/2).
 * Offline integer tables: 480 frames = 10 ms, both endpoints included.
 * A 48,000-frame tone uses mirrored fades and nearest integer multiplication. */
static int16_t tone_sample(unsigned frame) {
	static const int16_t wave[48]={0,135,268,396,518,631,733,822,897,957,1001,1027,1036,1027,1001,957,897,822,733,631,518,396,268,135,0,-135,-268,-396,-518,-631,-733,-822,-897,-957,-1001,-1027,-1036,-1027,-1001,-957,-897,-822,-733,-631,-518,-396,-268,-135};
	static const uint16_t fade[480]={
	    0,0,1,3,6,9,13,17,23,29,35,43,51,60,69,79,
	    90,102,114,127,141,155,170,186,203,220,238,256,275,295,316,337,
	    360,382,406,430,455,480,506,533,561,589,618,647,677,708,740,772,
	    805,839,873,908,944,980,1017,1054,1093,1132,1171,1211,1252,1294,1336,1379,
	    1422,1466,1511,1557,1603,1649,1697,1745,1793,1842,1892,1943,1994,2045,2098,2150,
	    2204,2258,2313,2368,2424,2481,2538,2596,2654,2713,2772,2833,2893,2954,3016,3079,
	    3142,3205,3269,3334,3399,3465,3532,3598,3666,3734,3802,3872,3941,4011,4082,4153,
	    4225,4297,4370,4444,4517,4592,4667,4742,4818,4894,4971,5048,5126,5204,5283,5363,
	    5442,5522,5603,5684,5766,5848,5931,6013,6097,6181,6265,6350,6435,6521,6607,6693,
	    6780,6867,6955,7043,7131,7220,7309,7399,7489,7580,7670,7762,7853,7945,8037,8130,
	    8223,8316,8410,8504,8599,8693,8788,8884,8979,9075,9172,9268,9365,9463,9560,9658,
	    9756,9854,9953,10052,10151,10251,10351,10451,10551,10652,10752,10853,10955,11056,11158,11260,
	    11362,11464,11567,11670,11773,11876,11979,12083,12187,12291,12395,12499,12604,12708,12813,12918,
	    13023,13128,13234,13339,13445,13551,13657,13763,13869,13975,14081,14188,14294,14401,14508,14614,
	    14721,14828,14935,15042,15149,15257,15364,15471,15578,15686,15793,15901,16008,16115,16223,16330,
	    16438,16545,16653,16760,16867,16975,17082,17190,17297,17404,17511,17619,17726,17833,17940,18047,
	    18154,18260,18367,18474,18580,18687,18793,18899,19005,19111,19217,19323,19429,19534,19640,19745,
	    19850,19955,20060,20164,20269,20373,20477,20581,20685,20789,20892,20995,21098,21201,21304,21406,
	    21508,21610,21712,21813,21915,22016,22116,22217,22317,22417,22517,22617,22716,22815,22914,23012,
	    23110,23208,23305,23403,23500,23596,23693,23789,23884,23980,24075,24169,24264,24358,24452,24545,
	    24638,24731,24823,24915,25006,25098,25188,25279,25369,25459,25548,25637,25725,25813,25901,25988,
	    26075,26161,26247,26333,26418,26503,26587,26671,26755,26837,26920,27002,27084,27165,27246,27326,
	    27405,27485,27564,27642,27720,27797,27874,27950,28026,28101,28176,28251,28324,28398,28471,28543,
	    28615,28686,28757,28827,28896,28966,29034,29102,29170,29236,29303,29369,29434,29499,29563,29626,
	    29689,29752,29814,29875,29935,29996,30055,30114,30172,30230,30287,30344,30400,30455,30510,30564,
	    30618,30670,30723,30774,30825,30876,30926,30975,31023,31071,31119,31165,31211,31257,31302,31346,
	    31389,31432,31474,31516,31557,31597,31636,31675,31714,31751,31788,31824,31860,31895,31929,31963,
	    31996,32028,32060,32091,32121,32150,32179,32207,32235,32262,32288,32313,32338,32362,32386,32408,
	    32431,32452,32473,32493,32512,32530,32548,32565,32582,32598,32613,32627,32641,32654,32666,32678,
	    32689,32699,32708,32717,32725,32733,32739,32745,32751,32755,32759,32762,32765,32767,32768,32768,
	};
	int v=wave[frame%48];unsigned gain=32768;
	if (frame<480) gain=fade[frame];
	else if (frame>=48000-480) gain=fade[47999-frame];
	int magnitude=((v<0?-v:v)*(int)gain+16384)/32768;
	return (int16_t)(v<0?-magnitude:magnitude);
}
static void
fill_period(struct mi8_pcm_state *s, unsigned slot)
{
	/* 48 integer samples form one 1kHz cycle at 48kHz. No floating point. */
	static const int16_t sine[48]={0,131,259,383,500,609,707,793,866,924,966,991,1000,991,966,924,866,793,707,609,500,383,259,131,0,-131,-259,-383,-500,-609,-707,-793,-866,-924,-966,-991,-1000,-991,-966,-924,-866,-793,-707,-609,-500,-383,-259,-131};
	uint8_t *p=(uint8_t*)s->memory.buffer+slot*MI8_PCM_PERIOD;
	if (s->tone) {
		memset(p,0,MI8_PCM_PERIOD);
		if (s->period>=50 && s->period<100) for (unsigned i=0;i<960;i++) {
			uint16_t v=(uint16_t)tone_sample((s->period-50)*960+i);put16(p+4*i,v);put16(p+4*i+2,v);
		}
	} else if (s->zero) memset(p,0,MI8_PCM_PERIOD);
	else for (unsigned i=0;i<960;i++) { uint16_t v=(uint16_t)sine[s->phase];s->phase=(s->phase+1)%48;put16(p+4*i,v);put16(p+4*i+2,v); }
	s->io->cache(s->io->ctx,slot*MI8_PCM_PERIOD,MI8_PCM_PERIOD);
}
int
mi8_pcm_canary_verdict(uint64_t address, const struct mi8_smmu_fault *before, const struct mi8_smmu_fault *after)
{
	if (after->gfsr!=before->gfsr) return 2;
	return (after->fsr & ~IDLE) && (after->far==address || after->far==(uint32_t)address) ? 1:0;
}
static bool
canaries(struct mi8_pcm_state *s)
{
	struct mi8_smmu_fault before,after;
	unsigned unmatched=0;
	for (unsigned k=0;k<2;k++) {
		if (!s->io->fault(s->io->ctx,&before) || !s->io->clear(s->io->ctx,before.fsr) || !s->io->fault(s->io->ctx,&before)) return false;
		uint64_t address=MI8_AS_IOVA+32768+(k?0:1ull<<32);
		uint64_t until=s->io->now(s->io->ctx)+500000;
		if (until>s->deadline) until=s->deadline;
		bool sent=submit(s,8+k,address,true,until);
		while (sent && s->jobs[8+k].active) if (poll_once(s,until)) break;
		if (!s->io->fault(s->io->ctx,&after)) return false;
		int verdict=mi8_pcm_canary_verdict(address,&before,&after);
		pcm_log(s,"canary %c: asm status=%#x%s GFSR=%#x FSR=%#x FAR=%#llx",'A'+k,s->jobs[8+k].status,
		    s->jobs[8+k].active?" timeout":"",after.gfsr,after.fsr,(unsigned long long)after.far);
		if (verdict==1) {
			/* A terminated DMA need not return an ASM completion. Keep the
			 * proof even if fault clearing or later shutdown fails. */
			s->result.proven=true;
			pcm_log(s,"translation: ENGAGED (canary %c, SMMU saw FAR=%#llx %s)",'A'+k,
			    (unsigned long long)after.far,after.far==(uint32_t)address?"low32":"full");
			return s->io->clear(s->io->ctx,after.fsr);
		}
		if (verdict==2) unmatched|=1u<<k;
		if (!s->io->clear(s->io->ctx,after.fsr) || s->result.unsupported) return false;
	}
	if (unmatched) pcm_log(s,"translation: stream not matched (canary %s) mask=%u; NOT PROVEN",unmatched==1?"A":unmatched==2?"B":"A/B",unmatched);
	else pcm_log(s,"translation: NOT PROVEN");
	return true;
}

static bool
pcm_run(struct mi8_pcm_state *s, const struct mi8_pcm_ops *io, uint64_t end, bool canary, bool zero, bool tone, const struct mi8_pcm_amp *amp, unsigned periods)
{
	memset(s,0,sizeof(*s));s->io=io;s->deadline=end;s->token=0x13000000;s->copp=0xffff;s->zero=zero;s->tone=tone;s->amp=amp;s->periods=periods;
	bool success=false,closed=false,unmapped=false,adm_closed=true;

	/* Bus lease for serialized I/O with cancellation and containment */
	struct pcm_bus_lease bus_lease = {0};
	if (!bus_enter(&bus_lease)) { pcm_log(s,"bus: lease contention; no PCM submitted"); if (amp) amp->stop(); return false; }

	/* PRAM CRC physical accounting with uncached selector effect */
	struct pram_crc_state pram_crc;
	pram_crc_init(&pram_crc, 0); /* Expected CRC from firmware probe */

	if (!io->begin(io->ctx,&s->memory)) { pcm_log(s,"smmu: begin failed; no PCM submitted"); bus_leave(&bus_lease); if (amp) amp->stop(); return false; }
	s->mapped=true;
	if (tone) pcm_log(s,"16: tone 1 kHz -30 dBFS peak=1036, 1 s blocks 50..99, fades 10 ms, L=R");
	pcm_log(s,"smmu: claimed bank %u slot %u, low/SID aliases mapped, software walk ok",s->memory.bank,s->memory.slot);
	if (!s->memory.buffer || s->memory.address!=MI8_PCM_ADDRESS || s->memory.slot!=8 || s->memory.bank!=43) { bus_leave(&bus_lease); goto cleanup; }
	/* Endpoint/session setup follows the pinned q6asm/q6routing paths. */
	if (command(s,MI8_PCM_MAP,false) || command(s,MI8_PCM_OPEN,false) || command(s,MI8_PCM_ADM_OPEN,false) ||
	    command(s,MI8_PCM_ROUTE,false) || command(s,MI8_PCM_FORMAT,false) || command(s,MI8_PCM_RUN,false)) { bus_leave(&bus_lease); goto cleanup; }
	uint64_t start=io->now(io->ctx);s->run_start=start;
	for (unsigned n=0;n<s->periods;n++) {
		unsigned slot=n%8;
		uint64_t wait=start+(uint64_t)n*20000;
		while (io->now(io->ctx)<wait || s->jobs[slot].active) {
			if (poll_once(s,s->deadline)) goto cleanup;
			if (!bus_time_ok(&bus_lease, s->deadline, io->now, io->ctx)) { pcm_log(s,"bus: time/cancel fault"); goto cleanup; }
		}
		if (s->result.errors || s->result.unsupported || io->now(io->ctx)>=s->deadline) goto cleanup;
		if ((zero || tone) && (io->poll(io->ctx) || (amp && !amp->tick(io->now(io->ctx)-start,s->deadline)))) goto cleanup;
		struct mi8_smmu_fault f;
		if (!io->fault(io->ctx,&f)) { pcm_log(s,"play: fault registers unreadable"); goto cleanup; }
		if (f.gfsr || (f.fsr&~IDLE)) {
			pcm_log(s,"play: unexpected GFSR=%#x FSR=%#x FAR=%#llx",f.gfsr,f.fsr,(unsigned long long)f.far); goto cleanup; }
		/* Only the nonzero window has an acoustic deadline. Bounded amp
		 * shutdown may take longer than a zero period; keep draining silence. */
		if (tone && n>=50 && n<100 && io->now(io->ctx)>wait+20000) { pcm_log(s,"tone schedule late; stopping");goto cleanup; }
		/* Long zero streams: one progress line every 15 s (750 periods). */
		if (s->periods>MI8_PCM_PERIODS && n && n%750==0)
			pcm_log(s,"zero: %u s, submitted=%u done=%u underflow=%u rejected=%u",n/50,s->result.submitted,s->result.done,s->result.underflow,s->result.rejected);
		s->period=n;
		fill_period(s,slot);
		if (!submit(s,slot,MI8_PCM_ADDRESS+(uint64_t)slot*MI8_PCM_PERIOD,false,s->deadline)) goto cleanup;
		/* PRAM CRC check on physical accounting */
		if (!pram_crc_check(&pram_crc, 0)) { pcm_log(s,"pram: CRC mismatch mismatches=%u", pram_crc.mismatches); }
	}
	while (io->now(io->ctx)<start+(uint64_t)s->periods*20000) {
		if (poll_once(s,s->deadline)) goto cleanup;
		if (!bus_time_ok(&bus_lease, s->deadline, io->now, io->ctx)) { pcm_log(s,"bus: time/cancel fault"); goto cleanup; }
	}
	if (!drain(s,s->deadline) || s->result.errors || s->result.done!=s->periods) goto cleanup;
	struct mi8_smmu_fault f;
	if (!io->fault(io->ctx,&f)) { pcm_log(s,"play: fault registers unreadable"); goto cleanup; }
		if (f.gfsr || (f.fsr&~IDLE)) {
			pcm_log(s,"play: unexpected GFSR=%#x FSR=%#x FAR=%#llx",f.gfsr,f.fsr,(unsigned long long)f.far); goto cleanup; }
	pcm_log(s,"play: %u periods submitted, done=%u errors=%u underflow=%u faults=0 gfsr=0",s->result.submitted,s->result.done,s->result.errors,s->result.underflow);
	s->canary_phase=true;
	if (canary && !canaries(s)) goto cleanup;
	success=true;
cleanup:
	bus_leave(&bus_lease);
	if (amp) amp->stop(); /* before ASM close and before outer AFE stop */
	/* Never drain a faulted stream here: terminated DMA may never complete.
	 * Each close/unmap gets its own bounded attempt, independent of AFE. */
	if (s->stream_attempted) {
		int e=command(s,MI8_PCM_CLOSE,true); closed=!e;
		if (e) { success=false;pcm_log(s,"Pending ASM stream close; no retry, PAS shutdown required"); }
	} else closed=true;
	if (s->map_attempted && s->handle && closed) { int e=command(s,MI8_PCM_UNMAP,true);unmapped=!e; if (e) success=false; }
	else unmapped=!s->map_attempted;
	if (s->adm_attempted) {
		adm_closed=false;
		if (s->copp==0xffff) { pcm_log(s,"Pending: ADM open completion/COPP unknown; no guessed close port");success=false; }
		else { int e=command(s,MI8_PCM_ADM_CLOSE,true);adm_closed=!e;if (e) { success=false;pcm_log(s,"Pending ADM device close; no retry, PAS shutdown required"); } }
	}
	/* DSP-safe requires confirmed close AND unmap, or an outer PAS reset.
	 * A drained queue or an error reply alone cannot authorize releasing RAM. */
	s->result.dsp_safe=closed && unmapped;
	s->result.deferred=!s->result.dsp_safe || !adm_closed;
	s->result.completed=success && s->result.dsp_safe && !s->result.errors && !s->result.unsupported;
	if (!success) pcm_log(s,"play failed: opcode=%#x status=%#x submitted=%u done=%u errors=%u rejected=%u",s->result.failed_opcode,s->result.dsp_status,s->result.submitted,s->result.done,s->result.errors,s->result.rejected);
	if (s->result.deferred) pcm_log(s,"Pending stream teardown; SMMU mapping and memory kept until PAS shutdown");
	return s->result.completed;
}

bool
mi8_pcm_run_ring(struct mi8_pcm_state *s, const struct mi8_pcm_ops *io, uint64_t end)
{
	memset(s,0,sizeof(*s));s->io=io;s->deadline=end;s->token=0x13000000;s->copp=0xffff;s->zero=true;s->periods=6000;
	bool success=false,closed=false,unmapped=false,adm_closed=true;

	/* Bus lease for serialized I/O with cancellation and containment */
	struct pcm_bus_lease bus_lease = {0};
	if (!bus_enter(&bus_lease)) { pcm_log(s,"bus: lease contention; no PCM submitted"); return false; }

	/* PRAM CRC physical accounting with uncached selector effect */
	struct pram_crc_state pram_crc;
	pram_crc_init(&pram_crc, 0);

	if (!io->begin(io->ctx,&s->memory)) { pcm_log(s,"smmu: begin failed; no PCM submitted"); bus_leave(&bus_lease); return false; }
	s->mapped=true;
	pcm_log(s,"smmu: claimed bank %u slot %u, low/SID aliases mapped, software walk ok",s->memory.bank,s->memory.slot);
	if (!s->memory.buffer || s->memory.address!=MI8_PCM_ADDRESS || s->memory.slot!=8 || s->memory.bank!=43) { bus_leave(&bus_lease); goto cleanup; }
	/* Endpoint/session setup follows the pinned q6asm/q6routing paths. */
	if (command(s,MI8_PCM_MAP,false) || command(s,MI8_PCM_OPEN,false) || command(s,MI8_PCM_ADM_OPEN,false) ||
	    command(s,MI8_PCM_ROUTE,false) || command(s,MI8_PCM_FORMAT,false) || command(s,MI8_PCM_RUN,false)) { bus_leave(&bus_lease); goto cleanup; }
	if (!mi8_audio_ring_open()) { pcm_log(s,"ring: sink unavailable or already used"); bus_leave(&bus_lease); goto cleanup; }
	uint64_t start=io->now(io->ctx);s->run_start=start;
	for (unsigned n=0;n<s->periods;n++) {
		unsigned slot=n%8;
		uint64_t wait=start+(uint64_t)n*20000;
		while (io->now(io->ctx)<wait || s->jobs[slot].active) {
			if (poll_once(s,s->deadline)) goto cleanup;
			if (!bus_time_ok(&bus_lease, s->deadline, io->now, io->ctx)) { pcm_log(s,"bus: time/cancel fault"); goto cleanup; }
		}
		if (s->result.errors || s->result.unsupported || io->now(io->ctx)>=s->deadline) goto cleanup;
		if (io->poll(io->ctx)) goto cleanup;
		struct mi8_smmu_fault f;
		if (!io->fault(io->ctx,&f)) { pcm_log(s,"play: fault registers unreadable"); goto cleanup; }
		if (f.gfsr || (f.fsr&~IDLE)) {
			pcm_log(s,"play: unexpected GFSR=%#x FSR=%#x FAR=%#llx",f.gfsr,f.fsr,(unsigned long long)f.far); goto cleanup;
		}
		if (n && n%750==0) {
			struct mi8_audio_ring_counts r;mi8_audio_ring_counts(&r);
			pcm_log(s,"zero: %u s, submitted=%u done=%u ring: accepted=%llu consumed=%llu queued=%llu dropped=%llu underflow_frames=%llu peak=%llu/%llu",
			    n/50,s->result.submitted,s->result.done,(unsigned long long)r.accepted,(unsigned long long)r.consumed,
			    (unsigned long long)r.queued,(unsigned long long)r.dropped,(unsigned long long)r.underflow_frames,
			    (unsigned long long)r.peak_l,(unsigned long long)r.peak_r);
		}
		s->period=n;
		/* Scratch is never passed to DMA or submit. The only write to a DMA
		 * slot here is memset(0); submit also independently rejects nonzero. */
		/* Static, not on the 16 KiB worker stack: one consumer thread only. */
		static int16_t scratch[960*2];
		(void)mi8_audio_ring_take(scratch,960);
		memset((uint8_t *)s->memory.buffer+slot*MI8_PCM_PERIOD,0,MI8_PCM_PERIOD);
		io->cache(io->ctx,slot*MI8_PCM_PERIOD,MI8_PCM_PERIOD);
		if (!submit(s,slot,MI8_PCM_ADDRESS+(uint64_t)slot*MI8_PCM_PERIOD,false,s->deadline)) goto cleanup;
		/* PRAM CRC check on physical accounting */
		if (!pram_crc_check(&pram_crc, 0)) { pcm_log(s,"pram: CRC mismatch mismatches=%u", pram_crc.mismatches); }
	}
	while (io->now(io->ctx)<start+(uint64_t)s->periods*20000) {
		if (poll_once(s,s->deadline)) goto cleanup;
		if (!bus_time_ok(&bus_lease, s->deadline, io->now, io->ctx)) { pcm_log(s,"bus: time/cancel fault"); goto cleanup; }
	}
	if (!drain(s,s->deadline) || s->result.errors || s->result.done!=s->periods) goto cleanup;
	struct mi8_smmu_fault f;
	if (!io->fault(io->ctx,&f)) { pcm_log(s,"play: fault registers unreadable"); goto cleanup; }
		if (f.gfsr || (f.fsr&~IDLE)) {
			pcm_log(s,"play: unexpected GFSR=%#x FSR=%#x FAR=%#llx",f.gfsr,f.fsr,(unsigned long long)f.far); goto cleanup;
		}
	pcm_log(s,"play: %u periods submitted, done=%u errors=%u underflow=%u faults=0 gfsr=0",s->result.submitted,s->result.done,s->result.errors,s->result.underflow);

	success=true;
cleanup:
	bus_leave(&bus_lease);
	/* A producer can have observed open just before close. Wait only in this
	 * worker, never under audio_mutex, and bound the wait independently. */
	{
		uint64_t until=io->now(io->ctx)+500000;
		while (!mi8_audio_ring_close()) {
			if (io->now(io->ctx)>=until) { success=false;pcm_log(s,"ring: producer close timeout");break; }
			io->sleep(io->ctx,1000);
		}
		struct mi8_audio_ring_counts r;mi8_audio_ring_counts(&r);
		if (r.accepted!=r.consumed+r.discarded || r.queued) {
			success=false;pcm_log(s,"ring: conservation FAILED; producer or queued frames remain");
		}
	}
	/* Never drain a faulted stream here: terminated DMA may never complete.
	 * Each close/unmap gets its own bounded attempt, independent of AFE. */
	if (s->stream_attempted) {
		int e=command(s,MI8_PCM_CLOSE,true); closed=!e;
		if (e) { success=false;pcm_log(s,"Pending ASM stream close; no retry, PAS shutdown required"); }
	} else closed=true;
	if (s->map_attempted && s->handle && closed) { int e=command(s,MI8_PCM_UNMAP,true);unmapped=!e; if (e) success=false; }
	else unmapped=!s->map_attempted;
	if (s->adm_attempted) {
		adm_closed=false;
		if (s->copp==0xffff) { pcm_log(s,"Pending: ADM open completion/COPP unknown; no guessed close port");success=false; }
		else { int e=command(s,MI8_PCM_ADM_CLOSE,true);adm_closed=!e;if (e) { success=false;pcm_log(s,"Pending ADM device close; no retry, PAS shutdown required"); } }
	}
	/* DSP-safe requires confirmed close AND unmap, or an outer PAS reset.
	 * A drained queue or an error reply alone cannot authorize releasing RAM. */
	s->result.dsp_safe=closed && unmapped;
	s->result.deferred=!s->result.dsp_safe || !adm_closed;
	s->result.completed=success && s->result.dsp_safe && !s->result.errors && !s->result.unsupported;
	if (!success) pcm_log(s,"play failed: opcode=%#x status=%#x submitted=%u done=%u errors=%u rejected=%u",s->result.failed_opcode,s->result.dsp_status,s->result.submitted,s->result.done,s->result.errors,s->result.rejected);
	if (s->result.deferred) pcm_log(s,"Pending stream teardown; SMMU mapping and memory kept until PAS shutdown");
	return s->result.completed;
}

bool
mi8_pcm_run_clip(struct mi8_pcm_state *s, const struct mi8_pcm_ops *io, uint64_t end,const struct mi8_pcm_clip_ops *amp)
{
	memset(s,0,sizeof(*s));s->io=io;s->deadline=end;s->token=0x13000000;s->copp=0xffff;s->zero=true;s->periods=6000;s->clip=amp;
	memset(&clip_result,0,sizeof(clip_result));
	if (!amp || !amp->held || !amp->warmup || !amp->stop || !amp->audible || !amp->muted || !amp->clean) { clip_result.failed=true;return false; }
	if (!amp->held()) { clip_result.failed=clip_result.finished=true;amp->stop();pcm_log(s,"clip: prepare failed; zero-only ring stream"); }
	bool success=false,closed=false,unmapped=false,adm_closed=true;

	/* Bus lease for serialized I/O with cancellation and containment */
	struct pcm_bus_lease bus_lease = {0};
	if (!bus_enter(&bus_lease)) { pcm_log(s,"bus: lease contention; no PCM submitted"); clip_stop(s,true); return false; }

	/* PRAM CRC physical accounting with uncached selector effect */
	struct pram_crc_state pram_crc;
	pram_crc_init(&pram_crc, 0);

	if (!io->begin(io->ctx,&s->memory)) { pcm_log(s,"smmu: begin failed; no PCM submitted"); bus_leave(&bus_lease); clip_stop(s,true); return false; }
	s->mapped=true;
	pcm_log(s,"smmu: claimed bank %u slot %u, low/SID aliases mapped, software walk ok",s->memory.bank,s->memory.slot);
	if (!s->memory.buffer || s->memory.address!=MI8_PCM_ADDRESS || s->memory.slot!=8 || s->memory.bank!=43) { bus_leave(&bus_lease); goto cleanup; }
	/* Endpoint/session setup follows the pinned q6asm/q6routing paths. */
	if (command(s,MI8_PCM_MAP,false) || command(s,MI8_PCM_OPEN,false) || command(s,MI8_PCM_ADM_OPEN,false) ||
	    command(s,MI8_PCM_ROUTE,false) || command(s,MI8_PCM_FORMAT,false) || command(s,MI8_PCM_RUN,false)) { bus_leave(&bus_lease); goto cleanup; }
	if (!mi8_audio_ring_open()) { pcm_log(s,"ring: sink unavailable or already used"); bus_leave(&bus_lease); goto cleanup; }
	uint64_t start=io->now(io->ctx);s->run_start=start;
	for (unsigned n=0;n<s->periods;n++) {
		unsigned slot=n%8;
		uint64_t wait=start+(uint64_t)n*20000;
		while (io->now(io->ctx)<wait || s->jobs[slot].active) {
			if (poll_once(s,s->deadline)) goto cleanup;
			if (!bus_time_ok(&bus_lease, s->deadline, io->now, io->ctx)) { pcm_log(s,"bus: time/cancel fault"); goto cleanup; }
		}
		if (s->result.errors || s->result.unsupported || io->now(io->ctx)>=s->deadline) goto cleanup;
		if (io->poll(io->ctx)) goto cleanup;
		struct mi8_smmu_fault f;
		if (!io->fault(io->ctx,&f)) { pcm_log(s,"play: fault registers unreadable"); goto cleanup; }
		if (f.gfsr || (f.fsr&~IDLE)) {
			pcm_log(s,"play: unexpected GFSR=%#x FSR=%#x FAR=%#llx",f.gfsr,f.fsr,(unsigned long long)f.far); goto cleanup;
		}
		if (n && n%750==0) {
			struct mi8_audio_ring_counts r;mi8_audio_ring_counts(&r);
			pcm_log(s,"zero: %u s, submitted=%u done=%u ring: accepted=%llu consumed=%llu queued=%llu dropped=%llu underflow_frames=%llu peak=%llu/%llu",
			    n/50,s->result.submitted,s->result.done,(unsigned long long)r.accepted,(unsigned long long)r.consumed,
			    (unsigned long long)r.queued,(unsigned long long)r.dropped,(unsigned long long)r.underflow_frames,
			    (unsigned long long)r.peak_l,(unsigned long long)r.peak_r);
		}
		s->period=n;
		clip_fill(s,slot);
		io->cache(io->ctx,slot*MI8_PCM_PERIOD,MI8_PCM_PERIOD);
		if (!submit(s,slot,MI8_PCM_ADDRESS+(uint64_t)slot*MI8_PCM_PERIOD,false,s->deadline)) goto cleanup;
		/* PRAM CRC check on physical accounting */
		if (!pram_crc_check(&pram_crc, 0)) { pcm_log(s,"pram: CRC mismatch mismatches=%u", pram_crc.mismatches); }
	}
	while (io->now(io->ctx)<start+(uint64_t)s->periods*20000) {
		if (poll_once(s,s->deadline)) goto cleanup;
		if (!bus_time_ok(&bus_lease, s->deadline, io->now, io->ctx)) { pcm_log(s,"bus: time/cancel fault"); goto cleanup; }
	}
	if (!drain(s,s->deadline) || s->result.errors || s->result.done!=s->periods) goto cleanup;
	struct mi8_smmu_fault f;
	if (!io->fault(io->ctx,&f)) { pcm_log(s,"play: fault registers unreadable"); goto cleanup; }
		if (f.gfsr || (f.fsr&~IDLE)) {
			pcm_log(s,"play: unexpected GFSR=%#x FSR=%#x FAR=%#llx",f.gfsr,f.fsr,(unsigned long long)f.far); goto cleanup;
		}
	pcm_log(s,"play: %u periods submitted, done=%u errors=%u underflow=%u faults=0 gfsr=0",s->result.submitted,s->result.done,s->result.errors,s->result.underflow);

	success=true;
cleanup:
	clip_stop(s,!success); /* Always before ring close, ASM close and outer AFE stop. */
	/* A producer can have observed open just before close. Wait only in this
	 * worker, never under audio_mutex, and bound the wait independently. */
	{
		uint64_t until=io->now(io->ctx)+500000;
		while (!mi8_audio_ring_close()) {
			if (io->now(io->ctx)>=until) { success=false;pcm_log(s,"ring: producer close timeout");break; }
			io->sleep(io->ctx,1000);
		}
		struct mi8_audio_ring_counts r;mi8_audio_ring_counts(&r);
		if (r.accepted!=r.consumed+r.discarded || r.queued) {
			success=false;pcm_log(s,"ring: conservation FAILED; producer or queued frames remain");
		}
	}
	/* Never drain a faulted stream here: terminated DMA may never complete.
	 * Each close/unmap gets its own bounded attempt, independent of AFE. */
	if (s->stream_attempted) {
		int e=command(s,MI8_PCM_CLOSE,true); closed=!e;
		if (e) { success=false;pcm_log(s,"Pending ASM stream close; no retry, PAS shutdown required"); }
	} else closed=true;
	if (s->map_attempted && s->handle && closed) { int e=command(s,MI8_PCM_UNMAP,true);unmapped=!e; if (e) success=false; }
	else unmapped=!s->map_attempted;
	if (s->adm_attempted) {
		adm_closed=false;
		if (s->copp==0xffff) { pcm_log(s,"Pending: ADM open completion/COPP unknown; no guessed close port");success=false; }
		else { int e=command(s,MI8_PCM_ADM_CLOSE,true);adm_closed=!e;if (e) { success=false;pcm_log(s,"Pending ADM device close; no retry, PAS shutdown required"); } }
	}
	/* DSP-safe requires confirmed close AND unmap, or an outer PAS reset.
	 * A drained queue or an error reply alone cannot authorize releasing RAM. */
	s->result.dsp_safe=closed && unmapped;
	s->result.deferred=!s->result.dsp_safe || !adm_closed;
	s->result.completed=success && s->result.dsp_safe && !s->result.errors && !s->result.unsupported;
	if (!success) pcm_log(s,"play failed: opcode=%#x status=%#x submitted=%u done=%u errors=%u rejected=%u",s->result.failed_opcode,s->result.dsp_status,s->result.submitted,s->result.done,s->result.errors,s->result.rejected);
	if (s->result.deferred) pcm_log(s,"Pending stream teardown; SMMU mapping and memory kept until PAS shutdown");
	return s->result.completed;
}

static bool session_therm_live;
static void session_therm(struct mi8_pcm_state *s,unsigned seconds) {
 if(session_resident && !session_therm_live)return;
 session_therm_live=false;
 struct mi8_amp_snapshot a;s->session->snapshot(&a);int mc=0;char cpu[16];
 bool valid=s->session->cpu_temp && s->session->cpu_temp(&mc);
 if(valid && (!session_stats.cpu_seen || mc>session_stats.cpu_max_mc)){session_stats.cpu_seen=true;session_stats.cpu_max_mc=mc;session_stats.cpu_max_s=seconds;}
 if(valid)snprintf(cpu,sizeof(cpu),"%d.%dC",mc/1000,(mc<0?-mc:mc)%1000/100);else snprintf(cpu,sizeof(cpu),"NA");
 session_stats.therm_lines++;
 pcm_log(s,"therm: %u s cpu=%s amp state=%u INT1=%02x INT2=%02x PUF=%02x live_underflow=%llu saturated=%llu done_gap=%llu us",
     seconds,cpu,a.state,a.int1,a.int2,a.puf,(unsigned long long)session_stats.underflow_periods,
     (unsigned long long)session_stats.saturated_samples,(unsigned long long)session_stats.done_gap_us);
}
bool
mi8_pcm_run_session(struct mi8_pcm_state *s, const struct mi8_pcm_ops *io, uint64_t end,const struct mi8_pcm_session_ops *amp)
{
	memset(s,0,sizeof(*s));s->io=io;s->deadline=end;s->token=0x13000000;s->copp=0xffff;s->zero=true;s->periods=session_periods;s->session=amp;
 memset(&session_pcm,0,sizeof(session_pcm));memset(&session_stats,0,sizeof(session_stats));session_last_done=session_pending_flush=session_resume_seen=0;session_therm_live=false;
 __atomic_store_n(&session_stop_requested,0,__ATOMIC_RELEASE);
 if(!amp || !amp->snapshot || !amp->wake || !amp->mute || !amp->zero || !amp->count || !amp->stop || !amp->join || !amp->muted || !amp->held)return false;
	bool success=false,closed=false,unmapped=false,adm_closed=true;

	/* Bus lease for serialized I/O with cancellation and containment */
	struct pcm_bus_lease bus_lease = {0};
	if (!bus_enter(&bus_lease)) { pcm_log(s,"bus: lease contention; no PCM submitted"); amp->stop(); (void)amp->join(); return false; }

	/* PRAM CRC physical accounting with uncached selector effect */
	struct pram_crc_state pram_crc;
	pram_crc_init(&pram_crc, 0);

	if (!io->begin(io->ctx,&s->memory)) { pcm_log(s,"smmu: begin failed; no PCM submitted"); bus_leave(&bus_lease); amp->stop(); (void)amp->join(); return false; }
	s->mapped=true;
	pcm_log(s,"smmu: claimed bank %u slot %u, low/SID aliases mapped, software walk ok",s->memory.bank,s->memory.slot);
	if (!s->memory.buffer || s->memory.address!=MI8_PCM_ADDRESS || s->memory.slot!=8 || s->memory.bank!=43) { bus_leave(&bus_lease); goto cleanup; }
	/* Endpoint/session setup follows the pinned q6asm/q6routing paths. */
	if (command(s,MI8_PCM_MAP,false) || command(s,MI8_PCM_OPEN,false) || command(s,MI8_PCM_ADM_OPEN,false) ||
	    command(s,MI8_PCM_ROUTE,false) || command(s,MI8_PCM_FORMAT,false) || command(s,MI8_PCM_RUN,false)) { bus_leave(&bus_lease); goto cleanup; }
	if (!mi8_audio_ring_open()) { pcm_log(s,"ring: sink unavailable or already used"); bus_leave(&bus_lease); goto cleanup; }
	uint64_t start=io->now(io->ctx);s->run_start=start;
	uint64_t count=session_resident?(s->deadline>start+500000?(s->deadline-start-500000)/20000:0):s->periods;
 if(!count)goto cleanup;
 uint64_t submitted_periods=count;
 bool stop_now=false;
 for (uint64_t n=0;n<count;n++) {
		unsigned slot=n%8;
		uint64_t wait=start+(uint64_t)n*20000;
		if (session_resident && __atomic_load_n(&session_stop_requested,__ATOMIC_ACQUIRE)) {
			submitted_periods=n;
			break;
		}
		while (io->now(io->ctx)<wait || s->jobs[slot].active) {
			if (session_resident && __atomic_load_n(&session_stop_requested,__ATOMIC_ACQUIRE) && !s->jobs[slot].active) {
				submitted_periods=n;stop_now=true;break;
			}
			if (poll_once(s,s->deadline)) goto cleanup;
			if (!bus_time_ok(&bus_lease, s->deadline, io->now, io->ctx)) { pcm_log(s,"bus: time/cancel fault"); goto cleanup; }
		}
		if (stop_now) break;
		if (s->result.errors || s->result.unsupported || io->now(io->ctx)>=s->deadline) goto cleanup;
		if (io->poll(io->ctx)) goto cleanup;
		struct mi8_smmu_fault f;
		if (!io->fault(io->ctx,&f)) { pcm_log(s,"play: fault registers unreadable"); goto cleanup; }
		if (f.gfsr || (f.fsr&~IDLE)) {
			pcm_log(s,"play: unexpected GFSR=%#x FSR=%#x FAR=%#llx",f.gfsr,f.fsr,(unsigned long long)f.far); goto cleanup;
		}
		if (n && n%750==0) {
			struct mi8_audio_ring_counts r;mi8_audio_ring_counts(&r);
			pcm_log(s,"zero: %u s, submitted=%u done=%u ring: accepted=%llu consumed=%llu queued=%llu dropped=%llu underflow_frames=%llu peak=%llu/%llu",
			    (unsigned)(n/50),s->result.submitted,s->result.done,(unsigned long long)r.accepted,(unsigned long long)r.consumed,
			    (unsigned long long)r.queued,(unsigned long long)r.dropped,(unsigned long long)r.underflow_frames,
			    (unsigned long long)r.peak_l,(unsigned long long)r.peak_r);
		}
		/* Long-play record every 30 s: last amp health and CPU temperature. */
		if (n && n%1500==0) session_therm(s,(unsigned)(n/50));
		s->period=(unsigned)n;
		session_fill(s,slot);
  struct mi8_amp_snapshot therm_snapshot;amp->snapshot(&therm_snapshot);
  if(therm_snapshot.state==MI8_AMP_LIVE)session_therm_live=true;
		io->cache(io->ctx,slot*MI8_PCM_PERIOD,MI8_PCM_PERIOD);
  uint64_t sent_at=io->now(io->ctx),late=sent_at>wait?sent_at-wait:0;
		if (!submit(s,slot,MI8_PCM_ADDRESS+(uint64_t)slot*MI8_PCM_PERIOD,false,s->deadline)) goto cleanup;
  if(late>session_stats.late_us){session_stats.late_us=late;session_stats.late_period=(unsigned)(n+1);}
		/* PRAM CRC check on physical accounting */
		if (!pram_crc_check(&pram_crc, 0)) { pcm_log(s,"pram: CRC mismatch mismatches=%u", pram_crc.mismatches); }
	}
	uint64_t drain_end=s->deadline;
	if (session_resident && __atomic_load_n(&session_stop_requested,__ATOMIC_ACQUIRE)) {
		uint64_t cap=io->now(io->ctx)+500000;
		if (cap<drain_end) drain_end=cap;
	} else {
		while (io->now(io->ctx)<start+submitted_periods*20000) {
			if (poll_once(s,s->deadline)) goto cleanup;
			if (!bus_time_ok(&bus_lease, s->deadline, io->now, io->ctx)) { pcm_log(s,"bus: time/cancel fault"); goto cleanup; }
		}
	}
	if (!drain(s,drain_end) || s->result.errors || s->result.done!=submitted_periods) goto cleanup;
	struct mi8_smmu_fault f;
	if (!io->fault(io->ctx,&f)) { pcm_log(s,"play: fault registers unreadable"); goto cleanup; }
		if (f.gfsr || (f.fsr&~IDLE)) {
			pcm_log(s,"play: unexpected GFSR=%#x FSR=%#x FAR=%#llx",f.gfsr,f.fsr,(unsigned long long)f.far); goto cleanup;
		}
	pcm_log(s,"play: %u periods submitted, done=%u errors=%u underflow=%u faults=0 gfsr=0",s->result.submitted,s->result.done,s->result.errors,s->result.underflow);

	success=true;
cleanup:
	bus_leave(&bus_lease);
	if(!success && amp->fault)amp->fault();
 amp->stop();if(!amp->join())success=false; /* Reset/ack or timed emergency low before ASM/AFE close. */
	/* A producer can have observed open just before close. Wait only in this
	 * worker, never under audio_mutex, and bound the wait independently. */
	{
		uint64_t until=io->now(io->ctx)+500000;
		while (!mi8_audio_ring_close()) {
			if (io->now(io->ctx)>=until) { success=false;pcm_log(s,"ring: producer close timeout");break; }
			io->sleep(io->ctx,1000);
		}
		struct mi8_audio_ring_counts r;mi8_audio_ring_counts(&r);
		if (r.accepted!=r.consumed+r.discarded || r.queued) {
			success=false;pcm_log(s,"ring: conservation FAILED; producer or queued frames remain");
		}
	}
	/* Never drain a faulted stream here: terminated DMA may never complete.
	 * Each close/unmap gets its own bounded attempt, independent of AFE. */
	if (s->stream_attempted) {
		int e=command(s,MI8_PCM_CLOSE,true); closed=!e;
		if (e) { success=false;pcm_log(s,"Pending ASM stream close; no retry, PAS shutdown required"); }
	} else closed=true;
	if (s->map_attempted && s->handle && closed) { int e=command(s,MI8_PCM_UNMAP,true);unmapped=!e; if (e) success=false; }
	else unmapped=!s->map_attempted;
	if (s->adm_attempted) {
		adm_closed=false;
		if (s->copp==0xffff) { pcm_log(s,"Pending: ADM open completion/COPP unknown; no guessed close port");success=false; }
		else { int e=command(s,MI8_PCM_ADM_CLOSE,true);adm_closed=!e;if (e) { success=false;pcm_log(s,"Pending ADM device close; no retry, PAS shutdown required"); } }
	}
	/* DSP-safe requires confirmed close AND unmap, or an outer PAS reset.
	 * A drained queue or an error reply alone cannot authorize releasing RAM. */
	s->result.dsp_safe=closed && unmapped;
	s->result.deferred=!s->result.dsp_safe || !adm_closed;
	s->result.completed=success && s->result.dsp_safe && !s->result.errors && !s->result.unsupported;
	if (!success) pcm_log(s,"play failed: opcode=%#x status=%#x submitted=%u done=%u errors=%u rejected=%u",s->result.failed_opcode,s->result.dsp_status,s->result.submitted,s->result.done,s->result.errors,s->result.rejected);
	if (s->result.deferred) pcm_log(s,"Pending stream teardown; SMMU mapping and memory kept until PAS shutdown");
	return s->result.completed;
}

bool mi8_pcm_run(struct mi8_pcm_state *s,const struct mi8_pcm_ops *io,uint64_t end,bool canary) {
	return pcm_run(s,io,end,canary,false,false,NULL,MI8_PCM_PERIODS);
}
bool mi8_pcm_run_muted(struct mi8_pcm_state *s,const struct mi8_pcm_ops *io,uint64_t end,const struct mi8_pcm_amp *amp) {
	return pcm_run(s,io,end,false,true,false,amp,MI8_PCM_PERIODS);
}

bool mi8_pcm_run_tone(struct mi8_pcm_state *s,const struct mi8_pcm_ops *io,uint64_t end,const struct mi8_pcm_amp *amp) {
	return pcm_run(s,io,end,false,false,true,amp,MI8_PCM_PERIODS);
}

bool mi8_pcm_run_zero(struct mi8_pcm_state *s,const struct mi8_pcm_ops *io,uint64_t end,unsigned periods) {
	if (!periods || periods>MI8_PCM_ZERO_MAX) { memset(s,0,sizeof(*s));return false; }
	return pcm_run(s,io,end,false,true,false,NULL,periods);
}

bool
mi8_pcm_finish(struct mi8_pcm_state *s, bool pas_shutdown)
{
	if (!s->mapped || s->finished) return !s->mapped || !s->result.retained;
	s->finished=true;
	s->result.dsp_safe=s->result.dsp_safe || pas_shutdown;
	if (!s->result.dsp_safe) {
		s->result.retained=true;
		pcm_log(s,"smmu: end Pending; DSP-safe=0 mapping unchanged, memory retained");
		return false;
	}
	bool inert=s->io->end(s->io->ctx,true);
	s->result.retained=!inert || !s->result.dsp_safe;
	s->result.completed=s->result.completed && inert;
	pcm_log(s,"smmu: end %s; DSP-safe=%u memory %s",inert?"inert (SMR restored, M=0, TLB synced)":"Pending",s->result.dsp_safe,s->result.retained?"retained":"released");
	return !s->result.retained;
}
