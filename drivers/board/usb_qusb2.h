/* SDM845 QUSB2 v2 intermediate-state startup, from pinned Linux
 * phy-qcom-qusb2.c. No cold GCC or regulator takeover: all controller clocks
 * must already be running and all board supplies observed ready. Called only
 * after exclusive loader claim and confirmed DWC3 halt. */
#ifndef HAKIOS_USB_QUSB2_H
#define HAKIOS_USB_QUSB2_H

static const struct { uint16_t offset; uint8_t value; } usb_qusb2_init[] = {
	{0x004, 0x03}, {0x18c, 0x7c}, {0x02c, 0x80}, {0x184, 0x0a},
	{0x0b4, 0x19}, {0x194, 0x40}, {0x198, 0x20}, {0x214, 0x21},
	{0x220, 0x00}, {0x224, 0x58}, {0x240, 0x30}, {0x244, 0x29},
	{0x248, 0xca}, {0x24c, 0x04}, {0x250, 0x03}, {0x23c, 0x00},
};
/* GCC PHY reset affects more than Linux's programming table. Preserve all
 * documented RW PLL words (0x000..0x19c) and digital configuration words,
 * excluding RO status/revision/reserved holes. SDM845 HWIO register layout;
 * see Documentation/fajita-overlap.md. Power and PLL override restore last. */
static const uint16_t usb_qusb2_digital[] = {
	0x214, 0x218, 0x21c, 0x220, 0x224, 0x228, 0x22c, 0x230,
	0x238, 0x23c, 0x240, 0x244, 0x248, 0x24c, 0x250, 0x254,
	0x258, 0x260, 0x264, 0x268, 0x27c, 0x280, 0x284, 0x288,
	0x28c, 0x2a4, 0x2ac,
};
#define USB_QUSB2_SAVED_WORDS (0x1a0 / 4 + sizeof(usb_qusb2_digital) / sizeof(usb_qusb2_digital[0]))
static unsigned
usb_qusb2_saved_offset(unsigned i)
{
	return i < 0x1a0 / 4 ? 4 * i : usb_qusb2_digital[i - 0x1a0 / 4];
}
static struct {
	vm_offset_t gcc, phy;
	uint32_t saved[USB_QUSB2_SAVED_WORDS];
	uint32_t reset, power;
	bool changed;
	vm_offset_t qs;
	uint32_t general;
	bool pipe_changed;
} usb_qusb2_state;

/* Linux dwc3-qcom.c: provide the USB3-capable core's PIPE-side clock from
 * UTMI when running the POCO port USB2-only (no QMP SuperSpeed PHY startup). */
static bool
usb_qusb2_pipe(vm_offset_t qs)
{
	const struct hakios_board *b = hakios_board();
	if (!b || !b->usb_qusb2.supply_ppid[0]) return true;
	if (!b->soc || strcmp(b->soc, "sdm845") || usb_qusb2_state.pipe_changed) return false;
	uint32_t general = rd(qs, 8);
	if ((general & 0x109) == 9) return true;
	usb_qusb2_state.qs = qs;
	usb_qusb2_state.general = general;
	usb_qusb2_state.pipe_changed = true;
	usb_io_write(qs + 8, general | 0x100);
	if (rd(qs, 8) != (general | 0x100)) return false;
	delay(100);
	usb_io_write(qs + 8, general | 0x109);
	if (rd(qs, 8) != (general | 0x109)) return false;
	delay(100);
	usb_io_write(qs + 8, (general | 9) & ~0x100u);
	return rd(qs, 8) == ((general | 9) & ~0x100u);
}

/* No allocation, maps, locks or RPMh on the single-CPU loader-return path.
 * Keep ownership on a rejected write so cleanup can retry, never return a
 * half-restored PHY to firmware. Only originally powered-down PHYs qualify. */
static bool
usb_qusb2_restore(void)
{
	if (usb_qusb2_state.pipe_changed) {
		/* Stop the selected clock before restoring the mux, then its gate. */
		vm_offset_t qs = usb_qusb2_state.qs;
		uint32_t general = usb_qusb2_state.general;
		usb_io_write(qs + 8, rd(qs, 8) | 0x100);
		if (!(rd(qs, 8) & 0x100)) return false;
		delay(100);
		usb_io_write(qs + 8, general | 0x100);
		if (rd(qs, 8) != (general | 0x100)) return false;
		delay(100);
		usb_io_write(qs + 8, general);
		if (rd(qs, 8) != general) return false;
		usb_qusb2_state.pipe_changed = false;
	}
	if (!usb_qusb2_state.changed) return true;
	vm_offset_t g = usb_qusb2_state.gcc, p = usb_qusb2_state.phy;
	usb_io_write(p + 0x210, rd(p, 0x210) | 0x23);
	if ((rd(p, 0x210) & 0x23) != 0x23) return false;
	usb_io_write(g + 0x12000, usb_qusb2_state.reset | 1);
	if (!(rd(g, 0x12000) & 1)) return false;
	delay(100);
	usb_io_write(g + 0x12000, usb_qusb2_state.reset);
	if (rd(g, 0x12000) != usb_qusb2_state.reset) return false;
	for (unsigned i = 0; i < USB_QUSB2_SAVED_WORDS; i++) {
		unsigned off = usb_qusb2_saved_offset(i);
		if (off == 0xa8) continue;
		usb_io_write(p + off, usb_qusb2_state.saved[i]);
		if (rd(p, off) != usb_qusb2_state.saved[i]) return false;
	}
	usb_io_write(p + 0xa8, usb_qusb2_state.saved[0xa8 / 4]);
	if (rd(p, 0xa8) != usb_qusb2_state.saved[0xa8 / 4]) return false;
	usb_io_write(p + 0x210, usb_qusb2_state.power);
	if (rd(p, 0x210) != usb_qusb2_state.power) return false;
	usb_qusb2_state.changed = false;
	return true;
}

