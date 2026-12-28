/* Passive C helpers compile without kernel headers or hardware. Run under ASan/UBSan too. */
#include <assert.h>
#include <stdio.h>
#include "peripheral_fixture.h"

int
main(void)
{
	struct hakios_board b;
	assert(hakios_wifi_snoc_described(&passive_snoc_board));
	assert(!hakios_wifi_snoc_described(NULL));
	assert(hakios_wcn3990_startup_ready(&passive_snoc_board)); /* existing admission policy */
	assert(!hakios_mi8_audio_startup_ready(&passive_snoc_board));
	assert(!hakios_wcn3990_startup_ready(NULL));
	assert(!hakios_mi8_audio_startup_ready(NULL));
	/* a board that describes the ADSP's firmware image and its reserved memory has an audio path */
	{
		struct hakios_board audio;
		audio = (struct hakios_board){ 0 };
		audio.adsp.firmware = "fw";
		audio.adsp.memory = 0x8c500000;
		audio.adsp.memory_size = 0x1e00000;
		assert(hakios_mi8_audio_startup_ready(&audio));
		audio.adsp.firmware = NULL;
		assert(!hakios_mi8_audio_startup_ready(&audio)); /* no firmware image: no audio path */
		audio.adsp.firmware = "fw";
		audio.adsp.memory = 0;
		assert(!hakios_mi8_audio_startup_ready(&audio)); /* no reserved memory */
		audio.adsp.memory = 0x8c500000;
		audio.adsp.memory_size = 0;
		assert(!hakios_mi8_audio_startup_ready(&audio));
	}
	b = (struct hakios_board){ 0 };
	assert(!hakios_wifi_snoc_described(&b)); /* default wifi.radio_model 0 is not SNOC */
	assert(hakios_wifi_snoc_mmio_contains(&passive_snoc_board, 0, 0x800000));
	assert(hakios_wifi_snoc_mmio_contains(&passive_snoc_board, 0x7ffffc, 4));
	assert(!hakios_wifi_snoc_mmio_contains(&passive_snoc_board, 0x800000, 1));
	assert(!hakios_wifi_snoc_mmio_contains(&passive_snoc_board, 0, 0));
	assert(!hakios_wifi_snoc_mmio_contains(&passive_snoc_board, UINT64_MAX, 8));
	assert(!hakios_wifi_snoc_mmio_contains(&passive_snoc_board, 4, UINT64_MAX));
	assert(!hakios_memory_range_valid((struct hakios_memory_range){ UINT64_MAX - 4095, 4096 }));
	assert(!hakios_memory_range_valid((struct hakios_memory_range){ 0x1001, 4096 }));
	assert(!hakios_memory_range_valid((struct hakios_memory_range){ 0x1000, 0 }));
	assert(!hakios_memory_ranges_overlap((struct hakios_memory_range){ 0x1000, 0x1000 },
	    (struct hakios_memory_range){ 0x2000, 0x1000 }));
	assert(hakios_memory_ranges_overlap((struct hakios_memory_range){ 0x1000, 0x2000 },
	    (struct hakios_memory_range){ 0x2000, 0x1000 }));
#define BAD(change) do { b = passive_snoc_board; change; assert(!hakios_wifi_snoc_described(&b)); \
	assert(!hakios_wcn3990_startup_ready(&b)); assert(!hakios_mi8_audio_startup_ready(&b)); } while (0)
	BAD(b.wifi_snoc.present = 0);
	BAD(b.wifi_snoc.present = 2);
	BAD(b.wifi_snoc.model = 0);
	BAD(b.wifi_snoc.irq_trigger = 0);
	BAD(b.wifi_snoc.host_cap_policy = 255);
	BAD(b.wifi_snoc.mmio_base = UINT64_MAX - 4095);
	BAD(b.wifi_snoc.mmio_size = 1);
	BAD(b.wifi_snoc.smmu_base = b.wifi_snoc.mmio_base);
	BAD(b.wifi_snoc.sid = 0);
	BAD(b.wifi_snoc.sid = 0x8000);
	BAD(b.wifi_snoc.sid_mask = 0x8000);
	BAD(b.wifi_snoc.sid_mask = 0x40);
	for (unsigned i = 0; i < HAKIOS_SNOC_CE_IRQS; i++) {
		BAD(b.wifi_snoc.ce_intids[i] = 0);
		BAD(b.wifi_snoc.ce_intids[i] = 1020);
		BAD(b.wifi_snoc.ce_intids[i] = b.wifi_snoc.ce_intids[(i + 1) % HAKIOS_SNOC_CE_IRQS]);
	}
	for (unsigned i = 0; i < HAKIOS_SNOC_SUPPLIES; i++) {
		BAD(b.wifi_snoc.supplies[i].name = NULL);
		BAD(b.wifi_snoc.supplies[i].name = "toolong_name");
		BAD(b.wifi_snoc.supplies[i].name = b.wifi_snoc.rf_clock);
		BAD(b.wifi_snoc.supplies[i].name = b.wifi_snoc.supplies[(i + 1) % HAKIOS_SNOC_SUPPLIES].name);
		BAD(b.wifi_snoc.supplies[i].min_uv = 0);
		BAD(b.wifi_snoc.supplies[i].min_uv = b.wifi_snoc.supplies[i].max_uv + 1);
		BAD(b.wifi_snoc.supplies[i].max_uv = 5000001);
	}
	BAD(b.wifi_snoc.rf_clock = "");
	BAD(b.wifi_snoc.clock_name = "bad/name");
	BAD(b.wifi_snoc.calibration_variant = NULL);
	BAD(b.remoteproc_memory.wlan_msa.size = 0);
	BAD(b.remoteproc_memory.mba.base = b.remoteproc_memory.mpss.base);
	BAD(b.remoteproc_memory.rmtfs.base = b.wifi_snoc.mmio_base);
	BAD(b.remoteproc_memory.adsp.base = b.wifi_snoc.smmu_base);
	BAD(b.remoteproc_memory.mba.base = UINT64_MAX - 4095);
#undef BAD
	puts("passive peripheral validation and independent denial: ok");
	return 0;
}
