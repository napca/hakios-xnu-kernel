#!/usr/bin/env python3
"""Run the staged FreeBSD DMA wrappers and Linux SNOC, HTT and WMI bodies on the LX pool."""
from contextlib import contextmanager
import os
from pathlib import Path
import re
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
deps = Path(os.environ.get('XNUDEPS', root.parent / 'xnu-12377-hakios-deps'))
stage = deps / 'build/ath10k'
linux = stage / 'src/ath10k'
dma = (stage / 'freebsd/sys/compat/linuxkpi/common/include/linux/dma-mapping.h').read_text()
skbuff = (stage / 'freebsd/sys/compat/linuxkpi/common/include/linux/skbuff.h').read_text()
htt_dma = (root / 'kernel/lx/include-ath10k/lx_htt_dma.h').read_text()
tx = (stage / 'gen/htt_tx.c').read_text()
txrx = (stage / 'gen/txrx.c').read_text()
rx = (stage / 'gen/htt_rx.c').read_text()
htt = (linux / 'htt.h').read_text()
hw = (linux / 'hw.h').read_text()
wmi = (linux / 'wmi.c').read_text()
tlv = (stage / 'gen/wmi-tlv.c').read_text()
tlv_header = (linux / 'wmi-tlv.h').read_text()
mac = (stage / 'gen/mac.c').read_text()
snoc = (stage / 'gen/snoc.c').read_text()
ce = (stage / 'gen/ce.c').read_text()
qmi = (root / 'kernel/lx/src-ath10k/lx_ath10k_qmi.c').read_text()
core = (linux / 'core.c').read_text()
bus = (root / 'kernel/lx/src-ath10k/lx_ath10k_bus.c').read_text()

for name in ('ce', 'htt_rx', 'htt_tx', 'mac', 'snoc', 'txrx', 'wmi-tlv'):
    original = linux / (name + '.c')
    patch = root / f'kernel/lx/ath10k-patches/{name}.c.patch'
    generated = subprocess.check_output(['patch', '-s', '-f', '-F', '0', '-o', '-', original], input=patch.read_bytes())
    if generated != (stage / 'gen' / original.name).read_bytes():
        raise SystemExit(f'Stale generated {name}.c, rebuild with kernel/lx/build-ath10k.sh')
    obj = stage / f'obj/ath10k_{name}.o'
    dependencies = obj.with_suffix('.o.d').read_text().replace('\\\n', ' ').split()
    if dependencies[1] != f'gen/{name}.c' or obj.stat().st_mtime_ns < (stage / dependencies[1]).stat().st_mtime_ns:
        raise SystemExit(f'Stale object {obj}, rebuild with kernel/lx/build-ath10k.sh')
    if name in ('htt_tx', 'txrx'):
        header = root / 'kernel/lx/include-ath10k/lx_htt_dma.h'
        if str(header) not in dependencies or obj.stat().st_mtime_ns < header.stat().st_mtime_ns:
            raise SystemExit(f'Stale DMA header dependency for {obj}')


def function(source, name):
    match = re.search(r'^(?:static (?:inline\s+)?)?(?:(?:int|unsigned int|void|bool|u8|u32|dma_addr_t)[ \n]|'
                      r'(?:void|uint8_t|struct sk_buff) \*\n?)'+name+r'\([^;{}]*\)\s*\{', source, re.M)
    if not match:
        raise ValueError(name)
    return source[match.start():source.index('\n}', match.end())+2] + '\n'


