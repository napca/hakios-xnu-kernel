#!/usr/bin/env python3
"""Exercise LX window selection and the separate SNOC MMIO gate with a fake mapper."""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = Path(os.environ.get('LX_SOURCE', root / 'drivers/board/lx.c')).read_text()
body = source[source.index('static unsigned\nlx_register_route'):source.index('/* ---- saying things')]
wifi = (root / 'drivers/board/wifi.c').read_text()
legacy = wifi[wifi.index('#define RADIO_WINDOW '):wifi.index('static bool\nstep_registers(void)')]
harness = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include "include/board/lx.h"
#include "workbench/peripheral_fixture.h"
static uint64_t page_mask = 4095;
#define trunc_page(n) ((n) & ~page_mask)
#define round_page(n) trunc_page((n) + page_mask)
#define VM_WIMG_IO 2
typedef uintptr_t vm_offset_t;
static struct hakios_board board;
static const struct hakios_board *selected = &board;
static uint64_t mapped_page, mapped_size;
static unsigned backend, legacy_checks, maps, cases;
static bool fail;
static int snoc_locked;
#define LCK_MTX_DECLARE(n,g) int n
static void lck_mtx_lock(int *p) { (void)p; assert(!snoc_locked); snoc_locked = 1; }
static void lck_mtx_unlock(int *p) { (void)p; assert(snoc_locked); snoc_locked = 0; }
const struct hakios_board *hakios_board(void) { return selected; }
unsigned lx_backend_id(void) { return backend; }
bool hakios_board_has(uint32_t feature) {
 assert(feature == HAKIOS_HAS_WIFI_WCN6750);
 legacy_checks++;
 return selected && (selected->features & feature);
}
static vm_offset_t ml_io_map_unmappable(uint64_t p, uint64_t n, int mode) {
 assert(mode==VM_WIMG_IO); maps++; mapped_page=p; mapped_size=n; return fail?0:0x100000;
}
static void say(const char *fmt, ...) { (void)fmt; }
'''
tests = r'''
static void rejected(uint64_t p, unsigned long n) {
 struct hakios_memory_range span = { 17, 23 };
 unsigned before = maps;
 assert(lx_register_route(p,n,&span) == LX_BACKEND_NONE);
 assert(span.base == 17 && span.size == 23);
 assert(!lx_os_map_registers(p,n) && maps == before);
 cases++;
}
static void passive(uint64_t p, unsigned long n, uint64_t base, uint64_t bytes) {
 struct hakios_memory_range span;
 assert(lx_register_route(p,n,&span) == LX_BACKEND_ATH10K);
 assert(span.base == base && span.size == bytes);
 assert(!lx_os_map_registers(p,n) && !maps && !legacy_checks);
 cases++;
}
int main(void) {
 const uint64_t snoc=0x18800000, length=0x800000, window=0x61e00000, window_size=0x200000;
 board=passive_snoc_board;
 backend=LX_BACKEND_ATH10K;
 passive(snoc,length,snoc,length);
 passive(snoc+3,4096,snoc,8192);
 passive(snoc+length-1,1,snoc+length-4096,4096);
 rejected(snoc,0); rejected(snoc-1,1); rejected(snoc+length,1);
 rejected(snoc+length-1,2); rejected(window,1); rejected(board.wifi_snoc.smmu_base,4);
 rejected(UINT64_MAX-1,2); rejected(UINT64_MAX-8191,8192);
 rejected(UINT64_MAX-4095,1); rejected(UINT64_MAX-8191,8191);
 /* Descriptor-relative, not hard-coded. Check both edges on larger VM pages. */
 board.wifi_snoc.mmio_base=snoc+4096;
 passive(snoc+4096,length,snoc+4096,length);
 page_mask=16383;
 rejected(snoc+4096,1); rejected(snoc+4096+length-1,1);
 passive(snoc+16384,4,snoc+16384,16384);
 page_mask=4095;
 board.wifi_snoc.mmio_base=UINT64_MAX-8191;
 board.wifi_snoc.mmio_size=4096;
 passive(UINT64_MAX-8191,4096,UINT64_MAX-8191,4096);
 board.wifi_snoc.mmio_size=8192;
 rejected(UINT64_MAX-8191,1);
 selected=NULL; rejected(snoc,4); selected=&board;
 board=(struct hakios_board){0}; rejected(snoc,4);
#define BAD(field,value) do { board=passive_snoc_board; board.field=value; rejected(snoc,4); } while(0)
 BAD(wifi_snoc.present,0); BAD(wifi_snoc.model,99); BAD(wifi_snoc.mmio_size,4097);
 BAD(wifi_snoc.ce_intids[1],446); BAD(wifi_snoc.calibration_variant,NULL);
 BAD(remoteproc_memory.wlan_msa.base,snoc); BAD(wifi.radio_model,1);
 BAD(features,HAKIOS_HAS_WIFI_WCN6750); rejected(window,4);
 backend=LX_BACKEND_ATH11K; rejected(window,4); rejected(snoc,4);
 board=passive_snoc_board; rejected(snoc,4); rejected(window,4);
 backend=LX_BACKEND_NONE; rejected(snoc,4);
 backend=99; rejected(snoc,4);
 assert(!legacy_checks && !maps);

 board=(struct hakios_board){.features=HAKIOS_HAS_WIFI_WCN6750};
 backend=LX_BACKEND_ATH10K; rejected(window,4); rejected(snoc,4);
 backend=LX_BACKEND_NONE; rejected(window,4);
 backend=99; rejected(window,4);
 backend=LX_BACKEND_ATH11K;
 board.wifi.radio_model=1; rejected(window,4); board.wifi.radio_model=0;
 assert(!legacy_checks && !maps);
 rejected(snoc,4);
 rejected(window,0); rejected(window-1,1); rejected(window+window_size,1);
 rejected(window+window_size-1,2); board.features=0; rejected(window,1);
 board.features=HAKIOS_HAS_WIFI_WCN6750;
 assert(lx_os_map_registers(window,window_size)==(void *)0x100000);
 assert(mapped_page==window && mapped_size==window_size && maps==1 && legacy_checks); cases++;
 assert(lx_os_map_registers(window+3,4096)==(void *)0x100003);
 assert(mapped_page==window && mapped_size==8192); cases++;
 assert(lx_os_map_registers(window+window_size-1,1)==(void *)0x100fff);
 assert(mapped_size==4096); cases++;
 fail=true; assert(!lx_os_map_registers(window,1) && maps==4); cases++;

 /* SNOC MMIO ownership: explicit claim required, exact window only, release
  * succeeds before mapping and refuses after any mapping. */
 {
  struct hakios_board other;
  unsigned before;
  board=passive_snoc_board; backend=LX_BACKEND_ATH10K; selected=&board; fail=false;
  before=maps;
  assert(!lx_os_map_registers(snoc,length) && maps==before && !snoc_locked); cases++;
  assert(!lx_snoc_mmio_release(&board) && !snoc_locked); cases++;
  assert(!lx_snoc_mmio_claim(NULL) && !snoc_locked); cases++;
  backend=LX_BACKEND_NONE; assert(!lx_snoc_mmio_claim(&board)); cases++;
  backend=LX_BACKEND_ATH11K; assert(!lx_snoc_mmio_claim(&board)); cases++;
  backend=99; assert(!lx_snoc_mmio_claim(&board)); cases++;
  backend=LX_BACKEND_ATH10K;
  board.wifi.radio_model=1; assert(!lx_snoc_mmio_claim(&board)); cases++;
  board=passive_snoc_board; board.features=HAKIOS_HAS_WIFI_WCN6750;
  assert(!lx_snoc_mmio_claim(&board)); cases++;
  board=passive_snoc_board; board.wifi_snoc.present=0;
  assert(!lx_snoc_mmio_claim(&board) && maps==before); cases++;
  board=passive_snoc_board;
  assert(lx_snoc_mmio_claim(&board) && !snoc_locked); cases++;
  assert(lx_snoc_mmio_claim(&board)); cases++;
  other=passive_snoc_board;
  assert(!lx_snoc_mmio_claim(&other)); cases++;
  assert(!lx_snoc_mmio_release(&other)); cases++;
  assert(lx_snoc_mmio_release(&board) && !snoc_locked); cases++;
  assert(!lx_snoc_mmio_release(&board)); cases++;
  assert(lx_snoc_mmio_claim(&board)); cases++;
  assert(!lx_os_map_registers(snoc,4096) && maps==before);
  assert(!lx_os_map_registers(snoc+4096,length-4096) && maps==before); cases++;
  assert(lx_os_map_registers(snoc,length)==(void *)0x100000);
  assert(maps==before+1 && mapped_page==snoc && mapped_size==length && !snoc_locked); cases++;
  assert(!lx_snoc_mmio_release(&board) && !snoc_locked); cases++;
  assert(lx_snoc_mmio_claim(&board)); cases++;
  assert(!lx_snoc_mmio_release(&other)); cases++;
  assert(!lx_os_map_registers(snoc,4096) && maps==before+1); cases++;
 }
 printf("LX register mapping: %u scenarios PASS\n",cases);
}
'''
with tempfile.TemporaryDirectory(prefix='lx-register-map-', dir='/tmp') as directory:
    work = Path(directory)
    code = work / 'test.c'
    code.write_text(harness + legacy + body + tests)
    for mode in os.environ.get('TEST_MODES', 'normal sanitized').split():
        flags = [] if mode == 'normal' else ['-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-fno-sanitize-recover=all']
        binary = work / mode
        subprocess.run([os.environ.get('CC', 'clang'), '-std=gnu11', '-Wall', '-Wextra', '-Werror',
                        '-O1', *flags, '-I' + str(root), '-I' + str(root / 'drivers'),
                        str(code), '-o', str(binary)], check=True)
        subprocess.run([str(binary)], check=True)
