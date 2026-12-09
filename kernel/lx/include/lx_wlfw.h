/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 yanei */
#ifndef _LX_WLFW_H_
#define _LX_WLFW_H_

#ifdef LX_WLFW_HOST_TEST
#include <stdint.h>
typedef uint32_t u32;
typedef uint16_t u16;
#else
#include <linux/types.h>
#endif

struct lx_wlfw_ce_tgt { u32 pipe_num, pipe_dir, nentries, nbytes_max, flags; };
struct lx_wlfw_ce_svc { u32 service_id, pipe_dir, pipe_num; };
struct lx_wlfw_shadow { u16 ce_id, reg_offset; };
struct lx_wlfw_cfg {
	u32 n_tgt, n_svc, n_shadow;
	const struct lx_wlfw_ce_tgt *tgt;
	const struct lx_wlfw_ce_svc *svc;
	const struct lx_wlfw_shadow *shadow;
};

/* The kernel consumes the configuration before returning; it must not retain its pointers. */
int lx_os_wlfw_enable(const struct lx_wlfw_cfg *cfg, int mode);
/* Success calls ready(arg) once, inline or later. Failure neither calls it nor retains arg. */
int lx_os_wlfw_wait_ready(void (*ready)(void *), void *arg);

#endif