code = r'''
#define main lx_base_main
#include "lx_base_test.c"
#undef main
#include <assert.h>
#define vtophys(ptr) pmap_kextract((uintptr_t)(ptr))
#define DMA_BIT_MASK(n) ((1ull << (n))-1)
@WRAPPERS@
typedef uint32_t u32, __le32;
typedef uint8_t u8;
typedef uint16_t u16, __le16;
typedef uint64_t u64;
typedef unsigned long long __le64;
#define __packed __attribute__((packed))
#define __aligned(n) __attribute__((aligned(n)))
@QUEUE@
@TX_WIRE@
struct ath10k;
struct ath10k_htt {
 struct ath10k *ar;
 struct { bool enabled; int mode, num_peers, num_tids, type;
          struct htt_q_state *vaddr; dma_addr_t paddr; } tx_q_state;
 struct {
  spinlock_t lock;
  int fill_level, fill_cnt, size, size_mask;
  bool in_ord_rx;
  struct sk_buff **netbufs_ring;
  struct hlist_node *skb_table;
  __le64 *paddrs_ring_64;
  dma_addr_t base_paddr;
  struct { __le32 *vaddr; dma_addr_t paddr; } alloc_idx;
  struct { int msdu_payld; } sw_rd_idx;
  struct timer_list refill_retry_timer;
 } rx_ring;
 struct idr pending_tx;
 spinlock_t tx_lock;
 unsigned num_pending_tx, max_num_pending_tx, prefetch_len, eid;
 struct { union { struct ath10k_htt_txbuf_64 *vaddr_txbuff_64;
                  struct ath10k_htt_txbuf_32 *vaddr_txbuff_32; }; dma_addr_t paddr; } txbuf;
 struct { union { struct htt_msdu_ext_desc_64 *vaddr_desc_64;
                  struct htt_msdu_ext_desc *vaddr_desc_32; }; dma_addr_t paddr; } frag_desc;
};
struct firmware { struct { unsigned fw_features[1]; } fw_file; } fw;
struct napi_struct { int unused; };
struct ath10k_wmi { struct idr mgmt_pending_tx; unsigned mgmt_max_num_pending_tx; };
struct ath10k_htc_ep {
 struct ath10k_htc *htc;
 u8 ul_pipe_id;
 struct { void (*ep_tx_complete)(struct ath10k *, struct sk_buff *); } ep_ops;
};
struct ath10k_htc { struct ath10k *ar; struct ath10k_htc_ep endpoint[1]; };
struct ath10k {
 struct device *dev;
 struct firmware *running_fw;
 struct { int dev_type; } bus_param;
 struct ath10k_htt htt;
 struct napi_struct napi;
 unsigned dev_flags;
 struct ath10k_wmi wmi;
 spinlock_t data_lock;
 struct sx conf_mutex;
 struct work_struct wmi_mgmt_tx_work, svc_rdy_work;
 struct sk_buff *wmi_mgmt_tx_queue, *svc_rdy_skb;
 int state;
 struct { bool bmi_ids_valid; } id;
 struct ath10k_hw_params { bool continuous_frag_desc, delay_unmap_buffer, rri_on_ddr, shadow_reg_support, target_64bit; } hw_params;
 struct hw_values { unsigned ce_desc_meta_data_lsb, ce_desc_meta_data_mask; } *hw_values;
 struct ath10k_htc htc;
 struct { u16 roc_freq; } scan;
 const struct ath10k_hw_ce_regs *hw_ce_regs;
};
#define ATH10K_DEV_TYPE_HL 1
#define HTT_TX_MODE_SWITCH_PUSH_PULL 1
#define HTT_Q_DEPTH_TYPE_BYTES 0
#define ATH10K_FW_FEATURE_PEER_FLOW_CONTROL 0
#define ATH10K_FLAG_NAPI_ENABLED 0
#define ATH10K_FLAG_CRASH_FLUSH 1
#define test_bit(bit, flags) (*(flags) & (1u << (bit)))
#define clear_bit(bit, flags) (*(flags) &= ~(1u << (bit)))
#define le32_to_cpu(v) (v)
#define cpu_to_le32(v) (v)
#define lockdep_assert_held(l) ((void)(l))
#define ath10k_dbg(ar,...) ((void)(ar))
#define spin_lock_bh spin_lock_irq
#define spin_unlock_bh spin_unlock_irq
#define ath10k_htc_stop_hl(ar) ((void)0)
static unsigned barriers, discarded;
static struct htt_q_state *observed;
static void dma_wmb(void) {
 if (observed) assert(observed->seq == (barriers == 0 ? 41 : 42));
 barriers++;
}
int ath10k_txrx_tx_unref(struct ath10k_htt *, const struct htt_tx_done *);
@HTT@
/* One CE with a posted RX buffer, an HTC command and a NULL HTT context.
 * The real HIF stop also runs with the crash flag, skipping IRQ disable. */
#define CE_COUNT 1
#define CE_COUNT_MAX 12
#ifndef __counted_by
#define __counted_by(x)
#endif
#define GENMASK_ULL(h,l) (((2ull << (h)) - 1) & (~0ull << (l)))
#define GENMASK(h,l) ((u32)GENMASK_ULL(h,l))
#define __le16_to_cpu(x) (x)
@CE_TYPES@
struct ath10k_snoc_pipe { struct ath10k *hif_ce_state; struct ath10k_ce_pipe *ce_hdl; int buf_sz; };
struct ath10k_snoc { struct timer_list rx_post_retry; struct ath10k_snoc_pipe pipe_info[CE_COUNT_MAX]; unsigned flags; } snoc;
static struct { struct sx service; struct napi_struct *napi; bool pending, napi_enabled; } bus;
static int irq_stops, commands;
#define ath10k_snoc_priv(ar) (&snoc)
#define ath10k_snoc_irq_disable(ar) (irq_stops++)
#define mutex_lock(m) _sx_xlock((m),0,__FILE__,__LINE__)
#define mutex_unlock(m) _sx_xunlock((m),__FILE__,__LINE__)
#define napi_synchronize(n) linuxkpi_napi_synchronize(n)
#define napi_disable(n) linuxkpi_napi_disable(n)
#define BUILD_BUG_ON(x) _Static_assert(!(x), #x)
#define container_of __containerof
struct hlist_node { struct hlist_node *next, **prev; };
@RX_CB@
#define KASSERT(cond,msg) assert(cond)
#define SKB_TRACE(skb) ((void)0)
#define unlikely(x) (x)
@SKBUFF@
static bool stopping;
static void dev_kfree_skb_any(struct sk_buff *skb) {
 if (stopping) assert(!bus.napi_enabled && !bus.pending && !lx_pool_dma_available());
 linuxkpi_kfree_skb(skb);
}
void ath10k_htc_tx_completion_handler(struct ath10k *, struct sk_buff *);
/* Imported cleanup loops use int with Linux's unsigned ring size. */
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wsign-compare"
@STOP@
#pragma clang diagnostic pop
#undef CE_COUNT
#define CE_COUNT CE_COUNT_MAX
@POWER@
/* The worker and TLV generator run against a one-element input queue. Only
 * command transport is simulated. Leave one frame for core_stop to discard. */
@WIRE@
struct ieee80211_hdr { __le16 frame_control, duration; u8 addr1[6]; } __packed;
struct ath10k_vif { int vdev_id; };
struct ieee80211_vif { struct ath10k_vif drv_priv[1]; } vif;
struct mgmt_tx_compl_params { unsigned desc_id, status, ack_rssi; };
struct ieee80211_tx_info {
 unsigned flags;
 union {
  struct { int ack_signal, flags; struct { int idx; } rates[1]; } status;
  u8 driver_data[IEEE80211_TX_INFO_DRIVER_DATA_SIZE];
 };
};
#define IEEE80211_SKB_CB(skb) ((struct ieee80211_tx_info *)(void *)(skb)->cb)
#define BIT(i) (1u << (i))
@TX_CB@
#define IEEE80211_TX_STAT_ACK 1
#define IEEE80211_TX_STATUS_ACK_SIGNAL_VALID 2
#define ATH10K_DEFAULT_NOISE_FLOOR (-95)
#define ATH10K_FW_FEATURE_MGMT_TX_BY_REF 1
#define IEEE80211_CCMP_MIC_LEN 8
static bool expect_no_header;
#define ieee80211_is_mgmt(fc) (assert(!expect_no_header), ((fc) & 12) == 0)
#define ieee80211_is_action(fc) (((fc) & 0xfc) == 0xd0)
#define ieee80211_is_deauth(fc) (((fc) & 0xfc) == 0xc0)
#define ieee80211_is_disassoc(fc) (((fc) & 0xfc) == 0xa0)
#define ieee80211_has_protected(fc) ((fc) & 0x4000)
#define ieee80211_is_nullfunc(fc) (false)
#define ieee80211_is_qos_nullfunc(fc) (false)
#define WMI_TLV_TAG_STRUCT_MGMT_TX_CMD 1
#define WMI_TLV_TAG_ARRAY_BYTE 2
#define __cpu_to_le16(x) (x)
#define __cpu_to_le32(x) (x)
#define __cpu_to_le64(x) (x)
#define round_up roundup2
#define min_t(t,a,b) ((t)(a) < (t)(b) ? (t)(a) : (t)(b))
static bool warn_once(bool x) { return x; }
#define WARN_ON_ONCE(x) warn_once(x)
#define ERR_PTR(x) ((void *)(intptr_t)(x))
#define GFP_ATOMIC 0
#define kmalloc_obj(obj,gfp) lkpi_kmalloc(sizeof(obj),gfp)
#define kfree lkpi_kfree
#define dev_kfree_skb linuxkpi_kfree_skb
#define cancel_work_sync linux_cancel_work_sync
#define ath10k_warn(...) ((void)0)
#define ath10k_wmi_mgmt_tx(ar,skb) (-EOPNOTSUPP)
#define ath10k_wmi_cleanup_mgmt_tx_send ath10k_wmi_tlv_op_cleanup_mgmt_tx_send
#define ieee80211_tx_status_irqsafe(hw,skb) linuxkpi_kfree_skb(skb)
#define ieee80211_free_txskb(hw,skb) free_frame(skb)
static bool fail_send;
static unsigned sent, forced, suspends;
static void free_frame(struct sk_buff *skb) {
 if (stopping) { assert(!lx_pool_dma_available()); forced++; }
 linuxkpi_kfree_skb(skb);
}
static struct sk_buff *skb_dequeue(struct sk_buff **queue) {
 struct sk_buff *skb = *queue; *queue = NULL; return skb;
}
static struct sk_buff *ath10k_wmi_alloc_skb(struct ath10k *ar, unsigned len) {
 struct sk_buff *skb = linuxkpi_dev_alloc_skb(len, 0);
 assert(skb); skb_put_zero(skb, len); return skb;
}
@WMI@
static int ath10k_wmi_mgmt_tx_send(struct ath10k *ar, struct sk_buff *frame, dma_addr_t address) {
 struct sk_buff *skb = ath10k_wmi_tlv_op_gen_mgmt_tx_send(ar, frame, address);
 if ((intptr_t)skb < 0) return (int)(intptr_t)skb;
 struct wmi_tlv_mgmt_tx_cmd *cmd = (void *)(skb->data + sizeof(struct wmi_tlv));
 unsigned char *payload = skb->data + sizeof(*cmd) + 2 * sizeof(struct wmi_tlv);
 assert(cmd->paddr == address && cmd->frame_len == frame->len && cmd->desc_id == ATH10K_SKB_CB(frame)->msdu_id);
 assert(cmd->buf_len == roundup2(min_t(u32, frame->len, WMI_TLV_MGMT_TX_FRAME_MAX_LEN),4));
 assert(!memcmp(payload, frame->data, min_t(u32, frame->len, cmd->buf_len)));
 for (unsigned i = frame->len; i < cmd->buf_len; i++) assert(payload[i] == 0);
 for (unsigned i = 27; i < frame->len; i++) assert(frame->data[i] == 0);
 assert(frame->len == (ieee80211_has_protected(((struct ieee80211_hdr *)frame->data)->frame_control) ? 35u : 27u));
 unsigned index = (address - pool.address - POOL_RINGS) / POOL_SLOT;
 assert(pool.packets[index].owner == frame && pool.packets[index].length == frame->len);
 linuxkpi_kfree_skb(skb); sent++;
 return fail_send ? -EIO : 0;
}
@WORK@
static void submit(struct ath10k *ar, uint16_t fc, unsigned spare, bool valid) {
 struct sk_buff *skb = linuxkpi_dev_alloc_skb(27 + spare, 0); assert(skb);
 memset(skb->data, 0xa5, 27 + spare);
 ((struct ieee80211_hdr *)skb->data)->frame_control = fc;
 skb->tail += 27; skb->len = 27;
 ATH10K_SKB_CB(skb)->vif = valid ? &vif : NULL;
 ar->wmi_mgmt_tx_queue = skb;
 ath10k_mgmt_over_wmi_tx_work(&ar->wmi_mgmt_tx_work);
 assert(!ar->wmi_mgmt_tx_queue && lx_pool_dma_available());
}
static void management(struct ath10k *ar) {
 fw.fw_file.fw_features[0] |= 1u << ATH10K_FW_FEATURE_MGMT_TX_BY_REF;
 idr_init(&ar->wmi.mgmt_pending_tx);
 ar->wmi.mgmt_max_num_pending_tx = 1;
 for (unsigned i = 0; i < 2; i++) {
  struct sk_buff *skb = linuxkpi_dev_alloc_skb(27, 0);
  assert(skb);
  skb_put_zero(skb, i ? 27 : 1);
  skb->data_len = i;
  ATH10K_SKB_CB(skb)->vif = &vif;
  ar->wmi_mgmt_tx_queue = skb;
  ath10k_mgmt_over_wmi_tx_work(&ar->wmi_mgmt_tx_work);
  assert(!sent && !allocations && pool.free_count == POOL_SLOTS);
 }
 submit(ar, 0x40d0, 8, true);
 void *first = idr_find(&ar->wmi.mgmt_pending_tx, 0);
 assert(first && sent == 1 && allocations == 2);
 submit(ar, 0x40c0, 7, true); /* short tail */
 submit(ar, 0x40c0, 8, false); /* rejected before ID allocation */
 assert(idr_find(&ar->wmi.mgmt_pending_tx, 0) == first);
 submit(ar, 0x40a0, 8, true); /* pending IDs full */
 assert(sent == 1 && allocations == 2 && idr_find(&ar->wmi.mgmt_pending_tx, 0) == first);
 ar->wmi.mgmt_max_num_pending_tx = 2;
 fail_send = true; submit(ar, 0x40c0, 8, true); fail_send = false;
 assert(sent == 2 && !idr_find(&ar->wmi.mgmt_pending_tx, 1) && allocations == 2);
 struct mgmt_tx_compl_params completion = {0};
 assert(!wmi_process_mgmt_tx_comp(ar, &completion) && !allocations && pool.free_count == POOL_SLOTS);
 assert(wmi_process_mgmt_tx_comp(ar, &completion) == -ENOENT);
 submit(ar, 0xd0, 3, true); /* no MIC, one byte of TLV padding */
 assert(!wmi_process_mgmt_tx_comp(ar, &completion) && !allocations);
 submit(ar, 0x40a0, 8, true);
 assert(sent == 4 && allocations == 2 && pool.free_count == POOL_SLOTS - 1);
}
#define ATH10K_STATE_RESTARTING 1
@DATA_TX@
@CE_BODIES@
@DATA_RX@
@CE_TESTS@
#define ATH10K_STATE_UTF 2
#define ath10k_debug_stop(ar) ((void)0)
#define ath10k_hif_stop ath10k_snoc_hif_stop
#define WMI_PDEV_SUSPEND_AND_DISABLE_INTR 1
static int ath10k_wait_for_suspend(struct ath10k *ar, int opt) {
 assert(lx_pool_dma_available() && bus.napi_enabled); suspends++; return -ETIMEDOUT;
}
@CORE_STOP@
static void stop(struct ath10k *ar, bool crash) {
 struct ath10k_ce_pipe *pipe = ring_pipe(ar, 0, 2, 1024);
 ce_rx(pipe);
 pipe->src_ring->per_transfer_context[1] = command(ar);
 bus.napi = &ar->napi; bus.napi_enabled = bus.pending = true;
 ar->dev_flags = 1u | (crash ? 2u : 0u);
 ar->state = crash ? ATH10K_STATE_RESTARTING : 0;
 stopping = true;
 ath10k_core_stop(ar);
 release_rings(pipe);
 assert(!test_bit(ATH10K_FLAG_NAPI_ENABLED, &ar->dev_flags));
 assert(irq_stops == !crash && suspends == (unsigned)!crash && commands == 2 && delays == 2);
 assert(forced == 1 && !ar->wmi.mgmt_pending_tx.top);
 assert(!ar->htt.rx_ring.netbufs_ring && !ar->htt.rx_ring.skb_table && !ar->htt.rx_ring.fill_cnt);
 assert(!linuxkpi_dev_alloc_skb(8, 0));
}
static void wrappers(struct ath10k *ar) {
 struct device *dev = ar->dev;
 struct sk_buff *skb = linuxkpi_dev_alloc_skb(400, 0);
 assert(skb && dma_mapping_error(dev, dma_map_single(dev, ar, 1, DMA_TO_DEVICE)));
 for (int dir = DMA_BIDIRECTIONAL; dir <= DMA_FROM_DEVICE; dir++) {
  dma_addr_t a = dma_map_single(dev, skb->data, 400, dir);
  assert(a == vtophys(skb->data) && !dma_mapping_error(dev, a));
  dma_sync_single_for_cpu(dev, a + 4, 396, dir);
  dma_sync_single_for_device(dev, a, 400, dir);
  assert(lx_pool_dma_available());
  dma_unmap_single(dev, a, 400, dir);
 }
 linuxkpi_kfree_skb(skb);
 assert(lx_pool_finish_packets());
}
int main(int argc, char **argv) {
 assert(argc == 2);
 struct device dev = {0};
 struct ath10k ar = {.dev=&dev, .running_fw=&fw};
 struct ath10k_htt *htt = &ar.htt;
 htt->ar = &ar;
 if (!strcmp(argv[1], "edge")) radio_base = (1ull << 32) - 8192;
 if (!strcmp(argv[1], "cross")) radio_base = (1ull << 32) - 4096;
 if (!strcmp(argv[1], "high")) radio_base = (1ull << 32);
 if (!strncmp(argv[1], "rri-", 4) || !strncmp(argv[1], "ce-", 3)) radio_base = (1ull << 35) - POOL_SIZE;
 assert(!lx_pool_init());
 if (!strncmp(argv[1], "ce-", 3)) {
  ce_test(&ar, argv[1]);
  assert(poll_reads == (unsigned)!strncmp(argv[1], "ce-init-ddr", 11));
  assert(pool.free_count == POOL_SLOTS && !allocations);
  return 0;
 }
 if (!strncmp(argv[1], "rri-", 4)) {
  power(&ar, argv[1]);
  return 0;
 }
 wrappers(&ar);
 assert(!ath10k_htt_tx_alloc_txq(htt) && !htt->tx_q_state.vaddr && !pool.rings_used);
 fw.fw_file.fw_features[0] = true;
 if (!strcmp(argv[1], "full")) {
  pool.rings_used = POOL_RINGS;
  assert(ath10k_htt_tx_alloc_txq(htt) == -ENOMEM && !htt->tx_q_state.vaddr);
  return 0;
 }
 int rc = ath10k_htt_tx_alloc_txq(htt);
 if (!strcmp(argv[1], "cross") || !strcmp(argv[1], "high")) {
  assert(rc == -ERANGE && !htt->tx_q_state.vaddr && !htt->tx_q_state.paddr);
  assert(!barriers && lx_pool_dma_available());
  return 0;
 }
 assert(!rc && htt->tx_q_state.paddr == radio_base && barriers == 1);
 observed = htt->tx_q_state.vaddr;
 assert(sizeof(*observed) > POOL_SLOT && vtophys(observed) == radio_base && !observed->seq);
 assert(dma_mapping_error(&dev, dma_map_single(&dev, observed, sizeof(*observed), DMA_TO_DEVICE)));
 barriers = 0; observed->seq = 41;
 __ath10k_htt_tx_txq_sync(&ar); assert(!barriers);
 htt->tx_q_state.enabled = true; htt->tx_q_state.mode = HTT_TX_MODE_SWITCH_PUSH_PULL;
 __ath10k_htt_tx_txq_sync(&ar); assert(barriers == 2 && observed->seq == 42);
 assert(lx_pool_dma_available());
 management(&ar);
 data_tx(&ar);
 data_rx(&ar, strcmp(argv[1], "ordinary") != 0);
 assert(pool.free_count == POOL_SLOTS - 5);
 stop(&ar, !strcmp(argv[1], "crash"));
 assert(discarded == 3 && !htt->num_pending_tx && pool.free_count == POOL_SLOTS && !allocations);
 ath10k_htt_tx_free_txq(htt);
 assert(!htt->tx_q_state.vaddr && !htt->tx_q_state.paddr && !htt->tx_q_state.enabled);
 assert(!lx_pool_finish_packets() && lx_pool_init() == EBUSY);
 return 0;
}
'''
wrappers = ''.join(function(dma, name) for name in (
    'dma_alloc_coherent', 'dma_free_coherent', 'dma_sync_single_for_cpu', 'dma_sync_single_for_device',
    'dma_mapping_error', '_dma_map_single_attrs', '_dma_unmap_single_attrs'))
