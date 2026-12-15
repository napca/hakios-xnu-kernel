/* Host fixture only: a complete passive description is still not startup permission. */
#ifndef HAKIOS_TEST_PERIPHERAL_FIXTURE_H
#define HAKIOS_TEST_PERIPHERAL_FIXTURE_H
#include "board/peripheral.h"

static const struct hakios_board passive_snoc_board = {
	.name = "described-snoc", .soc = "test-soc",
	.wifi_snoc = {
		.present = 1, .model = HAKIOS_SNOC_WCN3990, .irq_trigger = HAKIOS_IRQ_LEVEL_HIGH,
		.host_cap_policy = HAKIOS_HOST_CAP_SKIP,
		.mmio_base = 0x18800000, .mmio_size = 0x800000, .smmu_base = 0x15000000,
		.ce_intids = { 446, 447, 448, 449, 450, 451, 452, 453, 454, 455, 456, 457 },
		.sid = 0x40, .sid_mask = 1, .rf_clock = "rfclka2", .clock_name = "cxo_ref_clk_pin",
		.calibration_variant = "xiaomi_beryllium",
		.supplies = {
			{ "ldoa5", 800000, 800000 }, { "ldoa7", 1800000, 1800000 },
			{ "ldoa17", 1304000, 1304000 }, { "ldoa25", 3300000, 3312000 },
			{ "ldoa23", 3300000, 3312000 },
		},
	},
	.remoteproc_memory = {
		.wlan_msa = { 0x8e300000, 0x100000 }, .rmtfs = { 0xf6301000, 0x200000 },
		.adsp = { 0x8c500000, 0x1e00000 }, .mpss = { 0x8e400000, 0x7800000 },
		.mba = { 0x96900000, 0x200000 },
	},
};
#endif
