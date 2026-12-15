#!/usr/bin/env python3
"""Production MSS halt/reset/clock retention sequence, no MMIO or phone access."""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = Path(os.environ.get('RPROC_SOURCE', root / 'drivers/board/mi8_rproc.c')).read_text()
port = source[source.index('static bool\nhalt_port('):source.index('#define MBA_META_OFFSET')]
body = source[source.index('struct mss_runtime {'):source.index('static bool __attribute__((noinline))\nmss_finish_reclaim')]
body = body.replace('static struct mss_runtime mss_kept;', '')
guard_start = source.index('\n\tif ', source.index('static void\nmss_w2e(bool load)'))
guard = source[guard_start:source.index('\tmemset(&mss_kept', guard_start)]
failure_start = source.index('\tif (!mss_halt_and_clocks_off(&mss_kept))', source.index('static void\nmss_w2e(bool load)'))
failure = source[failure_start:source.index('\tif (back < 6)', failure_start)]
code = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef uintptr_t vm_offset_t;
#define MSS_CLOCKS 8
#define NSEC_PER_MSEC 1000000
static unsigned halts,resets,clocks,delays,cases,fail_mask;
static bool state_expected;
static void announce(int step,const char *s) { assert(step==5 && s); }
static void say(const char *fmt,...) { (void)fmt; }
static unsigned polls,ack_at,requests,idle_reads;
static bool requested,already,idle_during,idle_after;
static void delay_for_interval(unsigned n,unsigned scale) {
 assert(scale==NSEC_PER_MSEC);
 if(n==1){assert(requested);polls++;}else{assert(n==500);delays++;}
}
static uint32_t rd(vm_offset_t p) {
 if(p==0x104){assert(requested);return polls>=ack_at;}
 assert(p==0x108);idle_reads++;
 return !requests?already:requested?idle_during:idle_after;
}
static void wr(vm_offset_t p,uint32_t v) {
 assert(p==0x100 && v==!requested);requested=v;requests++;
}
@PORT@
static bool mock_halt_port(const char *s,vm_offset_t p) {
 static const unsigned offset[]={0x3000,0x5000,0x4000};
 assert(s && halts<3 && p==0x10000+offset[halts]);return !(fail_mask & (1u<<halts++));
}
static void mss_reset_assert(vm_offset_t p,vm_offset_t r) { assert(p==1 && r==2 && halts==3 && !fail_mask);resets++; }
static void mss_clocks_off(unsigned first,unsigned last,bool *turned) {
 static const unsigned lo[]={1,3,0},hi[]={3,MSS_CLOCKS,1};
 assert(clocks<3 && first==lo[clocks] && last==hi[clocks]);
 assert(!state_expected || resets==1);clocks++;
 for(unsigned i=first;i<last;i++)turned[i]=false;
}
#define halt_port mock_halt_port
@BODY@
#undef halt_port
static struct mss_runtime mss_kept;
static unsigned restarts;
static void restart_guard(void) {
@GUARD@
 restarts++;
}
static void failure_record(void) {
@FAILURE@
}
static void reset(bool released) {
 halts=resets=clocks=delays=fail_mask=0;state_expected=released;
 memset(&mss_kept,0,sizeof(mss_kept));mss_kept.released=released;
 mss_kept.pdc=1;mss_kept.restart=2;mss_kept.tcsr=0x10000;
 mss_kept.mba_owners=8;mss_kept.mpss_owners=32768;mss_kept.rails=true;
 for(unsigned i=0;i<MSS_CLOCKS;i++)mss_kept.turned[i]=true;
}
int main(void) {
 already=true;assert(halt_port("idle",0x100) && !requests && !polls);cases++;
 already=false;
 for(unsigned ack=0;ack<3;ack++)for(unsigned idle=0;idle<4;idle++) {
  requests=polls=idle_reads=0;ack_at=ack==0?0:ack==1?999:1000;
  idle_during=idle&1;idle_after=idle&2;
  assert(halt_port("requested",0x100)==(ack<2 && idle==3));
  assert(!requested && requests==2 && polls==ack_at && idle_reads==3);cases++;
 }
 for(unsigned mask=1;mask<8;mask++) {
  reset(true);fail_mask=mask;struct mss_runtime before=mss_kept;
  assert(!mss_halt_and_clocks_off(&mss_kept) && halts==3 && !resets && !clocks && delays==1);
  assert(!memcmp(&before,&mss_kept,sizeof(before)));cases++;
 }
 reset(true);assert(mss_halt_and_clocks_off(&mss_kept) && halts==3 && resets==1 && clocks==3 && !mss_kept.released);
 for(unsigned i=0;i<MSS_CLOCKS;i++)assert(!mss_kept.turned[i]);
 assert(mss_kept.mba_owners==8 && mss_kept.mpss_owners==32768 && mss_kept.rails);cases++;
 reset(false);assert(mss_halt_and_clocks_off(&mss_kept) && !halts && !resets && clocks==3 && !delays);cases++;
 reset(true);fail_mask=1;failure_record();assert(mss_kept.active && mss_kept.released && !clocks && !resets);cases++;
 restarts=0;restart_guard();assert(!restarts && mss_kept.active);cases++;
 fail_mask=0;halts=delays=0;assert(mss_halt_and_clocks_off(&mss_kept) && halts==3 && resets==1 && clocks==3);cases++;
 mss_kept.active=false;restart_guard();assert(restarts==1);cases++;
 printf("SDM845 MSS halt/reset/clock retention: %u scenarios PASS\n",cases);
}
'''.replace('@PORT@', port).replace('@BODY@', body).replace('@GUARD@', guard).replace('@FAILURE@', failure)
with tempfile.TemporaryDirectory(prefix='mi8-mss-halt-', dir='/tmp') as directory:
    work = Path(directory)
    (work / 'test.c').write_text(code)
    for mode in ('normal', 'sanitized'):
        flags = [] if mode == 'normal' else ['-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-fno-omit-frame-pointer']
        binary = work / mode
        subprocess.run([os.environ.get('CC', 'clang'), '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-O1', *flags,
                        str(work / 'test.c'), '-o', str(binary)], check=True)
        subprocess.run([str(binary)], check=True, env=dict(os.environ, ASAN_OPTIONS='detect_leaks=1:halt_on_error=1', UBSAN_OPTIONS='halt_on_error=1'))