wrappers += dma[dma.index('#define\tdma_map_single_attrs'):dma.index('\n', dma.index('#define dma_unmap_single('))]
queue = ''.join(re.search(r'^#define '+name+r'\s+\d+', hw, re.M).group()+'\n' for name in (
    'TARGET_10_4_NUM_QCACHE_PEERS_MAX', 'TARGET_10_4_NUM_VDEVS'))
queue += htt[htt.index('#define HTT_TX_Q_STATE_NUM_PEERS'):htt.index('#define HTT_TX_Q_STATE_ENTRY_SIZE')]
queue += re.search(r'struct htt_q_state \{.*?\} __packed;', htt, re.S).group()
def section(source, start, end):
    begin = source.index(start)
    return source[begin:source.index(end, begin)]


htc_header = (linux / 'htc.h').read_text()
ce_header = (linux / 'ce.h').read_text()
ce_types = section(ce_header, '#define CE_DESC_RING_ALIGN', '/* Copy Engine settable attributes */')
ce_types += section(ce_header, 'struct ath10k_ce {', '/*==================Send')
ce_types += section(ce_header, '#define CE_ATTR_DIS_INTR', 'static inline u32 ath10k_ce_base_address')
ce_types += section(ce_header, '#define CE_SRC_RING_TO_DESC_64', '#define CE_WRAPPER_INTERRUPT_SUMMARY_HOST_MSI_LSB')
ce_types += re.search(r'^#define CE_SEND_FLAG_BYTE_SWAP .*', ce_header, re.M).group()+'\n'
compiler = (stage / 'freebsd/sys/compat/linuxkpi/common/include/linux/compiler.h').read_text()
ce_types += section(compiler, '#define\tbarrier()', '#define\tlockless_dereference')
code = code.replace('@CE_TYPES@', ce_types)
skb_helpers = section(skbuff, 'enum sk_checksum_flags {', 'struct skb_frag {')
skb_helpers += ''.join(function(skbuff, name) for name in ('skb_is_nonlinear', 'skb_tail_pointer',
    'skb_tailroom', '__skb_put', 'skb_put', 'skb_put_zero', 'skb_pull'))
