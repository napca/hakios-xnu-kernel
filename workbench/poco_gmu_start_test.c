/* Exercise the production GX-first sequence with a synthetic SDM845 command DB. */
#define main adreno_scenarios_main
#include "adreno_driver_test.c"
#undef main
#include "cmd_db_image.h"

static unsigned phase, reject;
static bool table_installed;

static void
startup_event(vm_offset_t addr, bool writing, uint32_t v)
{
	if (!writing) return;
	uint32_t *info = reg(GMU + GMU_GMU2HOST_INTR_INFO);
	if (addr == GMU + GMU_GMU2HOST_INTR_CLR) {
		*info &= ~v;
	} else if (addr == GMU + GMU_HOST2GMU_INTR_SET && v == (1u << 22)) {
		CHECK(phase == 0 && *reg(GMU + GMU_GX_VOTE_IDX) == 3 && *reg(GMU + GMU_MX_VOTE_IDX) == 3, "low boot corner");
		table_installed = false;
		phase = 1;
		*info |= 1u << 30;
	} else if (addr == GMU + GMU_GX_SPTPRAC_POWER_CONTROL) {
		CHECK(phase == 1 && v == 0x778000, "SPTPRAC follows rail");
		*reg(GMU + GMU_SPTPRAC_PWR_CLK_STATUS) = 0x28;
		*reg(GPUCC + GPUCC_GX_GDSCR) = GDSC_POWER_ON;
		phase = 2;
	} else if (addr == GMU + GMU_HFI_CTRL_INIT) {
		CHECK(phase == 2 && v == 1, "queues after GX");
		*reg(GMU + GMU_HFI_CTRL_STATUS) = 1;
		phase = 3;
	} else if (addr == GMU + GMU_HOST2GMU_INTR_SET && v == 1) {
		static const unsigned packets[] = { 0x500, 0x201, 0x2b04, 0xa003, 0x105 };
		volatile struct hfi_queue *q = &hfi->queue[0];
		volatile uint32_t *p = (volatile uint32_t *)((vm_offset_t)hfi + 4096) + q->read;
		CHECK(phase >= 3 && phase < 8 && (p[0] & 0xffff) == packets[phase-3], "packet at phase %u", phase);
		CHECK(q->write - q->read == ((p[0] >> 8) & 255), "legacy unpadded length");
		if (phase == 3) CHECK(!p[1] && p[2] == 0x6000a000 && p[3] == 16384 && p[4] == 1, "cold init");
		if (phase == 4) CHECK(p[1] == 0x100a0000, "version");
		if (phase == 5) table_installed = p[12] == 596000 && p[11] == 0x1400407;
		if (phase == 6) CHECK(p[1] == 1 && p[4] == 5 && p[5] == 7 && p[6] == 0x50034 && p[24] == 0x50000 && p[25] == 0x5005c && p[26] == 0x5000c, "SDM845 BW layout");
		uint32_t ack[] = { 0x2047e, p[0], phase == reject, 0x100a0000 };
		answer(ack, 4);
		q->read = q->write;
		*info |= 1;
		phase++;
	}
}

int main(int argc, char **argv)
{
	struct resource votes[] = { {"SH2",0x50034}, {"SN15",0x5007c}, {"SN3",0x5004c},
	    {"MC0",0x50000}, {"SN7",0x5005c}, {"ACV",0x5000c} };
	struct hfi_perf_table_v1 perf = { .gpu_levels = 6, .gmu_levels = 2,
	    .gpu = { [1] = {0x400303,257000}, [4] = {0x1400407,596000} } };
	struct hfi_bw_table bw;
	reject = argc == 2 ? atoi(argv[1]) : 0;
	poco_hfi_v1 = true;
	queues();
	adreno_of_board.chip_id = 0x06030001;
	need(&gmu);
	need(&gpucc);
	empty();
	if (reject == 1) votes[4].address++;
	slave(0, CMD_DB_BCM, votes, 6);
	cmd_db = DB;
	gmu_v1_debug.memory = gmu_v1_dummy.memory = 1;
	post_mortem_done = true;
	mmio_event = startup_event;
	bool ok = poco_gmu_start(&perf, &bw);
	CHECK(ok == !reject && core_is_on == ok, "startup result: %s", log_text);
	CHECK(reject ? (reject == 1 ? phase == 0 : phase == reject+1) : (phase == 8 && table_installed), "phase %u", phase);
	poco_release_startup();
	CHECK(!poco_boot_oob && canary_whole(), "startup cleanup");
	free((void *)hfi);
	return failures != 0;
}
