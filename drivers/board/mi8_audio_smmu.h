/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 yanei */
/* Bounded apps SMMU diagnostics; no remote processor or DMA operations. */
#ifndef MI8_AUDIO_SMMU_H
#define MI8_AUDIO_SMMU_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MI8_AS_IOVA 0x10000000ull
#define MI8_AS_ADDRESS 0x0000fffffffff000ull
#define MI8_AS_PTE (3ull | 1ull << 2 | 1ull << 6 | 3ull << 8 | 1ull << 10 | 1ull << 11 | 3ull << 53)
struct mi8_smmu_memory {
	void *tables, *buffer;
	uint64_t table_phys[5], pages[8];
	unsigned table_count;
};
/* Caller-owned, zero-initialized; all access uses the Wi-Fi allocation lock.
 * A claim survives inert cleanup and reserves its bank until reboot. */
struct mi8_smmu_claim { bool owned; unsigned bank; };
struct mi8_smmu_ops {
	void *ctx;
	bool (*read)(void *, uint32_t, uint32_t *);
	bool (*write)(void *, uint32_t, uint32_t);
	void (*wait_us)(void *, uint32_t);
	void (*log)(void *, const char *);
	bool (*allocate)(void *, struct mi8_smmu_memory *);
	void (*release)(void *, struct mi8_smmu_memory *);
	void (*cache)(void *, const struct mi8_smmu_memory *);
	bool (*table_read)(void *, uint64_t, uint64_t *);
	struct mi8_smmu_claim *claim;
};
struct mi8_smmu_result {
	int slot, bank;
	bool restored, retained, passed;
	unsigned lines;
};
struct as_bank_regs { uint32_t cbar, cba2r, ctl, lo, hi, tcr, fsr; };
struct as_state {
	const struct mi8_smmu_ops *io;
	struct mi8_smmu_result *out;
	uint32_t scr, id0, id1, id2, gfsr, page, cbbase, oas;
	uint32_t smr[76], s2cr[76];
	bool used[45], failed, truncated, reuse_allowed;
	unsigned rejected[6]; /* referenced, CBAR, CBA2R, M, FSR, unstable */
	struct as_bank_regs selected;
	uint32_t fsr;
	char diff[96]; /* registers whose bits outside the compare mask read back differently from what we wrote */
};
/* mask: the bits of the register that we configure and require to echo a write. Bits outside it are NOT compared; they may
 * be defined by the architecture (ARM IHI0062D.c) or hold power-up residue of an unconfigured bank: run 20261111-audio-smmu-04
 * saw CB_TCR2 wanted 0x38015 got 0x38075. Bits 5/6 of CB_TCR2 are TBI0/TBI1 (top byte of the input address ignored); they read
 * back 1 here although written 0. That has no effect on us: the only input addresses are the audio IOVAs, far below 2^40, and
 * the DSP's stream bits sit at [35:32]. The masks are device-verified policy, not "every defined bit". first: what the register
 * read back right after our write. */
struct as_reg { uint32_t at, old, value, mask, first; };

/* Caller owns this transaction until end; backing RAM is retained on any
 * unconfirmed DSP access or context detachment. Legacy diagnostics use 3 tables. */
struct mi8_smmu_mapping {
	struct as_state state;
	struct mi8_smmu_memory mem;
	struct as_reg regs[12];
	uint32_t cb, slot, bank;
	bool good, clean, allocated, touched, active, dual;
};
struct mi8_smmu_fault { uint32_t gfsr, fsr; uint64_t far; };
bool mi8_smmu_begin(const struct mi8_smmu_ops *, struct mi8_smmu_mapping *, struct mi8_smmu_result *, bool);
bool mi8_smmu_hold(struct mi8_smmu_mapping *);
bool mi8_smmu_end(struct mi8_smmu_mapping *, bool);
bool mi8_smmu_faults(struct mi8_smmu_mapping *, struct mi8_smmu_fault *);
bool mi8_smmu_clear_faults(struct mi8_smmu_mapping *, uint32_t);
bool mi8_smmu_reserved(const struct mi8_smmu_claim *, const struct mi8_smmu_result *, unsigned, unsigned);
bool mi8_smmu_overlap(uint32_t, uint32_t, bool, uint32_t);
/* 1: page, 0: invalid descriptor, -1: inaccessible/malformed table. */
int mi8_smmu_walk(bool (*)(void *, uint64_t, uint64_t *), void *, uint64_t,
    uint64_t, uint64_t *, uint64_t *);
void mi8_smmu_diagnose(const struct mi8_smmu_ops *, unsigned, struct mi8_smmu_result *);
#ifndef MI8_SMMU_HOST_TEST
void mi8_audio_smmu_run(unsigned);
struct mi8_smmu_mapping *mi8_audio_smmu_begin(void);
struct mi8_smmu_mapping *mi8_rproc_audio_smmu_begin(void);
bool mi8_rproc_audio_smmu_end(bool safe);
bool mi8_audio_smmu_end(bool);
bool mi8_audio_smmu_faults(struct mi8_smmu_fault *);
bool mi8_audio_smmu_clear_faults(uint32_t);
void mi8_audio_smmu_cache(size_t, size_t);
const char *mi8_audio_smmu_problem(void);
bool mi8_audio_smmu_reserved(unsigned, unsigned);
#endif
#endif
