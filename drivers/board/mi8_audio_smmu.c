/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 yanei */
/* Independently written from SMMUv2 register/descriptor formats and the
 * existing apps SMMU adapters. Software checks do not establish DMA reachability. */
#include "mi8_audio_smmu.h"
#ifdef MI8_SMMU_HOST_TEST
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#else
#include <libkern/libkern.h>
#include <kern/clock.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>
#endif

#define AS_SIZE 0x80000u
#define AS_SMR(n) (0x800u + 4u * (n))
#define AS_S2CR(n) (0xc00u + 4u * (n))
#define AS_CBAR(n) (0x1000u + 4u * (n))
#define AS_CBA2R(n) (0x1800u + 4u * (n))
#define AS_CB(n) (0x40000u + 0x1000u * (n))
#define AS_FAULT (2u << 16)
#define AS_TCR (1u << 8 | 1u << 10 | 3u << 12 | 1u << 23)
#define AS_SCTLR (1u | 1u << 1 | 1u << 2 | 1u << 5 | 1u << 12)
#define AS_CBAR_VALUE (1u << 16 | 3u << 8 | 15u << 12)
#define AS_MAIR 0xf404ff44u
/* Measured FSR=0x400 in five hypervisor-configured idle banks (CB0..4).
 * Bit 10 is outside the SMMUv2 standard fault flags; no other bit is exempt. */
#define AS_FSR_CONFIGURED_IDLE (1u << 10)

static void
as_log(struct as_state *s, const char *fmt, ...)
{
	char text[320];
	va_list ap;
	if (s->out->lines >= 38) { s->truncated = true; return; }
	if (s->out->lines == 37) {
		s->io->log(s->io->ctx, "Pending: log limit reached; remaining details suppressed");
		s->out->lines++; s->truncated = true; return;
	}
	va_start(ap, fmt); vsnprintf(text, sizeof(text), fmt, ap); va_end(ap);
	s->io->log(s->io->ctx, text); s->out->lines++;
}

static bool
as_read(struct as_state *s, uint32_t at, uint32_t *value)
{
	if (!s->io->read(s->io->ctx, at, value) || *value == ~0u) {
		if (!s->failed) as_log(s, "Pending: unreadable register +%#x", at);
		s->failed = true; return false;
	}
	return true;
}

static bool
as_equal(struct as_state *s, uint32_t at, uint32_t value)
{
	uint32_t got;
	if (!as_read(s, at, &got)) return false;
	if (got != value) { as_log(s, "readback mismatch +%#x wanted %#x got %#x", at, value, got); return false; }
	return true;
}

static bool
as_write(struct as_state *s, uint32_t at, uint32_t value)
{
	uint32_t before;
	/* Configuration registers must echo each write exactly. */
	if (!as_read(s, at, &before) || !s->io->write(s->io->ctx, at, value) || !as_equal(s, at, value)) {
		as_log(s, "write/readback mismatch +%#x wanted %#x", at, value);
		return false;
	}
	return true;
}

/* Write, read back, compare the defined bits; differences outside the mask are collected (one summary line), not failures. */
static bool
as_write_reg(struct as_state *s, struct as_reg *r)
{
	uint32_t before, got;
	if (!as_read(s, r->at, &before) || !s->io->write(s->io->ctx, r->at, r->value) || !as_read(s, r->at, &got)) {
		as_log(s, "write/readback mismatch +%#x wanted %#x", r->at, r->value);
		return false;
	}
	if ((got ^ r->value) & r->mask) {
		as_log(s, "readback mismatch +%#x wanted %#x got %#x (mask %#x)", r->at, r->value, got, r->mask);
		as_log(s, "write/readback mismatch +%#x wanted %#x", r->at, r->value);
		return false;
	}
	r->first = got;
	if (got != r->value) {
		size_t n = strlen(s->diff);
		if (n + 24 < sizeof(s->diff)) snprintf(s->diff + n, sizeof(s->diff) - n, " +%#x:%#x", r->at, got ^ r->value);
	}
	return true;
}

static bool
as_valid(uint32_t smr, uint32_t s2cr, bool wide)
{
	return wide ? (s2cr & 1u << 10) != 0 : (smr & 1u << 31) != 0;
}

bool
mi8_smmu_overlap(uint32_t smr, uint32_t s2cr, bool wide, uint32_t stream)
{
	uint32_t bits = wide ? 0xffffu : 0x7fffu;
	return !(stream & ~bits) && as_valid(smr, s2cr, wide) && (((smr ^ stream) & bits & ~((smr >> 16) & bits)) == 0);
}

/* Independent of construction: follow physical table addresses and descriptor
 * bytes through the caller's bounded physical-memory reader. No builder indices. */
int
mi8_smmu_walk(bool (*read64)(void *, uint64_t, uint64_t *), void *ctx,
    uint64_t root, uint64_t iova, uint64_t *physical, uint64_t *attributes)
{
	uint64_t table = root & MI8_AS_ADDRESS, entry;
	if (iova >= (1ull << 39)) return -1;
	for (unsigned level = 0; level < 3; level++) {
		unsigned shift = 30 - level * 9;
		if (!read64(ctx, table + ((iova >> shift) & 511) * 8, &entry)) return -1;
		if (!(entry & 1)) return 0;
		if ((entry & 3) != 3) return -1; /* block mappings are never part of this object */
		table = entry & MI8_AS_ADDRESS;
		if (level == 2) {
			*physical = table | (iova & 4095); *attributes = entry & ~MI8_AS_ADDRESS;
			return 1;
		}
		if (entry & ~MI8_AS_ADDRESS & ~3ull) return -1;
	}
	return -1;
}

