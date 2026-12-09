/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 yanei */
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/of_reserved_mem.h>
#include <linux/clk.h>
#include <linux/regulator/consumer.h>
#include <linux/timer.h>
#include "core.h"
#include "snoc.h"
#include "debug.h"
#include <lx_os.h>
#include "lx.h"

void lx_ath10k_qmi_arm(struct ath10k *);
void lx_ath10k_qmi_cancel(struct ath10k *);
uint32_t lx_pool_free_slots(void);

static struct {
	struct platform_device pdev;
	struct platform_driver *drv;
	struct mutex service;
	bool initialized, up, starting, stopping, stop_requested, mission, fallback, worker, run;
	struct napi_struct *napi;
	bool napi_enabled, pending;
	struct {
		irq_handler_t fn;
		void *arg;
		unsigned vector;
		bool attached, enabled;
	} irq[12];
	uint64_t irq_dispatches, napi_polls, napi_exhausted, prev_polls;
	uint32_t prev_pending_tx, prev_confused;
	unsigned confused_seen, confused_recovered, health_lines;
	unsigned long long last_health_ns;
} bus;

/* sdm845.dtsi wifi@18800000; vector n is wired to SPI 414+n by the kernel. */
static struct resource membase = { .start = 0x18800000, .end = 0x18ffffff, .flags = IORESOURCE_MEM };
static const char compatible[] = "qcom,wcn3990-wifi";
static const struct property properties[] = {
	{ "compatible", sizeof(compatible), compatible },
	{ "qcom,snoc-host-cap-8bit-quirk", 0, "" },
};
static struct device_node node = {
	.name = "wifi", .full_name = "wifi@18800000", .properties = properties,
	.nproperties = ARRAY_SIZE(properties),
};

const struct property *
of_find_property(const struct device_node *n, const char *name, int *len)
{
	if (n)
		for (int i = 0; i < n->nproperties; i++)
			if (!strcmp(n->properties[i].name, name)) {
				if (len) *len = n->properties[i].length;
				return &n->properties[i];
			}
	return NULL;
}
const void *of_get_property(const struct device_node *n, const char *s, int *len)
{
	const struct property *p = of_find_property(n, s, len);
	return p ? p->value : NULL;
}
int of_property_read_string(const struct device_node *n, const char *s, const char **out)
{
	const struct property *p = of_find_property(n, s, NULL);
	if (!p || !p->length) return -EINVAL;
	*out = p->value;
	return 0;
}
int of_property_read_u32_index(const struct device_node *n, const char *s, u32 i, u32 *out) { return -EINVAL; }
bool of_device_is_compatible(const struct device_node *n, const char *s) { return n == &node && !strcmp(s, compatible); }
bool of_machine_is_compatible(const char *s) { return false; }
struct device_node *of_get_child_by_name(const struct device_node *n, const char *s) { return NULL; }
struct device_node *of_parse_phandle(const struct device_node *n, const char *s, int i) { return NULL; }
struct device_node *of_find_node_by_phandle(phandle h) { return NULL; }
int of_reserved_mem_region_to_resource(const struct device_node *n, unsigned int i, struct resource *r) { return -ENODEV; }
const struct of_device_id *of_match_node(const struct of_device_id *m, const struct device_node *n)
{
	for (; m && m->compatible[0]; m++)
		if (of_device_is_compatible(n, m->compatible)) return m;
	return NULL;
}
const void *device_get_match_data(const struct device *d)
{
	const struct of_device_id *m = of_match_node(d->driver->of_match_table, d->of_node);
	return m ? m->data : NULL;
}
struct resource *platform_get_resource_byname(struct platform_device *p, unsigned type, const char *name)
{
	return p == &bus.pdev && type == IORESOURCE_MEM && !strcmp(name, "membase") ? &membase : NULL;
}
int platform_get_irq(struct platform_device *p, unsigned i) { return p == &bus.pdev && i < 12 ? (int)i : -EINVAL; }
int linuxkpi_device_get_mac_address(struct device *d, char *out) { return lx_os_radio_address((unsigned char *)out) ? 0 : -ENOENT; }

