#!/usr/bin/env python3
"""Production LX worker/disable/detach boundaries with controlled interleavings."""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = Path(os.environ.get('LX_SOURCE', root / 'drivers/board/lx.c')).read_text()
dispatch = source[source.index('static void\nlx_irq_dispatch'):source.index('static void\nlx_irq_runs')]
drain = source[source.index('void\nlx_os_irq_enable'):source.index('unsigned long long\nlx_os_irq_count')]
harness = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define LX_VECTORS 32
#define THREAD_UNINT 1
#define LCK_SLEEP_DEFAULT 0
#define os_atomic_and(p,v,o) (*(p)&=(v))
#define os_atomic_store(p,v,o) (*(p)=(v))
typedef uintptr_t event_t;
static struct { void (*function)(void *); void *argument; bool attached, enabled, draining; uint32_t generation; } lx_vector[LX_VECTORS];
static uint32_t lx_irq_first=100, lx_irq_pending, lx_irq_running;
static int lx_irq_lock, lx_irq_thread=1, self=2;
static bool lx_irq_detaching;
static unsigned locked, masks, unmasks, detaches, sleeps, calls, wakes, cases;
static unsigned interleave;
static int current_thread(void) { return self; }
static void lck_mtx_lock(int *l) { (void)l;assert(!locked);locked=1; }
static void lck_mtx_unlock(int *l) { (void)l;assert(locked);locked=0; }
static void gic_v3_spi_mask(unsigned n) { assert(n>=100 && n<132);masks++; }
static void gic_v3_spi_unmask(unsigned n) { assert(n>=100 && n<132);unmasks++; }
static void thread_wakeup(event_t e) { (void)e;wakes++; }
static void lx_irq_dispatch(unsigned v, uint32_t generation);
void lx_os_irq_enable(unsigned v);
void lx_os_irq_disable(unsigned v);
static void gic_v3_spi_detach(unsigned n) {
 assert(n>=100 && n<132 && lx_irq_detaching && !locked);detaches++;
 lx_os_irq_enable(n-100);assert(!unmasks);lx_irq_dispatch(n-100,lx_vector[n-100].generation);assert(!calls);
}
static void lck_mtx_sleep(int *l, int mode, event_t event, int state) {
 (void)mode;(void)event;(void)state;assert(locked && interleave);sleeps++;
 lck_mtx_unlock(l);
 if(interleave==1) {
  /* The active callback tries to rearm while an external disable drains it. */
  self=1;lx_os_irq_enable(2);assert(!unmasks);
  /* Reentrant disable from this same worker must never sleep on its drainer. */
  lx_os_irq_disable(2);assert(sleeps==1);self=2;lx_irq_running=0;
 } else if(interleave==2) {
  assert(lx_irq_detaching);lx_os_irq_enable(2);assert(!unmasks);lx_irq_running=0;
 } else if(interleave==3) {
  /* Another disable completed while we slept; preserve disabled state. */
  lx_vector[2].draining=false;
  } else if(interleave==4) {
  /* First detach completed while this second detach waited. */
   lx_irq_detaching=false;lx_vector[2].attached=false;
  } else if(interleave==5) {
   lx_vector[2].draining=false;lx_vector[2].attached=false;
  } else if(interleave==6) {
   /* Old disable wakes after detach and a new registration. It cannot change
    * the new handler's enabled/draining state. */
   lx_vector[2].generation++;lx_vector[2].draining=false;lx_vector[2].enabled=true;
   lx_irq_running=0;
  } else if(interleave==7) {
   /* Detach changes the generation before the active callback returns. */
   if(sleeps==1) lx_vector[2].generation++;
   else { assert(sleeps==2);lx_irq_running=0; }
 }
 lck_mtx_lock(l);
}
@DISPATCH@
@DRAIN@
static void callback(void *p) { assert(p==(void *)7 && !locked);calls++; }
static void reset(void) {
 memset(lx_vector,0,sizeof(lx_vector));lx_vector[2].function=callback;lx_vector[2].argument=(void *)7;
 lx_vector[2].attached=true;lx_irq_pending=lx_irq_running=0;lx_irq_detaching=false;
 self=2;masks=unmasks=detaches=sleeps=calls=wakes=0;interleave=0;assert(!locked);
}
int main(void) {
 reset();lx_irq_dispatch(2,0);assert(!calls);cases++;
 reset();lx_os_irq_enable(2);assert(unmasks==1);lx_irq_dispatch(2,0);assert(calls==1 && !lx_irq_running);cases++;
 reset();lx_vector[2].enabled=true;lx_irq_pending=4;lx_os_irq_disable(2);
 assert(!lx_vector[2].enabled && !lx_irq_pending && masks==1);lx_irq_dispatch(2,0);assert(!calls);cases++;
 reset();lx_vector[2].enabled=true;lx_irq_running=4;interleave=1;
 lx_os_irq_disable(2);assert(sleeps==1 && !unmasks && !lx_vector[2].draining && !lx_vector[2].enabled);
 lx_irq_dispatch(2,0);assert(!calls);cases++;
 reset();self=1;lx_vector[2].enabled=true;lx_irq_running=4;
 lx_os_irq_disable(2);assert(!sleeps && !lx_vector[2].enabled && masks==1);cases++;
  reset();lx_vector[2].draining=true;interleave=3;lx_os_irq_disable(2);assert(sleeps==1 && masks==1);cases++;
  reset();lx_vector[2].draining=true;interleave=5;lx_os_irq_disable(2);assert(sleeps==1 && !masks);cases++;
  reset();lx_vector[2].draining=true;interleave=6;lx_os_irq_disable(2);
  assert(sleeps==1 && !masks && lx_vector[2].enabled);cases++;
  reset();lx_vector[2].enabled=true;lx_irq_running=4;interleave=6;lx_os_irq_disable(2);
  assert(sleeps==1 && masks==1 && lx_vector[2].enabled && !lx_vector[2].draining);cases++;
 reset();lx_vector[2].enabled=true;lx_irq_pending=4;lx_irq_running=4;interleave=2;
 lx_os_irq_detach_all();assert(sleeps==1 && detaches==1 && masks==1 && !lx_irq_pending && !lx_irq_detaching);cases++;
 reset();lx_irq_detaching=true;interleave=4;lx_os_irq_detach_all();
 assert(sleeps==1 && !detaches && !lx_irq_detaching);cases++;
 reset();self=1;lx_irq_detaching=true;lx_os_irq_detach_all();assert(!sleeps && !detaches);lx_irq_detaching=false;cases++;
  reset();lx_vector[2].attached=false;lx_os_irq_disable(2);lx_os_irq_enable(2);
  lx_os_irq_disable(32);lx_os_irq_enable(32);assert(!masks && !unmasks && !sleeps);cases++;
  reset();lx_vector[2].generation=2;lx_vector[2].enabled=true;
  lx_irq_dispatch(2,1);assert(!calls && !lx_irq_running);
  lx_irq_dispatch(2,2);assert(calls==1 && !lx_irq_running);cases++;
  reset();lx_vector[2].enabled=true;lx_os_irq_disable(2);lx_os_irq_enable(2);
  lx_irq_dispatch(2,0);assert(!calls);lx_irq_dispatch(2,lx_vector[2].generation);assert(calls==1);cases++;
  reset();lx_vector[2].enabled=true;lx_irq_running=4;interleave=7;lx_os_irq_disable(2);
  assert(sleeps==2 && !lx_irq_running);cases++;
  reset();lx_vector[2].draining=true;lx_irq_running=4;interleave=7;lx_os_irq_disable(2);
  assert(sleeps==2 && !lx_irq_running);cases++;
 printf("LX IRQ drainage and queued callback exclusion: %u scenarios PASS\n",cases);
}
'''.replace('@DISPATCH@', dispatch).replace('@DRAIN@', drain)
with tempfile.TemporaryDirectory(prefix='lx-irq-drain-', dir='/tmp') as directory:
    work = Path(directory)
    (work / 'test.c').write_text(harness)
    for mode in ('normal', 'sanitized'):
        flags = [] if mode == 'normal' else ['-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-fno-omit-frame-pointer']
        binary = work / mode
        subprocess.run([os.environ.get('CC', 'clang'), '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-O1', *flags,
                        str(work / 'test.c'), '-o', str(binary)], check=True)
        subprocess.run([str(binary)], check=True, env=dict(os.environ, ASAN_OPTIONS='detect_leaks=1:halt_on_error=1', UBSAN_OPTIONS='halt_on_error=1'))