static unsigned
as_bits(unsigned code)
{
	static const unsigned widths[] = { 32, 36, 40, 42, 44, 48 };
	return code < 6 ? widths[code] : 0;
}

static bool
as_bank_read(struct as_state *s, unsigned bank, struct as_bank_regs *r)
{
	uint32_t b = s->cbbase + bank * s->page;
	return as_read(s, s->page + 4 * bank, &r->cbar) && as_read(s, s->page + 0x800 + 4 * bank, &r->cba2r) &&
	    as_read(s, b + 0x58, &r->fsr) && as_read(s, b, &r->ctl) && as_read(s, b + 0x20, &r->lo) &&
	    as_read(s, b + 0x24, &r->hi) && as_read(s, b + 0x30, &r->tcr);
}

static void
as_bank_report(struct as_state *s, unsigned bank, const struct as_bank_regs *r, bool stable)
{
	as_log(s, "CB%u CBAR=%#x CBA2R=%#x SCTLR=%#x TTBR0=%#x:%08x TCR=%#x FSR=%#x%s",
	    bank, r->cbar, r->cba2r, r->ctl, r->hi, r->lo, r->tcr, r->fsr, stable ? " read twice stable" : "");
}

static bool
as_bank_free(struct as_state *s, unsigned bank, struct as_bank_regs *r)
{
	uint32_t b = s->cbbase + bank * s->page, ctl, lo, hi, tcr;
	bool reason[5], free = true;
	if (!as_bank_read(s, bank, r) || !as_read(s, b, &ctl) || !as_read(s, b + 0x20, &lo) ||
	    !as_read(s, b + 0x24, &hi) || !as_read(s, b + 0x30, &tcr)) return false;
	/* Disabled, unconfigured banks can contain stable power-on residue. */
	bool ours = s->reuse_allowed && s->io->claim->owned && s->io->claim->bank == bank;
	reason[0] = !ours && r->cbar != 0; reason[1] = !ours && r->cba2r != 0; reason[2] = (r->ctl & 1) != 0;
	reason[3] = ours ? (r->fsr & ~AS_FSR_CONFIGURED_IDLE) != 0 : r->fsr != 0;
	reason[4] = r->ctl != ctl || r->lo != lo || r->hi != hi || r->tcr != tcr;
	for (unsigned n = 0; n < 5; n++) if (reason[n]) { s->rejected[n + 1]++; free = false; }
	return free;
}

/* Shared with the native Wi-Fi allocator; a successfully detached slot is
 * reusable, but a claimed bank remains ours even if CBAR accepted restoration. */
bool
mi8_smmu_reserved(const struct mi8_smmu_claim *claim, const struct mi8_smmu_result *result,
    unsigned slot, unsigned bank)
{
	return (claim->owned && bank == claim->bank) ||
	    (result->retained && (slot == (unsigned)result->slot || bank == (unsigned)result->bank));
}

/* Best-effort clearing of claimed, disabled state. Never short-circuit the
 * remaining registers on an ignored write or failed readback. */
static void
as_sticky(char *summary, size_t size, uint32_t at, bool readable, uint32_t got)
{
	size_t len = strlen(summary);
	if (readable) snprintf(summary + len, size - len, " +%#x=%#x", at, got);
	else snprintf(summary + len, size - len, " +%#x=unreadable", at);
}