code = code.replace('@SKBUFF@', skb_helpers)
core_header = (linux / 'core.h').read_text()
hif = (linux / 'hif.h').read_text()
mac80211 = (stage / 'freebsd/sys/compat/linuxkpi/common/include/net/mac80211.h').read_text()
tx_wire = section(htc_header, 'struct ath10k_htc_hdr {', 'enum ath10k_ath10k_htc_msg_id')
tx_wire += section(hw, 'enum ath10k_hw_txrx_mode {', 'enum ath10k_mcast2ucast_mode {')
tx_wire += section(htt, 'enum htt_data_tx_ext_tid {', '#define HTT_INVALID_PEERID')
tx_wire += section(hif, 'struct ath10k_hif_sg_item {', 'struct ath10k_hif_ops {')
tx_wire += section(htt, 'enum htt_h2t_msg_type {', 'struct htt_ver_req {')
tx_wire += section(htt, 'struct htt_data_tx_desc_frag {', '#define HTT_TX_CREDIT_DELTA_ABS_M')
tx_wire += section(htt, 'struct htt_data_tx_desc {', 'enum htt_rx_ring_flags {')
tx_wire += section(htt, '#define HTT_MGMT_FRM_HDR_DOWNLOAD_LEN', 'enum htt_mgmt_tx_status {')
tx_wire += section(htt, 'struct htt_tx_done {', 'struct htt_peer_map_event {')
tx_wire += section(htt, 'struct ath10k_htt_txbuf_32 {', 'struct ath10k_htt {')
tx_wire += re.search(r'^#define\s+IEEE80211_TX_INFO_DRIVER_DATA_SIZE\s+\d+', mac80211, re.M).group() + '\n'
tx_cb = section(core_header, 'enum ath10k_skb_flags {', 'struct ath10k_skb_rxcb {')
tx_cb += section(core_header, 'static inline struct ath10k_skb_cb *ATH10K_SKB_CB', 'static inline struct ath10k_skb_rxcb')
data_tx = (root / 'workbench/lx_snoc_tx_test.h').read_text().replace('#include <lx_htt_dma.h>', htt_dma)
send = ''.join(function(tx, name) for name in ('ath10k_htt_tx_get_tid', 'ath10k_htt_tx_alloc_msdu_id', 'ath10k_htt_tx_free_msdu_id',
    'ath10k_htt_tx_dec_pending', 'ath10k_htt_tx_32', 'ath10k_htt_tx_64', 'ath10k_htt_mgmt_tx'))
