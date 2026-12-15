/* Included by lx_snoc_import_test.py with the staged HTT and TXRX bodies. */
#include <lx_htt_dma.h>
struct ieee80211_txq { void *sta, *drv_priv; };
struct ath10k_txq { int num_fw_queued; };
struct ieee80211_tx_status { void *sta; struct sk_buff *skb; struct ieee80211_tx_info *info; };
struct ieee80211_mmie_16 { u8 bytes[26]; };
struct htt_cmd { struct htt_cmd_hdr hdr; struct htt_mgmt_tx_desc mgmt_tx; } __packed;
#define ath10k_htt_tx_get_vdev_id(ar,skb) 0
#define IEEE80211_QOS_CTL_TID_MASK 15
#define ath10k_mac_tx_frm_has_freq(ar) false
#define ATH10K_FLAG_RAW_MODE 2
#define HTT_INVALID_PEERID 0xffff
#define IEEE80211_TX_CTL_TX_OFFCHAN 4
#define IEEE80211_TX_CTL_NO_ACK 8
#define IEEE80211_TX_STAT_NOACK_TRANSMITTED 16
#define IEEE80211_GCMP_MIC_LEN 16
#define WLAN_CIPHER_SUITE_GCMP 1
#define WLAN_CIPHER_SUITE_GCMP_256 2
#define ATH10K_INVALID_RSSI 255
#define SM(x,f) (((x) << f##_LSB) & f##_MASK)
#define ARRAY_SIZE nitems
#define min(a,b) min_t(u32,a,b)
#define roundup roundup2
#define fallthrough __attribute__((fallthrough))
#define trace_ath10k_htt_tx(...) ((void)0)
#define trace_ath10k_tx_hdr(...) ((void)0)
#define trace_ath10k_tx_payload(...) ((void)0)
#define trace_ath10k_txrx_tx_unref(...) ((void)0)
#define ath10k_dbg_dump(ar,...) ((void)(ar))
#define ath10k_mac_tx_unlock(...) ((void)0)
#define wake_up(...) ((void)0)
#define rcu_read_lock() ((void)0)
#define rcu_read_unlock() ((void)0)
#define ieee80211_sta_register_airtime(...) abort()
#define ath10k_report_offchan_tx(...) ((void)0)
#define is_multicast_ether_addr(addr) ((addr)[0] & 1)
#define ath10k_htc_alloc_skb(ar,n) linuxkpi_dev_alloc_skb(n, 0)
#define ieee80211_tx_status_ext(hw,status) tx_status(status)

