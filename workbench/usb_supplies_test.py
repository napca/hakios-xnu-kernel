#!/usr/bin/env python3
"""Production supply admission with failing read-only transport seams."""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root/'drivers/board/usb.c').read_text()
check = source[source.index('static bool\nusb_qusb2_supplies_ready'):source.index('/* the GCC (Linux')]
body = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "drivers/board/board.h"
typedef uintptr_t vm_offset_t;
struct hakios_spmi { uintptr_t core, cnfg, observer; };
static struct hakios_board board;
static uint8_t regs[3][256];
static bool mapped; static int missing, fail_at, calls, locks;
static unsigned cases;
static bool hakios_spmi_map(struct hakios_spmi *a) { a->core=a->cnfg=a->observer=1;return mapped; }
static void hakios_spmi_lock(void) {assert(!locks);locks++;}
static void hakios_spmi_unlock(void) {assert(locks==1);locks--;}
static int hakios_spmi_find(struct hakios_spmi *a, uint16_t ppid, void *p) {
 (void)a;(void)p;assert(locks==1);
 for(int i=0;i<3;i++) if(board.usb_qusb2.supply_ppid[i]==ppid) return i==missing?-1:i;
 assert(false);return -1;
}
static uintptr_t hakios_spmi_observer(struct hakios_spmi *a, unsigned ch) {(void)a;return ch;}
static const char *hakios_spmi_read(uintptr_t ch, unsigned reg, uint8_t *out, unsigned n) {
 assert(locks==1 && ch<3 && reg+n<=256);
 if(calls++==fail_at) return "injected";
 memcpy(out,&regs[ch][reg],n);return NULL;
}
static void say(const char *s, ...) {(void)s;}
@CHECK@
static void reset(void) {
 mapped=true;missing=fail_at=-1;calls=locks=0;memset(regs,0,sizeof(regs));
 const unsigned mv[]={880,1800,3088},ppid[]={0x140,0x14b,0x157};
 for(unsigned i=0;i<3;i++) {
  board.usb_qusb2.supply_ppid[i]=ppid[i];board.usb_qusb2.supply_mv[i]=mv[i];
   regs[i][4]=4;regs[i][5]=i==0?0x31:i==1?0x3c:0x35;
  regs[i][8]=regs[i][0x46]=0x80;regs[i][0x40]=mv[i];regs[i][0x41]=mv[i]>>8;
 }
}
int main(void) {
 reset();assert(usb_qusb2_supplies_ready(&board) && calls==12 && !locks);cases++;
 for(int n=0;n<12;n++) {
  reset();fail_at=n;assert(!usb_qusb2_supplies_ready(&board) && !locks);cases++;
 }
 for(unsigned rail=0;rail<3;rail++) for(unsigned fault=0;fault<10;fault++) {
  reset();
  switch(fault) {
   case 0:missing=rail;break;case 1:regs[rail][4]=0xff;break;
   case 2:regs[rail][5]=1;break;case 3:regs[rail][8]=0;break;
   case 4:regs[rail][8]|=0x20;break;case 5:regs[rail][0x46]=0;break;
    case 6:regs[rail][0x40]^=1;break;
    case 7:regs[rail][8]|=0x40;break;
    case 8:regs[rail][5]=rail==0?0x35:0x31;break;
    case 9:board.usb_qusb2.supply_ppid[rail]^=1;break;
  }
  assert(!usb_qusb2_supplies_ready(&board) && !locks);cases++;
 }
 reset();mapped=false;assert(!usb_qusb2_supplies_ready(&board) && !calls && !locks);cases++;
 printf("QUSB2 production supply admission: %u scenarios PASS\n",cases);
}
'''.replace('@CHECK@',check)
with tempfile.TemporaryDirectory(prefix='usb-supplies-',dir='/tmp') as temp:
    c=Path(temp)/'test.c';c.write_text(body)
    for name, flags in [('normal',['-O2']),('sanitized',['-O1','-g','-fsanitize=address,undefined'])]:
        exe=Path(temp)/name
        subprocess.run([os.environ.get('CC','clang'),'-std=gnu11','-Wall','-Wextra','-Werror',
                        '-I',str(root),*flags,str(c),'-o',str(exe)],check=True)
        subprocess.run([str(exe)],check=True,env={**os.environ,'ASAN_OPTIONS':'detect_leaks=1:halt_on_error=1',
                                               'UBSAN_OPTIONS':'halt_on_error=1'})