static bool
as_probe(struct as_state *s)
{
	uint32_t farlo, farhi;
	if (!as_read(s, 0, &s->scr) || !as_read(s, 0x20, &s->id0) || !as_read(s, 0x24, &s->id1) ||
	    !as_read(s, 0x28, &s->id2) || !as_read(s, 0x48, &s->gfsr) ||
	    !as_read(s, 0x40, &farlo) || !as_read(s, 0x44, &farhi)) return false;
	s->page = (s->id1 & 1u << 31) ? 0x10000 : 0x1000;
	s->cbbase = (2u << ((s->id1 >> 28) & 7)) * s->page;
	s->oas = as_bits((s->id2 >> 4) & 15);
	as_log(s, "SCR0=%#x IDR0=%#x IDR1=%#x IDR2=%#x GFSR=%#x GFAR=%#x:%08x", s->scr, s->id0, s->id1, s->id2, s->gfsr, farhi, farlo);
	as_log(s, "register page=%#x CB base=+%#x IAS=%u OAS=%u UBS=%u 4K=%u ATOSNS=%u",
	    s->page, s->cbbase, as_bits(s->id2 & 15), s->oas, as_bits((s->id2 >> 8) & 15), (s->id2 >> 12) & 1, (s->id0 >> 26) & 1);
	if (s->id0 != 0x4c017e4c || s->id1 != 0x5000002d || s->cbbase + 45 * s->page > AS_SIZE ||
	    !(s->id2 & 1u << 12) || !s->oas || !as_bits(s->id2 & 15) || !as_bits((s->id2 >> 8) & 15) ||
	    ((s->scr & 1u << 3) && !(s->id0 & 1u << 8))) {
		as_log(s, "Pending: unexpected IDR/geometry; no context access or writes"); return false;
	}
	for (unsigned n = 0; n < 76; n++) {
		uint32_t smr, s2cr;
		bool wide = (s->scr & 8) != 0;
		if (!as_read(s, AS_SMR(n), &smr) || !as_read(s, AS_S2CR(n), &s2cr)) return false;
		s->smr[n] = smr; s->s2cr[n] = s2cr;
		/* Even an invalid SMR with a translate S2CR reserves its context,
		 * except our own inert sticky slot 8 -> bank 43 claim. */
		bool own_sticky_s2cr8 = (n == 8 && !as_valid(smr, s2cr, wide) &&
		    s->reuse_allowed && s->io->claim->owned && s->io->claim->bank == 43 &&
		    s2cr == (43u | (wide ? 1u << 10 : 0)));
		if (((s2cr >> 16) & 3) == 0 && !own_sticky_s2cr8) {
			if ((s2cr & 255) >= 45) { as_log(s, "Pending: invalid S2CR context"); return false; }
			s->used[s2cr & 255] = true;
		}
		if (as_valid(smr, s2cr, wide)) {
			unsigned bits = wide ? 0xffff : 0x7fff;
			as_log(s, "SMR%u sid=%#x mask=%#x type=%u cb=%u raw=%#x/%#x", n, smr & bits, (smr >> 16) & bits, (s2cr >> 16) & 3, s2cr & 255, smr, s2cr);
			if (((s2cr >> 16) & 3) == 3) { as_log(s, "Pending: reserved S2CR type"); return false; }
			if (mi8_smmu_overlap(smr, s2cr, wide, 0x1821)) {
				as_log(s, "stream 0x1821: matched by SMR %u", n); s->out->slot = -2;
			}
		} else if (s->out->slot == -1 && (((s2cr >> 16) & 3) == 2 || own_sticky_s2cr8)) s->out->slot = (int)n;
	}
	if (s->out->slot != -2) as_log(s, "stream 0x1821: NOT MATCHED");
	for (unsigned n = 0; n < 45; n++) if (s->used[n]) {
		struct as_bank_regs r;
		if (!as_bank_read(s, n, &r)) return false;
		as_bank_report(s, n, &r, false);
	}
	/* Prefer our existing claim. A referenced, enabled or unstable claim is
	 * refused rather than abandoned in favor of stealing another bank. */
	if (s->reuse_allowed && s->io->claim->owned) {
		unsigned n = s->io->claim->bank;
		if (n < 44 && n >= ((s->id1 >> 16) & 255) && !s->used[n] && as_bank_free(s, n, &s->selected)) {
			s->out->bank = (int)n; as_bank_report(s, n, &s->selected, true);
			as_log(s, "reuse claimed bank %u: M=0, no S2CR references", n);
		}
	} else {
		/* Bank 44 is reserved for Wi-Fi even before its SMR is installed. */
		for (unsigned n = 44; n-- > ((s->id1 >> 16) & 255);) {
			if (s->used[n]) { s->rejected[0]++; continue; }
			if (as_bank_free(s, n, &s->selected)) { s->out->bank = (int)n; as_bank_report(s, n, &s->selected, true); break; }
			if (s->failed) break;
		}
	}
	as_log(s, "candidate SMR=%d CB=%d (CB44 reserved for Wi-Fi)", s->out->slot, s->out->bank);
	if (s->out->bank < 0) as_log(s, "bank rejects: referenced=%u CBAR!=0=%u CBA2R!=0=%u M=1=%u FSR!=0=%u unstable=%u",
	    s->rejected[0], s->rejected[1], s->rejected[2], s->rejected[3], s->rejected[4], s->rejected[5]);
	if (s->truncated) as_log(s, "Pending: report exceeded log budget");
	return !s->failed && !s->truncated;
}

static bool
as_faults_clear(struct as_state *s, uint32_t cb)
{
	uint32_t global, local, farlo, farhi;
	if (!as_read(s, 0x48, &global) || !as_read(s, cb + 0x58, &local) ||
	    !as_read(s, cb + 0x60, &farlo) || !as_read(s, cb + 0x64, &farhi)) return false;
	s->fsr = local;
	if (global || (local & ~AS_FSR_CONFIGURED_IDLE)) { as_log(s, "fault: GFSR=%#x FSR=%#x FAR=%#x:%08x", global, local, farhi, farlo); return false; }
	return true;
}

static bool
as_sync(struct as_state *s, uint32_t cb, unsigned asid)
{
	uint32_t status;
	/* Command registers are architecturally WO/RAZ. Read-before and read-after
 * are performed, but completion is checked via TLBSTATUS, not echo equality. */
	if (!as_read(s, cb + 0x610, &status) || !s->io->write(s->io->ctx, cb + 0x610, asid) ||
	    !as_read(s, cb + 0x610, &status) || !as_read(s, cb + 0x7f0, &status) ||
	    !s->io->write(s->io->ctx, cb + 0x7f0, 0) || !as_read(s, cb + 0x7f0, &status)) return false;
	for (unsigned n = 0; n < 1000; n++) {
		if (!as_read(s, cb + 0x7f4, &status)) return false;
		if (!(status & 1)) return true;
		s->io->wait_us(s->io->ctx, 10);
	}
	as_log(s, "Pending: context TLB synchronization timeout"); return false;
}

