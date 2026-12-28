#!/usr/bin/env python3
"""Production LX IRQ registration/arrival, deterministic locking model, no GIC."""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = Path(os.environ.get('LX_SOURCE', root / 'drivers/board/lx.c')).read_text()
arrive = source[source.index('static void\nlx_irq_arrived'):source.index('static void\nlx_irq_dispatch')]
attach = source[source.index('int\nlx_os_irq_attach'):source.index('void\nlx_os_irq_enable')]
harness = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include "include/board/lx.h"
#include "workbench/peripheral_fixture.h"
#define __unused __attribute__((unused))
#define LX_VECTORS 32
#define THREAD_NULL 0
#define KERN_SUCCESS 0
#define KERN_NAME_EXISTS 13
#define os_atomic_or(p,v,order) (*(p) |= (v))
typedef int kern_return_t;
typedef int thread_t;
typedef uintptr_t event_t;
static struct hakios_board board;
static const struct hakios_board *selected;
static unsigned route = LX_BACKEND_ATH11K;
static bool irq_lines_ok;
static uint32_t irq_lines_first;
static unsigned irq_line_calls;
static unsigned gic_low = 100, gic_span = 32;
const struct hakios_board *hakios_board(void) { return selected; }
unsigned lx_backend_id(void) { return route; }
static unsigned lx_radio_route(void) { return route; }
bool mi8_lx_irq_lines(uint32_t *first) {
 irq_line_calls++;
 if(!irq_lines_ok) return false;
 *first=irq_lines_first; return true;
}
static struct { void (*function)(void *); void *argument; bool attached, enabled, draining; uint32_t generation; } lx_vector[LX_VECTORS];
static bool lx_irq_detaching;
static uint32_t lx_irq_first=100, lx_irq_pending;
static thread_t lx_irq_thread;
static int lx_irq_lock, locked, attach_result, thread_result;
static unsigned registrations, threads, masks, wakes;
static void lck_mtx_lock(int *lock) { (void)lock; assert(!locked); locked=1; }
static void lck_mtx_unlock(int *lock) { (void)lock; assert(locked); locked=0; }
static void lx_irq_runs(void *p, int r) { (void)p; (void)r; }
static int kernel_thread_start(void (*fn)(void *,int), void *p, thread_t *t) {
 (void)fn; (void)p; threads++; if(!thread_result) *t=1; return thread_result;
}
static void thread_set_thread_name(thread_t t, const char *name) { (void)t; (void)name; }
static void hakios_wifi_tell(const char *fmt, ...) { (void)fmt; }
static void gic_v3_spi_mask(unsigned irq) { assert(irq>=gic_low && irq<gic_low+gic_span); masks++; }
static void thread_wakeup(event_t event) { (void)event; wakes++; }
static int gic_v3_spi_attach(unsigned irq, bool edge, void (*fn)(void *,uint32_t), void *p) {
 assert(irq>=gic_low && irq<gic_low+gic_span && edge); registrations++;
 /* A successful GIC attach enables the line before returning. Arrival does
  * not take lx_irq_lock; the worker must wait for publication under it. */
 if(!attach_result) fn(p,irq);
 return attach_result;
}
'''
tests = r'''
static void callback(void *p) { (void)p; }
static void other(void *p) { (void)p; }
int main(int argc, char **argv) {
 assert(argc==2); const char *s=argv[1];
 if(!strcmp(s,"duplicate")) {
  assert(lx_os_irq_attach(2,callback,(void *)1)==0);
  assert(lx_os_irq_attach(2,other,(void *)2)==EBUSY);
  assert(lx_vector[2].attached && lx_vector[2].function==callback && lx_vector[2].argument==(void *)1);
  assert(registrations==1 && threads==1 && masks==2 && lx_irq_pending==4);
 } else if(!strcmp(s,"failed_retry")) {
  attach_result=KERN_NAME_EXISTS; assert(lx_os_irq_attach(2,callback,NULL)==EBUSY && !lx_vector[2].attached);
  attach_result=0; assert(lx_os_irq_attach(2,other,NULL)==0 && lx_vector[2].attached && threads==1);
 } else if(!strcmp(s,"thread_failure")) {
  thread_result=1; assert(lx_os_irq_attach(2,callback,NULL)==ENOMEM);
  assert(!lx_vector[2].attached && !registrations && !locked && !lx_irq_thread);
  thread_result=0; assert(lx_os_irq_attach(2,callback,NULL)==0);
 } else if(!strcmp(s,"invalid")) {
  assert(lx_os_irq_attach(32,callback,NULL)==EINVAL && lx_os_irq_attach(2,NULL,NULL)==EINVAL);
  lx_irq_first=0; assert(lx_os_irq_attach(2,callback,NULL)==EINVAL && !threads && !registrations);
  } else if(!strcmp(s,"arrival_range")) {
  lx_irq_arrived(NULL,99); lx_irq_arrived(NULL,132); lx_irq_arrived(NULL,UINT32_MAX);
  assert(!masks && !wakes && !lx_irq_pending);
   lx_irq_arrived(NULL,131); assert(lx_irq_pending==0x80000000u && masks==1 && wakes==1);
  } else if(!strcmp(s,"detach_registration")) {
   lx_irq_detaching=true;
   assert(lx_os_irq_attach(2,callback,NULL)==EBUSY && !threads && !registrations);
   lx_irq_detaching=false;assert(!lx_os_irq_attach(2,callback,NULL));
  } else if(!strcmp(s,"snoc_irq")) {
   unsigned calls;
   board=passive_snoc_board; selected=&board; route=LX_BACKEND_ATH10K; lx_irq_first=0;
   assert(lx_os_irq_attach(0,callback,NULL)==EINVAL && !threads && !registrations && !masks && irq_line_calls==1);
   route=LX_BACKEND_NONE; assert(lx_os_irq_attach(0,callback,NULL)==EINVAL && !threads && !registrations);
   route=LX_BACKEND_ATH10K; selected=NULL;
   assert(lx_os_irq_attach(0,callback,NULL)==EINVAL && !threads && !registrations);
   selected=&board; calls=irq_line_calls;
   assert(lx_os_irq_attach(12,callback,NULL)==EINVAL && irq_line_calls==calls && !threads && !registrations);
   irq_lines_ok=true; irq_lines_first=0; calls=irq_line_calls;
   assert(lx_os_irq_attach(0,callback,NULL)==EINVAL && irq_line_calls==calls+1 && !threads && !registrations);
   irq_lines_first=446; irq_lines_ok=false; calls=irq_line_calls;
   assert(lx_os_irq_attach(0,callback,NULL)==EINVAL && irq_line_calls==calls+1 && !threads && !registrations);
   irq_lines_ok=true; gic_low=446; gic_span=12; lx_irq_first=0;
   assert(lx_os_irq_attach(0,callback,(void *)1)==0 && lx_irq_first==446);
   assert(threads==1 && registrations==1 && masks==2 && lx_irq_pending==1);
   assert(lx_os_irq_attach(11,other,(void *)2)==0 && lx_irq_first==446);
   assert(threads==1 && registrations==2 && masks==4 && lx_irq_pending==(1u|(1u<<11)));
   assert(lx_os_irq_attach(12,callback,NULL)==EINVAL && threads==1 && registrations==2 && masks==4);
   board.wifi_snoc.ce_intids[3]=999;
   assert(lx_os_irq_attach(3,callback,NULL)==EINVAL && threads==1 && registrations==2 && masks==4);
   board=passive_snoc_board; selected=NULL;
   assert(lx_os_irq_attach(3,callback,NULL)==EINVAL && threads==1 && registrations==2 && masks==4);
 } else return 2;
 assert(!locked); printf("LX IRQ %s PASS\n",s);
}
'''
with tempfile.TemporaryDirectory(prefix='lx-irq-', dir='/tmp') as directory:
    work = Path(directory)
    code = work / 'test.c'
    code.write_text(harness + arrive + attach + tests)
    for mode in os.environ.get('TEST_MODES', 'normal sanitized').split():
        flags = [] if mode == 'normal' else ['-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-fno-sanitize-recover=all']
        binary = work / mode
        subprocess.run([os.environ.get('CC', 'clang'), '-std=gnu11', '-Wall', '-Wextra', '-Werror',
                        '-O1', *flags, '-I' + str(root), '-I' + str(root / 'drivers'),
                        str(code), '-o', str(binary)], check=True)
        selected = os.environ.get('IRQ_SCENARIOS', '').split() or ('duplicate', 'failed_retry', 'thread_failure', 'invalid', 'arrival_range', 'detach_registration', 'snoc_irq')
        for scenario in selected:
            subprocess.run([str(binary), scenario], check=True)
        print(f'LX IRQ: {len(selected)} scenarios PASS ({mode})', flush=True)
