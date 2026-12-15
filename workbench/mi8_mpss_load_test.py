#!/usr/bin/env python3
"""Production SDM845 MPSS writer and ownership transitions; host-only."""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / 'drivers/board/mi8_rproc.c').read_text()
writer = source[source.index('static bool\nput_phys'):source.index('static bool modem_kept;')]
load = source[source.index('static bool\nmodem_load_and_run'):source.index('struct mss_runtime {')]
mapping = source[source.index('\trmb = ml_io_map(RMB_PHYS', source.index('static void\nmss_w2e')):
                 source.index('\tqmp = qmp_send', source.index('static void\nmss_w2e'))]
harness = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#define PAGE_SIZE 16384u
#define MPSS_MEMORY 0x8e400000u
#define MPSS_SIZE 0x07800000u
#define MBA_MEMORY 0x96900000u
#define MBA_META_OFFSET 0x100000u
#define VMID_HLOS 3
#define VMID_MSS_MSA 15
#define VM_WIMG_WCOMB 0
#define Z_WAITOK 0
#define MIN(a,b) ((a)<(b)?(a):(b))
typedef uintptr_t vm_offset_t;
#define RMB_CODE_LENGTH 0x18
#define RMB_META_DATA 0x10
#define RMB_COMMAND 8
#define RMB_CODE_START 0x14
#define RMB_MBA_STATUS 0xc
#define MBA_META_AUTH_OK 3
#define MBA_AUTH_COMPLETE 4
struct mi8_fw_segment { uint32_t paddr,at,file_size,memory_size,index; };
struct mi8_fw_layout { unsigned segments; uint32_t boot_addr; struct mi8_fw_segment segment[2]; };
struct fs_file { uint64_t size; };
static unsigned map_calls,unmaps,stores,assigns,fail_assign,allocs,cases;
static unsigned control_maps,missing_control;
enum { RMB_PHYS=1,PDC_PHYS,AOSS_CC_PHYS,QDSP6SS_PHYS,TCSR_HALT_PHYS };
static struct { vm_offset_t pdc,restart,tcsr; } mss_kept;
static vm_offset_t ml_io_map(unsigned phys,unsigned size) {
 assert(size==(phys==TCSR_HALT_PHYS?0x10000u:0x1000u));control_maps++;
 return phys==missing_control?0:phys;
}
static bool fail_map,corrupt,bad_owner,lookup_fail,read_fail;
static uint8_t memory[PAGE_SIZE*3], expected[PAGE_SIZE*3];
static uint64_t mapped_phys;
static uint32_t mapped_span, words[32];
static bool modem_kept;
static int modem_remote;
enum { ITEM_SMP2P_THEIRS_ALT,ITEM_GLINK_DESCRIPTOR,ITEM_GLINK_FIFO };
static vm_offset_t ml_io_map_unmappable(uint64_t base, uint32_t span, int flags) {
 (void)flags; map_calls++;
 assert(base%PAGE_SIZE==0 && span%PAGE_SIZE==0 && span<=sizeof(memory));
 mapped_phys=base; mapped_span=span;
 return fail_map?0:(uintptr_t)memory;
}
static void ml_io_unmap(vm_offset_t va,unsigned span) { assert(va==(uintptr_t)memory && span==mapped_span); unmaps++; }
static void settle(void) { if(corrupt) memory[13]^=1; }
static uint32_t rd(vm_offset_t addr) { assert(addr<sizeof(words)); return words[addr/4]; }
static void wr(vm_offset_t addr,uint32_t value) { assert(addr<sizeof(words)); words[addr/4]=value; }
static bool PE_parse_boot_argn(const char *name,void *out,unsigned size) { (void)name;(void)out;(void)size;return false; }
static void say(const char *fmt,...) { (void)fmt; }
static void announce(unsigned n,const char *text) { (void)n;(void)text; }
static int32_t mba_wait(vm_offset_t base,int32_t want,unsigned ms) { (void)base;(void)ms;return want; }
static bool assign_mem(const char *name,uint64_t base,uint64_t size,uint64_t *owners,bool us,bool them) {
 assert(!strcmp(name,"mpss") && base==MPSS_MEMORY && size==MPSS_SIZE);
 assigns++; if(assigns==fail_assign) return false;
 if(!bad_owner) *owners=(us?1ull<<VMID_HLOS:0)|(them?1ull<<VMID_MSS_MSA:0);
 return true;
}
static void *kalloc_data(unsigned n,int flags) { (void)flags;allocs++;return malloc(n); }
static void kfree_data(void *p,unsigned n) { (void)n;free(p); }
static bool fs_lookup(const char *name,struct fs_file *f) { (void)name;f->size=13;return !lookup_fail; }
static int fs_file_read(struct fs_file *f,unsigned off,void *p,unsigned n) { (void)f;(void)off;memset(p,0x39,n);return read_fail?-1:0; }
static uint64_t now_us(void) { return 1; }
static void modem_services_start(void) { assert(false); }
static bool modem_watch(unsigned s,unsigned ms) { (void)s;(void)ms;return true; }
static void *adsp_item(unsigned item,uint32_t *size) { (void)item;(void)size;return NULL; }
static void remote_ask_to_stop(void *r,const char *name,unsigned ms) { (void)r;(void)name;(void)ms; }
'''
# Keep the production writer in the full load path; count actual mapping calls.
tests = r'''
static void reset(void) {
 memset(memory,0xa7,sizeof(memory));memset(words,0,sizeof(words));
 map_calls=unmaps=stores=assigns=fail_assign=allocs=0;
 fail_map=corrupt=bad_owner=lookup_fail=read_fail=modem_kept=false;
 control_maps=missing_control=0;
}
int main(void) {
 uint8_t input[PAGE_SIZE+17];memset(input,0x39,sizeof(input));
 const uint64_t bad[]={0,MPSS_MEMORY-1,MPSS_MEMORY+MPSS_SIZE,UINT64_MAX};
 for(unsigned i=0;i<4;i++) { reset();assert(!put_phys(bad[i],input,13));assert(!map_calls);cases++; }
 reset();assert(!put_phys(MPSS_MEMORY,input,0));assert(!map_calls);cases++;
 reset();assert(!put_phys(MPSS_MEMORY+MPSS_SIZE-8,input,9));assert(!map_calls);cases++;
 for(unsigned zero=0;zero<2;zero++) for(unsigned off=0;off<4;off++) {
  reset();unsigned offsets[]={0,13,PAGE_SIZE-7,PAGE_SIZE+3};unsigned at=offsets[off];
  memcpy(expected,memory,sizeof(memory));memset(expected+at%PAGE_SIZE,zero?0:0x39,37);
  assert(put_phys(MPSS_MEMORY+at,zero?NULL:input,37));
  assert(mapped_phys==(MPSS_MEMORY+at)/PAGE_SIZE*PAGE_SIZE && unmaps==1);
  assert(!memcmp(memory,expected,sizeof(memory)));cases++;
 }
 reset();assert(put_phys(MPSS_MEMORY+MPSS_SIZE-1,input,1));assert(unmaps==1);cases++;
 reset();fail_map=true;assert(!put_phys(MPSS_MEMORY,input,13));assert(!unmaps);cases++;
 for(unsigned zero=0;zero<2;zero++) { reset();corrupt=true;assert(!put_phys(MPSS_MEMORY,zero?NULL:input,37));assert(unmaps==1);cases++; }
 struct mi8_fw_layout layout={.segments=1,.boot_addr=MPSS_MEMORY,
  .segment={{.paddr=MPSS_MEMORY,.at=0,.file_size=13,.memory_size=37,.index=2}}};
 for(unsigned failure=1;failure<=2;failure++) {
  reset();fail_assign=failure;uint64_t owner=1ull<<VMID_MSS_MSA;
  assert(!modem_load_and_run(0,&owner,&layout));assert(assigns==failure && !map_calls && !allocs);cases++;
 }
 reset();bad_owner=true;uint64_t owner=1ull<<VMID_MSS_MSA;
 assert(!modem_load_and_run(0,&owner,&layout));assert(assigns==2 && !map_calls && !allocs);cases++;
 reset();owner=1ull<<VMID_MSS_MSA;assert(modem_load_and_run(0,&owner,&layout));
 assert(assigns==3 && map_calls==1 && unmaps==1 && owner==(1ull<<VMID_MSS_MSA));
 for(unsigned i=0;i<37;i++) assert(memory[i]==(i<13?0x39:0));cases++;
 for(unsigned fail=0;fail<3;fail++) {
  reset();lookup_fail=fail==0;read_fail=fail==1;corrupt=fail==2;owner=1ull<<VMID_MSS_MSA;
  assert(!modem_load_and_run(0,&owner,&layout));assert(assigns==2);cases++;
 }
 reset();fail_assign=3;owner=1ull<<VMID_MSS_MSA;
 assert(!modem_load_and_run(0,&owner,&layout));assert(assigns==3 && unmaps==1);
 assert(owner==((1ull<<VMID_HLOS)|(1ull<<VMID_MSS_MSA)));cases++;
 for(unsigned missing=0;missing<=5;missing++) {
  reset();missing_control=missing;bool powered=false;
  control_mapping(&powered);assert(control_maps==5 && powered==!missing);cases++;
 }
 printf("SDM845 MPSS production writer/load: %u scenarios PASS\n",cases);
}
'''
with tempfile.TemporaryDirectory(prefix='mi8-mpss-', dir='/tmp') as tmp:
    path = Path(tmp)
    c = path / 'test.c'
    control = ('static void control_mapping(bool *powered) {\n'
               'vm_offset_t rmb,pdc,restart,q6,tcsr;\n' + mapping +
               '(void)pdc;(void)restart;(void)tcsr;*powered=true;\n}\n')
    c.write_text(harness + writer + load + control + tests)
    for strict in (False, True):
        exe = path / ('strict' if strict else 'normal')
        flags = ['-O1', '-fsanitize=address,undefined', '-fno-sanitize-recover=all'] if strict else ['-O2']
        subprocess.run([os.environ.get('CC', 'clang'), '-std=gnu11', '-Wall', '-Wextra', '-Werror',
                        *flags, str(c), '-o', str(exe)], check=True)
        subprocess.run([str(exe)], env=dict(os.environ, ASAN_OPTIONS='detect_leaks=1:halt_on_error=1',
                                           UBSAN_OPTIONS='halt_on_error=1'), check=True)
