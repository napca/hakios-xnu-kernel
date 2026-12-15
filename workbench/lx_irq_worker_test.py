#!/usr/bin/env python3
"""Execute the production IRQ worker loop with deterministic wake/cancel races."""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = Path(os.environ.get('LX_SOURCE', root / 'drivers/board/lx.c')).read_text()
worker = source[source.index('static void\nlx_irq_dispatch'):source.index('int\nlx_os_irq_msi')]
drain = source[source.index('void\nlx_os_irq_enable'):source.index('unsigned long long\nlx_os_irq_count')]
code = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <setjmp.h>
#define __unused __attribute__((unused))
#define LX_VECTORS 32
#define THREAD_UNINT 1
#define THREAD_AWAKENED 2
#define THREAD_CONTINUE_NULL 0
#define LCK_SLEEP_DEFAULT 0
#define os_atomic_xchg(p,v,o) exchange(p,v)
#define os_atomic_and(p,v,o) (*(p)&=(v))
#define os_atomic_store(p,v,o) (*(p)=(v))
typedef uintptr_t event_t;
typedef int wait_result_t;
static struct { void (*function)(void *); void *argument; bool attached, enabled, draining; uint32_t generation; } lx_vector[LX_VECTORS];
static uint32_t lx_irq_first=100, lx_irq_pending, lx_irq_running;
static int lx_irq_lock, lx_irq_thread=1;
static bool lx_irq_detaching, armed;
static unsigned locked, mode, calls[32], cases, clears, waits, blocks, masks;
static uint32_t inject_wait, inject_block;
static jmp_buf finished;
static int current_thread(void) { return lx_irq_thread; }
static void lck_mtx_lock(int *l) { (void)l;assert(!locked);locked=1; }
static void lck_mtx_unlock(int *l) { (void)l;assert(locked);locked=0; }
static void gic_v3_spi_mask(unsigned n) { assert(n>=100 && n<132);masks++; }
static void gic_v3_spi_unmask(unsigned n) { assert(n>=100 && n<132 && locked); }
static void gic_v3_spi_detach(unsigned n) { assert(n>=100 && n<132 && !locked); }
static void thread_wakeup(event_t e) { (void)e; }
static void lck_mtx_sleep(int *l,int m,event_t e,int s) { (void)l;(void)m;(void)e;(void)s;assert(0); }
static void assert_wait(event_t e,int s) {
 assert(e==(event_t)&lx_irq_pending && s==THREAD_UNINT && locked && !armed);
 armed=true;waits++;lx_irq_pending|=inject_wait;inject_wait=0;
}
static uint32_t exchange(uint32_t *p,uint32_t n) { assert(locked && armed);uint32_t old=*p;*p=n;return old; }
static void clear_wait(int t,int r) { assert(t==1 && r==THREAD_AWAKENED && armed && locked);armed=false;clears++; }
static void thread_block(int continuation) {
 assert(!continuation && !locked && armed);armed=false;blocks++;
 if(inject_block) { lx_irq_pending|=inject_block;inject_block=0;return; }
 longjmp(finished,1);
}
@WORKER@
@DRAIN@
static void callback(void *p) {
 unsigned v=(uintptr_t)p;assert(!locked && lx_irq_running==(1u<<v));calls[v]++;
 if(v==2 && mode==1) { lx_os_irq_disable(3);lx_os_irq_enable(3); }
 if(v==2 && mode==2) { lx_os_irq_detach_all(); }
 if(v==2 && mode==3) { lx_os_irq_disable(2);lx_irq_pending|=4; }
 if(v==2 && mode==4) { lx_irq_pending|=8; }
 if(v==2 && mode==5) { lx_irq_pending|=8;lx_os_irq_disable(3);lx_os_irq_enable(3); }
}
static void run(void) {
 if(!setjmp(finished)) lx_irq_runs(NULL,0);
 assert(!locked && !armed && !lx_irq_running);
}
static void reset(void) {
 memset(lx_vector,0,sizeof(lx_vector));memset(calls,0,sizeof(calls));
 for(unsigned v=0;v<32;v++) {
  lx_vector[v].attached=lx_vector[v].enabled=true;
  lx_vector[v].function=callback;lx_vector[v].argument=(void *)(uintptr_t)v;
 }
 lx_irq_pending=lx_irq_running=0;lx_irq_detaching=false;armed=false;
 locked=mode=clears=waits=blocks=masks=0;inject_wait=inject_block=0;
}
int main(void) {
 reset();run();assert(!clears && waits==1 && blocks==1);cases++;
 reset();lx_irq_pending=4|0x80000000u;run();assert(calls[2]==1 && calls[31]==1 && clears==1);cases++;
 reset();inject_wait=4;run();assert(calls[2]==1 && clears==1);cases++;
 reset();inject_block=4;run();assert(calls[2]==1 && blocks==2 && clears==1);cases++;
 reset();mode=1;lx_irq_pending=12;run();assert(calls[2]==1 && !calls[3] && lx_vector[3].enabled);cases++;
 reset();mode=2;lx_irq_pending=12;run();assert(calls[2]==1 && !calls[3] && masks==32);cases++;
 reset();mode=3;lx_irq_pending=4;run();assert(calls[2]==1 && clears==2 && !lx_vector[2].enabled);cases++;
 reset();mode=4;lx_irq_pending=4;run();assert(calls[2]==1 && calls[3]==1 && clears==2);cases++;
 reset();mode=5;lx_irq_pending=4;run();assert(calls[2]==1 && !calls[3] && clears==1);cases++;
 printf("LX production IRQ worker: %u scenarios PASS\n",cases);
}
'''.replace('@WORKER@', worker).replace('@DRAIN@', drain)
with tempfile.TemporaryDirectory(prefix='lx-irq-worker-', dir='/tmp') as directory:
    work = Path(directory)
    (work / 'test.c').write_text(code)
    for mode in ('normal', 'sanitized'):
        flags = [] if mode == 'normal' else ['-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-fno-omit-frame-pointer']
        binary = work / mode
        subprocess.run([os.environ.get('CC', 'clang'), '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-O1', *flags,
                        str(work / 'test.c'), '-o', str(binary)], check=True)
        subprocess.run([str(binary)], check=True, env=dict(os.environ, ASAN_OPTIONS='detect_leaks=1:halt_on_error=1', UBSAN_OPTIONS='halt_on_error=1'))
