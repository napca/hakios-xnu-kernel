#!/usr/bin/env python3
"""Production WLFW MSA exact-region ownership callback; host-only."""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = Path(os.environ.get('RPROC_SOURCE', root / 'drivers/board/mi8_rproc.c')).read_text()
body = source[source.index('#define VMID_WLAN '):source.index('/* The board data file')]
cleanup = source[source.index('\tif (wl_done && modem_wl != NULL)'):source.index('\textern void mi8_bt_stop', source.index('rproc_stop_mss_and_wlan(void)'))]
code = r'''
#include <assert.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include "workbench/peripheral_fixture.h"
#define __unused __attribute__((unused))
#define VMID_HLOS 3
#define VMID_MSS_MSA 15
static bool admitted, rproc_stopping, fail, wrong;
static unsigned assigns,cases;
static uint64_t extent;
static void *modem_wl;
static int destroy_result;
static unsigned destroys;
static int mi8_wlfw_destroy(void *p) { assert(p==(void *)1);destroys++;return destroy_result; }
static const uint64_t base=0x8e300000;
static const struct hakios_board *selected=&passive_snoc_board;
const struct hakios_board *hakios_board(void) { return selected; }
static bool startup(const struct hakios_board *b) { (void)b;return admitted; }
#define hakios_wcn3990_startup_ready startup
static uint64_t mi8_wlan_msa_phys(void) { return base; }
static uint64_t mi8_wlan_msa_size(void) { return extent; }
static void say(const char *fmt,...) { (void)fmt; }
static bool assign_owners(const char *name,uint32_t p,uint32_t n,uint64_t *owners,uint64_t next) {
 assert(!strcmp(name,"wlfw-msa") && p>=base && n && p-base+n<=extent);assigns++;
 if(fail)return false;
 if(!wrong)*owners=next;
 return true;
}
@BODY@
static void cleanup_client(bool wl_done) {
@CLEANUP@
}
static void reset(void) {
 memset(wl_msa_owner,0,sizeof(wl_msa_owner));admitted=true;rproc_stopping=fail=wrong=false;
 assigns=0;extent=0x100000;
}
static void invalid(uint64_t p,uint32_t n) {
 assert(wl_msa_assign(NULL,p,n,false,true)==EINVAL && !assigns);
 for(unsigned i=0;i<4;i++) assert(!wl_msa_owner[i].physical);
 cases++;
}
int main(void) {
 reset();admitted=false;assert(wl_msa_assign(NULL,UINT64_MAX,UINT32_MAX,false,true)==ENXIO && !assigns);cases++;
 reset();invalid(base,0);invalid(base+1,4096);invalid(base,4095);invalid(base-4096,4096);
 invalid(base+extent,4096);invalid(base+extent-4096,8192);invalid(UINT64_MAX-4095,4096);invalid(1ull<<32,4096);
 reset();extent=UINT64_MAX;invalid(0xfffff000,8192);
 for(unsigned secure=0;secure<2;secure++) {
  reset();assert(!wl_msa_assign(NULL,base,4096,secure,true));
  uint64_t target=(1ull<<VMID_MSS_MSA)|(1ull<<VMID_WLAN)|(secure?0:1ull<<VMID_WLAN_CE);
  assert(assigns==1 && wl_msa_owner[0].owners==target && wl_msa_owner[0].size==4096 && wl_msa_owner[0].secure==(bool)secure);
  assert(!wl_msa_assign(NULL,base,4096,secure,false) && wl_msa_owner[0].owners==(1ull<<VMID_HLOS));cases++;
 }
 reset();assert(wl_msa_assign(NULL,base,4096,false,false)==ENOENT && !assigns);cases++;
 reset();assert(!wl_msa_assign(NULL,base,8192,false,true));
 assert(wl_msa_assign(NULL,base,4096,false,false)==EINVAL && assigns==1);cases++;
 assert(wl_msa_assign(NULL,base,8192,true,false)==EINVAL && assigns==1);cases++;
 assert(wl_msa_assign(NULL,base+4096,4096,false,true)==EINVAL && assigns==1);cases++;
 assert(wl_msa_assign(NULL,base-4096,8192,false,true)==EINVAL && assigns==1);cases++;
 reset();for(unsigned i=0;i<4;i++) assert(!wl_msa_assign(NULL,base+i*4096,4096,false,true));
 assert(wl_msa_assign(NULL,base+4*4096,4096,false,true)==ENOSPC && assigns==4);cases++;
 reset();assert(!wl_msa_assign(NULL,base,4096,false,true));rproc_stopping=true;
 uint64_t previous=wl_msa_owner[0].owners;
 assert(wl_msa_assign(NULL,base,4096,false,false)==EBUSY && assigns==1 && wl_msa_owner[0].owners==previous);cases++;
 assert(wl_msa_assign(NULL,base+4096,4096,false,true)==EBUSY && assigns==1 && !wl_msa_owner[1].physical);cases++;
 for(unsigned bad=0;bad<2;bad++) {
  reset();fail=!bad;wrong=bad;assert(wl_msa_assign(NULL,base,4096,false,true)==EIO);
  assert(wl_msa_owner[0].physical==base && wl_msa_owner[0].owners==(1ull<<VMID_HLOS));
  fail=wrong=false;assert(!wl_msa_assign(NULL,base,4096,false,true) && assigns==2);cases++;
 }
 modem_wl=(void *)1;destroys=0;destroy_result=-EBUSY;cleanup_client(true);
 assert(modem_wl==(void *)1 && destroys==1);cases++;
 cleanup_client(false);assert(modem_wl==(void *)1 && destroys==1);cases++;
 destroy_result=0;cleanup_client(true);assert(!modem_wl && destroys==2);cases++;
 printf("WLFW MSA exact-region ownership: %u scenarios PASS\n",cases);
}
'''.replace('@BODY@', body).replace('@CLEANUP@', cleanup)
with tempfile.TemporaryDirectory(prefix='mi8-msa-owner-', dir='/tmp') as directory:
    work = Path(directory)
    (work / 'test.c').write_text(code)
    for mode in ('normal', 'sanitized'):
        flags = [] if mode == 'normal' else ['-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-fno-omit-frame-pointer']
        binary = work / mode
        subprocess.run([os.environ.get('CC', 'clang'), '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-O1', *flags,
                        '-I'+str(root), '-I'+str(root/'drivers'), str(work / 'test.c'), '-o', str(binary)], check=True)
        subprocess.run([str(binary)], check=True, env=dict(os.environ, ASAN_OPTIONS='detect_leaks=1:halt_on_error=1', UBSAN_OPTIONS='halt_on_error=1'))
