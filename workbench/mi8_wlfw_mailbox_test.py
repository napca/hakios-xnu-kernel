#!/usr/bin/env python3
"""Production WLFW request producer; host-only timeout/publication tests."""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = Path(os.environ.get('RPROC_SOURCE', root / 'drivers/board/mi8_rproc.c')).read_text()
body = source[source.index('static int\nwl_request_locked'):source.index('int\nlx_os_wlfw_wait_ready')]
code = r'''
#include <assert.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <pthread.h>
#include "drivers/board/mi8_lx.h"
#define NSEC_PER_MSEC 1000000
static bool admitted,rproc_stopping,wl_fw_ready;
static void *modem_wl;
static _Thread_local unsigned locked;
static unsigned locks,delays,cases,finish_at,stop_at,attempts;
static bool concurrent;
static pthread_mutex_t mutex=PTHREAD_MUTEX_INITIALIZER,gate=PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed=PTHREAD_COND_INITIALIZER;
static int wl_req,wl_req_mode,wl_req_rc,wl_req_lock;
static struct lx_wlfw_ce_tgt wl_req_tgt[12];
static struct lx_wlfw_ce_svc wl_req_svc[24];
static struct lx_wlfw_shadow wl_req_shadow[24];
static struct {unsigned num_ce_tgt_cfg,num_ce_svc_pipe_cfg,num_shadow_reg_cfg;
 const struct lx_wlfw_ce_tgt *ce_tgt_cfg;const struct lx_wlfw_ce_svc *ce_svc_cfg;
 const struct lx_wlfw_shadow *shadow_reg_cfg;} wl_req_cfg;
static void *hakios_board(void) { return NULL; }
static bool hakios_wcn3990_startup_ready(void *p) { (void)p;return admitted; }
static void lck_mtx_lock(int *p) {
 assert(p==&wl_req_lock && !locked);
 if(concurrent) {
  assert(!pthread_mutex_lock(&gate));attempts++;assert(!pthread_cond_broadcast(&changed));assert(!pthread_mutex_unlock(&gate));
 }
 assert(!pthread_mutex_lock(&mutex));locked=1;locks++;
}
static void lck_mtx_unlock(int *p) { assert(p==&wl_req_lock && locked);locked=0;assert(!pthread_mutex_unlock(&mutex)); }
static void say(const char *fmt,...) { (void)fmt; }
static void delay_for_interval(unsigned n,unsigned scale) {
 assert(locked && n==10 && scale==NSEC_PER_MSEC && wl_req);delays++;
 if(concurrent) {
  assert(!pthread_mutex_lock(&gate));
  while(attempts<2)assert(!pthread_cond_wait(&changed,&gate));
  assert(!pthread_mutex_unlock(&gate));
  assert(wl_req==1 && wl_req_cfg.ce_tgt_cfg==wl_req_tgt && wl_req_tgt[0].pipe_num==(unsigned)wl_req_mode);
  wl_req_rc=wl_req_mode;__atomic_store_n(&wl_req,0,__ATOMIC_RELEASE);return;
 }
 if(finish_at && delays==finish_at) {wl_req_rc=-17;__atomic_store_n(&wl_req,0,__ATOMIC_RELEASE);}
 if(stop_at && delays==stop_at)rproc_stopping=true;
}
@BODY@
static void reset(void) {
 assert(!locked);admitted=wl_fw_ready=true;rproc_stopping=false;modem_wl=(void *)1;
 locks=delays=finish_at=stop_at=attempts=0;concurrent=false;wl_req=0;wl_req_mode=31;wl_req_rc=9;
 memset(wl_req_tgt,0xa5,sizeof(wl_req_tgt));memset(wl_req_svc,0xa5,sizeof(wl_req_svc));
 memset(wl_req_shadow,0xa5,sizeof(wl_req_shadow));memset(&wl_req_cfg,0,sizeof(wl_req_cfg));
}
static void *caller(void *arg) {
 unsigned mode=(uintptr_t)arg;
 struct lx_wlfw_ce_tgt tgt={.pipe_num=mode};
 struct lx_wlfw_cfg cfg={.n_tgt=1,.tgt=&tgt};
 assert(lx_os_wlfw_enable(&cfg,mode)==(int)mode && !locked);return NULL;
}
int main(void) {
 struct lx_wlfw_cfg cfg={0};
 reset();admitted=false;assert(lx_os_wlfw_enable((void *)1,7)==-ENXIO && !locks && !delays);cases++;
 reset();rproc_stopping=true;assert(lx_os_wlfw_enable(&cfg,7)==-ESHUTDOWN && !wl_req && !delays && !locked);cases++;
 reset();modem_wl=NULL;assert(lx_os_wlfw_enable((void *)1,7)==-ENXIO && !wl_req && !delays);cases++;
 reset();wl_fw_ready=false;assert(lx_os_wlfw_enable((void *)1,7)==-ENXIO && !wl_req && !delays);cases++;
 reset();wl_req=1;assert(lx_os_wlfw_enable((void *)1,7)==-EBUSY && wl_req==1 && !delays && wl_req_rc==9);cases++;
 for(unsigned bad=0;bad<6;bad++) {
  reset();cfg=(struct lx_wlfw_cfg){0};
  if(bad==0)cfg.n_tgt=13;
  if(bad==1)cfg.n_svc=25;
  if(bad==2)cfg.n_shadow=25;
  if(bad==3)cfg.n_tgt=1;
  if(bad==4)cfg.n_svc=1;
  if(bad==5)cfg.n_shadow=1;
  assert(lx_os_wlfw_enable(&cfg,7)==-EINVAL && !wl_req && !delays && !locked);cases++;
 }
 reset();cfg=(struct lx_wlfw_cfg){0};finish_at=1;
 assert(lx_os_wlfw_enable(&cfg,7)==-17 && !wl_req && wl_req_mode==7 && delays==1 && !locked);cases++;
 reset();finish_at=1;assert(lx_os_wlfw_enable(NULL,3)==-17 && wl_req_mode==3 && !wl_req);cases++;
 struct lx_wlfw_ce_tgt tgt[12];struct lx_wlfw_ce_svc svc[24];struct lx_wlfw_shadow shadow[24];
 memset(tgt,0x11,sizeof(tgt));memset(svc,0x22,sizeof(svc));memset(shadow,0x33,sizeof(shadow));
 cfg=(struct lx_wlfw_cfg){12,24,24,tgt,svc,shadow};
 reset();assert(lx_os_wlfw_enable(&cfg,7)==-ETIMEDOUT && wl_req==1 && delays==1000 && !locked);
 assert(wl_req_cfg.ce_tgt_cfg==wl_req_tgt && wl_req_cfg.ce_svc_cfg==wl_req_svc && wl_req_cfg.shadow_reg_cfg==wl_req_shadow);
 assert(wl_req_cfg.num_ce_tgt_cfg==12 && wl_req_cfg.num_ce_svc_pipe_cfg==24 && wl_req_cfg.num_shadow_reg_cfg==24);
 assert(!memcmp(tgt,wl_req_tgt,sizeof(tgt)) && !memcmp(svc,wl_req_svc,sizeof(svc)) && !memcmp(shadow,wl_req_shadow,sizeof(shadow)));cases++;
 tgt[0].pipe_num=99;assert(wl_req_tgt[0].pipe_num!=99);
 assert(lx_os_wlfw_enable((void *)1,9)==-EBUSY && wl_req_mode==7 && delays==1000 && !locked);cases++;
 wl_req_rc=5;__atomic_store_n(&wl_req,0,__ATOMIC_RELEASE);finish_at=delays+1;
 assert(lx_os_wlfw_enable(NULL,2)==-17 && !wl_req && wl_req_mode==2);cases++;
 reset();stop_at=1;assert(lx_os_wlfw_enable(NULL,1)==-ESHUTDOWN && wl_req==2 && delays==1 && !locked);cases++;
 assert(lx_os_wlfw_enable((void *)1,9)==-ESHUTDOWN && wl_req==2 && delays==1);cases++;
 reset();concurrent=true;pthread_t a,b;
 assert(!pthread_create(&a,NULL,caller,(void *)11));assert(!pthread_create(&b,NULL,caller,(void *)12));
 assert(!pthread_join(a,NULL));assert(!pthread_join(b,NULL));
 assert(attempts==2 && locks==2 && delays==2 && !wl_req);cases++;
 printf("WLFW request serialization/publication: %u scenarios PASS\n",cases);
}
'''.replace('@BODY@', body)
with tempfile.TemporaryDirectory(prefix='mi8-wlfw-mailbox-', dir='/tmp') as directory:
    work = Path(directory)
    (work / 'test.c').write_text(code)
    for mode in ('normal', 'sanitized'):
        flags = [] if mode == 'normal' else ['-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-fno-omit-frame-pointer']
        binary = work / mode
        subprocess.run([os.environ.get('CC', 'clang'), '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-O1', '-pthread', *flags,
                        '-I'+str(root), str(work / 'test.c'), '-o', str(binary)], check=True)
        subprocess.run([str(binary)], check=True, timeout=30, env=dict(os.environ, ASAN_OPTIONS='detect_leaks=1:halt_on_error=1', UBSAN_OPTIONS='halt_on_error=1'))
