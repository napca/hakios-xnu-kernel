#!/usr/bin/env python3
"""Production MSS ownership/rail/QMP reclaim result handling; host-only."""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = Path(os.environ.get('RPROC_SOURCE', root / 'drivers/board/mi8_rproc.c')).read_text()
body = source[source.index('static bool __attribute__((noinline))\nmss_finish_reclaim'):source.index('static void\nmss_w2e(bool load)')]
code = r'''
#include <assert.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#define VMID_HLOS 3
#define MBA_MEMORY 0x96900000u
#define MBA_SIZE 0x200000u
#define MPSS_MEMORY 0x8e400000u
#define MPSS_SIZE 0x7800000u
struct mss_runtime {bool active,released,rails;uint64_t mba_owners,mpss_owners;};
static unsigned assigns,rails,qmps,gccs,cases,fail_at,wrong_at;
static bool rail_ok,qmp_ok;
static void announce(int n,const char *s) {assert(n==5 && s);}
static void say(const char *fmt,...) {(void)fmt;}
static bool assign_mem(const char *s,uint32_t p,uint32_t n,uint64_t *owners,bool local,bool remote) {
 assert(s && local && !remote && ((p==MBA_MEMORY && n==MBA_SIZE)||(p==MPSS_MEMORY && n==MPSS_SIZE)));
 assigns++;if(assigns==fail_at)return false;
 if(assigns!=wrong_at)*owners=1ull<<VMID_HLOS;
 return true;
}
static bool rpmh_level_pos(const char *s,unsigned n) {assert(!strcmp(s,"mss.lvl") && !n);rails++;return rail_ok;}
static bool qmp_send(const char *s) {assert(strstr(s,"modem") && strstr(s,"off"));qmps++;return qmp_ok;}
static void gcc_show(void) {gccs++;}
@BODY@
static struct mss_runtime rt;
static void reset(void) {
 rt=(struct mss_runtime){.active=true,.rails=true,.mba_owners=32768,.mpss_owners=32768};
 assigns=rails=qmps=gccs=fail_at=wrong_at=0;rail_ok=qmp_ok=true;
}
int main(void) {
 reset();rt.released=true;assert(!mss_finish_reclaim(&rt,7,true) && !assigns && !rails && !qmps && !gccs);cases++;
 for(unsigned at=1;at<=2;at++)for(unsigned wrong=0;wrong<2;wrong++) {
  reset();if(wrong)wrong_at=at;else fail_at=at;
  assert(!mss_finish_reclaim(&rt,7,true) && assigns==at && !rails && !qmps && !gccs && rt.active && rt.rails);
  assert((at==1?rt.mba_owners:rt.mpss_owners)==32768);cases++;
 }
 reset();assert(!mss_finish_reclaim(&rt,6,true) && assigns==2 && !rails && !qmps && !gccs && rt.rails);cases++;
 reset();rail_ok=false;assert(!mss_finish_reclaim(&rt,7,true) && rails==1 && !qmps && gccs==1 && rt.rails);cases++;
 rail_ok=true;assert(mss_finish_reclaim(&rt,7,false) && assigns==2 && rails==2 && qmps==1 && !rt.rails);cases++;
 reset();qmp_ok=false;assert(!mss_finish_reclaim(&rt,7,false) && assigns==2 && rails==1 && qmps==1 && !rt.rails);cases++;
 qmp_ok=true;assert(mss_finish_reclaim(&rt,7,false) && assigns==2 && rails==1 && qmps==2);cases++;
 reset();rt.mba_owners=rt.mpss_owners=1ull<<VMID_HLOS;rt.rails=false;
 assert(mss_finish_reclaim(&rt,7,false) && !assigns && !rails && qmps==1);cases++;
 reset();assert(mss_finish_reclaim(&rt,7,true) && assigns==2 && rails==1 && qmps==1 && gccs==1 && !rt.rails);cases++;
 printf("SDM845 MSS reclaim status/retention: %u scenarios PASS\n",cases);
}
'''.replace('@BODY@', body)
with tempfile.TemporaryDirectory(prefix='mi8-mss-reclaim-', dir='/tmp') as directory:
    work = Path(directory)
    (work / 'test.c').write_text(code)
    for mode in ('normal', 'sanitized'):
        flags = [] if mode == 'normal' else ['-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-fno-omit-frame-pointer']
        binary = work / mode
        subprocess.run([os.environ.get('CC', 'clang'), '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-O1', *flags,
                        str(work / 'test.c'), '-o', str(binary)], check=True)
        subprocess.run([str(binary)], check=True, env=dict(os.environ, ASAN_OPTIONS='detect_leaks=1:halt_on_error=1', UBSAN_OPTIONS='halt_on_error=1'))
