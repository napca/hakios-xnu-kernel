#!/usr/bin/env python3
"""Production one-shot FW_READY registration, no callbacks/device access."""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = Path(os.environ.get('RPROC_SOURCE', root / 'drivers/board/mi8_rproc.c')).read_text()
body = source[source.index('int\nlx_os_wlfw_wait_ready'):source.index("/* The modem's partition")]
code = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <errno.h>
#include <pthread.h>
static bool admitted,rproc_stopping,wl_fw_ready;
static void (*wl_ready_fn)(void *);
static void *wl_ready_arg;
static pthread_mutex_t wl_ready_lock=PTHREAD_MUTEX_INITIALIZER;
static _Thread_local unsigned locked;
static unsigned locks,cases;
static void *hakios_board(void) {return NULL;}
static bool hakios_wcn3990_startup_ready(void *p) {(void)p;return admitted;}
static void lck_mtx_lock(pthread_mutex_t *p) {assert(!pthread_mutex_lock(p));assert(!locked);locked=1;locks++;}
static void lck_mtx_unlock(pthread_mutex_t *p) {assert(locked);locked=0;assert(!pthread_mutex_unlock(p));}
static void say(const char *fmt,...) {(void)fmt;}
static void ready_a(void *p) {(void)p;assert(0);}
static void ready_b(void *p) {(void)p;assert(0);}
@BODY@
static void reset(void) {assert(!locked);admitted=true;rproc_stopping=wl_fw_ready=false;wl_ready_fn=NULL;wl_ready_arg=NULL;locks=0;}
static int results[2];
static void *caller(void *arg) {
 unsigned i=arg!=NULL;
 results[i]=lx_os_wlfw_wait_ready(i?ready_b:ready_a,i?(void *)2:(void *)1);
 assert(!locked);return NULL;
}
int main(void) {
 reset();admitted=false;assert(lx_os_wlfw_wait_ready(ready_a,(void *)1)==-ENXIO && !locks && !wl_ready_fn && !wl_ready_arg);cases++;
 reset();assert(lx_os_wlfw_wait_ready(NULL,(void *)1)==-EINVAL && !locks);cases++;
 reset();rproc_stopping=true;assert(lx_os_wlfw_wait_ready(ready_a,(void *)1)==-ESHUTDOWN && !wl_ready_fn && !wl_ready_arg && !locked);cases++;
 for(unsigned ready=0;ready<2;ready++) {
  reset();wl_fw_ready=ready;assert(!lx_os_wlfw_wait_ready(ready_a,(void *)1) && wl_ready_fn==ready_a && wl_ready_arg==(void *)1 && !locked);cases++;
  assert(lx_os_wlfw_wait_ready(ready_b,(void *)2)==-EBUSY && wl_ready_fn==ready_a && wl_ready_arg==(void *)1);cases++;
  assert(lx_os_wlfw_wait_ready(ready_a,(void *)1)==-EBUSY && wl_ready_arg==(void *)1);cases++;
 }
 reset();pthread_t a,b;assert(!pthread_create(&a,NULL,caller,NULL));assert(!pthread_create(&b,NULL,caller,(void *)1));
 assert(!pthread_join(a,NULL));assert(!pthread_join(b,NULL));
 assert((results[0]==0 && results[1]==-EBUSY && wl_ready_fn==ready_a && wl_ready_arg==(void *)1) ||
        (results[1]==0 && results[0]==-EBUSY && wl_ready_fn==ready_b && wl_ready_arg==(void *)2));cases++;
 printf("WLFW one-shot ready registration: %u scenarios PASS\n",cases);
}
'''.replace('@BODY@', body)
with tempfile.TemporaryDirectory(prefix='mi8-ready-registration-', dir='/tmp') as directory:
    work = Path(directory)
    (work / 'test.c').write_text(code)
    for mode in ('normal', 'sanitized'):
        flags = [] if mode == 'normal' else ['-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-fno-omit-frame-pointer']
        binary = work / mode
        subprocess.run([os.environ.get('CC', 'clang'), '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-O1', '-pthread', *flags,
                        str(work / 'test.c'), '-o', str(binary)], check=True)
        subprocess.run([str(binary)], check=True, env=dict(os.environ, ASAN_OPTIONS='detect_leaks=1:halt_on_error=1', UBSAN_OPTIONS='halt_on_error=1'))
