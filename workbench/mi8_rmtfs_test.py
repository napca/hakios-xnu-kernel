#!/usr/bin/env python3
"""Production RMTFS reservation/mapping/ownership preparation, no device access."""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = Path(os.environ.get('RPROC_SOURCE', root / 'drivers/board/mi8_rproc.c')).read_text()
prepare = source[source.index('static bool\nmodem_rmtfs_prepare'):source.index('static void\nsvc_log')]
code = r'''
#include <assert.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include "workbench/peripheral_fixture.h"
#define VMID_HLOS 3
#define VMID_MSS_MSA 15
#define PAGE_SIZE 16384u
#define VM_WIMG_WCOMB 1
typedef uintptr_t vm_offset_t;
static struct hakios_board board;
static const struct hakios_board *selected;
static uint64_t rmtfs_owners;
static vm_offset_t rmtfs_map;
static bool rmtfs_ready, rmtfs_failed, fail_map, fail_assign, bad_owner;
static unsigned maps,assigns,barriers,cases;
static uint8_t memory[0x208000];
const struct hakios_board *hakios_board(void) { return selected; }
static uint64_t mi8_rmtfs_phys(void) { return board.remoteproc_memory.rmtfs.base; }
static uint64_t mi8_rmtfs_size(void) { return board.remoteproc_memory.rmtfs.size; }
static uint64_t mapped_base,mapped_span;
static vm_offset_t ml_io_map_unmappable(uint64_t p,uint64_t n,int flags) {
 assert(flags==VM_WIMG_WCOMB && p%PAGE_SIZE==0 && n%PAGE_SIZE==0 && n<=sizeof(memory));
 mapped_base=p;mapped_span=n;maps++;return fail_map?0:(uintptr_t)memory;
}
static void settle(void) { barriers++; }
static void say(const char *fmt,...) { (void)fmt; }
static bool assign_mem(const char *name,uint32_t p,uint32_t n,uint64_t *owners,bool us,bool them) {
 assert(!strcmp(name,"rmtfs") && p==mi8_rmtfs_phys() && n==mi8_rmtfs_size() && us && them);
 assert(*owners==(1ull<<VMID_HLOS) && rmtfs_map && barriers==1);assigns++;
 /* Initialization must be complete before remote ownership is granted. */
 for(unsigned i=0;i<n;i++) assert(!((uint8_t *)rmtfs_map)[i]);
 if(fail_assign)return false;
 if(!bad_owner)*owners=(1ull<<VMID_HLOS)|(1ull<<VMID_MSS_MSA);
 return true;
}
@PREPARE@
static void reset(void) {
 board=passive_snoc_board;selected=&board;rmtfs_owners=1ull<<VMID_HLOS;rmtfs_map=0;
 rmtfs_ready=rmtfs_failed=fail_map=fail_assign=bad_owner=false;
 maps=assigns=barriers=0;memset(memory,0xa5,sizeof(memory));
}
static void no_effect(void) {
 assert(!modem_rmtfs_prepare() && !maps && !assigns && !barriers && !rmtfs_map);
 for(unsigned i=0;i<sizeof(memory);i++) assert(memory[i]==0xa5);
 cases++;
}
int main(void) {
 reset();selected=NULL;no_effect();
 reset();board.remoteproc_memory.rmtfs.size=0;no_effect();
 reset();board.remoteproc_memory.rmtfs.base++;no_effect();
 reset();board.remoteproc_memory.rmtfs.base=board.remoteproc_memory.mpss.base;no_effect();
 reset();board.remoteproc_memory.rmtfs.base=1ull<<32;no_effect();
 reset();board.remoteproc_memory.rmtfs.size=1ull<<32;no_effect();
 reset();board.remoteproc_memory.rmtfs.base=0xfffff000;board.remoteproc_memory.rmtfs.size=0x2000;no_effect();
 reset();rmtfs_failed=true;no_effect();
 reset();rmtfs_owners=1ull<<VMID_MSS_MSA;no_effect();
 reset();rmtfs_owners=(1ull<<VMID_HLOS)|(1ull<<VMID_MSS_MSA);no_effect();
 reset();fail_map=true;assert(!modem_rmtfs_prepare() && maps==1 && !assigns && !barriers && !rmtfs_map);cases++;
 fail_map=false;assert(modem_rmtfs_prepare() && maps==2 && assigns==1);cases++;
 for(unsigned off=0;off<PAGE_SIZE;off+=4096) {
  reset();board.remoteproc_memory.rmtfs.base=0xf6300000+off;
  assert(modem_rmtfs_prepare() && maps==1 && assigns==1 && rmtfs_ready);
  assert(mapped_base==0xf6300000 && mapped_span==(off?0x204000u:0x200000u) && rmtfs_map==(uintptr_t)memory+off);
  for(unsigned i=0;i<sizeof(memory);i++) assert(memory[i]==(i>=off && i<off+0x200000?0:0xa5));
  ((uint8_t *)rmtfs_map)[37]=0x39;assert(modem_rmtfs_prepare() && assigns==1 && maps==1 && ((uint8_t *)rmtfs_map)[37]==0x39);
  cases++;
 }
 for(unsigned bad=0;bad<2;bad++) {
  reset();fail_assign=!bad;bad_owner=bad;assert(!modem_rmtfs_prepare() && rmtfs_failed && rmtfs_map && !rmtfs_ready);
  ((uint8_t *)rmtfs_map)[37]=0x39;
  fail_assign=bad_owner=false;assert(!modem_rmtfs_prepare() && assigns==1 && maps==1 && ((uint8_t *)rmtfs_map)[37]==0x39);cases++;
 }
 reset();assert(modem_rmtfs_prepare());rmtfs_owners=1ull<<VMID_HLOS;
 assert(!modem_rmtfs_prepare() && maps==1 && assigns==1);cases++;
 printf("SDM845 RMTFS reservation/map/ownership: %u scenarios PASS\n",cases);
}
'''.replace('@PREPARE@', prepare)
with tempfile.TemporaryDirectory(prefix='mi8-rmtfs-', dir='/tmp') as directory:
    work = Path(directory)
    (work / 'test.c').write_text(code)
    for mode in ('normal', 'sanitized'):
        flags = [] if mode == 'normal' else ['-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-fno-omit-frame-pointer']
        binary = work / mode
        subprocess.run([os.environ.get('CC', 'clang'), '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-O1', *flags,
                        '-I'+str(root), '-I'+str(root/'drivers'), str(work / 'test.c'), '-o', str(binary)], check=True)
        subprocess.run([str(binary)], check=True, env=dict(os.environ, ASAN_OPTIONS='detect_leaks=1:halt_on_error=1', UBSAN_OPTIONS='halt_on_error=1'))
