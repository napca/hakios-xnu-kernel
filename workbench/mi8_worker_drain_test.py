#!/usr/bin/env python3
"""Production remoteproc worker launch and stop retention; deterministic host tests."""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = Path(os.environ.get('RPROC_SOURCE', root / 'drivers/board/mi8_rproc.c')).read_text()
workers = source[source.index('static void\nmi8_lx_start_thread'):source.index('/* Linux ath10k_qmi_map_msa_permission')]
stop = source[source.index('static void __attribute__((noinline))\nrproc_stop_mss_and_wlan'):source.index('\nvoid\nmi8_rproc_stop')]
code = r'''
#include <assert.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#define __unused __attribute__((unused))
#define KERN_SUCCESS 0
#define NSEC_PER_MSEC 1000000
typedef int thread_t;
typedef int wait_result_t;
static bool admitted, rproc_stopping, mi8_lx_on, wl_fw_ready;
static bool mi8_lx_started,mi8_lx_told,mi8_lx_start_alive,mi8_lx_ready_alive;
static bool wl_thread_alive,mss_thread_alive,modem_svc_thread_alive,wl_run,modem_svc_run;
static bool wl_powered,modem_kept;
static int wl_req,wl_req_cfg,wl_req_mode,wl_req_rc;
static unsigned wl_rf_vote,rf_off;
static bool wl_early_power,rf_ok,power_ok;
static void (*wl_ready_fn)(void *);
static void *wl_ready_arg;
static void *modem_wl,*modem_hs,*modem_gl,*srn_port;
static struct { bool active; bool halt_unconfirmed; } mss_kept;
static int modem_remote;
static unsigned launches,starts,ready_calls,terminations,deallocs,client_destroys,bt_stops;
static unsigned svc_destroys,gl_destroys,port_closes,halt_calls,reclaims,power_off,smmu_stops,remote_clears,delays,cases;
static bool spawn_fail,halt_ok,reclaim_ok;
static int destroy_rc,drain_after;
static void (*queued[2])(void *,wait_result_t);
static void say(const char *fmt,...) { (void)fmt; }
static const void *hakios_board(void) { return NULL; }
static bool hakios_wcn3990_startup_ready(const void *p) { (void)p;return admitted; }
static int current_thread(void) { return 1; }
static void thread_terminate(int t) { assert(t==1);terminations++; }
static void thread_deallocate(thread_t t) { assert(t==1);deallocs++; }
static void mi8_lx_start_thread(void *,wait_result_t);
static void mi8_lx_ready_thread(void *,wait_result_t);
static int kernel_thread_start(void (*fn)(void *,wait_result_t),void *p,thread_t *t) {
 assert(!p);unsigned i=fn==mi8_lx_start_thread?0:1;
 assert(fn==mi8_lx_start_thread || fn==mi8_lx_ready_thread);
 assert(i?mi8_lx_ready_alive:mi8_lx_start_alive);launches++;
 if(spawn_fail)return 1;
 assert(!queued[i]);queued[i]=fn;*t=1;return KERN_SUCCESS;
}
static int hakios_lx_start(void) { assert(mi8_lx_start_alive);starts++;return 0; }
static void ready(void *p) { assert(p==(void *)7 && mi8_lx_ready_alive);ready_calls++; }
static int mi8_wlfw_enable(void *p,void *cfg,int mode) { assert(p==modem_wl && cfg==&wl_req_cfg);return mode; }
static int mi8_wlfw_disable(void *p) { assert(p==modem_wl);return 0; }
static int mi8_wlfw_destroy(void *p) { assert(p==modem_wl);client_destroys++;return destroy_rc; }
void mi8_bt_stop(void) { bt_stops++; }
static void mi8_hostsvc_destroy(void *p) { assert(p==modem_hs);svc_destroys++; }
static void mi8_glink_destroy(void *p) { assert(p==modem_gl);gl_destroys++; }
static void close_port(void *p) { assert(p==srn_port);port_closes++; }
static const struct { void (*close)(void *); } ops={close_port},*srn_ops;
static void delay_for_interval(int n,int scale) {
 assert(n==10 && scale==NSEC_PER_MSEC);delays++;
 if(drain_after>0 && delays==(unsigned)drain_after) {
  wl_thread_alive=mss_thread_alive=mi8_lx_start_alive=mi8_lx_ready_alive=modem_svc_thread_alive=false;
 }
}
static int remote_ask_to_stop(void *p,const char *s,int n) { assert(p==&modem_remote && s && n==3000);return 0; }
static bool mss_halt_and_clocks_off(void *p) { assert(p==&mss_kept);halt_calls++;mss_kept.halt_unconfirmed=!halt_ok;return halt_ok; }
static void remote_clear_theirs_state(void *p) { assert(p==&modem_remote);remote_clears++; }
static int rpmh_write(const char *s,uint32_t a,int v) {
 assert(!strcmp(s,"rfclka2") && a==0x104 && !v && !power_off);rf_off++;return rf_ok;
}
static bool wlan_power(bool on) { assert(!on && !wl_rf_vote);power_off++;return power_ok; }
static bool detach_ok;
static bool rproc_stop_wsmmu(void) { smmu_stops++;return detach_ok; }
static bool mss_finish_reclaim(void *p,int n,bool b) { assert(p==&mss_kept && n==7 && !b);reclaims++;return reclaim_ok; }
@WORKERS@
@STOP@
static void reset(void) {
 admitted=true;rproc_stopping=false;mi8_lx_on=wl_fw_ready=true;
 mi8_lx_started=mi8_lx_told=mi8_lx_start_alive=mi8_lx_ready_alive=false;
 wl_thread_alive=mss_thread_alive=modem_svc_thread_alive=false;wl_run=modem_svc_run=true;
 wl_powered=modem_kept=true;wl_req=0;
 wl_early_power=false;wl_rf_vote=rf_off=0;detach_ok=rf_ok=power_ok=true;
 wl_ready_fn=ready;wl_ready_arg=(void *)7;
 modem_wl=(void *)1;modem_hs=(void *)2;modem_gl=(void *)3;srn_port=(void *)4;srn_ops=&ops;
 mss_kept.active=true;mss_kept.halt_unconfirmed=false;halt_ok=reclaim_ok=true;destroy_rc=0;drain_after=0;spawn_fail=false;
 launches=starts=ready_calls=terminations=deallocs=client_destroys=bt_stops=0;
 svc_destroys=gl_destroys=port_closes=halt_calls=reclaims=power_off=smmu_stops=remote_clears=delays=0;
 memset(queued,0,sizeof(queued));
}
static void retained(void) {
 assert(rproc_stopping && !wl_run && !modem_svc_run && modem_hs && modem_gl && srn_port);
 assert(!svc_destroys && !gl_destroys && !port_closes && !halt_calls && !reclaims && !power_off && !smmu_stops);
 assert(mss_kept.active && modem_kept && wl_powered);
}
int main(void) {
 reset();mi8_lx_turn();assert(launches==2 && deallocs==2 && mi8_lx_started && mi8_lx_told);
 assert(mi8_lx_start_alive && mi8_lx_ready_alive && !starts && !ready_calls);cases++;
 mi8_lx_turn();assert(launches==2);cases++;
 wl_req=1;wl_req_mode=7;mi8_lx_turn();assert(!wl_req && wl_req_rc==7);cases++;
 queued[0](NULL,0);queued[1](NULL,0);
 assert(starts==1 && ready_calls==1 && terminations==2 && !mi8_lx_start_alive && !mi8_lx_ready_alive);cases++;
 rproc_stop_mss_and_wlan();retained();assert(!client_destroys);cases++;
 reset();spawn_fail=true;mi8_lx_turn();assert(launches==2 && !mi8_lx_started && !mi8_lx_told && !mi8_lx_start_alive && !mi8_lx_ready_alive);cases++;
 spawn_fail=false;mi8_lx_turn();assert(launches==4 && queued[0] && queued[1]);cases++;
 reset();rproc_stopping=true;mi8_lx_turn();assert(!launches);cases++;
 reset();mi8_lx_turn();wl_fw_ready=false;queued[0](NULL,0);queued[1](NULL,0);
 assert(!starts && !ready_calls && !mi8_lx_start_alive && !mi8_lx_ready_alive && terminations==2);cases++;
 reset();admitted=false;mi8_lx_turn();assert(!launches);cases++;
 for(unsigned deny=0;deny<2;deny++) {
  reset();mi8_lx_start_alive=mi8_lx_ready_alive=true;
  admitted=deny;rproc_stopping=deny;
  mi8_lx_start_thread(NULL,0);mi8_lx_ready_thread(NULL,0);
  assert(!starts && !ready_calls && terminations==2 && !mi8_lx_start_alive && !mi8_lx_ready_alive);cases++;
 }
 for(unsigned flag=0;flag<4;flag++) {
  reset();bool *p=flag==0?&wl_thread_alive:flag==1?&mss_thread_alive:flag==2?&mi8_lx_start_alive:&mi8_lx_ready_alive;
  *p=true;rproc_stop_mss_and_wlan();retained();assert(!client_destroys && delays==150);cases++;
 }
 reset();modem_svc_thread_alive=true;rproc_stop_mss_and_wlan();retained();assert(client_destroys==1 && delays==50);cases++;
 reset();destroy_rc=-1;rproc_stop_mss_and_wlan();retained();assert(client_destroys==1 && modem_wl);cases++;
 reset();wl_thread_alive=mss_thread_alive=true;drain_after=2;rproc_stop_mss_and_wlan();
 assert(!modem_wl && !modem_hs && !modem_gl && !srn_port && !mss_kept.active && !wl_powered && !modem_kept);
 assert(client_destroys==1 && svc_destroys==1 && gl_destroys==1 && port_closes==1 && halt_calls==1 && reclaims==1 && power_off==1 && smmu_stops==1 && delays==2);cases++;
 reset();halt_ok=false;rproc_stop_mss_and_wlan();
 assert(halt_calls==1 && mss_kept.halt_unconfirmed && reclaims==1 && remote_clears==1 && power_off==1 && smmu_stops==1 && !mss_kept.active && !modem_kept && !wl_powered);cases++;
 reset();mss_kept.active=false;rproc_stop_mss_and_wlan();assert(!halt_calls && !reclaims && power_off==1 && smmu_stops==1);cases++;
 reset();reclaim_ok=false;rproc_stop_mss_and_wlan();assert(reclaims==1 && mss_kept.active && modem_kept);cases++;
 for(unsigned failure=0;failure<3;failure++) {
  reset();wl_rf_vote=0x104;rf_ok=failure!=1;power_ok=failure!=2;rproc_stop_mss_and_wlan();
  assert(rf_off==1 && wl_rf_vote==(failure==1?0x104u:0u) && power_off==rf_ok);
  assert(wl_powered==!!failure && mss_kept.active==!!failure && modem_kept==!!failure);
  assert(smmu_stops==!failure && reclaims==!failure);cases++;
 }
 reset();wl_powered=false;wl_early_power=true;power_ok=false;rproc_stop_mss_and_wlan();
 assert(power_off==1 && wl_early_power && !smmu_stops && !reclaims);cases++;
 reset();detach_ok=false;rproc_stop_mss_and_wlan();
 assert(smmu_stops==1 && !reclaims && mss_kept.active && modem_kept);cases++;
 printf("SDM845 worker launch/drain/stop retention: %u scenarios PASS\n",cases);
}
'''.replace('@WORKERS@', workers).replace('@STOP@', stop)
with tempfile.TemporaryDirectory(prefix='mi8-worker-drain-', dir='/tmp') as directory:
    work = Path(directory)
    (work / 'test.c').write_text(code)
    for mode in ('normal', 'sanitized'):
        flags = [] if mode == 'normal' else ['-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-fno-omit-frame-pointer']
        binary = work / mode
        subprocess.run([os.environ.get('CC', 'clang'), '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-O1', *flags,
                        str(work / 'test.c'), '-o', str(binary)], check=True)
        subprocess.run([str(binary)], check=True, env=dict(os.environ, ASAN_OPTIONS='detect_leaks=1:halt_on_error=1', UBSAN_OPTIONS='halt_on_error=1'))