static bool
as_walk_pages(struct as_state *s, const struct mi8_smmu_memory *m, uint64_t root)
{
	for (unsigned form = 0; form < (m->table_count == 5 ? 2u : 1u); form++) {
	for (unsigned n = 0; n <= 8; n++) {
		uint64_t phys = 0, attrs = 0;
		int walk = mi8_smmu_walk(s->io->table_read, s->io->ctx, root, MI8_AS_IOVA + (form ? 1ull << 32 : 0) + n * 4096, &phys, &attrs);
		if (n == 8 ? walk != 0 : walk != 1 || phys != m->pages[n] || attrs != MI8_AS_PTE) return false;
	}
	}
	return true;
}

static bool
as_tables(struct as_state *s, struct mi8_smmu_memory *m)
{
	uint64_t *root = m->tables, *l2 = root + 512, *l3 = l2 + 512;
	if (!root || !m->buffer) return false;
	for (unsigned n = 0; n < m->table_count + 8; n++) {
		uint64_t pa = n < m->table_count ? m->table_phys[n] : m->pages[n - m->table_count];
		if (!pa || (pa & 4095) || pa >= (1ull << s->oas)) return false;
		for (unsigned k = 0; k < n; k++) if (pa == (k < m->table_count ? m->table_phys[k] : m->pages[k - m->table_count])) return false;
	}
	memset(root, 0, m->table_count * 4096);
	root[MI8_AS_IOVA >> 30] = m->table_phys[1] | 3;
	l2[(MI8_AS_IOVA >> 21) & 511] = m->table_phys[2] | 3;
	for (unsigned n = 0; n < 8; n++) l3[((MI8_AS_IOVA >> 12) & 511) + n] = m->pages[n] | MI8_AS_PTE;
	if (m->table_count == 5) {
		uint64_t *alias_l2 = root + 3 * 512, *alias_l3 = root + 4 * 512;
		root[(MI8_AS_IOVA | 1ull << 32) >> 30] = m->table_phys[3] | 3;
		alias_l2[(MI8_AS_IOVA >> 21) & 511] = m->table_phys[4] | 3;
		for (unsigned n = 0; n < 8; n++) alias_l3[((MI8_AS_IOVA >> 12) & 511) + n] = m->pages[n] | MI8_AS_PTE;
	}
	s->io->cache(s->io->ctx, m);
	if (!as_walk_pages(s, m, m->table_phys[0])) return false;
	if (m->table_count == 5) as_log(s, "software walk: low/SID aliases each 8 pages correct; both ninth pages invalid; no DMA proof");
	else as_log(s, "software walk: 8 nonidentity pages correct; ninth invalid; no DMA proof");
	return true;
}