int devm_regulator_bulk_get(struct device *d, int n, struct regulator_bulk_data *r)
{
	static struct regulator rails[5];
	static const char *names[] = { "vdd-0.8-cx-mx", "vdd-1.8-xo", "vdd-1.3-rfa", "vdd-3.3-ch0", "vdd-3.3-ch1" };
	for (int i = 0; i < n; i++) {
		unsigned j;
		for (j = 0; j < ARRAY_SIZE(names); j++)
			if (!strcmp(r[i].supply, names[j])) break;
		if (j == ARRAY_SIZE(names)) return -ENODEV;
		r[i].consumer = &rails[j];
	}
	return 0;
}
int devm_clk_bulk_get_optional(struct device *d, int n, struct clk_bulk_data *c)
{
	static struct clk xo;
	for (int i = 0; i < n; i++) {
		if (!strcmp(c[i].id, "cxo_ref_clk_pin")) c[i].clk = &xo;
		else if (!strcmp(c[i].id, "qdss")) c[i].clk = NULL;
		else return -ENODEV;
	}
	return 0;
}

static void irq_dispatch(void *arg)
{
	unsigned v = *(unsigned *)arg;
	mutex_lock(&bus.service);
	if (__atomic_load_n(&bus.mission, __ATOMIC_ACQUIRE) && __atomic_load_n(&bus.irq[v].enabled, __ATOMIC_ACQUIRE) && bus.irq[v].fn) {
		bus.irq_dispatches++;
		bus.irq[v].fn(v, bus.irq[v].arg);
	}
	if (__atomic_load_n(&bus.mission, __ATOMIC_ACQUIRE) && __atomic_load_n(&bus.irq[v].enabled, __ATOMIC_ACQUIRE) && bus.irq[v].attached)
		lx_os_irq_enable(v);
	mutex_unlock(&bus.service);
}
int lkpi_request_irq(struct device *d, unsigned v, irq_handler_t fn, irq_handler_t thread,
    unsigned long flags, const char *name, void *arg)
{
	if (v >= 12 || !fn || thread || !(flags & IRQF_NO_AUTOEN)) return -EINVAL;
	bus.irq[v].fn = fn;
	bus.irq[v].arg = arg;
	bus.irq[v].vector = v;
	if (!bus.fallback) {
		int ret = lx_os_irq_attach(v, irq_dispatch, &bus.irq[v].vector);
		if (ret) {
			lx_os_irq_detach_all();
			for (unsigned i = 0; i < 12; i++) bus.irq[i].attached = false;
			bus.fallback = true;
			lx_tell("lx-ath10k: IRQ unavailable (%d); poll CE every 1 ms\n", ret);
		} else bus.irq[v].attached = true;
	}
	return 0;
}
int lkpi_enable_irq(unsigned v)
{
	if (v >= 12) return -EINVAL;
	lx_os_lock();
	__atomic_store_n(&bus.irq[v].enabled, true, __ATOMIC_RELEASE);
	bool enable = __atomic_load_n(&bus.mission, __ATOMIC_ACQUIRE) && bus.irq[v].attached;
	lx_os_unlock();
	if (enable) lx_os_irq_enable(v);
	return 0;
}
void lkpi_disable_irq(unsigned v)
{
	if (v >= 12) return;
	lx_os_lock();
	__atomic_store_n(&bus.irq[v].enabled, false, __ATOMIC_RELEASE);
	lx_os_unlock();
	if (bus.irq[v].attached) lx_os_irq_disable(v);
	mutex_lock(&bus.service);
	mutex_unlock(&bus.service);
}
void lkpi_free_irq(unsigned v, void *arg)
{
	if (v >= 12) return;
	lkpi_disable_irq(v);
	mutex_lock(&bus.service);
	bus.irq[v].fn = NULL;
	bus.irq[v].arg = NULL;
	mutex_unlock(&bus.service);
}
int enable_irq_wake(unsigned v) { return 0; }
int disable_irq_wake(unsigned v) { return 0; }

