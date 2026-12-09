/* Pure validation shared by the imported ADSP/MSS loaders, before PAS or reserved-memory writes.
 * This validates an image against supplied resources, NOT those resources against a board's RAM map. */
#ifndef HAKIOS_MI8_FIRMWARE_LAYOUT_H
#define HAKIOS_MI8_FIRMWARE_LAYOUT_H

#include <sys/param.h>
#include "mdt.h"

#define MI8_FW_MAX_SEGMENTS 48u
#define MI8_FW_RELOCATABLE (1u << 27)

struct mi8_fw_segment {
	uint32_t paddr, at, file_size, memory_size, index;
};

struct mi8_fw_layout {
	uint32_t count, segments, size, boot_addr, hashes;
	bool relocate;
	struct mi8_fw_segment segment[MI8_FW_MAX_SEGMENTS];
};

/* No allocation or side effects; output is usable only on true. `word' is the writer's
 * access granularity. Check the rounded writes too, including their overlaps and final page. */
static inline bool
mi8_fw_layout_read(const uint8_t *header, uint64_t bytes, uint64_t largest,
    uint32_t base, uint32_t region_size, bool may_relocate, uint32_t word, struct mi8_fw_layout *out)
{
	struct elf_segment segment;
	uint32_t lowest = UINT32_MAX, origin;
	uint64_t highest = 0;

	bzero(out, sizeof(*out));
	if (region_size == 0 || (uint64_t)base + region_size > UINT64_C(0x100000000) ||
	    word == 0 || (word & (word - 1)) != 0 || word > 4096 || base % word != 0) {
		return false;
	}
	out->count = mdt_segment_count(header, bytes, MI8_FW_MAX_SEGMENTS, largest);
	if (!mdt_split_metadata(header, out->count, bytes, &out->hashes)) {
		return false;
	}
	for (uint32_t i = 0; i < out->count; i++) {
		mdt_segment(header, i, &segment);
		if (mdt_loaded(&segment)) {
			lowest = MIN(lowest, segment.paddr);
			out->relocate |= may_relocate && (segment.flags & MI8_FW_RELOCATABLE) != 0;
		}
	}
	origin = out->relocate ? lowest : base;
	for (uint32_t i = 0; i < out->count; i++) {
		uint64_t rounded, at;
		struct mi8_fw_segment *s = &out->segment[out->segments];

		mdt_segment(header, i, &segment);
		if (!mdt_loaded(&segment)) {
			continue;
		}
		rounded = ((uint64_t)segment.memory_size + word - 1) & ~(uint64_t)(word - 1);
		at = (uint64_t)segment.paddr - origin;
		if (segment.paddr < origin || (uint64_t)segment.paddr + segment.memory_size > UINT64_C(0x100000000) ||
		    segment.file_size > segment.memory_size || at % word != 0 ||
		    at > region_size || rounded > region_size - at) {
			return false;
		}
		for (uint32_t j = 0; j < out->segments; j++) {
			if (!mdt_apart((uint32_t)at, (uint32_t)rounded, out->segment[j].at, out->segment[j].memory_size)) {
				return false;
			}
		}
		*s = (struct mi8_fw_segment){ .paddr = segment.paddr, .at = (uint32_t)at, .file_size = segment.file_size,
		    .memory_size = (uint32_t)rounded, .index = i };
		out->segments++;
		highest = MAX(highest, at + rounded);
	}
	highest = (highest + 4095) & ~UINT64_C(4095);
	if (out->segments == 0 || highest > region_size) {
		return false;
	}
	out->size = (uint32_t)highest;
	out->boot_addr = out->relocate ? base : lowest;
	return true;
}

#endif /* HAKIOS_MI8_FIRMWARE_LAYOUT_H */
