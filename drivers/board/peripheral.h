/* Passive descriptors and positive imported-peripheral policy; no kernel/hardware calls. */
#ifndef _HAKIOS_PERIPHERAL_H
#define _HAKIOS_PERIPHERAL_H

#include <stddef.h>
#include <string.h>
#include "board.h"

static inline bool
hakios_memory_range_valid(struct hakios_memory_range r)
{
	return r.base != 0 && r.size != 0 && ((r.base | r.size) & 4095u) == 0 && r.size <= UINT64_MAX - r.base;
}

static inline bool
hakios_memory_ranges_overlap(struct hakios_memory_range a, struct hakios_memory_range b)
{
	/* Subtraction avoids overflowing either end, even for malformed callers. */
	if (a.size == 0 || b.size == 0) return false;
	return a.base <= b.base ? b.base - a.base < a.size : a.base - b.base < b.size;
}

static inline bool
hakios_snoc_name_valid(const char *name, unsigned max, bool punctuation)
{
	if (name == NULL || name[0] == 0) return false;
	for (unsigned i = 0; i <= max; i++) {
		unsigned char c = name[i];
		if (c == 0) return true;
		if (i == max || !((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
		    (c >= '0' && c <= '9') || c == '_' || (punctuation && (c == '.' || c == '-')))) return false;
	}
	return false;
}

static inline bool
hakios_remoteproc_memory_valid(const struct hakios_remoteproc_memory *memory)
{
	if (memory == NULL) return false;
	const struct hakios_memory_range ranges[] = {
		memory->wlan_msa, memory->rmtfs, memory->adsp, memory->mpss, memory->mba,
	};
	for (unsigned i = 0; i < sizeof(ranges) / sizeof(ranges[0]); i++) {
		if (!hakios_memory_range_valid(ranges[i])) return false;
		for (unsigned j = 0; j < i; j++) {
			if (hakios_memory_ranges_overlap(ranges[i], ranges[j])) return false;
		}
	}
	return true;
}

static inline bool
hakios_wifi_snoc_described(const struct hakios_board *board)
{
	if (board == NULL) return false;
	const struct hakios_wifi_snoc *radio = &board->wifi_snoc;
	struct hakios_memory_range mmio = { radio->mmio_base, radio->mmio_size };
	struct hakios_memory_range smmu = { radio->smmu_base, 4096 };
	if (radio->present != 1 || radio->model != HAKIOS_SNOC_WCN3990 ||
	    radio->irq_trigger != HAKIOS_IRQ_LEVEL_HIGH || radio->host_cap_policy > HAKIOS_HOST_CAP_8BIT ||
	    !hakios_memory_range_valid(mmio) || !hakios_memory_range_valid(smmu) || hakios_memory_ranges_overlap(mmio, smmu) ||
	    radio->sid == 0 || radio->sid > 0x7fff || radio->sid_mask > 0x7fff || (radio->sid & radio->sid_mask) != 0 ||
	    !hakios_snoc_name_valid(radio->rf_clock, 8, false) || !hakios_snoc_name_valid(radio->clock_name, 63, true) ||
	    !hakios_snoc_name_valid(radio->calibration_variant, 63, true) ||
	    !hakios_remoteproc_memory_valid(&board->remoteproc_memory)) return false;
	const struct hakios_memory_range ranges[] = {
		board->remoteproc_memory.wlan_msa, board->remoteproc_memory.rmtfs, board->remoteproc_memory.adsp,
		board->remoteproc_memory.mpss, board->remoteproc_memory.mba,
	};
	for (unsigned i = 0; i < sizeof(ranges) / sizeof(ranges[0]); i++) {
		if (hakios_memory_ranges_overlap(mmio, ranges[i]) || hakios_memory_ranges_overlap(smmu, ranges[i])) return false;
	}
	for (unsigned i = 0; i < HAKIOS_SNOC_CE_IRQS; i++) {
		if (radio->ce_intids[i] < 32 || radio->ce_intids[i] > 1019) return false;
		for (unsigned j = 0; j < i; j++) {
			if (radio->ce_intids[i] == radio->ce_intids[j]) return false;
		}
	}
	for (unsigned i = 0; i < HAKIOS_SNOC_SUPPLIES; i++) {
		if (!hakios_snoc_name_valid(radio->supplies[i].name, 8, false) || radio->supplies[i].min_uv == 0 ||
		    radio->supplies[i].min_uv > radio->supplies[i].max_uv || radio->supplies[i].max_uv > 5000000) return false;
		if (strcmp(radio->supplies[i].name, radio->rf_clock) == 0) return false;
		for (unsigned j = 0; j < i; j++) {
			if (strcmp(radio->supplies[i].name, radio->supplies[j].name) == 0) return false;
		}
	}
	return true;
}

/* A bounds check only: never maps or grants access, even when true. */
static inline bool
hakios_wifi_snoc_mmio_contains(const struct hakios_board *board, uint64_t offset, uint64_t size)
{
	return hakios_wifi_snoc_described(board) && size != 0 && offset <= board->wifi_snoc.mmio_size &&
	    size <= board->wifi_snoc.mmio_size - offset;
}

/* Preserve the existing WCN3990 admission policy: a complete SNOC descriptor
 * admits the radio startup path, which must still establish ownership, power,
 * firmware and DMA/IRQ state. This predicate is not proof of working hardware.
 * Audio remains independently disabled; Wi-Fi presence cannot authorize it. */
static inline bool
hakios_wcn3990_startup_ready(const struct hakios_board *board)
{
	return hakios_wifi_snoc_described(board);
}

/*
 * The audio session is driven by the board's ADSP (audio DSP). A board that
 * describes the DSP's firmware image and its reserved memory has an audio path;
 * a board without them must stay disabled. This predicate is passive: it checks
 * described board data, not live hardware state, and Wi-Fi presence cannot
 * authorize it. Owning power, firmware load, SMMU/DMA and the DSP's link are
 * still each required before the session actually runs.
 */
static inline bool
hakios_mi8_audio_startup_ready(const struct hakios_board *board)
{
	if (board == NULL) return false;
	if (board->adsp.firmware == NULL) return false;
	if (board->adsp.memory == 0 || board->adsp.memory_size == 0) return false;
	return true;
}

#endif