/* No work may touch a CE after the kernel takes the firmware out of mission mode. */
void lx_ath10k_bus_mission(bool on)
{
	mutex_lock(&bus.service);
	__atomic_store_n(&bus.mission, on, __ATOMIC_RELEASE);
	mutex_unlock(&bus.service);
	for (unsigned v = 0; v < 12; v++)
		if (bus.irq[v].attached) {
			if (!on) lx_os_irq_disable(v);
			else if (__atomic_load_n(&bus.irq[v].enabled, __ATOMIC_ACQUIRE)) lx_os_irq_enable(v);
		}
}

static void bus_rx_health(struct ath10k *ar)
{
	bool confused, need_refill = false, recovered = false, changed;
	int fill_cnt, fill_level, mpdus, pending_tx;
	uint32_t sw_rd, fw_idx, free_slots, tx_cur;
	unsigned long long now;

	if (ar == NULL || !test_bit(ATH10K_FLAG_CORE_REGISTERED, &ar->dev_flags))
		return;

	spin_lock_bh(&ar->htt.rx_ring.lock);
	confused = ar->htt.rx_confused;
	fill_cnt = ar->htt.rx_ring.fill_cnt;
	fill_level = ar->htt.rx_ring.fill_level;
	sw_rd = ar->htt.rx_ring.sw_rd_idx.msdu_payld;
	fw_idx = ar->htt.rx_ring.alloc_idx.vaddr != NULL ?
	    __le32_to_cpu(*ar->htt.rx_ring.alloc_idx.vaddr) : 0;
	if (confused) {
		bus.confused_seen++;
		if (lx_os_option("wifi_no_recover") == 0) {
			ar->htt.rx_confused = false;
			recovered = true;
			bus.confused_recovered++;
			need_refill = fill_cnt < fill_level;
		}
	}
	spin_unlock_bh(&ar->htt.rx_ring.lock);

	if (need_refill)
		mod_timer(&ar->htt.rx_ring.refill_retry_timer, jiffies);

	free_slots = lx_pool_free_slots();
	mpdus = atomic_read(&ar->htt.num_mpdus_ready);
	pending_tx = ar->htt.num_pending_tx;
	if (confused && bus.confused_seen <= 16) {
		lx_tell("lx-ath10k: rx_confused#%u fill=%d/%d sw_rd=%u fw_idx=%u mpdus=%d free_slots=%u irqs=%llu polls=%llu recover=%u\n",
		    bus.confused_seen, fill_cnt, fill_level, sw_rd, (unsigned)fw_idx, mpdus, (unsigned)free_slots,
		    (unsigned long long)bus.irq_dispatches, (unsigned long long)bus.napi_polls,
		    recovered ? 1u : 0u);
	}

	now = lx_os_nanoseconds();
	if (bus.last_health_ns == 0) {
		bus.last_health_ns = now;
		return;
	}
	if (now - bus.last_health_ns < 30000000000ull || bus.health_lines >= 60)
		return;
	bus.last_health_ns = now;
	tx_cur = pending_tx < 0 ? 0u : (uint32_t)pending_tx;
	changed = bus.napi_polls != bus.prev_polls ||
	    tx_cur != bus.prev_pending_tx ||
	    bus.confused_seen != bus.prev_confused;
	if (!changed)
		return;
	bus.prev_polls = bus.napi_polls;
	bus.prev_pending_tx = tx_cur;
	bus.prev_confused = bus.confused_seen;
	bus.health_lines++;
	lx_tell("lx-ath10k: health fill=%d/%d sw_rd=%u fw_idx=%u mpdus=%d ptx=%d free_slots=%u irqs=%llu polls=%llu rec=%u\n",
	    fill_cnt, fill_level, sw_rd, (unsigned)fw_idx, mpdus, pending_tx, (unsigned)free_slots,
	    (unsigned long long)bus.irq_dispatches, (unsigned long long)bus.napi_polls, bus.confused_recovered);
}

