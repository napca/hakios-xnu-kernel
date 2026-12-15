/* The Linux bodies run against a short ring and a single hash bucket. */
#define hash_init(table) ((table) = NULL)
static void link_node(struct hlist_node **head, struct hlist_node *node) {
 node->next = *head; node->prev = head;
 if (*head) (*head)->prev = &node->next;
 *head = node;
}
#define hash_add(table,node,key) link_node(&(table),node)
static void hash_del(struct hlist_node *node) {
 *node->prev = node->next;
 if (node->next) node->next->prev = node->prev;
}
#define hash_for_each_possible(table,item,member,key) \
 for (struct hlist_node *p = table; p && ((item) = container_of(p, struct ath10k_skb_rxcb, member)); p = p->next)
#define hash_for_each_safe(table,i,n,item,member) \
 for (struct hlist_node *p = table; p && ((n) = p->next, (item) = container_of(p, struct ath10k_skb_rxcb, member)); p = n)
struct htt_rx_desc { u32 flags; };
#define HTT_RX_BUF_TO_RX_DESC(hw,data) ((void)(hw), (struct htt_rx_desc *)(data))
#define ath10k_htt_rx_desc_get_attention(hw,desc) (desc)
#define ath10k_htt_set_paddrs_ring ath10k_htt_set_paddrs_ring_64
#define ath10k_htt_reset_paddrs_ring ath10k_htt_reset_paddrs_ring_64
#define ath10k_htt_get_rx_ring_size(htt) ((htt)->rx_ring.size * sizeof(__le64))
#define ath10k_htt_get_vaddr_ring(htt) ((htt)->rx_ring.paddrs_ring_64)
#define ath10k_htt_config_paddrs_ring(htt,v) ((htt)->rx_ring.paddrs_ring_64 = (v))
#define skb_queue_purge(q) ((void)0)
#define IS_ALIGNED(ptr,a) (((ptr) & ((a)-1)) == 0)
#define PTR_ALIGN(ptr,a) ((u8 *)roundup2((uintptr_t)(ptr), (uintptr_t)(a)))
#define __le32_to_cpu(x) (x)
#define mb() __atomic_thread_fence(__ATOMIC_SEQ_CST)
#define WARN_ONCE(cond,...) assert(!(cond))
#define ATH10K_HTC_FLAG_SEND_BUNDLE 2
static int delays, rx_delivered, alloc_budget = -1;
static void mdelay(int ms) { assert(ms == 2); delays++; }
static struct sk_buff *dev_alloc_skb(unsigned size) {
 if (!alloc_budget) return NULL;
 if (alloc_budget > 0) alloc_budget--;
 return linuxkpi_dev_alloc_skb(size, 0);
}
struct sk_buff_head { struct sk_buff *first, *last; };
#define __skb_queue_head_init(q) ((q)->first = (q)->last = NULL)
static void __skb_queue_tail(struct sk_buff_head *q, struct sk_buff *skb) {
 if (q->last) q->last->next = skb; else q->first = skb;
 skb->next = NULL; q->last = skb;
}
static struct sk_buff *__skb_dequeue(struct sk_buff_head *q) {
 struct sk_buff *skb = q->first;
 if (skb) { q->first = skb->next; skb->next = NULL; if (!q->first) q->last = NULL; }
 return skb;
}
@RECEIVE@
static void rx_done(struct ath10k *ar, struct sk_buff *skb) {
 assert(!lease(skb)->length && skb->len == 97);
 rx_delivered++; dev_kfree_skb_any(skb);
}
static void ce_rx(struct ath10k_ce_pipe *pipe) {
 unsigned before = pool.free_count;
 assert(!__ath10k_snoc_rx_post_buf(&snoc.pipe_info[0]));
 assert(__ath10k_snoc_rx_post_buf(&snoc.pipe_info[0]) == -ENOSPC);
 assert(pool.free_count == before - 1);
 struct ce_desc_64 *desc = pipe->dest_ring->base_addr_owner_space;
 struct sk_buff *posted = pipe->dest_ring->per_transfer_context[0];
 assert(lease(posted)->length == 1024 && desc[0].addr == vtophys(posted->data));
 desc[0].nbytes = 1025;
 ath10k_snoc_process_rx_cb(pipe, rx_done);
 assert(!rx_delivered && pool.free_count == before - 1);
 desc[1].nbytes = 97;
 ath10k_snoc_process_rx_cb(pipe, rx_done);
 assert(rx_delivered == 1 && pool.free_count == before - 1);
}
static void cmd_done(struct ath10k *ar, struct sk_buff *skb) {
 assert(!lease(skb)->length && skb->len == 64 - sizeof(struct ath10k_htc_hdr));
 assert(lx_pool_dma_available() != stopping && delays == commands + 1);
 commands++; dev_kfree_skb_any(skb);
}
static struct sk_buff *command(struct ath10k *ar) {
 struct sk_buff *skb = frame_alloc(64, 0);
 memset(skb->data, 0, sizeof(struct ath10k_htc_hdr));
 ar->hw_params.delay_unmap_buffer = true;
 ar->htc.ar = ar;
 ar->htc.endpoint[0] = (struct ath10k_htc_ep){&ar->htc, 3, {cmd_done}};
 ATH10K_SKB_CB(skb)->paddr = dma_map_single(ar->dev, skb->data, 64, DMA_TO_DEVICE);
 assert(ATH10K_SKB_CB(skb)->paddr == vtophys(skb->data));
 return skb;
}
static void data_rx(struct ath10k *ar, bool reorder) {
 struct ath10k_htt *htt = &ar->htt;
 typeof(htt->rx_ring) *r = &htt->rx_ring;
 r->size = 8; r->size_mask = 7; r->fill_level = 2; r->in_ord_rx = reorder;
 r->alloc_idx.vaddr = dma_alloc_coherent(ar->dev, sizeof(__le32), &r->alloc_idx.paddr, GFP_KERNEL);
 r->paddrs_ring_64 = dma_alloc_coherent(ar->dev, ath10k_htt_get_rx_ring_size(htt), &r->base_paddr, GFP_KERNEL);
 r->netbufs_ring = lkpi_kmalloc(r->size * sizeof(*r->netbufs_ring), GFP_KERNEL);
 assert(r->alloc_idx.vaddr && r->paddrs_ring_64 && r->netbufs_ring);
 *r->alloc_idx.vaddr = r->sw_rd_idx.msdu_payld = r->size - 1;
 assert(!ath10k_htt_rx_ring_refill(ar) && r->fill_cnt == 2 && *r->alloc_idx.vaddr == 1);
 for (int i = 0; i < 2; i++) {
  int slot = (i == reorder) ? 7 : 0;
  struct sk_buff *expected = r->netbufs_ring[slot];
  dma_addr_t address = r->paddrs_ring_64[slot];
  assert(expected && address == vtophys(expected->data));
  assert(lease(expected)->length == HTT_RX_BUF_SIZE + HTT_RX_DESC_ALIGN);
  struct sk_buff *skb = reorder ? ath10k_htt_rx_pop_paddr(htt, address) : ath10k_htt_rx_netbuf_pop(htt);
  assert(skb == expected && !lease(skb)->length && r->fill_cnt == 1 - i);
  if (reorder) assert(!ath10k_htt_rx_pop_paddr(htt, address));
  else assert(!r->netbufs_ring[slot] && !r->paddrs_ring_64[slot]);
  dev_kfree_skb_any(skb);
 }
 /* Fail the second allocation. The first packet must survive to HIF stop. */
 alloc_budget = 1;
 assert(ath10k_htt_rx_ring_refill(ar) == -ENOMEM && r->fill_cnt == 1);
 assert(*r->alloc_idx.vaddr == 2 && lease(r->netbufs_ring[1])->length);
 alloc_budget = -1;
 ath10k_htc_tx_completion_handler(ar, command(ar));
 assert(commands == 1);
}
