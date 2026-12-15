#!/usr/bin/env python3
"""Run the production PMI8998 polling functions on a read-only, fault-injecting bus."""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / 'drivers/board/battery.c').read_text()
body = source[source.index('#define FG_BATT_SOC_PERIPH'):source.index('static void\npmi8998_fg_thread')]
header = (root / 'include/board/input.h').read_text()
state = header[header.index('struct hakios_battery_state {'):header.index('void hakios_battery_report(')]
harness = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
struct hakios_spmi { uint32_t channels; };
static uint8_t regs[4][256];
static uint32_t maps[4] = { 0x24000, 0x24100, 0x21000, 0x21300 };
static bool locked;
static unsigned locks, reads, soc_reads, mismatch_reads, fail_at, reports;
static unsigned long long battery_failures;
static uint32_t hakios_spmi_channel_map(struct hakios_spmi *a, uint32_t c) { assert(c<a->channels); return maps[c]; }
#define SPMI_ID_OF(m) (((m)>>8)&0xfff)
static uintptr_t hakios_spmi_observer(struct hakios_spmi *a, uint32_t c) { assert(c<a->channels); return c; }
static void hakios_spmi_lock(void) { assert(!locked); locked=true; locks++; }
static void hakios_spmi_unlock(void) { assert(locked); locked=false; }
static const char *hakios_spmi_read(uintptr_t c, uint8_t r, uint8_t *out, uint32_t n) {
 assert(locked && c<4 && (unsigned)r+n<=256); reads++;
 if(reads==fail_at) return "injected";
 memcpy(out, regs[c]+r, n);
 if(c==0 && r==9) { assert(n==2); soc_reads++; if(soc_reads<=mismatch_reads) out[1]^=1; }
 return NULL;
}
'''
harness += state + r'''
static struct hakios_battery_state report;
static void hakios_battery_report(const struct hakios_battery_state *b) { report=*b; reports++; }
static int say(const char *fmt, ...) { (void)fmt; return 0; }
#define printf say
'''
harness += body + r'''
#undef printf
static void reset(void) {
 memset(regs,0,sizeof(regs)); fg_arb.channels=4; locked=false; reads=locks=soc_reads=mismatch_reads=fail_at=reports=0;
 battery_failures=0; fg_soc_chan=0; fg_info_chan=1; fg_chgr_chan=2; fg_usbin_chan=3;
 fg_has_chgr=fg_has_usbin=true;
 regs[0][5]=0x10; regs[1][5]=0x11; regs[0][9]=regs[0][10]=128;
 regs[1][0xa0]=0; regs[1][0xa1]=0x80; /* 4 V */
 regs[1][0xa2]=0; regs[1][0xa3]=0xfc; /* negative gauge current: charging */
 regs[1][0x50]=0xb0; regs[1][0x51]=0xfc; /* masked 1200 quarter kelvin */
}
int main(void) {
 reset(); uint32_t c=99; assert(fg_find_channel(&fg_arb,0x241,&c) && c==1);
 assert(!fg_find_channel(&fg_arb,0x341,&c)); assert(fg_identify() && reads==2 && !locked);
 for(unsigned bad=0;bad<2;bad++) { reset(); regs[bad][5]^=1; assert(!fg_identify() && !locked); }
 for(unsigned at=1;at<=2;at++) { reset(); fail_at=at; assert(!fg_identify() && !locked); }
 for(unsigned raw=0;raw<256;raw++) {
  reset(); regs[0][9]=regs[0][10]=raw; int v=-1; assert(fg_soc_read(&v)==NULL);
  assert(v==(raw==255?10000:raw==0?0:100+((int)raw-1)*9800/253)); assert(locks==1 && !locked);
 }
 reset(); mismatch_reads=4; int v=-1; assert(fg_soc_read(&v)==NULL && soc_reads==5 && v>0 && !locked);
 reset(); mismatch_reads=5; v=-123; assert(fg_soc_read(&v)!=NULL && soc_reads==5 && v==-123 && !locked);
 for(unsigned at=1;at<=4;at++) { reset(); fail_at=at; pmi8998_fg_poll(); assert(reports==0 && battery_failures==1 && !locked); }
 reset(); mismatch_reads=5; pmi8998_fg_poll(); assert(reports==0 && battery_failures==1);
 for(unsigned plugged=0;plugged<2;plugged++) for(unsigned st=0;st<8;st++) {
  reset(); regs[3][0x10]=plugged?0x10:0; regs[2][6]=0xa0|st; pmi8998_fg_poll();
  assert(reports==1 && report.external==(int)plugged && report.usb_type==(int)plugged);
   assert(report.status==(!plugged?2:st<=4?1:st<=6?4:3));
  assert(report.voltage_uv==3999989 && report.current_ua==499999 && report.temperature_hundredths==2685);
  assert(reads==locks && !locked);
  }
  /* Status2 BAT_OV inhibits charging/full, for every status1 state. Bits
   * other than BAT_OV must not be mistaken for it (the reference has a
   * reg-vs-val typo in smbx_ov_status; do not reproduce that implementation). */
  for(unsigned st=0;st<8;st++) for(unsigned error=0;error<256;error++) {
   reset(); regs[3][0x10]=0x10; regs[2][6]=st; regs[2][7]=error; pmi8998_fg_poll();
   assert(report.status==((error&0x20)?3:st<=4?1:st<=6?4:3));
   assert(report.external==1 && reads==7 && !locked);
  }
 reset(); regs[1][0xa3]=4; pmi8998_fg_poll(); assert(report.current_ua==-499999);
  reset(); regs[3][0x10]=0x10; fail_at=6; pmi8998_fg_poll(); assert(reports==1 && report.external==1 && report.status==3);
  reset(); regs[3][0x10]=0x10; fail_at=7; pmi8998_fg_poll(); assert(reports==1 && report.external==1 && report.status==3);
 reset(); fail_at=5; pmi8998_fg_poll(); assert(reports==1 && report.external==0 && report.status==2);
 reset(); fg_has_chgr=false; regs[3][0x10]=0x10; pmi8998_fg_poll(); assert(report.status==3);
 reset(); fg_has_usbin=false; pmi8998_fg_poll(); assert(report.status==2 && report.external==0);
  puts("PMI8998: 256 SOC values, shadow retries, subtypes, transport failures, units/sign, all charger states/256 error bytes PASS");
}
'''
with tempfile.TemporaryDirectory(prefix='pmi8998-', dir='/tmp') as tmp:
    src = Path(tmp) / 'test.c'
    src.write_text(harness)
    for flags in ([], ['-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-fno-sanitize-recover=undefined']):
        exe = Path(tmp) / ('sanitized' if flags else 'normal')
        subprocess.run([os.environ.get('CC', 'cc'), '-std=c11', '-Wall', '-Wextra', '-Werror', *flags,
                        str(src), '-o', str(exe)], check=True)
        subprocess.run([str(exe)], check=True)