bool
mi8_smmu_begin(const struct mi8_smmu_ops *io, struct mi8_smmu_mapping *map,
    struct mi8_smmu_result *out, bool dual)
{
	memset(map, 0, sizeof(*map)); map->clean = true; map->dual = dual;
	struct as_state *s = &map->state;
	*s = (struct as_state){ .io = io, .out = out, .reuse_allowed = io->claim != NULL };
	uint32_t cb, slot, bank;
	memset(out, 0, sizeof(*out)); out->slot = out->bank = -1;
	if (!as_probe(s)) return false;
	if (!io->claim || out->slot < 0 || out->bank < 0 || s->gfsr || (s->scr & 1) || !(s->scr & 1u << 10)) {
		as_log(s, "precondition refused; no SMMU register writes"); return false;
	}
	slot = map->slot = (unsigned)out->slot; bank = map->bank = (unsigned)out->bank; cb = map->cb = AS_CB(bank);
	if (dual && (slot != 8 || bank != 43)) { as_log(s, "precondition refused: playback requires own slot 8 / bank 43"); return false; }
	map->mem.table_count = dual ? 5 : 3;
	/* Complete configuration snapshot, including both TTBRs and both MAIRs. */
	const uint32_t offsets[12] = { AS_CBAR(bank), AS_CBA2R(bank), cb + 0x20, cb + 0x24,
	    cb + 0x10, cb + 0x30, cb + 0x28, cb + 0x2c, cb + 0x38, cb + 0x3c, cb, AS_S2CR(slot) };
	for (unsigned n = 0; n < 12; n++) {
		map->regs[n].at = offsets[n]; if (!as_read(s, offsets[n], &map->regs[n].old)) return false;
	}
	if (!as_faults_clear(s, cb)) return false;
	if (!io->allocate(io->ctx, &map->mem)) { as_log(s, "allocation failed; no SMMU register writes"); return false; }
	map->allocated = true;
	if (!as_tables(s, &map->mem)) { as_log(s, "software page-table check failed; no SMMU writes"); goto failed; }
	map->regs[0].value = AS_CBAR_VALUE; map->regs[1].value = 1;
	map->regs[2].value = (uint32_t)map->mem.table_phys[0]; map->regs[3].value = (uint32_t)(map->mem.table_phys[0] >> 32) | bank << 16;
	map->regs[4].value = ((s->id2 >> 4) & 15) | 1u << 4 | 7u << 15;
	unsigned input_bits = as_bits((s->id2 >> 8) & 15);
	map->regs[5].value = AS_TCR | (64u - (input_bits < 39 ? input_bits : 39)); map->regs[6].value = map->regs[7].value = 0;
	map->regs[8].value = AS_MAIR; map->regs[9].value = 0; map->regs[10].value = AS_SCTLR;
	map->regs[11].value = bank | ((s->scr & 8) ? 1u << 10 : 0);
	/* Compared bits (the fields we set; Linux arm-smmu.h and ARM IHI0062D.c give the layouts): CBAR VMID[7:0] BPSHCFG[9:8]
	 * MEMATTR[15:12] TYPE[17:16] IRPTNDX[31:24] (not the TYPE-dependent extras); CBA2R VA64[0] VMID16[31:16]; TTBR/MAIR/S2CR:
	 * all bits; TCR2 PASIZE[3:0] AS[4] SEP[17:15] (TBI0/TBI1 [6:5] read 1 on this device, see struct as_reg); TCR: all but the
	 * reserved bit 6; SCTLR: controls [10:0] (ASIDPNE[12] reads back 0 on this SMMU, device run 20261111-audio-smmu-05). SCTLR's
	 * upper fields (WACFG/RACFG/SHCFG/MTCFG/MEMATTR) configure transactions that bypass translation (M=0); we run with M=1. */
	static const uint32_t masks[12] = { 0xff03f3ffu, 0xffff0001u, ~0u, ~0u, 0x3801fu, 0xffffffbfu, ~0u, ~0u, ~0u, ~0u, 0x07ffu, ~0u };
	for (unsigned n = 0; n < 12; n++) { map->regs[n].mask = masks[n]; map->regs[n].first = 0; }
	/* Recheck the whole allocation under the caller's shared allocation lock. */
	for (unsigned n = 0; n < 76; n++) if (!as_equal(s, AS_SMR(n), s->smr[n]) || !as_equal(s, AS_S2CR(n), s->s2cr[n])) goto failed;
	for (unsigned n = 0; n < 12; n++) if (!as_equal(s, map->regs[n].at, map->regs[n].old)) goto failed;
	if (!as_equal(s, 0, s->scr) || !as_faults_clear(s, cb)) goto failed;
	/* A second stable pair is required immediately before any register write,
 * and it must still agree with both selection and the saved snapshot. */
	struct as_bank_regs current;
	if (!as_bank_free(s, bank, &current) || current.ctl != s->selected.ctl || current.lo != s->selected.lo ||
	    current.hi != s->selected.hi || current.tcr != s->selected.tcr || current.ctl != map->regs[10].old ||
	    current.lo != map->regs[2].old || current.hi != map->regs[3].old || current.tcr != map->regs[5].old ||
	    current.cbar != map->regs[0].old || current.cba2r != map->regs[1].old) {
		as_log(s, "candidate changed/unstable before write; no SMMU writes"); goto failed;
	}
	map->touched = true;
	/* Reserve before the first attempt: a failed echo may still have claimed
	 * hardware. The same lock is held through cleanup and Wi-Fi allocation. */
	io->claim->owned = true; io->claim->bank = bank;
	for (unsigned n = 0; n < 11; n++) {
		if (!as_write_reg(s, &map->regs[n]) || !as_faults_clear(s, cb)) goto failed;
		if (n % 3 == 2) as_log(s, "write/readback +%#x=%#x +%#x=%#x +%#x=%#x exact",
		    map->regs[n-2].at, map->regs[n-2].value, map->regs[n-1].at, map->regs[n-1].value, map->regs[n].at, map->regs[n].value);
		else if (n == 10) as_log(s, "write/readback +%#x=%#x +%#x=%#x exact",
		    map->regs[9].at, map->regs[9].value, map->regs[10].at, map->regs[10].value);
	}
	if (!as_sync(s, cb, bank) || !as_faults_clear(s, cb)) goto failed;
	if (!as_write_reg(s, &map->regs[11]) || !as_faults_clear(s, cb) ||
	    !as_write(s, AS_SMR(slot), 0x1821u | ((s->scr & 8) ? 0 : 1u << 31))) goto failed;
	if (!as_faults_clear(s, cb)) goto failed;
	as_log(s, "route write/readback S2CR%u=%#x SMR%u=%#x exact; TLB synchronized", slot, map->regs[11].value, slot, 0x1821u | ((s->scr & 8) ? 0 : 1u << 31));
	map->active = true;
	return true;
failed:
	(void)mi8_smmu_end(map, true);
	return false;
}