static bool
usb_qusb2_start(vm_offset_t gcc, vm_offset_t phy)
{
	const struct hakios_board *b = hakios_board();
	/* Original power is recorded by inherited wake before clearing PD. */
	if (!b || !b->soc || strcmp(b->soc, "sdm845") || !b->usb_qusb2.supply_ppid[0] ||
	    !usb_changed_phy || !(usb_saved_phy_power & 1) || usb_qusb2_state.changed ||
	    (rd(gcc, 0x12000) & 1) || !usb_qusb2_supplies_ready(b)) return false;
	if (b->usb_qusb2.trim_fuse != 0x7841e8 || b->usb_qusb2.trim_shift != 25 ||
	    b->usb_qusb2.impedance > 63 || b->usb_qusb2.hstx_trim > 15 ||
	    b->usb_qusb2.preemphasis > 3 || b->usb_qusb2.half_bit > 1) return false;
	vm_offset_t fuse = ml_io_map(b->usb_qusb2.trim_fuse & ~0xfffu, 0x1000);
	if (!fuse) return false;
	/* Mainline's corrected QFPROM byte 0x1eb bits 1..4 is this aligned
	 * word's bits 25..28, NOT stock's raw 0x7801e8 three-bit field. Use
	 * the corrected four-bit mainline cell with the mainline tuning table. */
	unsigned trim = (rd(fuse, b->usb_qusb2.trim_fuse & 0xfff) >> 25) & 15;
	usb_qusb2_state.gcc = gcc; usb_qusb2_state.phy = phy;
	usb_qusb2_state.reset = rd(gcc, 0x12000);
	usb_qusb2_state.power = usb_saved_phy_power;
	for (unsigned i = 0; i < USB_QUSB2_SAVED_WORDS; i++)
		usb_qusb2_state.saved[i] = rd(phy, usb_qusb2_saved_offset(i));
	usb_qusb2_state.changed = true;
	usb_io_write(gcc + 0x12000, usb_qusb2_state.reset | 1);
	if (!(rd(gcc, 0x12000) & 1)) return false;
	delay(100);
	usb_io_write(gcc + 0x12000, usb_qusb2_state.reset);
	if (rd(gcc, 0x12000) != usb_qusb2_state.reset) return false;
	usb_io_write(phy + 0x210, rd(phy, 0x210) | 0x23);
	if ((rd(phy, 0x210) & 0x23) != 0x23) return false;
	for (unsigned i = 0; i < 16; i++) {
		usb_io_write(phy + usb_qusb2_init[i].offset, usb_qusb2_init[i].value);
		if (rd(phy, usb_qusb2_init[i].offset) != usb_qusb2_init[i].value) return false;
	}
	usb_io_write(phy + 0x220, (rd(phy, 0x220) & ~63u) | b->usb_qusb2.impedance);
	/* As Linux: nonzero factory trim supersedes the board's high nibble. */
	uint32_t tune = ((trim ? trim : b->usb_qusb2.hstx_trim) << 4) |
	    (b->usb_qusb2.half_bit << 2) | b->usb_qusb2.preemphasis;
	usb_io_write(phy + 0x240, tune);
	usb_io_write(phy + 0x230, 0); /* no DP/DM wake interrupt while active */
	/* Clear inherited suspend PLL reset override, not the v1 PLL_TEST bit. */
	usb_io_write(phy + 0xa8, rd(phy, 0xa8) & ~0x60u);
	if (rd(phy, 0x220) != b->usb_qusb2.impedance || rd(phy, 0x240) != tune ||
	    rd(phy, 0x230) != 0 || (rd(phy, 0xa8) & 0x60)) return false;
	usb_io_write(phy + 0x210, rd(phy, 0x210) & ~1u);
	delay(150);
	/* v2 defaults to single-ended XO; no PLL_TEST or new XO vote required.
	 * Existing GCC clkref and PHY aux clocks were checked by usb_phy_ready(). */
	delay(100);
	bool ready = !(rd(phy, 0x210) & 1) && (rd(phy, 0x1a0) & 1);
	say("usb: QUSB2 intermediate init: trim %u tune %#x power %#x status %#x ready %u\n",
	    trim, tune, rd(phy, 0x210), rd(phy, 0x1a0), ready);
	return ready;
}
#endif
