/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 yanei */
/*
 * Mi 8 (WCN3990): what the ath10k object on the lx layer asks of the kernel beyond sys/redwood_lx.h
 * (docs/tasks/TASK-006: wifi/lx/include/lx_wlfw.h is the driver's copy and must stay the same).
 * The firmware's own exchange (WLFW over QRTR) is bsd/dev/mi8_wlfw.c's; the driver only asks for
 * mission mode with its copy engine configuration, and to hear of FW_READY.
 */
#ifndef _SYS_MI8_LX_H_
#define _SYS_MI8_LX_H_
#include <stdint.h>

struct hakios_board;

struct lx_wlfw_ce_tgt { uint32_t pipe_num, pipe_dir, nentries, nbytes_max, flags; };   /* = mi8_wlfw_ce_tgt_pipe_cfg_s_v01 */
struct lx_wlfw_ce_svc { uint32_t service_id, pipe_dir, pipe_num; };                     /* = mi8_wlfw_ce_svc_pipe_cfg_s_v01 */
struct lx_wlfw_shadow { uint16_t ce_id, reg_offset; };                                  /* = mi8_wlfw_shadow_reg_cfg_s_v01 */
struct lx_wlfw_cfg {
	uint32_t n_tgt, n_svc, n_shadow;
	const struct lx_wlfw_ce_tgt *tgt;
	const struct lx_wlfw_ce_svc *svc;
	const struct lx_wlfw_shadow *shadow;
};

int lx_os_wlfw_enable(const struct lx_wlfw_cfg *cfg, int mode);        /* cfg NULL: off; 0 or a negative errno */
int lx_os_wlfw_wait_ready(void (*ready)(void *), void *arg);           /* ready(arg) once, when FW_READY has come */

/* for redwood_lx.c: the Mi 8's answers in place of redwood_wifi.c's (WCN6750) */
extern bool mi8_lx_on;
int mi8_lx_firmware(const char *name, const void **data, unsigned long *size);
bool mi8_lx_fw_ready(void);
/* Page-aligned identity mapping only with admitted startup + active translation.
 * False after publication may mean an unconfirmed TLB sync: backing memory must
 * remain pinned until confirmed device halt/detach. Not a DMA ownership grant. */
bool mi8_wsmmu_map(uint64_t physical, uint64_t size);
/* After device users are stopped/drained: exact leaves only, confirmed TLB
 * invalidation before caller may release backing memory. False retains it. */
bool mi8_wsmmu_unmap(uint64_t physical, uint64_t size);
bool mi8_lx_irq_lines(uint32_t *first);                                 /* the GIC number of CE0's SPI, when interrupts are wanted */
void mi8_wifi_stop(void);                                               /* orderly ath10k teardown and summary on exit */
/* WCN3990 SNOC MMIO ownership: the exact passive descriptor window may be
 * mapped only while this board owns the claim. Mapping is never unmapped, so
 * release refuses after any mapping; callers must stop and drain users first. */
bool lx_snoc_mmio_claim(const struct hakios_board *board);
bool lx_snoc_mmio_release(const struct hakios_board *board);
#endif