bool
mi8_smmu_hold(struct mi8_smmu_mapping *map)
{
	struct as_state *s = &map->state;
	uint32_t cb = map->cb, slot = map->slot;
	if (!map->active) return false;
	s->io->wait_us(s->io->ctx, 200000);
	for (unsigned n = 0; n < 12; n++) {
		/* Stable: identical to the first readback; and the defined bits are what we wrote. */
		uint32_t got;
		if (!as_read(s, map->regs[n].at, &got)) return false;
		if (got != map->regs[n].first || ((got ^ map->regs[n].value) & map->regs[n].mask)) {
			as_log(s, "hold readback changed +%#x first %#x now %#x wanted %#x (mask %#x)", map->regs[n].at, map->regs[n].first, got, map->regs[n].value, map->regs[n].mask);
			return false;
		}
	}
	if (s->diff[0]) as_log(s, "bits outside the compare mask differ (not compared):%s", s->diff);
	if (!as_equal(s, AS_SMR(slot), 0x1821u | ((s->scr & 8) ? 0 : 1u << 31)) || !as_faults_clear(s, cb) ||
	    !as_equal(s, 0x20, s->id0) || !as_equal(s, 0x24, s->id1) || !as_equal(s, 0x28, s->id2)) return false;
	if (!as_walk_pages(s, &map->mem, (uint64_t)map->regs[3].value << 32 | map->regs[2].value)) {
		as_log(s, "software walk changed during hold"); return false;
	}
	as_log(s, "200 ms hold: every register unchanged from its first readback, defined bits as written; GFSR=0 FSR=%#x (no fault); hardware translation Pending", s->fsr); map->good = true;
	return true;
}

bool
mi8_smmu_end(struct mi8_smmu_mapping *map, bool dsp_safe)
{
	if (!map->active && !map->allocated) return false;
	struct as_state *s = &map->state;
	const struct mi8_smmu_ops *io = s->io;
	struct mi8_smmu_result *out = s->out;
	uint32_t cb = map->cb, slot = map->slot, bank = map->bank;
	if (map->touched) {
		/* Detach and disable before invalidating TLBs; the caller separately
		 * confirms DSP quiescence before any backing memory can be released. */
		char sticky[256] = { 0 };
		uint32_t got = 0, final_cbar = 0;
		bool readable, wrote;
		if (!as_write(s, AS_SMR(slot), s->smr[slot])) map->clean = false;
		/* The unused slot's S2CR is FAULT type with CBNDX 0xff, outside the 45 banks. Device run 20261111-audio-smmu-05: after our
		 * first write (the claim) the hypervisor ignores every later S2CR write: the original value, and an in-range FAULT one. Like
		 * CBAR this is a one-way claim. The SMR is restored first and verified: with it invalid the slot matches no stream, and the
		 * S2CR that is left points at our own disabled bank, so the slot is inert. S2CR is therefore best effort, reported as sticky. */
		uint32_t s2cr_final = map->regs[11].old;
		bool s2cr_ok = true;
		if (!as_write(s, AS_S2CR(slot), map->regs[11].old)) {
			uint32_t alt = AS_FAULT | bank;
			s2cr_final = alt;
			if (io->write(io->ctx, AS_S2CR(slot), alt) && as_read(s, AS_S2CR(slot), &got) && got == alt)
				as_log(s, "S2CR %u: original %#x refused; in-range FAULT %#x set", slot, map->regs[11].old, alt);
			else if (as_read(s, AS_S2CR(slot), &got)) { s2cr_ok = false; as_sticky(sticky, sizeof(sticky), AS_S2CR(slot), true, got); }
			else map->clean = false;
		}
		as_log(s, "route revoke: SMR %u restored%s", slot, !map->clean ? " unconfirmed" : s2cr_ok ? ", S2CR restored" : "; S2CR sticky (inert: SMR invalid)");
		(void)as_read(s, cb, &got);
		wrote = io->write(io->ctx, cb, 0); readable = as_read(s, cb, &got);
		if (!wrote || !readable || (got & 1)) map->clean = false;
		if (!wrote || !readable || (got & map->regs[10].mask)) as_sticky(sticky, sizeof(sticky), cb, readable, got);
		if (!as_sync(s, cb, bank)) map->clean = false;
		/* CBAR is deliberately excluded: at most one restoration attempt below. */
		for (unsigned n = 1; n < 10; n++) {
			(void)as_read(s, map->regs[n].at, &got);
			wrote = io->write(io->ctx, map->regs[n].at, 0);
			readable = as_read(s, map->regs[n].at, &got);
			if (!wrote || !readable || (got & map->regs[n].mask)) as_sticky(sticky, sizeof(sticky), map->regs[n].at, readable, got);
		}
		/* CBAR may be a one-way hypervisor claim (inference, not established).
		 * Try the original unconfigured value once, without retries or coercion. */
		(void)as_read(s, AS_CBAR(bank), &final_cbar);
		wrote = io->write(io->ctx, AS_CBAR(bank), 0);
		readable = as_read(s, AS_CBAR(bank), &final_cbar);
		if (readable) as_log(s, "CBAR restore: wrote 0 got %#x (%s)", final_cbar,
		    wrote && final_cbar == 0 ? "restored" : "sticky");
		else as_log(s, "CBAR restore: wrote 0; readback unavailable (sticky)");
		if (!wrote || !readable || final_cbar) as_sticky(sticky, sizeof(sticky), AS_CBAR(bank), readable, final_cbar);
		/* Verify critical detach/disable state again after all independent writes. */
		if (!as_equal(s, AS_SMR(slot), s->smr[slot])) map->clean = false;
		if (s2cr_ok && !as_equal(s, AS_S2CR(slot), s2cr_final)) map->clean = false;
		if (!as_read(s, cb, &got) || (got & 1)) map->clean = false;
		if (!as_equal(s, 0, s->scr)) map->clean = false;
		if (!as_faults_clear(s, cb)) map->good = false;
		as_log(s, "inert check: routes revoked, SCTLR.M=0, TLB synchronized: %s; GFSR/FSR checked (FSR=%#x)", map->clean ? "confirmed" : "unconfirmed", s->fsr);
		as_log(s, "sticky registers:%s", *sticky ? sticky : " none");
		out->restored = map->clean;
		if (map->clean && readable) as_log(s, "bank %u claimed (CBAR=%#x), inert; SMR %u restored, S2CR %u %s", bank, final_cbar, slot, slot, s2cr_ok ? "restored" : "sticky");
		else if (map->clean) as_log(s, "bank %u claimed (CBAR unreadable), inert; SMR %u restored, S2CR %u %s", bank, slot, slot, s2cr_ok ? "restored" : "sticky");
		else as_log(s, "Pending: inert state unconfirmed; memory and SMR/CB reservations retained");
	}
	if (map->allocated) {
		io->cache(io->ctx, &map->mem);
		if ((!map->touched || map->clean) && dsp_safe) { io->release(io->ctx, &map->mem); map->allocated = false; } else out->retained = true;
	}
	out->passed = map->good && map->clean && dsp_safe;
	if (!out->passed && !out->retained && !map->dual) as_log(s, "self-check stopped; no DMA was issued");
	map->active = false;
	return map->clean && !out->retained;
}

