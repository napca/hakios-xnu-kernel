#!/usr/bin/env python3
"""Exercise production battery startup selection without touching a real bus."""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / 'drivers/board/battery.c').read_text()
body = source[source.index('void\nhakios_battery_init(void)'):]
harness = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
typedef uintptr_t vm_offset_t;
typedef int thread_t;
#define KERN_SUCCESS 0
#define HAKIOS_HAS_BATTERY_UEFI 1
#define HAKIOS_HAS_BATTERY_PMI8998 2
#define LOADER_PAGE_SIZE 0x4000UL
#define LOADER_BATTERY_MAGIC 0x2154544142574452ULL
#define LOADER_BATTERY_VERSION 1
#define FG_BATT_SOC_PERIPH 0x240
#define FG_BATT_INFO_PERIPH 0x241
#define SMB2_CHGR_PERIPH 0x210
#define SMB2_USBIN_PERIPH 0x213
struct loader_battery { uint64_t magic; unsigned version, size; };
static struct loader_battery cache;
static volatile struct loader_battery *shared_battery;
static unsigned features, enabled, starts, releases, mappings, bus_maps, finds, identifies;
static unsigned battery_shown_override, fg_soc_chan, fg_info_chan, fg_chgr_chan, fg_usbin_chan;
static bool fg_has_chgr, fg_has_usbin, map_ok, identify_ok;
static uint16_t missing;
static uintptr_t address;
static int fg_arb;
static bool hakios_board_has(unsigned feature) { return (features & feature) != 0; }
static bool PE_parse_boot_argn(const char *name, void *out, unsigned size) {
 if (!strcmp(name,"battery")) { assert(size==sizeof(enabled)); memcpy(out,&enabled,size); return true; }
 if (!strcmp(name,"battery_shared_pa")) { assert(size==sizeof(address)); memcpy(out,&address,size); return address!=0; }
 return false;
}
static uintptr_t ml_io_map(uintptr_t pa, unsigned size) {
 assert(pa==0x10000 && size==LOADER_PAGE_SIZE); mappings++; return (uintptr_t)&cache;
}
static bool hakios_spmi_map(int *a) { assert(a==&fg_arb); bus_maps++; return map_ok; }
static bool fg_find_channel(int *a, uint16_t p, unsigned *out) {
 assert(a==&fg_arb); finds++; *out=p; return p!=missing;
}
static bool fg_identify(void) { identifies++; return identify_ok; }
static void battery_thread(void) {}
static void pmi8998_fg_thread(void) {}
static void (*started)(void);
static int kernel_thread_start(void (*fn)(void), void *arg, int *thread) {
 assert(arg==NULL); starts++; started=fn; *thread=42; return KERN_SUCCESS;
}
static void thread_deallocate(int thread) { assert(thread==42); releases++; }
static int say(const char *fmt, ...) { (void)fmt; return 0; }
#define printf say
'''
harness += body + r'''
#undef printf
static void reset(void) {
 features=enabled=starts=releases=mappings=bus_maps=finds=identifies=0;
 started=NULL; address=missing=0; map_ok=identify_ok=true;
 cache=(struct loader_battery){LOADER_BATTERY_MAGIC,1,sizeof(cache)};
}
int main(void) {
 for(unsigned f=0;f<4;f++) for(unsigned on=0;on<2;on++) for(unsigned pa=0;pa<2;pa++) {
  reset(); features=f; enabled=on; address=pa?0x10000:0;
  hakios_battery_init();
  bool loader=on && (f&1) && pa, native=on && !loader && (f&2);
  assert(mappings==(unsigned)loader && bus_maps==(unsigned)native);
  assert(starts==(unsigned)(loader||native) && releases==starts);
  assert(started==(loader?battery_thread:native?pmi8998_fg_thread:NULL));
  assert(finds==(native?4u:0u) && identifies==(unsigned)native);
 }
 for(unsigned bad=0;bad<4;bad++) {
  reset(); enabled=1; features=2;
  if(bad==0) map_ok=false;
  if(bad==1) missing=FG_BATT_SOC_PERIPH;
  if(bad==2) missing=FG_BATT_INFO_PERIPH;
  if(bad==3) identify_ok=false;
  hakios_battery_init(); assert(bus_maps==1 && starts==0 && releases==0);
 }
 for(unsigned p=0;p<2;p++) {
  reset(); enabled=1; features=2; missing=p?SMB2_USBIN_PERIPH:SMB2_CHGR_PERIPH;
  hakios_battery_init(); assert(starts==1 && fg_has_chgr==(bool)p && fg_has_usbin==!p);
 }
 reset(); enabled=1; features=3; address=0x10000; cache.magic=0;
 hakios_battery_init(); assert(mappings==1 && bus_maps==0 && starts==0);
 puts("PMI8998 startup: 16 source/argument combinations, probe failures, optional charger channels and bad cache PASS");
}
'''
with tempfile.TemporaryDirectory(prefix='pmi8998-init-', dir='/tmp') as tmp:
    src = Path(tmp) / 'test.c'
    src.write_text(harness)
    for flags in ([], ['-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-fno-sanitize-recover=undefined']):
        exe = Path(tmp) / ('sanitized' if flags else 'normal')
        subprocess.run([os.environ.get('CC', 'cc'), '-std=c11', '-Wall', '-Wextra', '-Werror', *flags,
                        str(src), '-o', str(exe)], check=True)
        subprocess.run([str(exe)], check=True)