send += function(txrx, 'ath10k_txrx_tx_unref')
code = code.replace('@TX_WIRE@', tx_wire).replace('@TX_CB@', tx_cb).replace('@DATA_TX@', data_tx.replace('@SEND@', send))
bodies = ''.join(function(tx, name) for name in ('ath10k_htt_tx_free_txq', 'ath10k_htt_tx_alloc_txq',
    '__ath10k_htt_tx_txq_sync', 'ath10k_htt_tx_clean_up_pending', 'ath10k_htt_flush_tx_queue', 'ath10k_htt_tx_stop'))
stop = bus[bus.index('void linuxkpi_napi_synchronize'):bus.index('void linuxkpi_netif_napi_del')]
stop += function(core, 'ath10k_core_napi_sync_disable')
stop += snoc[snoc.index('static void ath10k_snoc_rx_pipe_cleanup'):snoc.index('static int ath10k_snoc_hif_start')]
code = code.replace('@WRAPPERS@', wrappers).replace('@QUEUE@', queue).replace('@HTT@', bodies).replace('@STOP@', stop)
power = (root / 'workbench/lx_snoc_power_test.h').read_text()
# Keep WCN3990 register offsets, masks and all 12 pipe geometries from the import.
hw_source = (linux / 'hw.c').read_text()
layout = section(hw, 'struct ath10k_hw_ce_regs_addr_map {', 'struct ath10k_hw_values {')
layout += section(hw_source, 'static const struct ath10k_hw_ce_regs_addr_map wcn3990_src_ring =',
                  'const struct ath10k_hw_values wcn3990_values =')
