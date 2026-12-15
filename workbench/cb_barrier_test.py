#!/usr/bin/env python3
"""Exercise the production bounded barrier with real libdispatch workers."""
from pathlib import Path
import subprocess
import tempfile

src = (Path(__file__).resolve().parents[1]/'darwin/userland/cb_barrier.c').read_text()
unit = r'''
#include <assert.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <dispatch/dispatch.h>
#define QOS_CLASS_UTILITY DISPATCH_QUEUE_PRIORITY_DEFAULT
typedef void *id, *SEL, *CFTypeRef;
static atomic_uint refs, calls, warnings;
static dispatch_semaphore_t gate;
static void CFRetain(id obj) { assert(obj); atomic_fetch_add(&refs,1); }
static void CFRelease(id obj) { assert(obj && atomic_fetch_sub(&refs,1)==1); }
static void cb_say(const char *s) { assert(s); atomic_fetch_add(&warnings,1); }
static void barrier(id obj, SEL sel) {
    assert(obj && !sel && atomic_load(&refs)==1);
    atomic_fetch_add(&calls,1);
    if (gate) dispatch_semaphore_wait(gate,DISPATCH_TIME_FOREVER);
}
''' + src[src.index('#define CB_BARRIER_MS'):src.index('static void\ncb_say')] + src[src.index('static void\ncb_barrier_bounded'):src.index('static void\ncb_hook')] + r'''
int main(void) {
    cb_original=barrier;
    gate=dispatch_semaphore_create(0);
    cb_barrier_bounded(&refs,NULL);
    assert(cb_stuck && warnings==1 && refs==1);
    for (int i=0;i<20;i++) cb_barrier_bounded(&refs,NULL);
    assert(warnings==1 && refs==1);
    dispatch_semaphore_signal(gate);
    dispatch_time_t limit=dispatch_time(DISPATCH_TIME_NOW,2*NSEC_PER_SEC);
    while (cb_stuck) assert(dispatch_time(DISPATCH_TIME_NOW,0)<limit);
    assert(!refs && calls==1);
    dispatch_release(gate);
    gate=NULL;
    for (int i=0;i<100;i++) cb_barrier_bounded(&refs,NULL);
    assert(!cb_stuck && calls==101 && !refs && warnings==1);
}
'''
with tempfile.TemporaryDirectory() as td:
    exe = Path(td)/'barrier'
    for flags in ([], ['-fsanitize=address,undefined','-fno-sanitize-recover=all']):
        subprocess.run(['clang','-x','c','-','-O1','-fblocks',*flags,'-ldispatch','-lBlocksRuntime','-o',exe],
                       input=unit, text=True, check=True)
        subprocess.run([exe], check=True, timeout=6)
        print('bounded barrier: timeout, late release, suppression and recovery passed', flags)