bool
mi8_smmu_faults(struct mi8_smmu_mapping *map, struct mi8_smmu_fault *fault)
{
	uint32_t lo, hi;
	struct as_state *s = &map->state;
	if (!map->active || !map->dual || map->bank != 43) return false;
	if (!as_read(s, 0x48, &fault->gfsr) || !as_read(s, map->cb + 0x58, &fault->fsr) ||
	    !as_read(s, map->cb + 0x60, &lo) || !as_read(s, map->cb + 0x64, &hi)) return false;
	fault->far = (uint64_t)hi << 32 | lo; return true;
}

bool
mi8_smmu_clear_faults(struct mi8_smmu_mapping *map, uint32_t observed)
{
	struct mi8_smmu_fault fault;
	if (!mi8_smmu_faults(map, &fault)) return false;
	/* Only architecturally W1C fault bits which were observed and remain set.
	 * FORMAT/idle bits and all global status/configuration are never written. */
	uint32_t clear = observed & fault.fsr & 0xc00001feu;
	if (clear && !map->state.io->write(map->state.io->ctx, map->cb + 0x58, clear)) return false;
	return mi8_smmu_faults(map, &fault) && !(fault.fsr & ~AS_FSR_CONFIGURED_IDLE);
}

void
mi8_smmu_diagnose(const struct mi8_smmu_ops *io, unsigned step, struct mi8_smmu_result *out)
{
	if (step < 12) {
		struct as_state s = { .io = io, .out = out };
		memset(out, 0, sizeof(*out)); out->slot = out->bank = -1;
		if (!as_probe(&s)) return;
		as_log(&s, "read-only report; no SMMU register writes"); return;
	}
	struct mi8_smmu_mapping map;
	if (!mi8_smmu_begin(io, &map, out, false)) return;
	(void)mi8_smmu_hold(&map);
	(void)mi8_smmu_end(&map, true);
}

#ifndef MI8_SMMU_HOST_TEST
#include "peripheral.h"
extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern uint64_t kvtophys(vm_offset_t);
extern void mi8_rproc_smmu_log(const char *);
static vm_offset_t native_smmu;
static struct mi8_smmu_result native_result;
static struct mi8_smmu_claim native_claim;
static struct mi8_smmu_memory native_memory;

static bool
native_read(void *ctx, uint32_t at, uint32_t *value)
{
	(void)ctx;
	if ((at & 3) || at >= AS_SIZE) return false;
	__asm__ volatile("ldr %w0, [%1]" : "=r" (*value) : "r" (native_smmu + at) : "memory");
	return true;
}
static bool __attribute__((noinline))
native_write(void *ctx, uint32_t at, uint32_t value)
{
	(void)ctx;
	/* Ordinary source register, never a post-indexed MMIO access or XZR. */
	__asm__ volatile("str %w0, [%1]" : : "r" (value), "r" (native_smmu + at) : "memory");
	__asm__ volatile("dsb sy" ::: "memory"); return true;
}
static void native_wait(void *ctx, uint32_t us) { (void)ctx; delay_for_interval(us, NSEC_PER_USEC); }
static void native_log(void *ctx, const char *text) { (void)ctx; mi8_rproc_smmu_log(text); }