layout += re.search(r'^#define CE_POLL_PIPE .*', snoc, re.M).group() + '\n'
layout += re.search(r'^#define CE_ATTR_FLAGS .*', ce_header, re.M).group() + '\n'
config = section(snoc, 'static struct ce_attr host_ce_config_wlan[]', 'static struct ce_pipe_config target_ce_config_wlan')
layout += re.sub(r'^\s*\.(send|recv)_cb = .*,$', '', config, flags=re.M)
power = power.replace('@LAYOUT@', layout)
power_bodies = function(ce, 'ath10k_ce_alloc_rri') + function(ce, 'ath10k_ce_free_rri')
power_bodies += function(qmi, 'lx_ath10k_wlan_retire') + function(qmi, 'ath10k_qmi_wlan_disable')
power_bodies += ''.join(function(snoc, name) for name in ('ath10k_snoc_check_pipes',
    'ath10k_snoc_publish_rri', 'ath10k_snoc_init_pipes', 'ath10k_snoc_wlan_disable',
    'ath10k_snoc_hif_power_down', 'ath10k_snoc_hif_power_up'))
code = code.replace('@POWER@', power.replace('@POWER_BODIES@', power_bodies))
rx_cb = section(core_header, 'struct ath10k_skb_rxcb {', 'static inline struct ath10k_skb_cb *ATH10K_SKB_CB')
rx_cb += section(core_header, 'static inline struct ath10k_skb_rxcb *ATH10K_SKB_RXCB', 'static inline u32 host_interest')
htc = (linux / 'htc.c').read_text()
data_rx = (root / 'workbench/lx_snoc_rx_test.h').read_text()
receive = ''.join(re.search(r'^#define '+name+r'\s+[^\n]+', htt, re.M).group()+'\n' for name in (
    'HTT_RX_RING_SIZE_MAX', 'HTT_RX_RING_SIZE', 'HTT_RX_RING_FILL_LEVEL', 'HTT_RX_DESC_ALIGN', 'HTT_RX_BUF_SIZE'))