static struct lx_packet_slot *lease(struct sk_buff *skb) {
 unsigned index = (vtophys(skb->data) - pool.address - POOL_RINGS) / POOL_SLOT;
 assert(index < POOL_SLOTS && pool.packets[index].owner == skb);
 return &pool.packets[index];
}
static void tx_status(struct ieee80211_tx_status *s) {
 assert(!lease(s->skb)->length);
 if (stopping) {
  assert(!lx_pool_dma_available() && !(s->info->flags & IEEE80211_TX_STAT_ACK));
  discarded++;
 } else assert(s->info->flags & IEEE80211_TX_STAT_ACK);
 linuxkpi_kfree_skb(s->skb);
}
static unsigned expected_frame, expected_prefix, submissions, legacy;
static bool narrow, expected_mgmt;
static int ath10k_snoc_hif_tx_sg(struct ath10k *, u8, struct ath10k_hif_sg_item *, int);
static int ath10k_hif_tx_sg(struct ath10k *ar, u8 pipe, struct ath10k_hif_sg_item *sg, int n) {
 struct ath10k_htt *htt = &ar->htt;
 assert(n == 2 && !sg[0].transfer_context && !sg[1].transfer_context);
 struct ath10k_htc_hdr *hdr = sg[0].vaddr;
 u16 id, flags;
 u32 checksum = 0;
 dma_addr_t address;
 if (narrow) {
  struct ath10k_htt_txbuf_32 *buf = container_of(hdr, struct ath10k_htt_txbuf_32, htc_hdr);
  id = buf->cmd_tx.id;
  flags = buf->cmd_tx.flags1;
  address = buf->cmd_tx.frags_paddr;
  assert(buf->cmd_tx.len == expected_frame);
  if (!expected_mgmt) {
   struct htt_msdu_ext_desc *ext = &htt->frag_desc.vaddr_desc_32[id];
   assert(address == vtophys(ext));
   assert(ext->frags[0].tword_addr.len_16 == expected_frame);
   assert(ext->frags[0].tword_addr.paddr_lo == sg[1].paddr);
   checksum = ext->flags;
  }
 } else {
  struct ath10k_htt_txbuf_64 *buf = container_of(hdr, struct ath10k_htt_txbuf_64, htc_hdr);
  id = buf->cmd_tx.id;
  flags = buf->cmd_tx.flags1;
  address = buf->cmd_tx.frags_paddr;
  assert(buf->cmd_tx.len == expected_frame);
  if (!expected_mgmt) {
   struct htt_msdu_ext_desc_64 *ext = &htt->frag_desc.vaddr_desc_64[id];
   assert(address == vtophys(ext));
   assert(ext->frags[0].tword_addr.len_16 == expected_frame);
   assert(ext->frags[0].tword_addr.paddr_hi == sg[1].paddr >> 32);
   assert(ext->frags[0].tword_addr.paddr_lo == (u32)sg[1].paddr);
   checksum = ext->tso_flag[3];
  }
 }
 struct sk_buff *skb = idr_find(&htt->pending_tx, id);
 assert(skb && sg[0].paddr == vtophys(hdr) && sg[1].paddr == vtophys(skb->data));
 if (expected_mgmt) assert(address == sg[1].paddr);
 unsigned tid = expected_mgmt ? HTT_DATA_TX_EXT_TID_MGMT : HTT_DATA_TX_EXT_TID_NON_QOS_MCAST_BCAST;
 assert((flags & HTT_DATA_TX_DESC_FLAGS1_EXT_TID_MASK) == SM(tid, HTT_DATA_TX_DESC_FLAGS1_EXT_TID));
 u16 offload = HTT_DATA_TX_DESC_FLAGS1_CKSUM_L3_OFFLOAD | HTT_DATA_TX_DESC_FLAGS1_CKSUM_L4_OFFLOAD;
 bool partial = skb->ip_summed == CHECKSUM_PARTIAL;
 assert((flags & offload) == (partial ? offload : 0));
 assert(checksum == (partial ? (narrow ? HTT_MSDU_CHECKSUM_ENABLE : HTT_MSDU_CHECKSUM_ENABLE_64) : 0));
 assert(sg[1].len == expected_prefix && sg[1].vaddr == skb->data);
 assert(hdr->len == sg[0].len - sizeof(*hdr) + expected_prefix);
 assert(skb->len == expected_frame);
 assert(skb->tail == skb->data + expected_frame);
 assert(lease(skb)->length == (expected_frame > expected_prefix ? expected_frame : expected_prefix));
 for (unsigned i = expected_frame; i < expected_prefix; i++) assert(skb->data[i] == 0);
 submissions++;
 if (ring_mode) return ath10k_snoc_hif_tx_sg(ar, pipe, sg, n);
 return fail_send ? -ENOSR : 0;
}
static int ath10k_htc_send(void *htc, unsigned eid, struct sk_buff *txdesc) {
 struct htt_cmd *cmd = (void *)txdesc->data;
 struct sk_buff *frame = idr_find(&container_of(htc, struct ath10k, htc)->htt.pending_tx, cmd->mgmt_tx.desc_id);
 assert(frame && cmd->mgmt_tx.msdu_paddr == vtophys(frame->data));
 assert(cmd->mgmt_tx.len == frame->len && lease(frame)->length == frame->len);
 assert(!memcmp(cmd->mgmt_tx.hdr, frame->data, min(frame->len, sizeof(cmd->mgmt_tx.hdr))));
 legacy++;
 if (fail_send) return -EIO;
 linuxkpi_kfree_skb(txdesc);
 return 0;
}
@SEND@
static struct sk_buff *frame_alloc(unsigned len, unsigned spare) {
 struct sk_buff *skb = linuxkpi_dev_alloc_skb(len + spare, 0);
 assert(skb);
 memset(skb->data, 0xa5, len + spare);
 skb->len = len; skb->tail += len;
 return skb;
}
static void complete(struct ath10k_htt *htt, u16 id) {
 struct htt_tx_done done = {.msdu_id=id, .status=HTT_TX_COMPL_STATE_ACK};
 assert(!ath10k_txrx_tx_unref(htt, &done));
 assert(ath10k_txrx_tx_unref(htt, &done) == -ENOENT);
}
static void management_tx(struct ath10k_htt *htt, bool use_32) {
 int (*send)(struct ath10k_htt *, enum ath10k_hw_txrx_mode, struct sk_buff *) =
     use_32 ? ath10k_htt_tx_32 : ath10k_htt_tx_64;
 narrow = use_32;
 expected_mgmt = true;
 struct sk_buff *skb = frame_alloc(27, 8);
 ((struct ieee80211_hdr *)skb->data)->frame_control = 0x40d0;
 unsigned before = submissions;
 expect_no_header = true;
 skb->ip_summed = CHECKSUM_PARTIAL;
 assert(send(htt, ATH10K_HW_TXRX_MGMT, skb) == -EINVAL);
 assert(submissions == before && !lease(skb)->length && !idr_find(&htt->pending_tx, 0));
 assert(skb->len == 27 && skb->tail == skb->data + 27 && skb->data[27] == 0xa5);
 expect_no_header = false;
 skb->ip_summed = CHECKSUM_NONE;
 expected_frame = 35; expected_prefix = 28;
 if (use_32 && vtophys(skb->data) > UINT32_MAX) {
  assert(send(htt, ATH10K_HW_TXRX_MGMT, skb) == -ERANGE);
  assert(submissions == before && !lease(skb)->length && !idr_find(&htt->pending_tx, 0));
  linuxkpi_kfree_skb(skb);
 } else {
  assert(!send(htt, ATH10K_HW_TXRX_MGMT, skb) && submissions == before + 1);
  for (unsigned i = 27; i < 35; i++) assert(!skb->data[i]);
  htt->num_pending_tx++; complete(htt, 0);
 }
 expected_mgmt = false;
 narrow = false;
}
static void setup_tx(struct ath10k *ar) {
 struct ath10k_htt *htt = &ar->htt;
 idr_init(&htt->pending_tx);
 htt->max_num_pending_tx = 8; htt->prefetch_len = 50;
 ar->hw_params.continuous_frag_desc = true;
 htt->txbuf.vaddr_txbuff_64 = dma_alloc_coherent(ar->dev, 8 * sizeof(struct ath10k_htt_txbuf_64),
     &htt->txbuf.paddr, GFP_KERNEL);
 htt->frag_desc.vaddr_desc_64 = dma_alloc_coherent(ar->dev, 8 * sizeof(struct htt_msdu_ext_desc_64),
     &htt->frag_desc.paddr, GFP_KERNEL);
 assert(htt->txbuf.vaddr_txbuff_64 && htt->frag_desc.vaddr_desc_64);
}
static void data_tx(struct ath10k *ar) {
 setup_tx(ar);
 struct ath10k_htt *htt = &ar->htt;
 const unsigned sizes[][2] = {{25,28}, {26,28}, {27,28}, {28,28}, {49,52}, {50,52}, {51,52}, {52,52}, {201,52}};
 for (unsigned i = 0; i < nitems(sizes); i++) {
  expected_frame = sizes[i][0]; expected_prefix = sizes[i][1];
  struct sk_buff *skb = frame_alloc(expected_frame, 3);
  if (i == 0) skb->ip_summed = CHECKSUM_PARTIAL;
  assert(!ath10k_htt_tx_64(htt, ATH10K_HW_TXRX_ETHERNET, skb));
  htt->num_pending_tx++;
  complete(htt, 0);
  assert(!htt->num_pending_tx && pool.free_count == POOL_SLOTS - 1);
 }
 struct sk_buff *skb = frame_alloc(25, 2);
 assert(ath10k_htt_tx_64(htt, ATH10K_HW_TXRX_ETHERNET, skb) == -EINVAL);
 assert(!idr_find(&htt->pending_tx, 0) && !lease(skb)->length && skb->data[25] == 0xa5);
 linuxkpi_kfree_skb(skb);
 management_tx(htt, false);
 management_tx(htt, true);
 skb = frame_alloc(27, 3);
 unsigned before = submissions;
 expected_frame = 27; expected_prefix = 28; fail_send = true;
 assert(ath10k_htt_tx_64(htt, ATH10K_HW_TXRX_ETHERNET, skb) == -ENOSR);
 assert(!lease(skb)->length && !idr_find(&htt->pending_tx, 0) && submissions == before + 1);
 fail_send = false;
 narrow = true;
 if (vtophys(skb->data) > UINT32_MAX) {
  assert(ath10k_htt_tx_32(htt, ATH10K_HW_TXRX_ETHERNET, skb) == -ERANGE);
 } else {
  fail_send = true;
  assert(ath10k_htt_tx_32(htt, ATH10K_HW_TXRX_ETHERNET, skb) == -ENOSR);
  fail_send = false;
  assert(!lease(skb)->length && !idr_find(&htt->pending_tx, 0));
  skb->ip_summed = CHECKSUM_PARTIAL;
  assert(!ath10k_htt_tx_32(htt, ATH10K_HW_TXRX_ETHERNET, skb));
  htt->num_pending_tx++; complete(htt, 0);
  skb = frame_alloc(27, 3);
 }
 narrow = false;
 assert(!lease(skb)->length && !idr_find(&htt->pending_tx, 0));
 skb->data_len = 1;
 assert(ath10k_htt_tx_64(htt, ATH10K_HW_TXRX_ETHERNET, skb) == -EINVAL);
 assert(ath10k_htt_mgmt_tx(htt, skb) == -EINVAL);
 skb->data_len = 0;
 ((struct ieee80211_hdr *)skb->data)->frame_control = 0x40c0;
 assert(ath10k_htt_tx_64(htt, ATH10K_HW_TXRX_MGMT, skb) == -EINVAL);
 assert(ath10k_htt_mgmt_tx(htt, skb) == -EINVAL);
 assert(skb->len == 27 && !lease(skb)->length && !idr_find(&htt->pending_tx, 0));
 ((struct ieee80211_hdr *)skb->data)->frame_control = 0xd0;
 if (vtophys(skb->data) > UINT32_MAX) {
  assert(ath10k_htt_mgmt_tx(htt, skb) == -ERANGE && !legacy);
  assert(!lease(skb)->length && !idr_find(&htt->pending_tx, 0));
  linuxkpi_kfree_skb(skb);
 } else {
  fail_send = true;
  assert(ath10k_htt_mgmt_tx(htt, skb) == -EIO && !lease(skb)->length);
  fail_send = false;
  assert(!ath10k_htt_mgmt_tx(htt, skb) && legacy == 2);
  htt->num_pending_tx++; complete(htt, 0);
  const unsigned mic[] = {8, 16, sizeof(struct ieee80211_mmie_16)};
  for (unsigned i = 0; i < nitems(mic); i++) {
   skb = frame_alloc(27, mic[i]);
   struct ieee80211_hdr *hdr = (void *)skb->data;
   hdr->frame_control = 0x40d0;
   hdr->addr1[0] = i == 2;
   if (i == 1) ATH10K_SKB_CB(skb)->ucast_cipher = WLAN_CIPHER_SUITE_GCMP_256;
   assert(!ath10k_htt_mgmt_tx(htt, skb) && skb->len == 27 + mic[i]);
   for (unsigned j = 27; j < skb->len; j++) assert(!skb->data[j]);
   htt->num_pending_tx++; complete(htt, 0);
  }
 }
 skb = frame_alloc(1, 0);
 expect_no_header = true;
 assert(ath10k_htt_tx_32(htt, ATH10K_HW_TXRX_RAW, skb) == -EINVAL);
 assert(ath10k_htt_tx_64(htt, ATH10K_HW_TXRX_MGMT, skb) == -EINVAL);
 assert(ath10k_htt_mgmt_tx(htt, skb) == -EINVAL && !idr_find(&htt->pending_tx, 0));
 expect_no_header = false;
 linuxkpi_kfree_skb(skb);
 for (unsigned i = 0; i < 5; i++) {
  expected_frame = 25 + i; expected_prefix = i == 4 ? 32 : 28;
  skb = frame_alloc(expected_frame, 3);
  assert(!ath10k_htt_tx_64(htt, ATH10K_HW_TXRX_ETHERNET, skb));
  htt->num_pending_tx++;
 }
 complete(htt, 3); complete(htt, 1);
 assert(htt->num_pending_tx == 3 && lx_pool_dma_available());
}