static void rings(void *unused)
{
	for (;;) {
		lx_os_lock();
		bool run = bus.run;
		lx_os_unlock();
		if (!run) break;
		mutex_lock(&bus.service);
		if (__atomic_load_n(&bus.mission, __ATOMIC_ACQUIRE)) {
			if (bus.fallback)
				for (unsigned v = 0; v < 12; v++)
					if (__atomic_load_n(&bus.irq[v].enabled, __ATOMIC_ACQUIRE) && bus.irq[v].fn) {
						bus.irq_dispatches++;
						bus.irq[v].fn(v, bus.irq[v].arg);
					}
			lx_os_lock();
			bool poll = bus.napi_enabled && bus.pending;
			bus.pending = false;
			lx_os_unlock();
			if (poll && bus.napi) {
				int done = bus.napi->poll(bus.napi, 64);
				bus.napi_polls++;
				if (done >= 64) {
					bus.napi_exhausted++;
					lx_os_lock();
					bus.pending = true;
					lx_os_unlock();
				}
			}
			bus_rx_health(platform_get_drvdata(&bus.pdev));
		}
		mutex_unlock(&bus.service);
		lx_pause_ms(1);
	}
	lx_os_lock();
	bus.worker = false;
	lx_os_unlock();
}

/* NAPI work runs on rings(), never on a FreeBSD taskqueue. */
struct net_device *linuxkpi_alloc_netdev(size_t extra, const char *name, uint32_t type, void (*setup)(struct net_device *))
{
	struct net_device *d = kzalloc(sizeof(*d) + extra, GFP_KERNEL);
	if (d && setup) setup(d);
	return d;
}
void linuxkpi_free_netdev(struct net_device *d) { kfree(d); }
void linuxkpi_netif_napi_add(struct net_device *d, struct napi_struct *n, int (*poll)(struct napi_struct *, int))
{
	n->dev = d; n->poll = poll; n->budget = 64;
	bus.napi = n;
}
void linuxkpi_napi_synchronize(struct napi_struct *n) { mutex_lock(&bus.service); mutex_unlock(&bus.service); }
void linuxkpi_napi_disable(struct napi_struct *n)
{
	lx_os_lock(); bus.napi_enabled = false; bus.pending = false; lx_os_unlock();
	linuxkpi_napi_synchronize(n);
}
void linuxkpi_napi_enable(struct napi_struct *n) { lx_os_lock(); bus.napi_enabled = true; lx_os_unlock(); }
void linuxkpi_netif_napi_del(struct napi_struct *n) { linuxkpi_napi_disable(n); bus.napi = NULL; }
bool linuxkpi_napi_schedule(struct napi_struct *n)
{
	lx_os_lock(); bool enabled = bus.napi_enabled; bus.pending |= enabled; lx_os_unlock(); return enabled;
}
bool linuxkpi_napi_complete(struct napi_struct *n) { return true; }

/* Only managed allocations made by this single platform device are retained here. */
struct managed { struct managed *next; void (*release)(struct device *, void *); };
static struct managed *managed;
void *lkpi_devres_alloc(void (*release)(struct device *, void *), size_t size, gfp_t gfp)
{
	struct managed *m = kzalloc(sizeof(*m) + size, gfp);
	if (m) m->release = release;
	return m ? m + 1 : NULL;
}
void lkpi_devres_add(struct device *d, void *p) { struct managed *m = (struct managed *)p - 1; m->next = managed; managed = m; }
void lkpi_devres_free(void *p) { if (p) kfree((struct managed *)p - 1); }
void lkpi_devm_kmalloc_release(struct device *d, void *p) { }
static void release_managed(void)
{
	while (managed) {
		struct managed *m = managed;
		managed = m->next;
		if (m->release) m->release(&bus.pdev.dev, m + 1);
		kfree(m);
	}
}

static void says(const char *level, const char *fmt, va_list ap)
{
	char line[384];
	vsnprintf(line, sizeof(line), fmt, ap);
	lx_tell("ath10k%s: %s%s", level, line, line[0] && line[strlen(line)-1] == '\n' ? "" : "\n");
}
#define LOGFN(name, level) void name(struct ath10k *ar, const char *fmt, ...) { va_list ap; va_start(ap, fmt); says(level, fmt, ap); va_end(ap); }
LOGFN(ath10k_info, "")
LOGFN(ath10k_warn, " WARN")
LOGFN(ath10k_err, " ERROR")
void __ath10k_dbg(struct ath10k *ar, enum ath10k_debug_mask mask, const char *fmt, ...)
{
	va_list ap; va_start(ap, fmt); says(" debug", fmt, ap); va_end(ap);
}
void ath10k_dbg_dump(struct ath10k *ar, enum ath10k_debug_mask mask, const char *msg, const char *prefix, const void *buf, size_t len) { }

