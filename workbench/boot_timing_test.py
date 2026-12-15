#!/usr/bin/env python3
"""Execute production CPU timing scopes with deterministic host clocks/log sink."""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / 'graphics/arcturus/runtime/ArcturusEngineCA.m').read_text()
part = source[source.index('/* Bounded CPU startup diagnostics'):source.index('static void\nhm_main_timed_end')]
# dispatch_once's process-lifetime initialization only: plain C host adapter.
# Timing, aggregation, selection, budgets and cleanup code stay production.
assert part.count('dispatch_once(&once, ^{') == part.count('\n\t});') == 1
part = part.replace('dispatch_once(&once, ^{', 'if (!once++) {').replace('\n\t});', '\n\t}')
harness = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include "graphics/arcturus/runtime/boot_timing.h"
typedef unsigned dispatch_once_t;
static const char *args, *process;
static unsigned begins, ends, snapshots, timecalls;
static uint64_t clock_us=100;
static int sysctlbyname(const char *name, void *out, size_t *size, void *in, size_t length) {
 (void)name; (void)in; (void)length;
 assert(strlen(args)<*size); strcpy(out,args); return 0;
}
static const char *getprogname(void) { return process; }
static int pthread_main_np(void) { return 1; }
static uint64_t hm_now_us(void) { timecalls++; return clock_us; }
static void hm_print(const char *format, ...) {
 if(strstr(format,"begin ")) begins++;
 else if(strstr(format,"end ")) ends++;
 else if(strstr(format,"totals ")) snapshots++;
 else abort();
}
@PRODUCTION@
static void early(void) { HM_BOOT_TIMED(renderPipeline); clock_us+=123; return; }
int main(int argc, char **argv) {
 assert(argc==2); int mode=atoi(argv[1]);
 process=mode==2?"cameracaptured":"backboardd";
 args=mode==0?"metal_fps=1":mode==1?"metal_boot_timing=0":"metal_boot_timing=1 metal_fps=0";
 if(mode<=2) {
  early(); assert(timecalls==0 && begins==0 && ends==0 && snapshots==0); return 0;
 }
 if(mode==3) {
  early(); assert(begins==1 && ends==1);
  assert(hm_boot_stats[HM_BOOT_renderPipeline].calls==1 && hm_boot_stats[HM_BOOT_renderPipeline].total==123);
  assert(hm_boot_stats[HM_BOOT_renderPipeline].maximum==123); return 0;
 }
 if(mode==4) {
  for(unsigned i=0;i<10000;i++) early();
  assert(begins==128 && ends==128 && snapshots==0);
  assert(hm_boot_stats[HM_BOOT_renderPipeline].calls==10000);
  assert(hm_boot_stats[HM_BOOT_renderPipeline].total==1230000); return 0;
 }
 if(mode==5) {
  for(unsigned i=0;i<100;i++) {
   struct hm_boot_timed t=hm_boot_timed_begin(HM_BOOT_commit); clock_us+=10000000; hm_boot_timed_end(&t);
  }
  assert(snapshots==12*HM_BOOT_KINDS && begins==100 && ends==100); return 0;
 }
 if(mode==6) {
  for(unsigned i=0;i<1000;i++) {
   struct hm_boot_timed t=hm_boot_timed_begin(HM_BOOT_commit); clock_us++; hm_boot_timed_end(&t);
  }
  assert(snapshots==HM_BOOT_KINDS && begins==128 && ends==128); return 0;
 }
 if(mode==7) {
  struct hm_boot_timed outer=hm_boot_timed_begin(HM_BOOT_renderPipeline); clock_us+=200;
  early(); clock_us+=100; hm_boot_timed_end(&outer);
  assert(begins==2 && ends==2 && hm_boot_stats[HM_BOOT_renderPipeline].calls==2);
  assert(hm_boot_stats[HM_BOOT_renderPipeline].total==546 && hm_boot_stats[HM_BOOT_renderPipeline].maximum==423);
  return 0;
 }
 abort();
}
'''.replace('@PRODUCTION@', part)
with tempfile.TemporaryDirectory(prefix='boot-timing-production-', dir='/tmp') as tmp:
    c = Path(tmp) / 'test.c'; c.write_text(harness)
    for sanitized in (False, True):
        flags = ['-O1', '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-fno-omit-frame-pointer'] if sanitized else ['-O2']
        binary = Path(tmp) / 'test'
        subprocess.run([os.environ.get('CC', 'clang'), '-std=gnu11', '-Wall', '-Wextra', '-Werror',
                        '-pthread', '-I' + str(root), *flags, str(c), '-o', str(binary)], check=True)
        for mode in range(8):
            subprocess.run([str(binary), str(mode)], check=True,
                           env=dict(os.environ, ASAN_OPTIONS='detect_leaks=1:halt_on_error=1', UBSAN_OPTIONS='halt_on_error=1'))
        print('CPU startup timing production scopes: 8 scenarios PASS ' + ('strict ASan/UBSan' if sanitized else 'normal'))