receive += ''.join(function(rx, name) for name in ('ath10k_htt_set_paddrs_ring_64', 'ath10k_htt_reset_paddrs_ring_64',
    'ath10k_htt_rx_find_skb_paddr', 'ath10k_htt_rx_ring_free', '__ath10k_htt_rx_ring_fill_n', 'ath10k_htt_rx_ring_fill_n',
    'ath10k_htt_rx_ring_refill', 'ath10k_htt_rx_free', 'ath10k_htt_rx_netbuf_pop', 'ath10k_htt_rx_pop_paddr'))
receive += re.search(r'^#define ATH10K_SNOC_RX_POST_RETRY_MS .*', snoc, re.M).group()+'\n'
receive += ''.join(function(snoc, name) for name in ('__ath10k_snoc_rx_post_buf', 'ath10k_snoc_rx_post_pipe',
    'ath10k_snoc_process_rx_cb'))
receive += ''.join(function(htc, name) for name in ('ath10k_htc_restore_tx_skb', 'ath10k_htc_notify_tx_completion',
    'ath10k_htc_tx_completion_handler'))
code = code.replace('@RX_CB@', rx_cb).replace('@DATA_RX@', data_rx.replace('@RECEIVE@', receive))
ring = function(ce, 'shadow_sr_wr_ind_addr')
ring += ''.join(function(ce, name) for name in ('ath10k_ce_dest_ring_write_index_get',
    'ath10k_ce_dest_ring_read_index_from_ddr', 'ath10k_ce_dest_ring_read_index_get'))
