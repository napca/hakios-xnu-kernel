#!/usr/bin/env python3
"""Exercise SNOC IRQ, NAPI, polling and firmware mode transitions without hardware."""
from pathlib import Path
import subprocess
import tempfile

src = Path(__file__).resolve().parents[1] / 'kernel/lx/src-ath10k'
bus = (src / 'lx_ath10k_bus.c').read_text()
qmi = (src / 'lx_ath10k_qmi.c').read_text()
code = r'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
struct mutex { bool held; };
struct platform_device { int dummy; };
struct net_device { int dummy; };
struct napi_struct {
 struct net_device *dev;
 int (*poll)(struct napi_struct *, int);
 int budget;
};
typedef int (*irq_handler_t)(int, void *);
struct ath10k { int dummy; } ar;
struct ath10k_qmi_wlan_enable_cfg { int error; } cfg;
struct lx_ath10k_cfg { int cfg; };
enum wlfw_driver_mode_enum_v01 { QMI_WLFW_MISSION_V01, QMI_WLFW_OFF_V01 };
@STATE@
static struct napi_struct n, foreign;
static bool locked, retired, retire_in_request, finish_poll;
static int mode_error, requests, retires, interrupts, polls, health, enables, disables;
static void lx_os_lock(void) { assert(!locked); locked = true; }
static void lx_os_unlock(void) { assert(locked); locked = false; }
static void mutex_lock(struct mutex *m) {
 assert(!locked && !m->held);
 /* An already executing poll reaches its budget as disable waits for service. */
 if (finish_poll) { finish_poll = false; bus.pending = true; }
 m->held = true;
}
static void mutex_unlock(struct mutex *m) { assert(m->held && !locked); m->held = false; }
static void lx_os_irq_enable(unsigned v) { assert(v == 3); enables++; }
static void lx_os_irq_disable(unsigned v) { assert(!bus.service.held && v == 3); disables++; }
static void lx_pool_retire_dma(void) { assert(!locked); retired = true; retires++; }
static bool lx_pool_dma_available(void) { assert(!locked); return !retired; }
static void lx_pause_ms(unsigned ms) { assert(ms == 1 && !bus.service.held && !locked); bus.run = false; }
static struct ath10k *platform_get_drvdata(struct platform_device *p) { assert(p == &bus.pdev); return &ar; }
static void bus_rx_health(struct ath10k *a) { assert(a == &ar && bus.service.held); health++; }
static void lx_tell(const char *fmt, ...) { assert(fmt && !locked); }
static int lx_ath10k_translate(struct ath10k_qmi_wlan_enable_cfg *c, struct lx_ath10k_cfg *out) {
 out->cfg = 42; return c->error;
}
static int lx_os_wlfw_enable(int *config, enum wlfw_driver_mode_enum_v01 mode) {
 assert(!locked && !bus.service.held);
 if (mode == QMI_WLFW_OFF_V01) assert(retired && !bus.mission && !config);
 else assert(config && *config == 42 && !retired);
 if (retire_in_request) lx_pool_retire_dma();
 requests++; return mode_error;
}
@IRQ@
@MISSION@
@RINGS@
@NAPI@
@MODE@
static int poll_once(struct napi_struct *ctx, int budget) {
 assert(ctx == &n && budget == 64 && bus.service.held && !locked);
 polls++; return budget;
}
static int interrupt(int v, void *arg) {
 assert(v == 3 && arg == &ar && bus.service.held && !locked);
 interrupts++; assert(linuxkpi_napi_schedule(&n)); return 0;
}
static void cycle(void) {
 bus.run = bus.worker = true;
 rings(NULL);
 assert(!bus.worker && !locked && !bus.service.held);
}
static void reset(void) {
 memset(&bus, 0, sizeof(bus));
 retired = retire_in_request = finish_poll = false;
 mode_error = requests = retires = interrupts = polls = health = enables = disables = 0;
 cfg.error = 0;
 linuxkpi_netif_napi_add(NULL, &n, poll_once);
 bus.irq[3].fn = interrupt; bus.irq[3].arg = &ar;
 bus.irq[3].attached = bus.irq[3].enabled = true;
}
static int start(void) { return ath10k_qmi_wlan_enable(&ar, &cfg, QMI_WLFW_MISSION_V01, NULL); }
int main(void) {
 reset(); cfg.error = -EINVAL;
 assert(start() == -EINVAL && !requests && !retired);
 linuxkpi_netif_napi_del(&n);
 assert(!retired && !bus.napi);
 reset(); mode_error = -ETIMEDOUT;
 assert(start() == -ETIMEDOUT && retired && !bus.mission);
 assert(start() == -EBUSY && requests == 1);
 reset(); retire_in_request = true;
 assert(start() == -EBUSY && retired && !bus.mission && !enables);
 reset(); assert(!start() && bus.mission);
 assert(!ath10k_qmi_wlan_disable(&ar) && retired && disables == 1);
 assert(start() == -EBUSY && requests == 2);
 for (int fallback = 0; fallback < 2; fallback++) {
  reset(); bus.fallback = fallback; bus.irq[3].attached = !fallback;
  assert(!start());
  unsigned v = 3;
  irq_dispatch(&v); cycle(); assert(!interrupts && !health && !polls);
  linuxkpi_napi_enable(&n);
  assert(!linuxkpi_napi_schedule(&foreign));
  if (!fallback) irq_dispatch(&v);
  cycle(); assert(interrupts == 1 && polls == 1 && health == 1 && bus.pending);
  linuxkpi_napi_disable(&foreign); assert(bus.napi_enabled && bus.pending && !retired);
  bus.pending = false; finish_poll = true;
  linuxkpi_napi_disable(&n);
  assert(!bus.pending && !bus.napi_enabled && retired && retires == 1);
  assert(!linuxkpi_napi_schedule(&n));
  /* Crash recovery may keep IRQ lines enabled until after software cleanup. */
  int old = enables;
  irq_dispatch(&v); cycle();
  assert(enables == old && interrupts == 1 && polls == 1 && health == 1);
  linuxkpi_napi_enable(&n); assert(!bus.napi_enabled);
  linuxkpi_netif_napi_del(&n); assert(!bus.napi && retires == 1);
  mode_error = -EIO; assert(ath10k_qmi_wlan_disable(&ar) == -EIO && !bus.mission);
  assert(start() == -EBUSY && requests == 2);
 }
 puts("SNOC service: IRQ, fallback, budget requeue, RX health, discard and firmware mode gates PASS");
}
'''
sections = {
    'STATE': bus[bus.index('static struct {'):bus.index('/* sdm845.dtsi')],
    'IRQ': bus[bus.index('static void irq_dispatch'):bus.index('int lkpi_request_irq')],
    'MISSION': bus[bus.index('bool lx_ath10k_bus_mission'):bus.index('static void bus_rx_health')],
    'RINGS': bus[bus.index('static void rings('):bus.index('/* NAPI work')],
    'NAPI': bus[bus.index('void linuxkpi_netif_napi_add'):bus.index('/* Only managed')],
    'MODE': qmi[qmi.index('int\nath10k_qmi_wlan_enable'):qmi.index('int\nath10k_qmi_set_fw_log_mode')],
}
for name, body in sections.items():
    code = code.replace(f'@{name}@', body)
with tempfile.TemporaryDirectory(dir='/tmp') as tmp:
    exe = Path(tmp) / 'service'
    for flags in ([], ['-fsanitize=address,undefined', '-fno-sanitize-recover=all']):
        subprocess.run(['clang', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
                        '-std=gnu11', '-O1', *flags, '-x', 'c', '-', '-o', exe],
                       text=True, input=code, check=True)
        subprocess.run([exe], timeout=10, check=True)