int platform_driver_register(struct platform_driver *drv)
{
	bus.drv = drv;
	bus.pdev.name = "ath10k_snoc";
	bus.pdev.dev.kobj.name = "wifi";
	bus.pdev.dev.of_node = &node;
	bus.pdev.dev.driver = &drv->driver;
	bus.pdev.dev.dma_priv = &bus;
	int ret = drv->probe(&bus.pdev);
	if (ret) { release_managed(); bus.drv = NULL; dev_set_drvdata(&bus.pdev.dev, NULL); return ret; }
	bus.up = true;
	lx_tell("lx-ath10k: bus up membase 0x18800000 size 0x800000\n");
	lx_ath10k_qmi_arm(platform_get_drvdata(&bus.pdev));
	return 0;
}
void platform_driver_unregister(struct platform_driver *drv)
{
	if (!bus.up) return;
	lx_ath10k_qmi_cancel(platform_get_drvdata(&bus.pdev));
	drv->remove(&bus.pdev);
	bus.up = false;
	bus.drv = NULL;
	dev_set_drvdata(&bus.pdev.dev, NULL);
	lx_os_irq_detach_all();
	release_managed();
}
unsigned lx_backend_id(void) { return LX_BACKEND_ATH10K; }
int lx_prepare(void) { return lx_base_init() || lx_pool_init() ? ENOMEM : 0; }
void lx_stop(void)
{
	unsigned waited = 0;

	__atomic_store_n(&bus.stop_requested, true, __ATOMIC_RELEASE);
	while (waited < 15000) {
		lx_os_lock();
		bool starting = bus.starting;
		lx_os_unlock();
		if (!starting)
			break;
		lx_pause_ms(10);
		waited += 10;
	}
	lx_os_lock();
	bool active = bus.initialized && !bus.stopping && (bus.up || bus.worker);
	if (active)
		bus.stopping = true;
	lx_os_unlock();
	if (!active) return;

	if (bus.up) {
		lx_station_say();
		lx_memory_say();
		lx_tell("lx-ath10k: stop summary irqs=%llu polls=%llu exhausted=%llu rx_confused=%u recovered=%u\n",
		    (unsigned long long)bus.irq_dispatches, (unsigned long long)bus.napi_polls,
		    (unsigned long long)bus.napi_exhausted, bus.confused_seen, bus.confused_recovered);
		lx_station_withdraw();
		lx_station_leave();
		lx_ath10k_platform_stop();
	}
	lx_os_lock(); bus.run = false; lx_os_unlock();
	for (;;) {
		lx_os_lock(); bool running = bus.worker; lx_os_unlock();
		if (!running) break;
		lx_pause_ms(1);
	}
	lx_os_irq_detach_all();
	lx_os_lock();
	bus.stopping = false;
	bus.stop_requested = false;
	lx_os_unlock();
}
int lx_start(void)
{
	int ret;

	lx_os_lock();
	if (bus.up || bus.starting || bus.stopping) {
		lx_os_unlock();
		return EBUSY;
	}
	bus.starting = true;
	bus.stop_requested = false;
	lx_os_unlock();

	if ((ret = lx_prepare())) goto out_not_up;
	if (lx_os_option("wifi_lx") < 2) {
		lx_tell("lx-ath10k: FAIL snoc requires wifi_lx=2\n");
		ret = EINVAL;
		goto out_not_up;
	}
	if (!bus.initialized) { mutex_init(&bus.service); bus.initialized = true; }
	memset(bus.irq, 0, sizeof(bus.irq));
	bus.fallback = false; bus.mission = false; bus.pending = false;
	bus.irq_dispatches = bus.napi_polls = bus.napi_exhausted = bus.prev_polls = 0;
	bus.prev_pending_tx = bus.prev_confused = 0;
	bus.confused_seen = bus.confused_recovered = bus.health_lines = 0;
	bus.last_health_ns = 0;
	bus.run = bus.worker = true;
	ret = lx_os_thread("ath10k-rings", rings, NULL);
	if (ret) { bus.worker = bus.run = false; goto out_not_up; }
	ath10k_debug_mask = lx_os_option("wifi_quiet") ? 0 : ATH10K_DBG_BOOT | ATH10K_DBG_QMI | ATH10K_DBG_SNOC;
	ret = lx_ath10k_platform_start();
	if (ret) { lx_tell("lx-ath10k: FAIL probe %d\n", ret); ret = -ret; goto fail; }
	struct ath10k *ar = platform_get_drvdata(&bus.pdev);
	unsigned long long began = lx_os_nanoseconds();
	while (!__atomic_load_n(&bus.stop_requested, __ATOMIC_ACQUIRE) &&
	    !test_bit(ATH10K_FLAG_CORE_REGISTERED, &ar->dev_flags) &&
	    lx_os_nanoseconds() - began < 60000000000ull)
		lx_pause_ms(10);
	if (__atomic_load_n(&bus.stop_requested, __ATOMIC_ACQUIRE)) { ret = EINTR; goto fail; }
	if (!test_bit(ATH10K_FLAG_CORE_REGISTERED, &ar->dev_flags)) { ret = ETIMEDOUT; goto fail; }
	if (lx_os_option("wifi_station")) ret = lx_station_offer();
	else if (lx_os_option("wifi_join")) ret = lx_station_join();
	else {
		ret = lx_os_option("wifi_scan") ? lx_station_scan() : 0;
		lx_os_lock(); bus.starting = false; lx_os_unlock();
		lx_stop();
		return ret;
	}
	if (!ret) {
		lx_os_lock(); bus.starting = false; lx_os_unlock();
		return 0;
	}
fail:
	lx_tell("lx-ath10k: FAIL start %d\n", ret);
	lx_os_lock(); bus.starting = false; lx_os_unlock();
	lx_stop();
	return ret;
out_not_up:
	lx_os_lock(); bus.starting = false; lx_os_unlock();
	return ret;
}
int lx_transmit(const unsigned char *frame, unsigned long size) { return bus.up ? lx_station_send(frame, size) : ENETDOWN; }

