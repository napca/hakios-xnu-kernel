/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 yanei */
#ifndef _LX_ATH10K_CFG_H_
#define _LX_ATH10K_CFG_H_
#include <lx_wlfw.h>
struct ath10k_qmi_wlan_enable_cfg;
/* WLFW v01 limits, also enforced by mi8_wlfw_enable(). */
struct lx_ath10k_cfg {
	struct lx_wlfw_cfg cfg;
	struct lx_wlfw_ce_tgt tgt[12];
	struct lx_wlfw_ce_svc svc[24];
	struct lx_wlfw_shadow shadow[24];
};
int lx_ath10k_translate(const struct ath10k_qmi_wlan_enable_cfg *, struct lx_ath10k_cfg *);
#endif
