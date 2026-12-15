/* Share the CE register model between isolated ring tests and SNOC startup. */
static struct ath10k_ce ce;
#define ce_regs ath10k_hw_ce_regs
#define ARRAY_SIZE nitems
#define BIT(i) (1u << (i))
@LAYOUT@
enum ath10k_firmware_mode { ATH10K_FIRMWARE_MODE_NORMAL };
static struct ath10k_ce *ath10k_ce_priv(struct ath10k *ar) { return &ce; }
#define ath10k_ce_base_address(ar,i) ((i) << 12)
#define ath10k_err(...) ((void)0)
#define ATH10K_SNOC_FLAG_RECOVERY 0
#define COPY_ENGINE_ID(base) ((base) >> 12)
#define dma_rmb() __atomic_thread_fence(__ATOMIC_ACQUIRE)
#define lower_32_bits(x) ((u32)(x))
#define upper_32_bits(x) ((x) >> 32)
#define QMI_WLFW_OFF_V01 1
static unsigned writes, bases, interrupts, power_offs, off_requests, ticks, poll_reads;
static bool mission;
static const char *scenario;
static bool fault(const char *name) { return !strcmp(scenario, name); }
/* CE0-relative addresses, with the wrapper in the next page after CE11. */
static u32 mmio[(CE_COUNT + 1) * 1024];
#define REG(i, off) mmio[((i) << 10) + ((off) >> 2)]
static u32 ath10k_snoc_read32(struct ath10k *ar, u32 reg) {
 assert(mission && ce.vaddr_rri);
 if (reg >= 0x240000) reg -= 0x240000;
 assert(reg < sizeof(mmio) && !(reg & 3));
 return mmio[reg / 4];
}
static void refresh(void) {
 ce.vaddr_rri[4] = 0xbeef0000 | (fault("rri-wrong") ? 1 : REG(4, 0x44));
 if (fault("rri-stray")) ce.vaddr_rri[6] = 0;
 if (fault("rri-moved")) REG(11, 0x48) = REG(11, 0x40) = 3;
}
static void udelay(unsigned us) {
 assert(us == 10 && writes == 3 && !bases && ++ticks <= 100);
 if (fault("rri-delayed") && ticks == 3) refresh();
}
static void ath10k_snoc_write32(struct ath10k *ar, u32 reg, u32 value) {
 const struct ath10k_hw_ce_regs *r = ar->hw_ce_regs;
 assert(mission && ce.vaddr_rri && lx_pool_dma_available());
 assert(barriers == 1 && !bases);
 assert(writes < 3 && reg == (writes == 0 ? r->ce_rri_low : writes == 1 ? r->ce_rri_high : 0x4018));
 for (unsigned i = 0; i < CE_COUNT; i++) assert(ce.vaddr_rri[i] == UINT32_MAX);
 if (reg >= 0x240000) reg -= 0x240000;
 assert(reg < sizeof(mmio) && !(reg & 3));
 mmio[reg / 4] = value;
 if (++writes == 2) {
  assert(((dma_addr_t)REG(12, 8) << 32 | REG(12, 4)) == vtophys(ce.vaddr_rri));
  if (fault("rri-readback")) REG(12, 8) ^= 1;
  if (fault("rri-early")) ce.vaddr_rri[4] = 0;
 } else if (writes == 3) {
  assert(value == (1 | r->upd->mask));
  if (!fault("rri-timeout") && !fault("rri-delayed")) refresh();
 }
}
static unsigned doorbell, doorbells, read_index, reads;
static bool ring_mode;
static u32 ath10k_ce_read32(struct ath10k *ar, u32 reg) {
 if (ring_mode) {
  if ((reg & 4095) == 0x3c || (reg & 4095) == 0x40) return doorbell;
  assert((reg & 4095) == 0x44 || (reg & 4095) == 0x48);
  if (reg == 0x4044) poll_reads++; else reads++;
  return read_index;
 }
 return ath10k_snoc_read32(ar, reg);
}
static void ath10k_ce_write32(struct ath10k *ar, u32 reg, u32 value) {
 if (ring_mode) {
  assert(ce.ce_lock.m.mtx_lock && (reg == 0x3200c || reg == 0x32010 || (reg & 4095) == 0x40));
  if (!observed) assert(barriers == doorbells + 1);
  doorbell = value; doorbells++; return;
 }
 abort();
}
static bool lx_ath10k_bus_mission(bool on) {
 assert(!on && !lx_pool_dma_available()); mission = false; return true;
}
static int lx_os_wlfw_enable(void *cfg, int mode) {
 assert(!mission && !cfg && mode == QMI_WLFW_OFF_V01 && !power_offs);
 off_requests++; return -ETIMEDOUT;
}
static int ath10k_hw_power_on(struct ath10k *ar) { return 0; }
static int ath10k_snoc_wlan_enable(struct ath10k *ar, enum ath10k_firmware_mode mode) {
 assert(!mission && lx_pool_dma_available()); mission = true; return 0;
}
static void ath10k_hw_power_off(struct ath10k *ar) {
 assert(!lx_pool_dma_available());
 assert(!mission); power_offs++;
}
int ath10k_ce_init_pipe(struct ath10k *, unsigned, const struct ce_attr *);
static void ath10k_ce_enable_interrupts(struct ath10k *ar) {
 assert(writes == 3 && bases == 12 && mission && lx_pool_dma_available()); interrupts++;
}
@POWER_BODIES@
/* The ring initializer's register setters are the publication boundary. */
#define roundup_pow_of_two(n) (1u << (32 - __builtin_clz((unsigned)(n) - 1)))
static unsigned programmed;
static void program(struct ath10k *ar, unsigned reg, dma_addr_t val) {
 assert(barriers == (ring_mode ? 1 : bases + 1) && lx_pool_dma_available()); programmed++;
}
static void set_base(struct ath10k *ar, unsigned id, dma_addr_t val, bool dst) {
 if (!ring_mode) {
  assert(writes == 3 && ce.vaddr_rri[4] != UINT32_MAX);
  assert(id < CE_COUNT && id != 6);
  REG(id, dst ? 12 : 0) = lower_32_bits(val);
  REG(id, dst ? 16 : 4) = upper_32_bits(val);
  bases++;
  /* CE11 changes after both all-pipe checks, before its own initializer. */
  if (id == 10 && fault("rri-pipe-failure")) REG(11, 0x40)++;
  if (id == 11 && fault("rri-final")) REG(0, 0) ^= 64;
 }
 program(ar, id, val);
}
static void set_size(struct ath10k *ar, unsigned base, u32 val, bool dst) {
 if (!ring_mode) REG(COPY_ENGINE_ID(base), dst ? 20 : 8) = val;
 program(ar, base, val);
}
#define ath10k_ce_src_ring_base_addr_set(a,i,v) set_base(a,i,v,false)
#define ath10k_ce_src_ring_size_set(a,b,v) set_size(a,b,v,false)
#define ath10k_ce_src_ring_dmax_set program
#define ath10k_ce_src_ring_byte_swap_set program
#define ath10k_ce_src_ring_lowmark_set program
#define ath10k_ce_src_ring_highmark_set program
#define ath10k_ce_dest_ring_base_addr_set(a,i,v) set_base(a,i,v,true)
#define ath10k_ce_dest_ring_size_set(a,b,v) set_size(a,b,v,true)
#define ath10k_ce_dest_ring_byte_swap_set program
#define ath10k_ce_dest_ring_lowmark_set program
#define ath10k_ce_dest_ring_highmark_set program
static struct ath10k_ce_ring *new_ring(struct ath10k *, unsigned);
static void power(struct ath10k *ar, const char *which) {
 scenario = which;
 ar->hw_ce_regs = &wcn3990_ce_regs;
 ar->hw_params.rri_on_ddr = ar->hw_params.target_64bit = true;
 for (unsigned i = 0; i < CE_COUNT; i++) {
  const struct ce_attr *attr = &host_ce_config_wlan[i];
  struct ath10k_ce_pipe *p = &ce.ce_states[i];
  *p = (struct ath10k_ce_pipe){.ar=ar, .id=i, .ctrl_addr=i << 12, .attr_flags=attr->flags};
  if (attr->src_nentries) p->src_ring = new_ring(ar, attr->src_nentries);
  if (attr->dest_nentries) p->dest_ring = new_ring(ar, attr->dest_nentries);
  REG(i, 0x18) = 1;
 }
 /* Opposite directions on CE7 have independent indices. CE6 has no host ring. */
 REG(7, 0x40) = REG(7, 0x48) = 1;
 REG(6, 0x44) = UINT32_MAX;
 struct ath10k_ce_ring *last = ce.ce_states[11].dest_ring;
 struct ce_desc_64 *first_desc = ce.ce_states[0].src_ring->base_addr_owner_space;
 struct ce_desc_64 *last_desc = last->base_addr_owner_space;
 first_desc->addr = last_desc->addr = 0xabcd;
 bool recovery = fault("rri-recovery");
 bool full = recovery || fault("rri-full");
 if (recovery) {
  ar->dev_flags = 1u << ATH10K_FLAG_CRASH_FLUSH;
  snoc.flags = 1u << ATH10K_SNOC_FLAG_RECOVERY;
 }
 if (full) pool.rings_used = POOL_RINGS;
 if (fault("rri-busy")) REG(11, 0x40) = 1;
 if (fault("rri-range")) REG(7, 0x40) = REG(7, 0x48) = 2;
 if (fault("rri-base")) REG(11, 16) = 1;
 if (fault("rri-size")) REG(11, 20) = 512;
 if (fault("rri-inherited")) REG(12, 4) = 64;
 if (fault("rri-autonomous")) REG(6, 0x18) |= ar->hw_ce_regs->upd->mask;
 if (fault("rri-context")) last->per_transfer_context[last->nentries - 1] = ar;
 if (fault("rri-delayed")) REG(4, 0x44) = REG(4, 0x3c) = 37;
 int err = ath10k_snoc_hif_power_up(ar, ATH10K_FIRMWARE_MODE_NORMAL);
 if (fault("rri-success") || fault("rri-delayed")) {
  assert(!err && interrupts == 1 && !power_offs && lx_pool_dma_available());
  assert(ticks == (fault("rri-delayed") ? 3u : 0u));
  assert(ce.ce_states[4].src_ring->sw_index == REG(4, 0x44));
  assert(ce.ce_states[7].dest_ring->sw_index == 1 && !ce.ce_states[7].src_ring->sw_index);
  ath10k_snoc_hif_power_down(ar);
 } else {
  assert(!interrupts);
  if (full) assert(err == -ENOMEM && !writes && !ce.vaddr_rri);
  else if (fault("rri-timeout")) assert(err == -ETIMEDOUT && ticks == 100 && writes == 3);
  else if (fault("rri-context")) assert(err == -EBUSY && !writes);
  else {
   assert(err == -EIO);
   if (fault("rri-readback") || fault("rri-early")) assert(writes == 2);
   else if (fault("rri-wrong") || fault("rri-stray") || fault("rri-moved") ||
            fault("rri-pipe-failure") || fault("rri-final")) assert(writes == 3);
   else assert(!writes);
  }
  if (fault("rri-pipe-failure")) assert(bases == 11 && !first_desc->addr && last_desc->addr == 0xabcd);
  else if (fault("rri-final")) assert(bases == 12);
  else assert(!programmed && first_desc->addr == 0xabcd && last_desc->addr == 0xabcd);
 }
 assert(off_requests == (unsigned)!recovery && power_offs == 1 && lx_pool_init() == EBUSY);
 assert(!lx_pool_dma_available() && !linuxkpi_dev_alloc_skb(32, 0));
 for (unsigned i = 0; i < CE_COUNT; i++) {
  free(ce.ce_states[i].src_ring);
  free(ce.ce_states[i].dest_ring);
 }
}