void DELAY(int usec)
{
	unsigned long long start = lx_os_nanoseconds();
	while (usec > 0 && lx_os_nanoseconds() - start < (unsigned long long)usec * 1000)
		__asm __volatile("yield");
}
void nanouptime(struct timespec *t)
{
	unsigned long long ns = lx_os_nanoseconds();
	t->tv_sec = ns / 1000000000;
	t->tv_nsec = ns % 1000000000;
}
int device_printf(device_t dev, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt); says(" device", fmt, ap); va_end(ap);
	return 0;
}
/* This bus uses the lx DMA pool, not FreeBSD busdma tags. */
int linux_dma_tag_init(struct device *d, u64 mask) { return mask == DMA_BIT_MASK(35) ? 0 : -EINVAL; }
int linux_dma_tag_init_coherent(struct device *d, u64 mask) { return linux_dma_tag_init(d, mask); }
void *linuxkpi_dmam_alloc_coherent(struct device *d, size_t size, dma_addr_t *addr, gfp_t flags)
{
	void *p = linux_dma_alloc_coherent(d, size, addr, flags);
	if (p && (*addr > DMA_BIT_MASK(35) || size - 1 > DMA_BIT_MASK(35) - *addr)) return NULL;
	return p;
}
/* IEEE 802.2 LLC/SNAP encapsulation, also used by Linux net/wireless/util.c. */
const unsigned char rfc1042_header[] = { 0xaa, 0xaa, 0x03, 0x00, 0x00, 0x00 };

/* An unresolved queue-depth call must not leave the driver's output variables uninitialized. */
void linuxkpi_ieee80211_txq_get_depth(struct ieee80211_txq *txq, unsigned long *frames, unsigned long *bytes)
{
	lx_stub("linuxkpi_ieee80211_txq_get_depth");
	if (frames) *frames = 0;
	if (bytes) *bytes = 0;
}
