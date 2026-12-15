#!/usr/bin/env python3
"""Run production intermediate PHY init/restore with ordered MMIO fault injection."""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
body = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "drivers/board/board.h"
typedef uintptr_t vm_offset_t;
static uint32_t gcc[0x13000/4], phy[0x400/4], fuse[0x1000/4], qs[0x100/4];
static vm_offset_t usb_changed_phy;
static uint32_t usb_saved_phy_power;
static struct hakios_board board;
static bool supplies, map_fuse, lock_ready, ready_stuck, no_board;
static unsigned elapsed, supply_checks, writes, fail_write, cases;
/* Independent hardware RW map, not the production snapshot list. */
static bool writable(unsigned off) {
 if(off<0x1a0) return true;
 switch(off) {
 case 0x210:case 0x214:case 0x218:case 0x21c:case 0x220:case 0x224:
 case 0x228:case 0x22c:case 0x230:case 0x238:case 0x23c:case 0x240:
 case 0x244:case 0x248:case 0x24c:case 0x250:case 0x254:case 0x258:
 case 0x260:case 0x264:case 0x268:case 0x27c:case 0x280:case 0x284:
 case 0x288:case 0x28c:case 0x2a4:case 0x2ac:return true;
 default:return false;
 }
}
const struct hakios_board *hakios_board(void) { return no_board ? NULL : &board; }
static bool usb_qusb2_supplies_ready(const struct hakios_board *b) {
 assert(b==&board); supply_checks++; return supplies;
}
static vm_offset_t ml_io_map(uint64_t pa, unsigned size) {
 assert(pa==0x784000 && size==0x1000); return map_fuse?(uintptr_t)fuse:0;
}
static uint32_t rd(vm_offset_t b, unsigned o) {
 assert((b==(uintptr_t)phy && o<sizeof(phy)) || (b==(uintptr_t)gcc && o<sizeof(gcc)) ||
        (b==(uintptr_t)fuse && o<sizeof(fuse)) || (b==(uintptr_t)qs && o<sizeof(qs)));
 return *(uint32_t *)(b+o);
}
static void usb_io_write(vm_offset_t a, uint32_t v) {
 writes++; if(writes==fail_write) return;
 if(a==(uintptr_t)gcc+0x12000) {
  if(v&1) {
   for(unsigned o=0;o<sizeof(phy);o+=4) if(writable(o)) phy[o/4]=0;
   phy[0x210/4]=0x23;phy[0x1a0/4]=0;lock_ready=false;
  }
 } else if(a!=(uintptr_t)qs+8) {
   assert(a>=(uintptr_t)phy && a<(uintptr_t)(phy+sizeof(phy)/4));
   assert(writable((unsigned)(a-(uintptr_t)phy)));
  if(a==(uintptr_t)phy+0x210 && !(v&1)) {
   assert(elapsed>=100); assert(phy[0x240/4]==0x45 || phy[0x240/4]==0xb5);
   assert(phy[0x220/4]==8 && !(phy[0xa8/4]&0x60)); lock_ready=true;
  }
 }
 *(uint32_t *)a=v;
}
static void delay(unsigned us) {
 elapsed+=us;
 if(lock_ready && !ready_stuck && us==100) phy[0x1a0/4]=1;
}
static void say(const char *s, ...) { (void)s; }
#include "drivers/board/usb_qusb2.h"
static void reset(void) {
 memset(gcc,0,sizeof(gcc)); memset(phy,0,sizeof(phy)); memset(fuse,0,sizeof(fuse));
 memset(&board,0,sizeof(board)); memset(&usb_qusb2_state,0,sizeof(usb_qusb2_state));
 board.soc="sdm845"; board.usb_qusb2.supply_ppid[0]=0x140;
 board.usb_qusb2.impedance=8; board.usb_qusb2.hstx_trim=4;
 board.usb_qusb2.preemphasis=1; board.usb_qusb2.half_bit=1;
 board.usb_qusb2.trim_fuse=0x7841e8; board.usb_qusb2.trim_shift=25;
 for(unsigned o=0;o<sizeof(phy);o+=4) if(writable(o)) phy[o/4]=(o/4)^0xa5;
 phy[0xa8/4]=0x70; phy[0x210/4]=0x64;
 usb_changed_phy=(uintptr_t)phy; usb_saved_phy_power=0x65;
 supplies=map_fuse=true; no_board=ready_stuck=lock_ready=false;
 elapsed=supply_checks=writes=fail_write=0;
}
static bool start(void) { return usb_qusb2_start((uintptr_t)gcc,(uintptr_t)phy); }
static void restored(uint32_t *before) {
 assert(usb_qusb2_restore()); assert(!usb_qusb2_state.changed);
 for(unsigned o=0;o<sizeof(phy);o+=4)
  if(writable(o) && o!=0x210) assert(phy[o/4]==before[o/4]);
 assert(phy[0x210/4]==0x65 && gcc[0x12000/4]==0);
 unsigned n=writes; assert(usb_qusb2_restore() && writes==n);
}
int main(void) {
 reset();assert(usb_qusb2_pipe((uintptr_t)qs) && qs[2]==9);
 assert(usb_qusb2_restore() && qs[2]==0);cases++;
 for(unsigned n=1;n<=3;n++) {
  reset();qs[2]=4;fail_write=n;
  assert(!usb_qusb2_pipe((uintptr_t)qs) && usb_qusb2_state.pipe_changed);
  fail_write=0;assert(usb_qusb2_restore() && qs[2]==4);cases++;
 }
 for(unsigned n=1;n<=3;n++) {
  reset();qs[2]=4;assert(usb_qusb2_pipe((uintptr_t)qs));
  fail_write=writes+n;bool ok=usb_qusb2_restore();
  if(!ok) assert(usb_qusb2_state.pipe_changed);
  fail_write=0;assert(usb_qusb2_restore() && qs[2]==4);cases++;
 }
 reset();qs[2]=13;assert(usb_qusb2_pipe((uintptr_t)qs) && !writes);cases++;
 for(unsigned denied=0;denied<10;denied++) {
  reset();
  switch(denied) {
   case 0:no_board=true;break; case 1:board.soc="sm7325";break;
   case 2:board.usb_qusb2.supply_ppid[0]=0;break; case 3:usb_changed_phy=0;break;
   case 4:usb_saved_phy_power=0x64;break; case 5:gcc[0x12000/4]=1;break;
   case 6:supplies=false;break;case 7:map_fuse=false;break;
   case 8:board.usb_qusb2.impedance=64;break;case 9:board.usb_qusb2.trim_shift=24;break;
  }
  assert(!start() && !writes && !usb_qusb2_state.changed); cases++;
 }
 for(unsigned fused=0;fused<2;fused++) {
  reset();fuse[0x1e8/4]=fused?11u<<25:0;
  uint32_t before[sizeof(phy)/4];memcpy(before,phy,sizeof(phy));
  assert(start() && elapsed==350 && usb_qusb2_state.changed && supply_checks==1);
  assert(phy[0x240/4]==(fused?0xb5:0x45));
  unsigned count=writes;assert(!start() && writes==count);restored(before);cases++;
 }
 reset();ready_stuck=true;uint32_t before[sizeof(phy)/4];memcpy(before,phy,sizeof(phy));
 assert(!start() && usb_qusb2_state.changed);restored(before);cases++;
 /* Drop each initialization write, including reset, tuning and power. If an
  * identical-value write is harmless it may pass; every failure must restore. */
 reset();assert(start());unsigned init_writes=writes;
 for(unsigned n=1;n<=init_writes;n++) {
  reset();memcpy(before,phy,sizeof(phy)); fail_write=n;
  bool ok=start(); assert(usb_qusb2_state.changed);
  if(ok) assert(phy[0x1a0/4]&1);
  fail_write=0;restored(before);cases++;
 }
 /* Restoration rejects every changed-register write which fails to stick,
  * retaining its snapshot for a later retry. */
 reset();assert(start());unsigned base_writes=writes;assert(usb_qusb2_restore());
 unsigned restore_writes=writes-base_writes;
 for(unsigned n=1;n<=restore_writes;n++) {
  reset();memcpy(before,phy,sizeof(phy)); assert(start());
  fail_write=writes+n;bool ok=usb_qusb2_restore();
  if(!ok) assert(usb_qusb2_state.changed);
  fail_write=0;restored(before);cases++;
 }
 printf("QUSB2 production init/restore: %u scenarios PASS\n",cases);
}
'''
with tempfile.TemporaryDirectory(prefix='usb-qusb2-', dir='/tmp') as temp:
    c = Path(temp)/'test.c'
    c.write_text(body)
    for name, flags in [('normal', ['-O2']), ('sanitized', ['-O1', '-g', '-fsanitize=address,undefined', '-fno-omit-frame-pointer'])]:
        exe = Path(temp)/name
        subprocess.run([os.environ.get('CC', 'clang'), '-std=gnu11', '-Wall', '-Wextra', '-Werror',
                        '-I', str(root), *flags, str(c), '-o', str(exe)], check=True)
        subprocess.run([str(exe)], check=True, env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=1:halt_on_error=1',
                                                 'UBSAN_OPTIONS': 'halt_on_error=1'})