static bool
native_allocate(void *ctx, struct mi8_smmu_memory *m)
{
	vm_offset_t tables = 0, buffer = 0;
	(void)ctx;
	if (kmem_alloc(kernel_map, &tables, round_page(m->table_count * 4096), KMA_KOBJECT | KMA_DATA | KMA_ZERO, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) return false;
	if (kmem_alloc(kernel_map, &buffer, 32768, KMA_KOBJECT | KMA_DATA | KMA_ZERO, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		kmem_free(kernel_map, tables, round_page(m->table_count * 4096)); return false;
	}
	m->tables = (void *)tables; m->buffer = (void *)buffer;
	for (unsigned n = 0; n < m->table_count; n++) m->table_phys[n] = kvtophys(tables + 4096 * n);
	for (unsigned n = 0; n < 8; n++) m->pages[n] = kvtophys(buffer + 4096 * n);
	native_memory = *m; return true;
}
static void
native_cache(void *ctx, const struct mi8_smmu_memory *m)
{
	(void)ctx;
	for (vm_offset_t line = (vm_offset_t)m->tables; line < (vm_offset_t)m->tables + round_page(m->table_count * 4096); line += 64)
		__asm__ volatile("dc civac, %0" : : "r" (line) : "memory");
	for (vm_offset_t line = (vm_offset_t)m->buffer; line < (vm_offset_t)m->buffer + 32768; line += 64)
		__asm__ volatile("dc civac, %0" : : "r" (line) : "memory");
	__asm__ volatile("dsb sy" ::: "memory");
}
static void
native_release(void *ctx, struct mi8_smmu_memory *m)
{
	(void)ctx;
	kmem_free(kernel_map, (vm_offset_t)m->tables, round_page(m->table_count * 4096));
	kmem_free(kernel_map, (vm_offset_t)m->buffer, 32768);
	memset(&native_memory, 0, sizeof(native_memory));
}
static bool
native_table_read(void *ctx, uint64_t physical, uint64_t *value)
{
	(void)ctx;
	for (unsigned n = 0; n < native_memory.table_count; n++) if (physical >= native_memory.table_phys[n] && physical - native_memory.table_phys[n] <= 4088 && !(physical & 7)) {
		memcpy(value, (const char *)native_memory.tables + 4096 * n + physical - native_memory.table_phys[n], 8); return true;
	}
	return false;
}
bool
mi8_audio_smmu_reserved(unsigned slot, unsigned bank)
{
	return mi8_smmu_reserved(&native_claim, &native_result, slot, bank);
}
void
mi8_audio_smmu_run(unsigned step)
{
	if (!hakios_mi8_audio_startup_ready(hakios_board())) return;
	const struct mi8_smmu_ops ops = { NULL, native_read, native_write, native_wait, native_log,
	    native_allocate, native_release, native_cache, native_table_read, &native_claim };
	if (native_result.retained) { native_log(NULL, "Pending: prior SMMU reservation retained; reboot required"); return; }
	if (!native_smmu) native_smmu = ml_io_map(0x15000000ul, AS_SIZE);
	mi8_smmu_diagnose(&ops, step, &native_result);
}
static struct mi8_smmu_mapping native_play_map;
static char native_problem[320];
static void
native_play_log(void *ctx, const char *text)
{
	(void)ctx;
	/* The playback caller emits bounded phase summaries, not a second survey. */
	if (!*native_problem && (strnstr(text, "mismatch", 320) || strnstr(text, "Pending", 320) ||
	    strnstr(text, "fault:", 320) || strnstr(text, "refused", 320) || strnstr(text, "failed", 320)))
		snprintf(native_problem, sizeof(native_problem), "%s", text);
}
const char *mi8_audio_smmu_problem(void) { return native_problem; }
struct mi8_smmu_mapping *
mi8_audio_smmu_begin(void)
{
	if (!hakios_mi8_audio_startup_ready(hakios_board())) return NULL;
	static const struct mi8_smmu_ops ops = { NULL, native_read, native_write, native_wait, native_play_log,
	    native_allocate, native_release, native_cache, native_table_read, &native_claim };
	*native_problem = 0;
	if (native_result.retained || native_play_map.active) return NULL;
	if (!native_smmu) native_smmu = ml_io_map(0x15000000ul, AS_SIZE);
	if (!native_claim.owned) {
		uint32_t scr = 0, smr8 = 0, s2cr8 = 0, cbar43 = 0, cb43 = 0;
		if (native_read(NULL, 0, &scr) && native_read(NULL, AS_SMR(8), &smr8) &&
		    native_read(NULL, AS_S2CR(8), &s2cr8) && native_read(NULL, AS_CBAR(43), &cbar43) &&
		    native_read(NULL, AS_CB(43), &cb43)) {
			bool wide = (scr & 8) != 0;
			if (!as_valid(smr8, s2cr8, wide) && s2cr8 == (43u | (wide ? 1u << 10 : 0)) &&
			    (cbar43 & 0xff03f3ffu) == AS_CBAR_VALUE && !(cb43 & 1u)) {
				native_claim.owned = true;
				native_claim.bank = 43;
			}
		}
	}
	return mi8_smmu_begin(&ops, &native_play_map, &native_result, true) ? &native_play_map : NULL;
}
bool mi8_audio_smmu_faults(struct mi8_smmu_fault *fault) { return mi8_smmu_faults(&native_play_map,fault); }
bool mi8_audio_smmu_clear_faults(uint32_t observed) { return mi8_smmu_clear_faults(&native_play_map,observed); }
bool mi8_audio_smmu_end(bool dsp_safe) { return mi8_smmu_end(&native_play_map, dsp_safe); }
void
mi8_audio_smmu_cache(size_t offset, size_t bytes)
{
	if (!native_play_map.active || offset > 32768 || bytes > 32768 - offset) return;
	vm_offset_t first = ((vm_offset_t)native_play_map.mem.buffer + offset) & ~(vm_offset_t)63;
	vm_offset_t end = (vm_offset_t)native_play_map.mem.buffer + offset + bytes;
	for (; first < end; first += 64) __asm__ volatile("dc civac, %0" : : "r" (first) : "memory");
	__asm__ volatile("dsb sy" ::: "memory");
}

#endif
