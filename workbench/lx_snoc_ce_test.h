/* WCN3990 CE64 operations on small coherent rings; only the target and
 * register file are simulated. Use real SNOC publication and completion. */
static struct ath10k_ce_ring *new_ring(struct ath10k *ar, unsigned n) {
 struct ath10k_ce_ring *r = calloc(1, sizeof(*r) + n * sizeof(void *));
 assert(r && n >= 2 && !(n & (n - 1)));
 r->nentries = n; r->nentries_mask = n - 1;
 r->base_addr_owner_space = dma_alloc_coherent(ar->dev, n * sizeof(struct ce_desc_64),
     &r->base_addr_ce_space, GFP_KERNEL);
 assert(r->base_addr_owner_space && r->base_addr_ce_space == vtophys(r->base_addr_owner_space));
 return r;
}
static struct ath10k_ce_pipe *ring_pipe(struct ath10k *ar, unsigned id, unsigned n, unsigned size) {
 static struct ce_regs layout = {.sr_wr_index_addr=0x3c, .dst_wr_index_addr=0x40, .current_srri_addr=0x44, .current_drri_addr=0x48};
 static struct hw_values values = {.ce_desc_meta_data_mask=0xfff0, .ce_desc_meta_data_lsb=4};
 static const struct ath10k_ce_ops ops = {
  .ce_rx_post_buf=__ath10k_ce_rx_post_buf_64,
  .ce_completed_recv_next_nolock=_ath10k_ce_completed_recv_next_nolock_64,
  .ce_send_nolock=_ath10k_ce_send_nolock_64,
  .ce_completed_send_next_nolock=_ath10k_ce_completed_send_next_nolock_64,
 };
 ring_mode = true;
 ar->hw_params.target_64bit = true;
 ar->hw_params.rri_on_ddr = ar->hw_params.shadow_reg_support = true;
 ar->hw_ce_regs = &layout; ar->hw_values = &values;
 ce.vaddr_rri = dma_alloc_coherent(ar->dev, CE_COUNT_MAX * sizeof(u32), &ce.paddr_rri, GFP_KERNEL);
 assert(ce.vaddr_rri);
 struct ath10k_ce_pipe *p = &ce.ce_states[id];
 *p = (struct ath10k_ce_pipe){.ar=ar, .id=id, .ctrl_addr=id << 12, .src_sz_max=size, .ops=&ops,
     .attr_flags=id == 4 ? CE_ATTR_DIS_INTR : 0};
 if (id != 5) p->src_ring = new_ring(ar, n);
 if (!id || id == 5) p->dest_ring = new_ring(ar, n);
 snoc.pipe_info[id] = (struct ath10k_snoc_pipe){ar, p, size};
 return p;
}
static void release_rings(struct ath10k_ce_pipe *p) {
 struct ath10k_ce_ring *rings[] = {p->src_ring, p->dest_ring};
 for (unsigned i = 0; i < nitems(rings); i++) {
  struct ath10k_ce_ring *r = rings[i];
  if (!r) continue;
  for (unsigned j = 0; j < r->nentries; j++) assert(!r->per_transfer_context[j]);
  dma_free_coherent(p->ar->dev, r->nentries * sizeof(struct ce_desc_64), r->base_addr_owner_space, r->base_addr_ce_space);
  free(r);
 }
 dma_free_coherent(p->ar->dev, CE_COUNT_MAX * sizeof(u32), ce.vaddr_rri, ce.paddr_rri);
 ce.vaddr_rri = NULL;
 p->src_ring = p->dest_ring = NULL;
}
static int send_cmd(struct ath10k_ce_pipe *p, struct sk_buff *skb) {
 struct ath10k_hif_sg_item item = {.transfer_id=3, .transfer_context=skb,
     .paddr=ATH10K_SKB_CB(skb)->paddr, .len=skb->len};
 return ath10k_snoc_hif_tx_sg(p->ar, p->id, &item, 1);
}
static void ce_htc(struct ath10k *ar) {
 struct ath10k_ce_pipe *p = ring_pipe(ar, 3, 4, 2048);
 struct ath10k_ce_ring *r = p->src_ring;
 struct sk_buff *first = command(ar), *next = command(ar);
 assert(!send_cmd(p, first) && !send_cmd(p, command(ar)) && !send_cmd(p, command(ar)));
 assert(!ath10k_ce_num_free_src_entries(p));
 /* Hardware ran ahead of the interrupt. Software still owns all three. */
 ce.vaddr_rri[3] = read_index = 2;
 assert(send_cmd(p, next) == -ENOSR);
 assert(doorbells == 3 && doorbell == 3 && r->per_transfer_context[0] == first && lease(first)->length == 64);
 ath10k_snoc_htc_tx_cb(p);
 assert(commands == 2 && r->sw_index == 2 && ath10k_ce_num_free_src_entries(p) == 2);
 assert(!send_cmd(p, next) && !doorbell && !send_cmd(p, command(ar)) && doorbell == 1);
 read_index = 1;
 ath10k_snoc_htc_tx_cb(p);
 assert(commands == 5 && delays == 5 && r->sw_index == 1 && reads == 7 && lx_pool_dma_available());
 release_rings(p);
}
static void ce_htt(struct ath10k *ar) {
 struct ath10k_ce_pipe *p = ring_pipe(ar, 4, 4, 256);
 struct ath10k_ce_ring *r = p->src_ring;
 struct ce_desc_64 *desc = r->base_addr_owner_space;
 setup_tx(ar); ar->htc.endpoint[0].ul_pipe_id = 4;
 expected_frame = 25; expected_prefix = 28;
 struct sk_buff *a = frame_alloc(25, 3), *b = frame_alloc(25, 3);
 assert(!ath10k_htt_tx_64(&ar->htt, ATH10K_HW_TXRX_ETHERNET, a));
 ar->htt.num_pending_tx++;
 assert(doorbells == 1 && doorbell == 2 && (desc[0].addr >> 63) && desc[1].addr == vtophys(a->data));
 assert(desc[1].nbytes == 28 && (desc[0].flags & CE_DESC_FLAGS_GATHER));
 /* One free entry: reject the second fragment and undo the first. */
 assert(ath10k_htt_tx_64(&ar->htt, ATH10K_HW_TXRX_ETHERNET, b) == -ENOSR);
 assert(doorbells == 1 && r->write_index == 2 && !lease(b)->length && !idr_find(&ar->htt.pending_tx, 1));
 ce.vaddr_rri[4] = 0xbeef0002;
 ath10k_snoc_htt_tx_cb(p);
 assert(!reads && r->sw_index == 2 && !desc[0].nbytes && !desc[1].nbytes);
 assert(idr_find(&ar->htt.pending_tx, 0) == a && lease(a)->length == 28);
 assert(!ath10k_htt_tx_64(&ar->htt, ATH10K_HW_TXRX_ETHERNET, b));
 ar->htt.num_pending_tx++;
 assert(doorbells == 2 && !doorbell && desc[3].addr == vtophys(b->data));
 ce.vaddr_rri[4] = 0;
 ath10k_snoc_htt_tx_cb(p);
 assert(!r->sw_index && !reads && lease(b)->length == 28);
 complete(&ar->htt, 1); complete(&ar->htt, 0);
 assert(!ar->htt.num_pending_tx && lx_pool_dma_available());
 idr_destroy(&ar->htt.pending_tx);
 release_rings(p);
}
static void ce_rx_starved(struct ath10k *ar) {
 struct ath10k_ce_pipe *p = ring_pipe(ar, 5, 4, 512);
 struct ath10k_ce_ring *r = p->dest_ring;
 struct ce_desc_64 *desc = r->base_addr_owner_space;
 ath10k_snoc_rx_post_pipe(&snoc.pipe_info[5]);
 assert(doorbells == 3 && doorbell == 3 && pool.free_count == POOL_SLOTS - 3);
 desc[0].nbytes = 97; desc[1].nbytes = 513; alloc_budget = 0;
 ath10k_snoc_process_rx_cb(p, rx_done);
 assert(rx_delivered == 1 && r->sw_index == 2 && pool.free_count == POOL_SLOTS - 1);
 assert(!r->per_transfer_context[0] && !r->per_transfer_context[1]);
 assert(timer_delete_sync(&snoc.rx_post_retry) == 1 && r->per_transfer_context[2]);
 lx_pool_retire_dma(); stopping = true;
 ath10k_snoc_rx_pipe_cleanup(&snoc.pipe_info[5]);
 release_rings(p);
}
static void ce_invalid(struct ath10k *ar, const char *which) {
 bool ddr = !strcmp(which, "ce-ddr-invalid");
 struct ath10k_ce_pipe *p = ring_pipe(ar, ddr ? 4 : 3, 4, 2048);
 if (!strcmp(which, "ce-stale")) {
  assert(!send_cmd(p, command(ar)));
  read_index = 1;
  ath10k_snoc_htc_tx_cb(p);
  assert(commands == 1 && p->src_ring->sw_index == 1);
 }
 unsigned before = p->src_ring->sw_index;
 struct sk_buff *skb = command(ar);
 assert(!send_cmd(p, skb));
 if (ddr) ce.vaddr_rri[4] = 0xface0005; /* masking to ring size would yield 1 */
 else if (before) read_index = 0; /* behind software */
 else if (!strcmp(which, "ce-removed")) read_index = UINT32_MAX;
 else if (!strcmp(which, "ce-range")) read_index = 5;
 else { assert(!strcmp(which, "ce-invalid")); read_index = 2; }
 void *ctx = NULL;
 int err = ath10k_ce_completed_send_next(p, &ctx);
 assert(err == (read_index == UINT32_MAX ? -ENODEV : -EIO) && !ctx);
 assert(p->src_ring->sw_index == before && p->src_ring->hw_index == before);
 assert(p->src_ring->per_transfer_context[before] == skb);
 assert(!lx_pool_dma_available() && lease(skb)->length == 64);
 ce.vaddr_rri[4] = read_index = before + 1;
 assert(ath10k_ce_completed_send_next(p, &ctx) == -ESHUTDOWN && !ctx);
 assert(send_cmd(p, skb) == -ESHUTDOWN && doorbells == before + 1);
 stopping = true;
 ath10k_snoc_tx_pipe_cleanup(&snoc.pipe_info[p->id]);
 assert((unsigned)commands == before + 1);
 release_rings(p);
}
static void ce_unposted(struct ath10k *ar) {
 struct ath10k_ce_pipe *p = ring_pipe(ar, 5, 4, 512);
 struct ce_desc_64 *desc = p->dest_ring->base_addr_owner_space;
 desc[0].nbytes = 97;
 unsigned size = 0;
 void *ctx = NULL;
 assert(ath10k_ce_completed_recv_next(p, &ctx, &size) == -EIO);
 assert(!lx_pool_dma_available() && !ctx && !size && !p->dest_ring->sw_index);
 release_rings(p);
}
static void ce_init(struct ath10k *ar, const char *which) {
 bool dst = strstr(which, "-dst") != NULL, ddr = strstr(which, "-ddr") != NULL;
 unsigned id = dst ? 5 : ddr ? 4 : 3;
 struct ath10k_ce_pipe *p = ring_pipe(ar, id, 4, 512);
 struct ath10k_ce_ring *r = dst ? p->dest_ring : p->src_ring;
 struct ce_attr attr = {.src_nentries=dst ? 0 : 4, .dest_nentries=dst ? 4 : 0, .src_sz_max=512};
 struct ce_desc_64 *desc = r->base_addr_owner_space;
 desc[3].addr = 0xabcd;
 doorbell = read_index = 2;
 if (strstr(which, "-busy")) doorbell = 3;
 if (strstr(which, "-range")) doorbell = read_index = 6;
 if (strstr(which, "-removed")) doorbell = read_index = UINT32_MAX;
 ce.vaddr_rri[id] = 0xbeef0000 | read_index;
 int err = ath10k_ce_init_pipe(ar, id, &attr);
 assert(reads == !ddr);
 if (read_index == 2 && doorbell == 2) {
  assert(!err && programmed == (dst ? 5u : 6u) && !desc[3].addr);
  assert(r->sw_index == 2 && r->write_index == 2 && (dst || r->hw_index == 2));
 } else {
  assert(err == -EIO && !programmed && desc[3].addr == 0xabcd);
  assert(!r->sw_index && !r->write_index && !r->hw_index && !lx_pool_dma_available());
 }
 release_rings(p);
}
static void ce_test(struct ath10k *ar, const char *which) {
 if (!strcmp(which, "ce-htc")) ce_htc(ar);
 else if (!strcmp(which, "ce-htt")) ce_htt(ar);
 else if (!strcmp(which, "ce-rx")) ce_rx_starved(ar);
 else if (!strcmp(which, "ce-unposted")) ce_unposted(ar);
 else if (!strncmp(which, "ce-init-", 8)) ce_init(ar, which);
 else ce_invalid(ar, which);
}
