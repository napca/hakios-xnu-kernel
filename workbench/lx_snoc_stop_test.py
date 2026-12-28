#!/usr/bin/env python3
"""Production ath10k start, stop and TX with deterministic callback interleavings."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
src = (root / 'kernel/lx/src-ath10k/lx_ath10k_bus.c').read_text()
state = src[src.index('static struct {'):src.index('/* sdm845.dtsi')]
body = src[src.index('static void stop_generation'):src.index('void DELAY')]
harness = r'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
struct mutex { int init; };
struct platform_device { int dummy; };
struct ath10k { int dev_flags; } ar = {1};
typedef int (*irq_handler_t)(int, void *);
@STATE@
#define ATH10K_DBG_BOOT 1
#define ATH10K_DBG_QMI 2
#define ATH10K_DBG_SNOC 4
#define ATH10K_FLAG_CORE_REGISTERED 1
static int ath10k_debug_mask;
static bool locked, cancel_prepare, cancel_offer, fail_probe, stop_in_tx, newer, retired;
static bool claim_ok = true, release_ok = true;
static unsigned elapsed, removed, detached, finished, launched, released_at, claims, releases;
int lx_start(void);
void lx_stop(void);
int lx_transmit(const unsigned char *,unsigned long);
static int lx_os_snoc_mmio_claim(void) { assert(!locked); claims++; return claim_ok; }
static int lx_os_snoc_mmio_release(void) { assert(!locked); releases++; return release_ok; }
static void lx_os_lock(void) { assert(!locked); locked=true; }
static void lx_os_unlock(void) { assert(locked); locked=false; }
static void lx_tell(const char *msg,...) { (void)msg; assert(!locked); }
static void lx_pause_ms(unsigned ms) {
 assert(!locked); elapsed+=ms;
 if (ms==1) { assert(!bus.run); bus.worker=false; }
 if (released_at && elapsed==released_at) {
  bus.tx_active=0;
  if (newer) { bus.generation++; bus.stop_requested=false; }
 }
}
static void lx_station_say(void) { assert(!bus.tx_active && !bus.starting && bus.stopping); }
static void lx_memory_say(void) {}
static void lx_station_withdraw(void) { assert(lx_transmit(NULL,0)==ENETDOWN); }
static void lx_station_leave(void) {}
static void lx_ath10k_platform_stop(void) {
 assert(bus.up && !locked && bus.stopping && !bus.starting);
 assert(lx_start()==EBUSY); lx_stop(); bus.up=false; removed++;
}
static void lx_os_irq_detach_all(void) { assert(!bus.worker && !bus.up); detached++; }
static bool lx_pool_finish_packets(void) { assert(detached==finished+1); finished++; return true; }
static bool lx_pool_dma_available(void) { assert(!locked); return !retired; }
static int lx_prepare(void) { if (cancel_prepare) lx_stop(); return 0; }
static int lx_os_option(const char *name) { return !strcmp(name,"wifi_lx") ? 2 : !strcmp(name,"wifi_station"); }
static void mutex_init(struct mutex *m) { m->init=1; }
static void rings(void *p) { (void)p; }
static int lx_os_thread(const char *s,void (*fn)(void *),void *arg) {
 assert(s && fn==rings && !arg && !locked); launched++; return 0;
}
static int lx_ath10k_platform_start(void) { if(fail_probe)return -EIO; bus.up=true; return 0; }
static struct ath10k *platform_get_drvdata(struct platform_device *p) { assert(p==&bus.pdev);return &ar; }
static unsigned long long lx_os_nanoseconds(void) { return elapsed*1000000ull; }
static bool test_bit(int bit, int *p) { return *p & bit; }
static int lx_station_offer(void) {
 assert(!retired);
 assert(lx_transmit(NULL,0)==ENETDOWN);
 if(cancel_offer) { lx_stop(); assert(bus.up && bus.starting && bus.worker && !bus.stopping); }
 return 0;
}
static int lx_station_join(void) { return EIO; }
static int lx_station_scan(void) { return EIO; }
static int lx_station_send(const unsigned char *frame,unsigned long n) {
 assert(!locked && frame && n && bus.tx_active==1);
 if(stop_in_tx) { lx_stop(); assert(bus.up && bus.stop_requested && bus.worker); }
 return EIO;
}
@BODY@
int main(void) {
 lx_stop(); assert(!locked && !detached && lx_transmit(NULL,0)==ENETDOWN);
 cancel_prepare=true; assert(lx_start()==EINTR && !launched && elapsed==15000);
 cancel_prepare=false; fail_probe=true;
 assert(lx_start()==EIO && !removed && detached==1 && finished==1 && ath10k_debug_mask==7);
 fail_probe=false; cancel_offer=true; elapsed=0;
 assert(lx_start()==EINTR && elapsed==15001 && removed==1 && finished==2);
 cancel_offer=false; assert(!lx_start());
 stop_in_tx=true; unsigned char frame=0;
 assert(lx_transmit(&frame,1)==EIO && !bus.tx_active && removed==1);
 assert(lx_transmit(&frame,1)==ENETDOWN && lx_start()==EBUSY);
 lx_stop(); lx_stop(); assert(removed==2 && finished==3);
 assert(!lx_start()); elapsed=0; released_at=30; bus.tx_active=1;
 lx_stop(); assert(removed==3 && finished==4 && elapsed==31);
 assert(!lx_start()); elapsed=0; newer=true; bus.tx_active=1;
 lx_stop(); assert(removed==3 && bus.up && !bus.stop_requested && elapsed==30);
 lx_stop(); assert(removed==4 && finished==5 && !locked);
 retired=true; assert(lx_start()==EBUSY && !bus.up && removed==5 && finished==6);
 unsigned c0=claims, r0=releases, rem=removed, det=detached, fin=finished;
 claim_ok=false;
 assert(lx_start()==EBUSY && claims==c0+1 && releases==r0 && removed==rem &&
     detached==det+1 && finished==fin+1 && !bus.mmio_claimed && !bus.up && !locked);
 claim_ok=true; release_ok=false; retired=false;
 assert(!lx_start() && !bus.starting && bus.mmio_claimed);
 lx_stop();
 assert(removed==rem+1 && detached==det+2 && finished==fin+2 && bus.mmio_claimed && !locked);
 release_ok=true;
 assert(releases==r0+1 && !lx_start());
 lx_stop();
 assert(removed==rem+2 && finished==fin+3 && !bus.mmio_claimed && releases==r0+2 && !locked);
 puts("SNOC lifecycle: probe, offer, TX timeout, drain, concurrent stop, generation change, MMIO claim/release PASS");
}
'''.replace('@STATE@', state).replace('@BODY@', body)
with tempfile.TemporaryDirectory(dir='/tmp') as tmp:
    exe = Path(tmp) / 'test'
    for flags in ([], ['-fsanitize=address,undefined', '-fno-sanitize-recover=all']):
        subprocess.run(['clang', '-Wall', '-Wextra', '-Werror', '-std=gnu11', '-O1', *flags,
                        '-x', 'c', '-', '-o', exe], text=True, input=harness, check=True)
        subprocess.run([exe], timeout=10, check=True)