ring += ''.join(function(ce, name) for name in ('ath10k_ce_dest_ring_write_index_set',
    'ath10k_ce_src_ring_write_index_set', 'ath10k_ce_src_ring_write_index_get',
    'ath10k_ce_src_ring_read_index_from_ddr', 'ath10k_ce_src_ring_read_index_get',
    'ath10k_ce_shadow_src_ring_write_index_set', '_ath10k_ce_send_nolock_64', 'ath10k_ce_send_nolock',
    '__ath10k_ce_send_revert', 'ath10k_ce_num_free_src_entries', '__ath10k_ce_rx_num_free_bufs',
    '__ath10k_ce_rx_post_buf_64', '_ath10k_ce_completed_recv_next_nolock_64', 'ath10k_ce_completed_recv_next',
    '_ath10k_ce_completed_send_next_nolock_64', 'ath10k_ce_completed_send_next_nolock', 'ath10k_ce_completed_send_next'))
ring += ''.join(function(ce, name) for name in ('ath10k_ce_init_src_ring', 'ath10k_ce_init_dest_ring', 'ath10k_ce_init_pipe'))
ring += function(snoc, 'ath10k_snoc_hif_tx_sg') + function(tx, 'ath10k_htt_hif_tx_complete')
ring_tests = function(snoc, 'ath10k_snoc_htc_tx_cb') + function(snoc, 'ath10k_snoc_htt_tx_cb')
ring_tests += (root / 'workbench/lx_snoc_ce_test.h').read_text()
code = code.replace('@CE_BODIES@', ring).replace('@CE_TESTS@', ring_tests)
wire = re.search(r'^#define WMI_TLV_MGMT_TX_FRAME_MAX_LEN\s+\d+', tlv_header, re.M).group() + '\n'
wire += tlv_header[tlv_header.index('struct wmi_tlv {'):tlv_header.index('struct chan_info_params {')]
wire += re.search(r'struct wmi_tlv_mgmt_tx_cmd \{.*?\} __packed;', tlv_header, re.S).group()
mgmt = ''.join(function(tlv, name) for name in ('ath10k_wmi_tlv_op_cleanup_mgmt_tx_send',
    'ath10k_wmi_mgmt_tx_alloc_msdu_id', 'ath10k_wmi_tlv_op_gen_mgmt_tx_send'))
mgmt += ''.join(function(wmi, name) for name in ('wmi_process_mgmt_tx_comp',
    'ath10k_wmi_mgmt_tx_clean_up_pending', 'ath10k_wmi_detach'))
code = code.replace('@WIRE@', wire).replace('@WMI@', mgmt).replace('@WORK@', function(mac, 'ath10k_mgmt_over_wmi_tx_work'))
code = code.replace('@CORE_STOP@', function(core, 'ath10k_core_stop'))

MODES = ('normal', 'sanitized')
CASES = ('ordinary', 'crash', 'edge', 'cross', 'high', 'full',
         'ce-htc', 'ce-htt', 'ce-rx', 'ce-invalid',
         'ce-stale', 'ce-removed', 'ce-range', 'ce-ddr-invalid', 'ce-unposted',
         'ce-init-src', 'ce-init-dst', 'ce-init-ddr', 'ce-init-src-busy', 'ce-init-dst-busy',
         'ce-init-src-range', 'ce-init-dst-range', 'ce-init-ddr-range', 'ce-init-dst-removed',
         'rri-full', 'rri-recovery', 'rri-busy', 'rri-range', 'rri-base', 'rri-size',
         'rri-inherited', 'rri-autonomous', 'rri-context', 'rri-readback', 'rri-early',
         'rri-timeout', 'rri-wrong', 'rri-stray', 'rri-moved', 'rri-pipe-failure',
         'rri-final', 'rri-success', 'rri-delayed')


@contextmanager
def compiled(source, mode):
    with tempfile.TemporaryDirectory() as directory:
        tmp = Path(directory)
        for header in re.findall(r'^#include <(.*)>$', (root/'kernel/lx/src/lx_base.c').read_text(), re.M):
            path = tmp / header
            path.parent.mkdir(exist_ok=True, parents=True)
            path.touch()
        flags = [] if mode == 'normal' else ['-fsanitize=address,undefined', '-fno-sanitize-recover=all']
        exe = tmp / 'import'
        subprocess.run(['clang', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
                        '-pthread', '-O1', '-DCONFIG_ATH10K_SNOC', *flags, '-I', tmp, '-I', root/'workbench',
                        '-x', 'c', '-', '-o', exe], input=source, text=True, check=True, timeout=90)
        yield exe


if __name__ == '__main__':
    for mode in MODES:
        with compiled(code, mode) as exe:
            for case in CASES:
                subprocess.run([exe, case], cwd=exe.parent, timeout=10, check=True)
        print(f'SNOC {len(CASES)} cases, FreeBSD DMA, HTT queue, TX prefetch, legacy management, partial refill, core/HIF stop, CE64 wrapping, gather rollback, 12-pipe preflight, fresh RRI, timeout and cleanup, WMI TX and IDR discard PASS ({mode})')
