#!/usr/bin/env python3
"""Production LinuxKPI pool address/ring bounds, with no device access."""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = Path(os.environ.get('LX_BASE_SOURCE', root / 'kernel/lx/src/lx_base.c')).read_text()
pool = source[source.index('#define POOL_SIZE'):source.index('int\nlx_pool_init')]
allocate = source[source.index('static bool\nin_pool'):source.index('void\nkmem_free')]
mapping = source[source.index('vm_paddr_t\npmap_kextract'):source.index('void\nlkpi_dma_unmap')]
init = source[source.index('int\nlx_pool_init'):source.index('static bool\nin_pool')]
harness = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <limits.h>
#include <errno.h>
typedef uintptr_t vm_offset_t;
typedef uint64_t vm_paddr_t, dma_addr_t;
typedef unsigned gfp_t;
struct device { int unused; };
enum dma_data_direction { DMA_BIDIRECTIONAL };
#define DMA_MAPPING_ERROR UINT64_MAX
#define roundup2(n,a) (((n)+(a)-1)&~((a)-1))
static unsigned locked, cases;
static uint8_t memory[44u << 20];
static unsigned allocations;
static unsigned allocation_mode;
static int lx_pool_init(void);
static void *lx_os_radio_memory(unsigned long size,unsigned long long *out);
static void lx_os_lock(void) { assert(!locked);locked=1; }
static void lx_os_unlock(void) { assert(locked);locked=0; }
@POOL@
@INIT@
@ALLOCATE@
@MAPPING@
static void *lx_os_radio_memory(unsigned long size,unsigned long long *out) {
 assert(size==POOL_SIZE && !locked);allocations++;
 if(allocation_mode==1) { *out=0xdead;return NULL; }
 if(allocation_mode==2) { *out=0;return memory; }
 if(allocation_mode==3) { *out=UINT64_MAX-4095;return memory; }
 if(allocation_mode==4) {
  assert(lx_pool_init()==EBUSY && allocations==1 && !pool.memory && !pool.free_count);
  dma_addr_t handle=0x1234;assert(!linux_dma_alloc_coherent(NULL,64,&handle,0) && handle==0x1234);
 }
 *out=0x80000000;return memory;
}
static void reset(void) { memset(&pool,0,sizeof(pool));pool.memory=memory;pool.address=0x80000000;assert(!locked); }
static void denied(size_t size, dma_addr_t *out) {
 uint32_t used=pool.rings_used;dma_addr_t old=out?*out:0;
 assert(!linux_dma_alloc_coherent(NULL,size,out,0));assert(pool.rings_used==used && !locked);
 if(out) assert(*out==old);cases++;
}
int main(void) {
 reset();assert(in_pool(memory,POOL_SIZE) && in_pool(memory+POOL_SIZE-1,1));cases++;
 assert(!in_pool(memory,0) && !in_pool(memory+POOL_SIZE,1));cases++;
 assert(!in_pool((void *)(uintptr_t)1,1) && !in_pool((void *)(UINTPTR_MAX-15),32));cases++;
 assert(!in_pool(memory,SIZE_MAX));cases++;
 pool.memory=NULL;assert(!in_pool(memory,1) && !pmap_kextract((uintptr_t)memory));cases++;
 assert(lkpi_dma_map_phys(NULL,0,1,0,0)==DMA_MAPPING_ERROR);cases++;
 reset();assert(pmap_kextract((uintptr_t)memory)==pool.address);
 assert(pmap_kextract((uintptr_t)(memory+POOL_SIZE-1))==pool.address+POOL_SIZE-1);cases++;
 assert(!pmap_kextract((uintptr_t)(memory+POOL_SIZE)));cases++;
 const uint64_t bad[][2]={{0,1},{0x7fffffff,1},{0x80000000,0},{0x80000000,UINT64_MAX},
  {UINT64_MAX-15,32},{0x80000000+POOL_SIZE,1},{0x80000000+POOL_SIZE-1,2}};
 for(unsigned i=0;i<sizeof(bad)/sizeof(bad[0]);i++) {
  assert(lkpi_dma_map_phys(NULL,bad[i][0],bad[i][1],0,0)==DMA_MAPPING_ERROR);cases++;
 }
 assert(lkpi_dma_map_phys(NULL,pool.address,POOL_SIZE,0,0)==pool.address);cases++;
 assert(lkpi_dma_map_phys(NULL,pool.address+POOL_SIZE-1,1,0,0)==pool.address+POOL_SIZE-1);cases++;
 pool.address=UINT64_MAX-4095;assert(lkpi_dma_map_phys(NULL,pool.address,1,0,0)==DMA_MAPPING_ERROR);cases++;
 assert(!pmap_kextract((uintptr_t)(memory+8192)));cases++;
 reset();dma_addr_t out=0x1234;denied(0,&out);denied(SIZE_MAX,&out);denied(POOL_RINGS+1,&out);denied(1,NULL);
 pool.memory=NULL;denied(1,&out);
 reset();pool.address=UINT64_MAX-4095;denied(1,&out);
 reset();pool.rings_used=UINT32_MAX;denied(4096,&out);denied(1,&out);
 reset();pool.rings_used=POOL_RINGS;denied(1,&out);
 reset();pool.rings_used=POOL_RINGS-64;
 assert(linux_dma_alloc_coherent(NULL,64,&out,0)==memory+POOL_RINGS-64 && out==pool.address+POOL_RINGS-64);cases++;
 denied(1,&out);
 reset();memset(memory,0xa5,8192);
 assert(linux_dma_alloc_coherent(NULL,1,&out,0)==memory && out==pool.address && pool.rings_used==64);cases++;
 for(unsigned i=0;i<64;i++) assert(!memory[i]);assert(memory[64]==0xa5);
 assert(linux_dma_alloc_coherent(NULL,4096,&out,0)==memory+4096 && out==pool.address+4096 && pool.rings_used==8192);cases++;
 for(unsigned i=4096;i<8192;i++) assert(!memory[i]);assert(memory[4095]==0xa5);
 for(unsigned mode=0;mode<=4;mode++) {
  reset();pool.memory=NULL;pool.address=0;allocations=0;allocation_mode=mode;
  int error=lx_pool_init();assert(!locked);
  if(mode==1) {
   assert(error==ENOMEM && !pool.memory && !pool.address && !pool.free_count && !pool.initializing);
   allocation_mode=0;assert(!lx_pool_init() && allocations==2);cases++;
  } else if(mode==2 || mode==3) {
   assert(error==EIO && !pool.memory && !pool.free_count && pool.retained_memory==memory);
   assert(pool.retained_address==(mode==2?0:UINT64_MAX-4095));
   assert(lx_pool_init()==EIO && allocations==1);cases++;
  } else {
   assert(!error && allocations==1 && pool.memory==memory && pool.address==0x80000000 && pool.free_count==POOL_SLOTS);
   for(unsigned i=0;i<POOL_SLOTS;i++) assert(pool.free_slots[i]==POOL_SLOTS-1-i);
   assert(!lx_pool_init() && allocations==1);cases++;
  }
 }
 printf("LX DMA pool address and ring bounds: %u scenarios PASS\n",cases);
}
'''.replace('@POOL@', pool).replace('@INIT@', init).replace('@ALLOCATE@', allocate).replace('@MAPPING@', mapping)
with tempfile.TemporaryDirectory(prefix='lx-dma-pool-', dir='/tmp') as directory:
    work = Path(directory)
    (work / 'test.c').write_text(harness)
    for mode in ('normal', 'sanitized'):
        flags = [] if mode == 'normal' else ['-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-fno-omit-frame-pointer']
        binary = work / mode
        subprocess.run([os.environ.get('CC', 'clang'), '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-O1', *flags,
                        str(work / 'test.c'), '-o', str(binary)], check=True)
        subprocess.run([str(binary)], check=True, env=dict(os.environ, ASAN_OPTIONS='detect_leaks=1:halt_on_error=1', UBSAN_OPTIONS='halt_on_error=1'))
