#!/usr/bin/env python3
"""Production LX radio allocator bounds/rollback; no radio or DMA qualification."""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = Path(os.environ.get('LX_SOURCE', root / 'drivers/board/lx.c')).read_text()
body = source[source.index('void *\nlx_os_radio_memory('):source.index('/*\n * The driver maps')]
owners = source[source.index('#define LX_DMA_OWNERS'):source.index('static void\nlx_reserve_radio_pool')]
route = source[source.index('static unsigned\nlx_radio_route'):source.index('void *\nlx_os_radio_memory(')]
harness = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <limits.h>
#include "include/board/lx.h"
#include "workbench/peripheral_fixture.h"
typedef uintptr_t vm_offset_t;
#define round_page(n) (((n) + 4095UL) & ~4095UL)
#define trunc_page(n) ((n) & ~4095UL)
#define VM_WIMG_IO 2
bool mi8_wsmmu_map(uint64_t physical, uint64_t size);
#define KMA_KOBJECT 1
#define KMA_ZERO 2
#define KMA_DATA 4
#define VM_KERN_MEMORY_IOKIT 1
#define VM_WIMG_WCOMB 1
#define KERN_SUCCESS 0
static unsigned char memory[8192];
static vm_offset_t lx_early_pool;
static unsigned long lx_early_pool_bytes;
static void *kernel_map;
static unsigned allocs, frees, maps, unmaps, radio_maps, flushes, cases;
static bool alloc_fail, map_fail, radio_fail;
static unsigned bad_address;
static unsigned long requested;
static unsigned locked;
static struct hakios_board board;
static const struct hakios_board *selected = &board;
static unsigned backend = LX_BACKEND_ATH11K;
static unsigned wsmmu_maps;
static bool wsmmu_fail;
static uint64_t wsmmu_physical, wsmmu_size;
static uint64_t fake_physical = 0x80000000ULL;
const struct hakios_board *hakios_board(void) { return selected; }
unsigned lx_backend_id(void) { return backend; }
#define LCK_MTX_DECLARE(n,g) int n
static void lck_mtx_lock(int *p) { (void)p;assert(!locked);locked=1; }
static void lck_mtx_unlock(int *p) { (void)p;assert(locked);locked=0; }
@OWNERS@
static int kmem_alloc_contig(void *map, vm_offset_t *out, unsigned long size,
    int a, int b, int c, int flags, int tag) {
 (void)map; (void)a; (void)b; (void)c; (void)flags; (void)tag;
 allocs++; requested=size; assert(size && size<=sizeof(memory));
 if(alloc_fail) return 1;
 *out=(uintptr_t)memory; return KERN_SUCCESS;
}
static uint64_t kvtophys(vm_offset_t p) { assert(p==(uintptr_t)memory); return fake_physical; }
static void hakios_cache_flush(vm_offset_t begin, vm_offset_t end) {
 assert(begin==(uintptr_t)memory && end>begin && end-begin<=sizeof(memory)); flushes++;
}
static vm_offset_t ml_io_map_unmappable(uint64_t physical, unsigned long size, int mode) {
 assert(physical==fake_physical && size<=sizeof(memory) && mode==VM_WIMG_WCOMB); maps++;
 return map_fail?0:(uintptr_t)memory;
}
static bool hakios_wifi_radio_map(uint64_t physical, unsigned long size, unsigned long long *out) {
 assert(physical==fake_physical && size<=sizeof(memory)); radio_maps++;
 assert(locked && lx_dma_owner[0].cached==(uintptr_t)memory && lx_dma_owner[0].uncertain);
 if(radio_fail) { *out=0xdead;return false; }
 *out=bad_address==1?0:bad_address==2?UINT64_MAX-4095:physical; return true;
}
bool mi8_wsmmu_map(uint64_t physical, uint64_t size) {
 wsmmu_maps++; wsmmu_physical=physical; wsmmu_size=size;
 assert(physical==fake_physical && size<=sizeof(memory) && locked);
 assert(lx_dma_owner[0].cached==(uintptr_t)memory && lx_dma_owner[0].uncertain);
 return !wsmmu_fail;
}
static void kmem_free(void *map, vm_offset_t p, unsigned long size) {
 (void)map; assert(p==(uintptr_t)memory && size<=sizeof(memory)); frees++;
}
static void say(const char *fmt, ...) { (void)fmt; }
'''
tests = r'''
static void reset(bool early) {
 assert(!locked);memset(lx_dma_owner,0,sizeof(lx_dma_owner));lx_dma_failed=false;bad_address=0;
 memset(memory,0xa5,sizeof(memory));
 lx_early_pool=early?(uintptr_t)memory:0; lx_early_pool_bytes=early?sizeof(memory):0;
 allocs=frees=maps=unmaps=radio_maps=flushes=0;
 alloc_fail=map_fail=radio_fail=false; requested=0;
 selected=&board; backend=LX_BACKEND_ATH11K; board=(struct hakios_board){.features=HAKIOS_HAS_WIFI_WCN6750};
 wsmmu_maps=0; wsmmu_fail=false; wsmmu_physical=wsmmu_size=0; fake_physical=0x80000000ULL;
}
int main(void) {
 for(unsigned early=0;early<2;early++) {
  const unsigned long invalid[]={0,ULONG_MAX,ULONG_MAX-1,ULONG_MAX-4094};
  for(unsigned i=0;i<sizeof(invalid)/sizeof(invalid[0]);i++) {
   reset(early); unsigned long long address=0x1234;
   vm_offset_t pool=lx_early_pool;
   assert(!lx_os_radio_memory(invalid[i],&address));
   assert(address==0x1234 && lx_early_pool==pool);
   assert(!allocs && !frees && !maps && !unmaps && !radio_maps && !flushes); cases++;
  }
  reset(early); vm_offset_t pool=lx_early_pool;
  assert(!lx_os_radio_memory(1,NULL));
  assert(lx_early_pool==pool && !allocs && !maps && !flushes); cases++;
  for(unsigned failure=0;failure<2;failure++) {
   reset(early); map_fail=failure==0; radio_fail=failure==1;
   unsigned long long address=0x1234;
   assert(!lx_os_radio_memory(1,&address));
   assert(address==0x1234 && maps==1 && flushes==1);
    assert(!unmaps && radio_maps==failure);
    assert(allocs==!early && frees==(!early && !failure));
    assert(lx_early_pool==(early && !failure?(uintptr_t)memory:0));
    if(failure) assert(lx_dma_owner[0].cached==(uintptr_t)memory && lx_dma_owner[0].uncertain &&
      lx_dma_owner[0].address==0xdead && lx_dma_owner[0].early==(bool)early);
    else assert(!lx_dma_owner[0].cached);
    cases++;
  }
  for(unsigned i=0;i<3;i++) {
   const unsigned long sizes[]={1,4096,4097};
   reset(early); unsigned long long address=0x1234;
   assert(lx_os_radio_memory(sizes[i],&address)==memory);
    assert(address==0x80000000 && !lx_early_pool);
    assert(lx_dma_owner[0].cached==(uintptr_t)memory && !lx_dma_owner[0].uncertain &&
     lx_dma_owner[0].bytes==round_page(sizes[i]) && lx_dma_owner[0].address==address);
    assert(lx_dma_owner[0].allocation_bytes==(early?sizeof(memory):round_page(sizes[i])));
   assert(allocs==!early && !frees && !unmaps && maps==1 && radio_maps==1 && flushes==1);
   if(!early) assert(requested==round_page(sizes[i]));
   for(unsigned j=0;j<round_page(sizes[i]);j++) assert(memory[j]==0);
   cases++;
  }
 }
 reset(false); alloc_fail=true; unsigned long long address=0x1234;
 assert(!lx_os_radio_memory(1,&address));
  assert(address==0x1234 && allocs==1 && !maps && !flushes && !frees); cases++;
  reset(false);for(unsigned i=0;i<LX_DMA_OWNERS;i++) lx_dma_owner[i].cached=1;
  assert(!lx_os_radio_memory(4096,&address) && !allocs && !maps && !radio_maps && !locked);cases++;
  reset(true);radio_fail=true;assert(!lx_os_radio_memory(4096,&address));
  assert(lx_dma_owner[0].uncertain && !lx_early_pool && !frees && !unmaps);
  radio_fail=false;assert(!lx_os_radio_memory(4096,&address) && !allocs && radio_maps==1);
  assert(lx_dma_owner[0].uncertain && !lx_dma_owner[1].cached && lx_dma_failed);cases++;
  for(unsigned mode=1;mode<=2;mode++) {
   reset(false);bad_address=mode;address=0x1234;
   assert(!lx_os_radio_memory(8192,&address) && address==0x1234 && !frees && !unmaps);
   assert(lx_dma_failed && lx_dma_owner[0].uncertain && lx_dma_owner[0].allocation_bytes==8192);
   assert(!lx_os_radio_memory(4096,&address) && allocs==1 && radio_maps==1);cases++;
  }
  /* WCN3990: identity WSMMU mapping, refusal quarantine and route-deny. */
  reset(false); board=passive_snoc_board; backend=LX_BACKEND_ATH10K; address=0x1234;
  assert(lx_os_radio_memory(4096,&address)==memory);
  assert(address==0x80000000ULL && wsmmu_maps==1 && wsmmu_physical==0x80000000ULL && wsmmu_size==4096);
  assert(!radio_maps && !unmaps && lx_dma_owner[0].address==address && !lx_dma_owner[0].uncertain);
  assert(allocs==1 && maps==1 && flushes==1 && !frees && !lx_dma_failed); cases++;
  for(unsigned i=0;i<4096;i++) assert(memory[i]==0);
  reset(false); board=passive_snoc_board; backend=LX_BACKEND_ATH10K; wsmmu_fail=true;
  address=0x1234; assert(!lx_os_radio_memory(4096,&address));
  assert(address==0x1234 && wsmmu_maps==1 && maps==1 && flushes==1 && !radio_maps);
  assert(!frees && !unmaps && lx_dma_failed && lx_dma_owner[0].uncertain);
  assert(lx_dma_owner[0].cached==(uintptr_t)memory && lx_dma_owner[0].address==0);
  wsmmu_fail=false; assert(!lx_os_radio_memory(4096,&address) && allocs==1 && wsmmu_maps==1); cases++;
  /* Invalid physical ranges quarantine before any WSMMU request. */
  for(unsigned bad=0;bad<2;bad++) {
   reset(true); board=passive_snoc_board; backend=LX_BACKEND_ATH10K; address=0x1234;
   fake_physical=bad==0?0x80000001ULL:UINT64_MAX-4095ULL;
   assert(!lx_os_radio_memory(4096,&address));
   assert(address==0x1234 && wsmmu_maps==0 && lx_dma_failed && lx_dma_owner[0].uncertain);
   assert(!unmaps && !frees && !radio_maps); cases++;
  }
  /* Route-denied requests touch no memory, mapper or pool. */
  for(unsigned bad=0;bad<6;bad++) {
   reset(true); address=0x1234; vm_offset_t pool=lx_early_pool;
   if(bad==0) backend=LX_BACKEND_NONE;
   else if(bad==1) backend=LX_BACKEND_ATH10K;
   else if(bad==2) { board=passive_snoc_board; backend=LX_BACKEND_ATH11K; }
   else if(bad==3) selected=NULL;
   else if(bad==4) { board=passive_snoc_board; board.wifi.radio_model=1; backend=LX_BACKEND_ATH10K; }
   else { board=passive_snoc_board; board.features=HAKIOS_HAS_WIFI_WCN6750; backend=LX_BACKEND_ATH10K; }
   assert(!lx_os_radio_memory(4096,&address));
   assert(address==0x1234 && lx_early_pool==pool && !allocs && !frees && !maps && !unmaps &&
    !radio_maps && !wsmmu_maps && !flushes && !lx_dma_failed); cases++;
  }
 printf("LX radio allocation: %u scenarios PASS\n",cases);
}
'''
with tempfile.TemporaryDirectory(prefix='lx-radio-memory-', dir='/tmp') as directory:
    work = Path(directory)
    code = work / 'test.c'
    code.write_text(harness.replace('@OWNERS@', owners + route) + body + tests)
    for mode in ('normal', 'sanitized'):
        flags = [] if mode == 'normal' else ['-fsanitize=address,undefined', '-fno-omit-frame-pointer',
                                             '-fno-sanitize-recover=all']
        binary = work / mode
        subprocess.run([os.environ.get('CC', 'clang'), '-std=gnu11', '-Wall', '-Wextra', '-Werror',
                        '-O1', *flags, '-I' + str(root), '-I' + str(root / 'drivers'),
                        str(code), '-o', str(binary)], check=True)
        subprocess.run([str(binary)], check=True, env=dict(os.environ,
                       ASAN_OPTIONS='detect_leaks=1:halt_on_error=1', UBSAN_OPTIONS='halt_on_error=1'))
