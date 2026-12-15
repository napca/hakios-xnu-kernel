/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 yanei */
#include <lx_prelude.h>
#include <linux/delay.h>
DEFINE_LOCK_GUARD_1(spinlock_bh, spinlock_t,
    spin_lock_bh(_T->lock), spin_unlock_bh(_T->lock))
#define IRQF_NO_AUTOEN 0x80000
static inline void netif_threaded_enable(struct net_device *d) { }
void lx_ath10k_wlan_retire(void);
void lx_pool_retire_dma(void);
bool lx_pool_dma_available(void);
