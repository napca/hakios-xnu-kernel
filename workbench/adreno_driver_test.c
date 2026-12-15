/*
 * The GPU's driver (drivers/board/adreno.c), compiled as it is, its pieces called one at a time
 * against a model of the registers they touch: the clock controllers' (a power switch that follows
 * its collapse bit, the frequency counter counting what is selected onto it), the SMMU's, the
 * GMU's message queues in memory of the test's, and the display interface's counters. The steps
 * as a whole, the GMU's firmware and the 3D core are not modelled; what is tested is the way back
 * (a panic's quiesce, the stop at the end of a run, the next kernel's stop of what an earlier one
 * left running) and the parts that read what the GPU block or a file hands them.
 *
 *   adreno_driver_test SCENARIO      one scenario a process: the driver keeps its state in statics
 */
#include <unistd.h>

#include "fakekernel.h"

extern char log_text[];
/* This harness models ordinary managed RAM, not XNU's physical-page database. */
boolean_t pmap_valid_page(ppnum_t page __unused) { return TRUE; }

/* ---- the registers: every address a word, 0 until written; what writing some of them does ----------- */

#define REGS            8192
static struct {
	vm_offset_t address;
	uint32_t value;
	bool used;
} regs[REGS];

static uint32_t *
reg(vm_offset_t address)
{
	unsigned at = (unsigned)(address >> 2) % REGS;

	while (regs[at].used && regs[at].address != address) {
		at = (at + 1) % REGS;
	}
	if (!regs[at].used) {
		regs[at].used = true;
		regs[at].address = address;
		regs[at].value = 0;
	}
	return &regs[at].value;
}

/* every write, in order */
#define WRITES          8192
static struct {
	vm_offset_t address;
	uint32_t value;
} writes[WRITES];
static unsigned write_count;

/* the first write of `value` to `address` from write number `from` on; -1: none */
static int
written(vm_offset_t address, uint32_t value, unsigned from)
{
	for (unsigned i = from; i < write_count && i < WRITES; i++) {
		if (writes[i].address == address && writes[i].value == value) {
			return (int)i;
		}
	}
	return -1;
}

static unsigned
writes_to(vm_offset_t from, vm_offset_t to)
{
	unsigned n = 0;

	for (unsigned i = 0; i < write_count && i < WRITES; i++) {
		n += writes[i].address >= from && writes[i].address < to;
	}
	return n;
}

/* where the model's blocks are: the test's phone's SoC file, as blocks_of_board() takes them */
#define GCC             0x00100000ul
#define GPUCC           0x03d90000ul
#define GMU             0x03d6a000ul
#define SMMU            0x03da0000ul
#define DISPCC          0x0af00000ul
#define INTF            0x0ae36000ul

static bool clock_runs[256];            /* which of the GPU clock controller's debug selections has a running clock */
static bool counter_stuck;               /* a measurement never asserts DONE */
static bool frames_run;                 /* the display interface's frame counter moves between any two reads */
static unsigned frame_reads;
static void (*mmio_event)(vm_offset_t address, bool writing, uint32_t value);

uint32_t
hakios_test_rd(vm_offset_t address)
{
	if (mmio_event) {
		mmio_event(address, false, 0);
	}
	if (address == INTF + 0xac) {           /* INTF_FRAME_COUNT */
		frame_reads++;
		if (frames_run && frame_reads < 100000) {
			(*reg(address))++;
		}
	}
	return *reg(address);
}

void
hakios_test_wr(vm_offset_t address, uint32_t value)
{
	if (write_count < WRITES) {
		writes[write_count].address = address;
		writes[write_count].value = value;
	}
	write_count++;
	/* a power switch (CX, GX): on while its collapse bit is clear, at once */
	if (address == GPUCC + 0x106c || address == GPUCC + 0x100c) {
		value = value & 1 ? value & ~(1u << 31) : value | 1u << 31;
	}
	/* the frequency counter: started, it is done at once with a count of the ticks it ran for, 10 a tick of a clock that runs */
	if (address == GCC + 0x62038 && (value & 1u << 20)) {
		uint32_t select = *reg(GPUCC + 0x1568) & 0xff;

		*reg(GCC + 0x6203c) = counter_stuck ? 0 : (1u << 25 | (clock_runs[select] ? (value & 0xfffff) * 10 : 0));
	}
	*reg(address) = value;
	if (mmio_event) {
		mmio_event(address, true, value);
	}
}

/* ---- what the driver has of the kernel and the rest of the system --------------------------------------- */

vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size __unused) { return phys; }
vm_offset_t ml_io_map_wcomb(vm_offset_t phys, vm_size_t size __unused) { return phys; }
uint64_t kvtophys(vm_offset_t va) { return va; }
void loader_return(void) {}
void MiniIOMobileFramebufferShow(const uint8_t *pixels __unused, uint32_t width __unused, uint32_t height __unused,
    uint32_t row_bytes __unused) {}
void HakiosGPUStart(void) {}
void HakiosGPUStop(void) {}
/* what the GPU's user clients hold, from BoardGPU.cpp (for the log at a fault): none here */
int hakios_gpu_memory_report(char *out, size_t room) { if (room > 0) { out[0] = 0; } return 0; }
void hakios_tl(const char *format __unused, ...) {}

/* the small image's files: none, unless a scenario puts one there */
static const uint8_t *image_data;
static uint64_t image_size;

const uint8_t *
hakios_image_file(const char *dir __unused, const char *name __unused, uint64_t *size, int *disk_out)
{
	*disk_out = 1;
	*size = image_size;
	return image_data;
}

/* allocations of the kernel's memory, of which the one numbered fail_allocation (from 1) is refused */
static unsigned allocations, fail_allocation;

int
kmem_alloc(void *map, vm_offset_t *address, vm_size_t size, int flags, int tag)
{
	if (++allocations == fail_allocation) {
		return KERN_FAILURE;
	}
	return kmem_alloc_contig(map, address, size, PAGE_MASK, 0, 0, flags, tag);
}

/* TrustZone: no call is answered, and none is made on the host (an SMC there is not ours to make) */
#include "board/scm.h"
static unsigned scm_calls;
static int
test_scm_call(uint64_t function __unused, uint64_t arguments __unused, uint64_t first __unused, uint64_t second __unused,
    uint64_t third __unused, uint64_t *answer)
{
	scm_calls++;
	*answer = ~0ull;
	return -1;
}
#define hakios_scm_call test_scm_call

/*
 * Memory as the SMMU sees it: what this processor's cache held of a 4K page when it was last written
 * out (to_memory()). A page never written out holds, for the SMMU, whatever it held before.
 */
#include "board/cache.h"
#define SNAPSHOTS       4096
static struct {
	vm_offset_t address;
	uint8_t bytes[4096];
} snapshots[SNAPSHOTS];
static unsigned snapshot_count;

static void
test_cache_flush(uintptr_t start, uintptr_t end)
{
	for (uintptr_t page = (start + 4095) & ~(uintptr_t)4095; page + 4096 <= end; page += 4096) {
		unsigned i;

		for (i = 0; i < snapshot_count && snapshots[i].address != page; i++) {
		}
		if (i == SNAPSHOTS) {
			continue;
		}
		snapshot_count += i == snapshot_count;
		snapshots[i].address = page;
		memcpy(snapshots[i].bytes, (const void *)page, 4096);
	}
}
#define hakios_cache_flush test_cache_flush

static bool
in_memory(const void *table)
{
	for (unsigned i = 0; i < snapshot_count; i++) {
		if (snapshots[i].address == (vm_offset_t)table) {
			return memcmp(snapshots[i].bytes, table, 4096) == 0;
		}
	}
	return false;
}

#pragma GCC diagnostic ignored "-Wformat"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#define KERNEL 1
#define HAKIOS_MMIO_TEST 1
#define get adreno_get
#define set adreno_set
#include "board/board.c"
#include "board/adreno.c"
#undef get
#undef set

static struct gpu_space * const spaces_all[] = { &core_space, &second_space, &gmu_space };

/* A fresh run, including the shared table pool and the one free address range. */
static void
spaces_reset(void)
{
	for (unsigned i = 0; i < 3; i++) {
		struct gpu_space *space = spaces_all[i];

		if (space->tables != NULL && space->tables != space->tables_inline) {
			kmem_free(kernel_map, (vm_offset_t)space->tables, round_page(space->table_made * sizeof(space->tables[0])));
		}
		bzero(space->tables_inline, sizeof(space->tables_inline));
		space->tables = space->tables_inline;
		space->table_made = SPACE_TABLES_INLINE;
		space->table_count = 0;
		space->table_retired = 0;
		space->root = NULL;
		space->last_entry = space->last_table = NULL;
		space->last_changed = 0;
	}
	space_spare = 0;
	space_spare_left = 0;
	space_reusable = NULL;
	snapshot_count = 0;
	if (gpu_free != gpu_free_inline) {
		kmem_free(kernel_map, (vm_offset_t)gpu_free, round_page(gpu_free_room * sizeof(gpu_free[0])));
	}
	gpu_free = gpu_free_inline;
	gpu_free_room = sizeof(gpu_free_inline) / sizeof(gpu_free_inline[0]);
	bzero(gpu_free_inline, sizeof(gpu_free_inline));
	allocations = 0;
	fail_allocation = 0;
	gpu_free_count = gpu_va_holes = 1;
	gpu_free[0].start = GPU_ADDRESSES_START;
	gpu_free[0].size = GPU_ADDRESSES_SIZE;
	gpu_va_used = gpu_va_lost = gpu_va_refused = 0;
	gpu_va_live = 0;
	gpu_va = 0;
	gpu_kept = false;
}

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

/* the test's phone with a GPU: its blocks where its SoC file has them, nothing said aloud waited for */
static void
phone(void)
{
	spaces_reset();
	board = "phone-video";
	fake_delay_divisor = 100;
	gpu_profile = adreno_profile_for_board();
	CHECK(gpu_profile != NULL && blocks_of_board(), "the test's phone has a GPU and says where its blocks are");
	CHECK(!adreno_is_a630(), "the test's A635/642L is not an A630");
	CHECK(gcc.phys == GCC && gpucc.phys == GPUCC && gmu.phys == GMU && smmu.phys == SMMU,
	    "the model is where the phone's SoC file puts the blocks");
	pause_ms = 0;
	*reg(GCC + GCC_GPU_CFG_AHB_CBCR) = CBCR_ENABLE;         /* (step 3: the clock controller's registers answer) */
	*reg(SMMU + SMMU_IDR0) = 16;                            /* 16 stream match registers */
	*reg(SMMU + SMMU_IDR1) = 3u << 28 | 7;                  /* 16 pages of 4K before the contexts, 7 contexts */
}

/* ---- scenarios ---------------------------------------------------------------------------------- */

/*
 * A panic's quiesce with the core's second stream sent through context 0 (adreno_stream1=1, the
 * default): that stream is sent to fault too, before context 0 stops translating
 */
static void
quiesce_second_stream(void)
{
	phone();
	need(&smmu);
	smmu_page = 0x1000;
	smmu_pages = 16;
	core_space_is_on = second_stream_is_on = true;
	*reg(SMMU + SMMU_SMR(CORE_MATCH)) = SMMU_SMR_VALID | SMMU_STREAM_MASK << 16 | CORE_STREAM;
	*reg(SMMU + SMMU_SMR(SECOND_MATCH)) = SMMU_SMR_VALID | SMMU_STREAM_MASK << 16 | 1;
	*reg(SMMU + SMMU_S2CR(SECOND_MATCH)) = core_space.context;
	*reg(SMMU + smmu_context(&core_space) + SMMU_CB_SCTLR) = SMMU_SCTLR_ON | core_space.control;
	hakios_adreno_quiesce();

	int smr = written(SMMU + SMMU_SMR(SECOND_MATCH), 0, 0), s2cr = written(SMMU + SMMU_S2CR(SECOND_MATCH), SMMU_S2CR_FAULT, 0);
	int sctlr = written(SMMU + smmu_context(&core_space) + SMMU_CB_SCTLR, 0, 0);

	CHECK(*reg(SMMU + SMMU_SMR(SECOND_MATCH)) == 0 && *reg(SMMU + SMMU_S2CR(SECOND_MATCH)) == SMMU_S2CR_FAULT,
	    "the second stream matches nothing and faults: smr %#x, s2cr %#x", *reg(SMMU + SMMU_SMR(SECOND_MATCH)),
	    *reg(SMMU + SMMU_S2CR(SECOND_MATCH)));
	CHECK(sctlr >= 0 && smr >= 0 && s2cr >= 0 && smr < sctlr && s2cr < sctlr,
	    "before context 0's translation is off (writes %d, %d; sctlr %d)", smr, s2cr, sctlr);
	CHECK(*reg(SMMU + SMMU_SMR(CORE_MATCH)) == 0 && *reg(SMMU + SMMU_S2CR(CORE_MATCH)) == SMMU_S2CR_FAULT,
	    "and the core's own stream as before");
}

/* every table the SMMU can reach from the root is in memory as it is here, or is marked to go there with the next commit */
static unsigned
tables_not_in_memory(const struct gpu_space *space)
{
	unsigned missing = 0;

	for (uint32_t i = 0; i < space->table_count; i++) {
		const uint64_t *table = space->tables[i].table;
		bool reachable = table == space->root;

		for (uint32_t j = 0; j < space->table_count && !reachable; j++) {
			if (j != i && space->tables[j].table != NULL) {
				for (unsigned e = 0; e < 512; e++) {
					if ((space->tables[j].table[e] & 1) && (space->tables[j].table[e] & PTE_ADDRESS) == space->tables[i].phys) {
						reachable = true;
					}
				}
			}
		}
		if (reachable && !space->tables[i].changed && !in_memory(table)) {
			fprintf(stderr, "table %u (%p) is reached and neither in memory nor marked changed\n", i, (const void *)table);
			missing++;
		}
	}
	return missing;
}

/*
 * A mapping whose table at the last level cannot be made, after the one above it has been made and
 * linked into the root: that table, empty here, is not empty in memory until it is written out
 */
static void
map_fails_between_levels(void)
{
	static struct gpu_space space = { .name = "the test's", .context = 0 };

	phone();
	/* a page of the kernel's holds four tables: the root and two below it for the first page mapped, one more for the next */
	CHECK(space_map(&space, 0x01000000, 0x80000000, PTE_CORE), "the first page is mapped");
	CHECK(space.table_count == 3 && allocations == 1, "with three tables of one page (%u, %u)", space.table_count, allocations);
	space_commit(&space);
	CHECK(tables_not_in_memory(&space) == 0, "all three in memory");
	fail_allocation = 2;
	CHECK(!space_map(&space, 0x40000000, 0x80001000, PTE_CORE), "a page a gigabyte on is not, there being no memory");
	CHECK(space.table_count == 4, "a table below the root was made before (%u)", space.table_count);
	CHECK(tables_not_in_memory(&space) == 0, "what the SMMU can reach is in memory or goes there with the next commit");
	space_commit(&space);
	CHECK(tables_not_in_memory(&space) == 0 && in_memory(space.tables[3].table), "and after that commit, in memory");
}

/*
 * Repeatedly map and unmap in different gigabytes. Only the root stays active, and detached tables are reused
 * instead of consuming wired pages forever. A buffer remapped at an earlier address gets a real leaf entry.
 */
static void
unmapped_tables_are_dropped(void)
{
	phone();
	for (unsigned buffer = 0; buffer < 64; buffer++) {
		uint64_t start = GPU_ADDRESSES_START + (uint64_t)buffer * 0x40000000ull;

		for (unsigned at = 0; at < 32; at++) {
			CHECK(hakios_gpu_map(start + at * 0x10000ull, 0x80000000 + (buffer * 32 + at) * 0x1000, false),
			    "buffer %u, page %u is mapped", buffer, at);
		}
		for (unsigned at = 0; at < 32; at++) {
			CHECK(hakios_gpu_unmap(start + at * 0x10000ull, 0x1000), "buffer %u, page %u is unmapped", buffer, at);
		}
		CHECK(core_space.table_count == 1 && core_space.table_retired == 0,
		    "only the root stays after buffer %u (%u active, %u retired)", buffer, core_space.table_count, core_space.table_retired);
	}
	CHECK(core_space.root[0] == 0, "the root's entry for that gigabyte is empty too: %#llx",
	    (unsigned long long)(core_space.root ? core_space.root[0] : 0));
	CHECK(allocations == 1, "the same three 4K tables are reused (%u kernel allocations)", allocations);
	CHECK(hakios_gpu_map(GPU_ADDRESSES_START, 0x80000000, false), "a page mapped where an earlier one was");
	CHECK(core_space.table_count == 3, "with the tables a page in a fresh gigabyte needs made again (%u)", core_space.table_count);
	uint64_t *level2 = space_table_for(&core_space, &core_space.root[0], false);
	uint64_t *level3 = level2 ? space_table_for(&core_space, &level2[GPU_ADDRESSES_START >> 21 & 0x1ff], false) : NULL;
	CHECK(level3 != NULL && level3[0] == (0x80000000ull | PTE_CORE | PTE_PAGE), "the remapped page has its leaf entry");
	hakios_gpu_mapped();
	CHECK(tables_not_in_memory(&core_space) == 0, "and what the SMMU can reach is in memory");
}

/* hakios_gpu_unmap() of addresses nothing was mapped at: no tables are made for them */
static void
unmap_makes_no_tables(void)
{
	phone();
	CHECK(hakios_gpu_map(0x01000000, 0x80000000, false), "a page is mapped");
	CHECK(core_space.table_count == 3, "with three tables (%u)", core_space.table_count);
	hakios_gpu_unmap(0x40000000, 0x10000);
	CHECK(core_space.table_count == 3, "an unmap where nothing was mapped makes none (%u tables)", core_space.table_count);
	CHECK(core_space.root[1] == 0, "nor an entry in the root for them: %#llx", (unsigned long long)core_space.root[1]);
	hakios_gpu_unmap(0x01200000, 0x1000);
	CHECK(core_space.table_count == 3, "nor where the level above has a table and the level below none (%u)",
	    core_space.table_count);
	hakios_gpu_unmap(0x01000000, 0x1000);
	CHECK(core_space.table_count == 1 && core_space.root[0] == 0, "both empty levels are detached (%u)", core_space.table_count);
	allocations = 0;
	fail_allocation = 0;
	hakios_gpu_unmap(0x7f00000000ull, 0x4000);
	CHECK(allocations == 0, "and no memory was asked for (%u)", allocations);
}

/*
 * Addresses are never handed out twice, and buffers returned in any order coalesce. More than 5300 live buffers
 * and more than 1024 actual holes exercise both the phone's workload and growth of the free list.
 */
static void
blocks_given_back_in_any_order(void)
{
	enum { LIVE = 8192 };
	static uint64_t addresses[LIVE];

	phone();
	for (unsigned i = 0; i < LIVE; i++) {
		addresses[i] = hakios_gpu_address(8192 + (i % 7) * 4096);
		CHECK(addresses[i] != 0, "buffer %u has an address", i);
		CHECK(addresses[i] == GPU_ADDRESSES_START + i * GPU_ADDRESS_GRANULE, "buffer %u has a distinct address", i);
	}
	CHECK(gpu_free_count <= 2, "the space is in a run or two (%u)", gpu_free_count);
	/* the newest first, then every other: the order a cache or a window server lets go of its textures in */
	for (unsigned left = LIVE / 2; left > 0; left--) {
		unsigned i = (left - 1) * 2;

		hakios_gpu_address_free(addresses[i], 8192 + (i % 7) * 4096);
	}
	CHECK(gpu_free_count == LIVE / 2 + 1 && gpu_free_room > 1024,
	    "every other buffer leaves real holes, and the list grows (%u, room %u)", gpu_free_count, gpu_free_room);
	for (unsigned i = 1; i < LIVE; i += 2) {
		hakios_gpu_address_free(addresses[i], 8192 + (i % 7) * 4096);
	}
	CHECK(gpu_va_live == 0 && gpu_va_used == 0, "all of it given back (%u live, %llu used)", gpu_va_live,
	    (unsigned long long)gpu_va_used);
	CHECK(gpu_free_count == 1 && gpu_free[0].start == GPU_ADDRESSES_START &&
	    gpu_free[0].size == GPU_ADDRESSES_SIZE, "as one run again, the whole range (%u, %#llx, %#llx bytes)", gpu_free_count,
	    (unsigned long long)gpu_free[0].start, (unsigned long long)gpu_free[0].size);
	CHECK(gpu_va_lost == 0, "nothing lost (%llu)", (unsigned long long)gpu_va_lost);
	/* and again, in another order, to see that nothing piles up over the runs */
	for (unsigned round = 0; round < 4; round++) {
		for (unsigned i = 0; i < LIVE; i++) {
			addresses[i] = hakios_gpu_address(4096 * (1 + (i + round) % 5));
			CHECK(addresses[i] != 0, "round %u, buffer %u has an address", round, i);
		}
		for (unsigned i = 0; i < LIVE; i++) {
			unsigned j = (i * 37 + round * 11) % LIVE;

			hakios_gpu_address_free(addresses[j], 4096 * (1 + (j + round) % 5));
		}
		CHECK(gpu_free_count == 1 && gpu_va_used == 0 && gpu_va_live == 0,
		    "after round %u one run again (%u)", round, gpu_free_count);
	}
	CHECK(gpu_va_lost == 0 && gpu_va_refused == 0, "nothing lost or refused (%llu, %u)",
	    (unsigned long long)gpu_va_lost, gpu_va_refused);
}

/* The old fixed table array could not describe even a fully mapped 4 GB space. Grow it, preserving every entry. */
static void
table_list_grows(void)
{
	enum { LEAVES = 2056 };
	const uint64_t start = 0x20000000ull;

	phone();
	for (unsigned i = 0; i < LEAVES; i++) {
		CHECK(hakios_gpu_map(start + (uint64_t)i * 0x200000, 0x80000000ull + i * 4096ull, false),
		    "leaf %u is mapped", i);
	}
	CHECK(core_space.table_count > 2048 && core_space.table_made >= core_space.table_count &&
	    core_space.tables != core_space.tables_inline, "the list grew (%u tables, room %u)",
	    core_space.table_count, core_space.table_made);
	hakios_gpu_mapped();
	for (unsigned i = 0; i < LEAVES; i++) {
		uint64_t address = start + (uint64_t)i * 0x200000;
		uint64_t *level2 = space_table_for(&core_space, &core_space.root[address >> 30 & 0x1ff], false);
		uint64_t *level3 = level2 ? space_table_for(&core_space, &level2[address >> 21 & 0x1ff], false) : NULL;

		CHECK(level3 && level3[0] == ((0x80000000ull + i * 4096ull) | PTE_CORE | PTE_PAGE) && in_memory(level3),
		    "leaf %u is still mapped and in memory after growth", i);
	}
	CHECK(hakios_gpu_unmap(start, (uint64_t)LEAVES * 0x200000), "all the mappings are removed");
	CHECK(core_space.table_count == 1 && core_space.table_retired == 0, "only the root remains (%u, %u)",
	    core_space.table_count, core_space.table_retired);
}

/* A failed list growth must not replace a parent entry or lose the tables that were there already. */
static void
table_growth_can_fail(void)
{
	phone();
	for (unsigned i = 0; i < SPACE_TABLES_INLINE - 2; i++) {
		CHECK(hakios_gpu_map((uint64_t)i * 0x200000, 0x80000000ull + i * 4096ull, false), "leaf %u is mapped", i);
	}
	CHECK(core_space.table_count == SPACE_TABLES_INLINE, "the inline list is full (%u)", core_space.table_count);
	fail_allocation = allocations + 1;
	CHECK(!hakios_gpu_map((SPACE_TABLES_INLINE - 2) * 0x200000ull, 0x90000000, false), "growth with no memory fails");
	CHECK(core_space.tables == core_space.tables_inline && core_space.table_count == SPACE_TABLES_INLINE,
	    "the original list is kept intact");
	hakios_gpu_mapped();
	CHECK(tables_not_in_memory(&core_space) == 0, "all reachable tables are still in memory");
	fail_allocation = 0;
	CHECK(hakios_gpu_map((SPACE_TABLES_INLINE - 2) * 0x200000ull, 0x90000000, false), "a retry grows the list");
	CHECK(core_space.table_count == SPACE_TABLES_INLINE + 1, "exactly one table added (%u)", core_space.table_count);
}

/* Detached tables remain pinned on TLB timeout, including through list growth; a later successful sync releases them. */
static void
table_reuse_waits_for_tlb(void)
{
	uint64_t *retired[2];

	phone();
	need(&smmu);
	smmu_page = 0x1000;
	smmu_pages = 16;
	gpu_kept = true;
	CHECK(hakios_gpu_map(GPU_ADDRESSES_START, 0x80000000, false), "the first page is mapped");
	hakios_gpu_mapped();
	retired[0] = core_space.tables[1].table;
	retired[1] = core_space.tables[2].table;
	*reg(SMMU + smmu_context(&core_space) + SMMU_CB_TLBSTATUS) = 1;
	CHECK(!hakios_gpu_unmap(GPU_ADDRESSES_START, 4096), "a stuck TLB refuses the unmap");
	CHECK(core_space.table_count == 1 && core_space.table_retired == 2 && space_reusable == NULL,
	    "both tables are retired, not reusable");
	CHECK(in_memory(core_space.root) && core_space.root[0] == 0, "the root's detachment was written to memory");
	for (unsigned i = 0; i < 70; i++) {
		CHECK(hakios_gpu_map(0x40000000ull + (uint64_t)i * 0x200000, 0x90000000ull + i * 4096ull, false),
		    "another leaf %u can be mapped while tables are retired", i);
	}
	unsigned found = 0;
	for (unsigned i = 0; i < core_space.table_count + core_space.table_retired; i++) {
		for (unsigned r = 0; r < 2; r++) {
			if (core_space.tables[i].table == retired[r]) {
				CHECK(i >= core_space.table_count && space_all_empty(retired[r]), "retired table %u was not reused", r);
				found++;
			}
		}
	}
	CHECK(found == 2 && core_space.table_made > SPACE_TABLES_INLINE, "retired entries survive growth (%u found)", found);
	*reg(SMMU + smmu_context(&core_space) + SMMU_CB_TLBSTATUS) = 0;
	CHECK(hakios_gpu_unmap(GPU_ADDRESSES_START, 4096), "a later invalidation succeeds");
	CHECK(core_space.table_retired == 0 && space_reusable != NULL, "only now may the tables be reused");
	CHECK(hakios_gpu_map(GPU_ADDRESSES_START, 0xa0000000, false), "the old address can be mapped again");
	CHECK(space_reusable == NULL, "both detached tables were reused");
	hakios_gpu_mapped();
	CHECK(tables_not_in_memory(&core_space) == 0, "all active tables have the new contents in memory");
}

/* Guard pages belong to their allocation; bad sizes and duplicate/out-of-range frees cannot alter the list. */
static void
address_guards_and_bad_ranges(void)
{
	phone();
	gpu_va = 2;
	uint64_t a = hakios_gpu_address(1), b = hakios_gpu_address(0x10001);

	CHECK(a == GPU_ADDRESSES_START && b == a + 2 * GPU_ADDRESS_GRANULE, "the first allocation includes its guard");
	CHECK(gpu_free[0].start == b + 3 * GPU_ADDRESS_GRANULE && gpu_va_used == 5 * GPU_ADDRESS_GRANULE,
	    "the rounded second allocation includes its guard too");
	CHECK(hakios_gpu_address(0) == 0 && hakios_gpu_address(UINT64_MAX) == 0 &&
	    hakios_gpu_address(GPU_ADDRESSES_SIZE) == 0, "zero, overflow and an oversized guarded allocation are refused");
	hakios_gpu_address_free(a + 1, 1);
	hakios_gpu_address_free(GPU_ADDRESSES_START - GPU_ADDRESS_GRANULE, 1);
	hakios_gpu_address_free(GPU_ADDRESSES_START + GPU_ADDRESSES_SIZE, 1);
	CHECK(gpu_va_live == 2 && gpu_va_used == 5 * GPU_ADDRESS_GRANULE, "bad frees change nothing");
	hakios_gpu_address_free(a, 1);
	hakios_gpu_address_free(a, 1);
	CHECK(gpu_va_live == 1 && gpu_va_used == 3 * GPU_ADDRESS_GRANULE, "a duplicate free changes nothing");
	hakios_gpu_address_free(b, 0x10001);
	CHECK(gpu_free_count == 1 && gpu_free[0].size == GPU_ADDRESSES_SIZE && gpu_va_used == 0 && gpu_va_live == 0,
	    "both guards coalesce with their buffers");
}

/* If growing the holes list is refused, account for that exact lost range without corrupting other allocations. */
static void
free_list_growth_can_fail(void)
{
	static uint64_t addresses[2050];

	phone();
	for (unsigned i = 0; i < 2050; i++) {
		addresses[i] = hakios_gpu_address(4096);
		CHECK(addresses[i] != 0, "buffer %u has an address", i);
	}
	for (unsigned i = 0; i < 2046; i += 2) {
		hakios_gpu_address_free(addresses[i], 4096);
	}
	CHECK(gpu_free_count == 1024, "the inline list is full (%u)", gpu_free_count);
	fail_allocation = allocations + 1;
	hakios_gpu_address_free(addresses[2046], 4096);
	CHECK(gpu_free_count == 1024 && gpu_va_lost == GPU_ADDRESS_GRANULE, "a failed growth loses only one range");
	fail_allocation = 0;
	hakios_gpu_address_free(addresses[2048], 4096);
	CHECK(gpu_free_count == 1025 && gpu_free_room > 1024, "the next hole grows the list");
	for (unsigned i = 1; i < 2050; i += 2) {
		hakios_gpu_address_free(addresses[i], 4096);
	}
	CHECK(gpu_va_live == 0 && gpu_va_used == 0 && gpu_free_count == 2, "the known holes coalesce around the lost range");
	CHECK(gpu_free[0].size + gpu_free[1].size + gpu_va_lost == GPU_ADDRESSES_SIZE, "all addresses are accounted for");
}

/*
 * The next kernel's step 4 finds CX on with the GMU's clocks running: the register bus's clock reads
 * 0 in its control register, as on the phone, but measures running. The whole of the stop is done
 */
static void
stale_stop_measures_ahb(void)
{
	phone();
	step = newest_step = 4;
	*reg(GPUCC + GPUCC_CX_GDSCR) = GDSC_POWER_ON;
	*reg(GPUCC + GPUCC_CX_GMU_CBCR) = CBCR_ENABLE;
	*reg(GPUCC + GPUCC_HUB_AON_CBCR) = CBCR_ENABLE;
	*reg(GPUCC + GPUCC_AHB_CBCR) = 0;
	clock_runs[GPUCC_DEBUG_AHB] = true;
	*reg(SMMU + SMMU_SMR(0)) = SMMU_SMR_VALID | SMMU_STREAM_MASK << 16;
	*reg(SMMU + SMMU_SMR(1)) = SMMU_SMR_VALID | SMMU_STREAM_MASK << 16 | GMU_STREAM;
	*reg(SMMU + SMMU_SMR(2)) = SMMU_SMR_VALID | SMMU_STREAM_MASK << 16 | 1;
	CHECK(step_cx_power(), "step 4 goes on");
	CHECK(written(GMU + GMU_CM3_SYSRESET, 1, 0) >= 0, "the GMU's processor is put into reset: %s", log_text);
	for (uint32_t match = 0; match < 3; match++) {
		CHECK(written(SMMU + SMMU_SMR(match), 0, 0) >= 0 && written(SMMU + SMMU_S2CR(match), SMMU_S2CR_FAULT, 0) >= 0,
		    "stream table entry %u is taken away", match);
	}
	CHECK(!logged("the GMU's clocks are off"), "the clocks are not said to be off: %s", log_text);
	CHECK(*reg(GPUCC + GPUCC_CX_GDSCR) & GDSC_POWER_ON, "CX is on again for the steps");
}

/* ... and one whose register bus has no clock by measurement either: CX alone is switched off, nothing of the GMU touched */
static void
stale_stop_without_ahb(void)
{
	phone();
	step = newest_step = 4;
	*reg(GPUCC + GPUCC_CX_GDSCR) = GDSC_POWER_ON;
	*reg(GPUCC + GPUCC_CX_GMU_CBCR) = CBCR_ENABLE;
	*reg(GPUCC + GPUCC_HUB_AON_CBCR) = CBCR_ENABLE;
	CHECK(step_cx_power(), "step 4 goes on");
	CHECK(logged("the GMU's clocks are off"), "said: %s", log_text);
	CHECK(writes_to(GMU, GPUCC) == 0 && writes_to(SMMU, SMMU + 0x20000) == 0, "the GMU and the SMMU are not written");
	CHECK(written(GPUCC + GPUCC_CX_GDSCR, GDSC_POWER_ON | GDSC_SW_COLLAPSE, 0) >= 0, "CX is switched off first");
}

/*
 * The steps from 4 on (adreno_skip=0xe: the earlier ones read what the model does not have), on a phone whose GPU bus
 * clock does not come on: step 5 fails, after CX and the memory interconnect's clock were switched on by the run
 */
static void
steps_from_4(const char *arguments)
{
	phone();
	boot_args = arguments;
	*reg(GPUCC + GPUCC_CX_GDSCR) = GDSC_SW_COLLAPSE;
	*reg(GCC + GCC_GPU_SNOC_DVM_GFX_CBCR) = CBCR_OFF;      /* (stays off, and step 5 must have it) */
	hakios_adreno_init();
}

/* a step fails after CX was switched on (here 5; the same for 6 to 13): CX goes off again, and the clocks step 5 voted for */
static void
stop_after_cx(void)
{
	steps_from_4("adreno=5 adreno_skip=0xe adreno_watch=0 adreno_pause=0");
	CHECK(logged("step 5: FAILED") && written(GPUCC + GPUCC_CX_GDSCR, 0, 0) >= 0, "CX was switched on, and step 5 failed: %s",
	    log_text);
	CHECK(!(*reg(GPUCC + GPUCC_CX_GDSCR) & GDSC_POWER_ON), "CX is off at the end: %#x", *reg(GPUCC + GPUCC_CX_GDSCR));
	CHECK(!(*reg(GCC + GCC_GPU_MEMNOC_GFX_CBCR) & CBCR_ENABLE), "and the bus clock step 5 turned on");
}

/* a run that stops where adreno=N asked, before step 13, nothing failed: CX stays on, for the next kernel's adreno_only=N+1 */
static void
stop_as_asked_keeps_cx(void)
{
	steps_from_4("adreno=4 adreno_skip=0xe adreno_watch=0 adreno_pause=0");
	CHECK(logged("step 4: done") && !logged("FAILED"), "step 4 done: %s", log_text);
	CHECK(*reg(GPUCC + GPUCC_CX_GDSCR) & GDSC_POWER_ON, "CX is on at the end: %#x", *reg(GPUCC + GPUCC_CX_GDSCR));
}

/* ... and one that found CX on and could not switch it off: it is not switched off at the end either (it was not ours) */
static void
stop_with_cx_not_ours(void)
{
	phone();
	step = newest_step = 4;
	*reg(GPUCC + GPUCC_CX_GDSCR) = 0;
	*reg(GPUCC + GPUCC_CX_HW_CTRL) = GDSC_POWER_ON;         /* (on by the other register, which a collapse does not change here) */
	CHECK(step_cx_power(), "step 4 goes on with CX as it is");
	write_count = 0;
	gpu_block_stop();
	CHECK(writes_to(GPUCC, GPUCC + 0x9000) == 0, "nothing of the GPU's clock controller is written at the end");
}

/* the GMU's message queues, in memory of the test's */
static void
queues(void)
{
	phone();
	step = newest_step = 17;
	hfi = calloc(1, HFI_QUEUE_AT(HFI_QUEUES));
	for (unsigned i = 0; i < HFI_QUEUES; i++) {
		hfi->queue[i].words = HFI_QUEUE_WORDS;
	}
}

static void
answer(uint32_t *words, unsigned count)
{
	volatile uint32_t *data = (volatile uint32_t *)((vm_offset_t)hfi + HFI_QUEUE_AT(1));

	for (unsigned i = 0; i < count; i++) {
		data[hfi->queue[1].write % HFI_QUEUE_WORDS] = words[i];
		hfi->queue[1].write = (hfi->queue[1].write + 1) % HFI_QUEUE_WORDS;
	}
	if (!adreno_is_a630()) {
		hfi->queue[1].write = (hfi->queue[1].write + 3) / 4 * 4 % HFI_QUEUE_WORDS;
	}
}

/* an answer of two words has no verdict: it is not a yes; one of three with a 0 in its third is */
static void
short_answer_messages(void)
{
	uint32_t verdict = 0, two[2] = { HFI_ANSWER << 16 | 2 << 8 | HFI_PERF_TABLE, 5u << 20 },
	         three[3] = { HFI_ANSWER << 16 | 3 << 8 | HFI_PERF_TABLE, 6u << 20, 0 };
	bool answered;

	answer(two, 2);
	answered = hfi_receive(1, 5, &verdict);
	CHECK(!(answered && verdict == 0), "an answer of two words is not taken for a yes (answered %d, verdict %#x)", answered,
	    verdict);
	CHECK(hfi->queue[1].read == hfi->queue[1].write, "it is read past");
	verdict = ~0u;
	answer(three, 3);
	CHECK(hfi_receive(1, 6, &verdict) && verdict == 0, "one of three words with a 0 is (verdict %#x)", verdict);
}

static void
short_answer(void)
{
	queues();
	short_answer_messages();
}

static void
short_answer_a630(void)
{
	queues();
	adreno_of_board.chip_id = 0x06030001;
	CHECK(adreno_is_a630(), "the SDM845's 6.3.0.1 selects legacy HFI");
	short_answer_messages();
}

static void
beryllium_speed(void)
{
	struct adreno_board_profile p = { .board = "beryllium", .speed_count = 6, .default_speed = 5,
	    .speeds = { [4] = { 596000, 320 } } };
	for (unsigned n = 0; n <= 6; n++) {
		CHECK(adreno_operating_speed(&p, n) == 4, "POCO only requests 596 MHz");
	}
	CHECK(adreno_operating_speed(&p, ~0u) == 4, "invalid override ignored");
	p.speed_count = 4;
	CHECK(!adreno_operating_speed(&p, 1), "missing corner refused");
	p.speed_count = 6;
	p.speeds[4].level = 192;
	CHECK(!adreno_operating_speed(&p, 4), "wrong supply level refused");
	p.speeds[4] = (struct adreno_speed){ 710000, 320 };
	CHECK(!adreno_operating_speed(&p, 4), "wrong frequency refused");
	p.board = "phone-video";
	CHECK(adreno_operating_speed(&p, 2) == 2 && adreno_operating_speed(&p, 0) == 5,
	    "other boards retain override and default");
}

static unsigned legacy_polls;
static bool legacy_stale, legacy_silent, legacy_no_halt, legacy_no_sleep;

static void
legacy_event(vm_offset_t a, bool write, uint32_t v)
{
	uint32_t *irq = reg(GMU + GMU_GMU2HOST_INTR_INFO);
	if (!write) {
		if (a == GMU + GMU_GMU2HOST_INTR_INFO && hfi->queue[0].write && ++legacy_polls == 4) {
			uint32_t ack[] = { 0x2037e, *(volatile uint32_t *)((vm_offset_t)hfi + 4096), 0 };
			answer(ack, 3);
			*irq |= 1;
		}
		return;
	}
	if (a == GMU + GMU_GMU2HOST_INTR_CLR && !legacy_stale) *irq &= ~v;
	if (a == GMU + GMU_HOST2GMU_INTR_SET && v == (1u << 22) && !legacy_silent) {
		*irq |= 1u << 30;
		if (!legacy_no_sleep) *reg(GMU + GMU_RPMH_POWER_STATE) = 15;
	}
	if (a == gpu.base + GPU_WORD(0x3080) && !legacy_no_halt) *reg(gpu.base + GPU_WORD(0x3081)) = v;
	if (a == GMU + GMU_GX_SPTPRAC_POWER_CONTROL && v == 0x778001) *reg(GMU + GMU_SPTPRAC_PWR_CLK_STATUS) = 4;
}

static void
legacy_setup(void)
{
	poco_hfi_v1 = true;
	queues();
	adreno_of_board.chip_id = 0x06030001;
	need(&gmu); need(&gpucc); need(&gpu);
	post_mortem_done = true;
	*reg(GMU + GMU_CM3_FW_INIT_RESULT) = 0xbabeface;
	*reg(GPUCC + GPUCC_GX_GDSCR) = GDSC_POWER_ON;
	*reg(GMU + GMU_SPTPRAC_PWR_CLK_STATUS) = 0x28;
	mmio_event = legacy_event;
}

static void
legacy_delayed(void)
{
	legacy_setup();
	uint32_t msg = 0;
	CHECK(hfi_send("delayed", HFI_TEST, &msg, 1) && legacy_polls == 4, "delayed answer despite success mask");
	*reg(GMU + GMU_GMU2HOST_INTR_INFO) = GMU_CM3_FAULT;
	/* One poll, then the failure diagnostic reads interrupt status again. */
	CHECK(!hfi_send("fault", HFI_TEST, &msg, 1) && legacy_polls == 6, "stop on CM3 fault (%u reads)", legacy_polls);
}

static void
legacy_handshake(void)
{
	legacy_setup();
	uint32_t *irq = reg(GMU + GMU_GMU2HOST_INTR_INFO);
	*irq = 1u << 30;
	legacy_stale = true;
	CHECK(!poco_oob(22,30), "stuck acknowledgement");
	legacy_stale = false;
	*irq |= GMU_CM3_FAULT;
	CHECK(!poco_oob(22,30) && written(GMU + GMU_HOST2GMU_INTR_SET, 1u << 22, 0) < 0, "fault prevents request");
	*irq = 1u << 30;
	CHECK(poco_oob(22,30) && !*irq, "clear stale then fresh ack");
	poco_boot_oob = poco_gpu_oob = true;
	unsigned start = write_count;
	poco_release_startup();
	poco_release_startup();
	CHECK(write_count == start+2 && written(GMU + GMU_HOST2GMU_INTR_SET, 1u << 24, start) == (int)start &&
	    written(GMU + GMU_HOST2GMU_INTR_SET, 1u << 30, start) == (int)start+1, "release in order once");
}

static void
legacy_shutdown(void)
{
	legacy_setup();
	*reg(gpu.base + CP_RB_RPTR) = ring_at + 1;
	CHECK(!poco_slumber() && write_count == 0, "busy ring untouched");
	*reg(gpu.base + CP_RB_RPTR) = ring_at;
	legacy_no_halt = true;
	CHECK(!poco_slumber() && write_count == 2 && !*reg(gpu.base + GPU_WORD(0x3080)), "failed halt unwound");
	legacy_no_halt = false;
	unsigned start = write_count;
	CHECK(poco_slumber(), "idle core shuts down");
	int halt = written(gpu.base + GPU_WORD(0x3080), 15, start);
	int stop = written(GMU + GMU_POWER_COUNTER_ENABLE, 0, start);
	int down = written(GMU + GMU_GX_SPTPRAC_POWER_CONTROL, 0x778001, start);
	int req = written(GMU + GMU_HOST2GMU_INTR_SET, 1u << 22, start);
	int release = written(GMU + GMU_HOST2GMU_INTR_SET, 1u << 30, start);
	CHECK(halt >= 0 && halt < stop && stop < down && down < req && req < release &&
	    written(GMU + GMU_AO_AHB_FENCE_CTRL, 0, start) > release, "shutdown sequence");
}

static void
legacy_timeout(void)
{
	legacy_setup();
	legacy_silent = true;
	CHECK(!poco_slumber() && written(GMU + GMU_HOST2GMU_INTR_SET, 1u << 30, 0) >= 0, "timeout releases request");
	*reg(GMU + GMU_SPTPRAC_PWR_CLK_STATUS) = 0x28;
	legacy_silent = false;
	legacy_no_sleep = true;
	CHECK(!poco_slumber(), "ack without state change insufficient");
}

static void
legacy_perf_words(void)
{
	/* SDM845 OPPs in Hz, independently of the kernel's kHz profile. The
	 * rail tables are from beryllium cold boot, including the duplicate 16. */
	static const uint32_t hz[] = { 0, 257000000, 342000000, 414000000, 596000000, 710000000 };
	static const uint16_t gfx[] = { 0, 16, 48, 64, 128, 192, 256, 320, 384, 416 };
	static const uint16_t mx[] = { 0, 16, 16, 256, 384 };
	static const uint32_t levels[] = { 0, 64, 128, 192, 320, 416 };
	struct hfi_perf_table v2 = { .gpu_levels = 6, .gmu_levels = GMU_SPEEDS };
	struct hfi_perf_table_v1 v1;
	uint32_t words[43];
	const uint32_t expected[43] = { 0, 6, 2, 0, 0, 0x400303, 257000, 0x800304, 342000,
	    0xc00305, 414000, 0x1400407, 596000, 0x1a00409, 710000, [37] = 0x300302, 200000 };
	for (unsigned i = 0; i < 6; i++) {
		v2.gpu[i].khz = hz[i] / 1000;
		v2.gpu[i].acd = ~0u;
		CHECK(rail_vote(levels[i], gfx, 10, mx, 5, &v2.gpu[i].vote), "GX rail %u", i);
	}
	v2.gmu[1].vote = 0x300302;
	v2.gmu[1].khz = GMU_LEVEL_MHZ * 1000;
	memset(&v1, 0xa5, sizeof(v1));
	CHECK(hfi_pack_perf_v1(&v1, &v2), "pack v1");
	memcpy(words, &v1, sizeof(words));
	for (unsigned i = 0; i < 43; i++) {
		CHECK(words[i] == expected[i], "wire word %u got %#x wanted %#x", i, words[i], expected[i]);
	}
	v2.gpu_levels = 17;
	CHECK(!hfi_pack_perf_v1(&v1, &v2), "too many GX levels");
	v2.gpu_levels = 6;
	v2.gmu_levels = 5;
	CHECK(!hfi_pack_perf_v1(&v1, &v2), "too many GMU levels");
	v2.gmu_levels = 1;
	CHECK(!hfi_pack_perf_v1(&v1, &v2), "no powered GMU level");
}

static void
counter_unavailable_a630(void)
{
	phone();
	adreno_of_board.chip_id = 0x06030001;
	gpu_kept = core_is_on = true;
	clock_runs[GPUCC_DEBUG_GX_GFX3D] = true;
	CHECK(hakios_adreno_core_mhz() == 192, "the live model measures ten cycles per 19.2 MHz tick");
	counter_stuck = true;
	CHECK(measure_clocks() && a630_counter_unavailable, "A630 tolerates and remembers the failed crystal probe");
	counter_stuck = false;
	unsigned before = write_count;
	CHECK(hakios_adreno_core_mhz() == 0 && write_count == before,
	    "thermal polling skips even a now responsive counter without touching either debug mux");
}

static _Alignas(4096) uint32_t timing_ring[RING_WORDS];
static _Alignas(4096) uint8_t timing_page[4096];

static void
cp_ring_time(void)
{
	/* Type 7 REG_TO_MEM, three payload words, 64-bit reads. Use the last slot after a lap. */
	const uint32_t stamp = CORE_SCRATCH_ADDRESS + GPU_TIMES_AT + 16 * (GPU_TIMES - 1);
	const uint32_t cycles = CORE_SCRATCH_ADDRESS + GPU_CYCLES_AT + 16 * (GPU_TIMES - 1);
	const uint32_t expected[] = {
		0x703e8003, 0x40080400, cycles, 0, 0x703e8003, 0x40080980, stamp, 0,
		0x703e8003, 0x40080400, cycles + 8, 0, 0x703e8003, 0x40080980, stamp + 8, 0,
	};
	core_ring.memory = (vm_offset_t)timing_ring;
	for (unsigned mode = 0; mode < 2; mode++) {
		gpu_cp_cycles = mode;
		ring_at = 0;
		memset(timing_ring, 0xff, sizeof(expected));
		for (unsigned end = 0; end < 2; end++) {
			unsigned at = ring_at, words = mode ? 8 : 4;
			ring_time(2 * GPU_TIMES - 1, end);
			CHECK(ring_at == at + words && !memcmp(timing_ring + at, expected + 8 * end + (mode ? 0 : 4),
			    words * sizeof(uint32_t)), "mode %u end %u: only requested counters, in order, at their own offsets", mode, end);
		}
	}
}

static void
cp_ring_capacity(void)
{
	static uint64_t addresses[RING_WORDS / 4];
	static uint32_t words[RING_WORDS / 4];
	phone();
	need(&gpu);
	need(&gmu);
	core_ring.memory = (vm_offset_t)timing_ring;
	core_scratch.memory = (vm_offset_t)timing_page;
	gpu_kept = true;
	for (unsigned i = 0; i < RING_WORDS / 4; i++) {
		addresses[i] = CORE_TARGET_ADDRESS + 4 * i;
		words[i] = 1;
	}
	for (unsigned mode = 0; mode < 2; mode++) {
		/* The two extra snapshots displace two four-word indirect buffers. */
		unsigned limit = (RING_WORDS - 1 - 26) / 4 - 2 * mode;
		gpu_cp_cycles = mode;
		*reg(gpu.base + CP_RB_RPTR) = ring_sent; /* the previous submission has drained */
		unsigned before = ring_sent, writes_before = write_count;
		CHECK(!hakios_gpu_submit(addresses, words, limit + 1) && gpu_fence == mode && ring_at == before &&
		    write_count == writes_before, "mode %u: one extra buffer refused before publishing anything", mode);
		CHECK(hakios_gpu_submit(addresses, words, limit) == mode + 1, "mode %u: largest submission fits", mode);
		unsigned used = (ring_sent + RING_WORDS - before) % RING_WORDS;
		CHECK(used == 4 * limit + 20 + 8 * mode && ring_sent == ring_at && *reg(gpu.base + CP_RB_WPTR) == ring_sent,
		    "mode %u: published %u words including both timestamps and fence", mode, used);
	}
}

/* Populate the two pairs independently of the completion fence, as the core does. */
static void
timing_sample(uint32_t fence, uint64_t ticks, uint64_t cycles)
{
	unsigned offset = 16 * (fence % GPU_TIMES);
	const uint64_t start = 0xffffffffull; /* exercise both high words even for a 1 ms job */
	uint64_t times[] = { start, start + ticks }, counts[] = { start, start + cycles };
	memcpy(timing_page + GPU_TIMES_AT + offset, times, sizeof(times));
	memcpy(timing_page + GPU_CYCLES_AT + offset, counts, sizeof(counts));
}

static void
complete_through(uint32_t done)
{
	core_scratch.memory = (vm_offset_t)timing_page;
	memcpy(timing_page + GPU_FENCE_AT, &done, sizeof(done));
	gpu_times();
}

static void
cp_stale_slot(void)
{
	gpu_cp_cycles = true;
	gpu_fence = GPU_TIMES + 1;
	timing_sample(gpu_fence, 19200, 596000); /* already overwriting fence 1, but not yet signalled */
	timing_sample(2, 38400, 1192000);
	complete_through(1);
	CHECK(gpu_rate.rejected == 1 && !gpu_rate.samples && !gpu_rate.cycles && !gpu_rate.ticks,
	    "a plausible pair one full lap behind the submitted fence cannot be trusted");
	complete_through(2);
	CHECK(gpu_rate.samples == 1 && gpu_rate.cycles == 1192000 && gpu_rate.ticks == 38400 && gpu_rate.rejected == 1,
	    "the adjacent slot is still owned by its completed fence");
}

static void
cp_bad_samples(void)
{
	gpu_cp_cycles = true;
	gpu_fence = 5;
	timing_sample(1, 0, 596000);           /* no elapsed time */
	timing_sample(2, 19200001, 596000);   /* over one second */
	timing_sample(3, 19200, 0);           /* stalled */
	timing_sample(4, 19200, UINT64_MAX);  /* last count one below first */
	timing_sample(5, 19200, 768001);      /* one cycle above 768 MHz */
	complete_through(5);
	CHECK(gpu_rate.rejected == 5 && !gpu_rate.short_jobs && !gpu_rate.samples && !gpu_rate.cycles && !gpu_rate.ticks,
	    "bad time, reset, stall and impossible rate contribute nothing to the rate");
	CHECK(gpu_timed_count == 4 && gpu_timed_by[4] == 3 && gpu_timed_by[6] == 1,
	    "positive always-on intervals still count as work");
}

static void
cp_gaps(void)
{
	gpu_fence = 8;
	gpu_sample_gap(1, 100, 200);
	gpu_sample_gap(2, 153800, 154000);
	gpu_sample_gap(3, 461201, 462000);
	gpu_sample_gap(4, 2190000, 2190100);
	CHECK(gpu_gaps.count == 2 && gpu_gaps.ticks == 460801 && gpu_gaps.worst == 307201 &&
	    gpu_gaps.over8 == 1 && gpu_gaps.over16 == 1 && gpu_gaps.pauses == 1, "pause and strict gap boundaries");
	gpu_sample_gap(5, 1, 50);
	gpu_sample_gap(6, 200, 200);
	gpu_sample_gap(7, 400, 500);
	gpu_fence = 8 + GPU_TIMES;
	gpu_sample_gap(8, 800, 900);
	CHECK(gpu_gaps.count == 2 && !gpu_prev_end, "never bridge reset, invalid or reused samples");
}

static void
cp_worked(void)
{
	uint64_t us;
	uint32_t n, by[7];
	core_khz = 596000;
	gpu_fence = 5;
	timing_sample(1, 19200, 596000);
	complete_through(1);
	hakios_gpu_worked(&us, &n, by);
	CHECK(us == 1000 && n == 1 && by[4] == 1 && !gpu_rate.samples && !logged("gpu_cp:"),
	    "with CP sampling off only ordinary work is returned");
	gpu_cp_cycles = true;
	timing_sample(2, 19199, 595969);
	timing_sample(3, 19200, 596000);
	timing_sample(4, 19200, 0);
	timing_sample(5, 38400, 1192000);
	complete_through(4);
	CHECK(gpu_rate.samples == 1 && gpu_rate.cycles == 596000 && gpu_rate.ticks == 19200 &&
	    gpu_rate.short_jobs == 1 && gpu_rate.rejected == 1, "1 ms is eligible; fence 5 is not complete yet");
	uint32_t done = 5;
	memcpy(timing_page + GPU_FENCE_AT, &done, sizeof(done));
	hakios_gpu_worked(&us, &n, by);
	CHECK(us == 4999 && n == 4 && by[3] == 1 && by[4] == 2 && by[5] == 1, "all four jobs count exactly once");
	CHECK(logged("gpu_cp: samples 2 cycles 1788000 ticks 57600 short 1 rejected 1 requested_khz 596000"),
	    "two 596 MHz samples across both polls: %s", log_text);
	CHECK(!gpu_rate.samples && !gpu_rate.cycles && !gpu_rate.ticks && !gpu_rate.short_jobs && !gpu_rate.rejected,
	    "reporting clears every CP accumulator");
	hakios_gpu_worked(&us, &n, by);
	CHECK(!us && !n && !memcmp(by, (uint32_t[7]){0}, sizeof(by)) &&
	    logged("gpu_cp: samples 0 cycles 0 ticks 0 short 0 rejected 0 requested_khz 596000"),
	    "an unchanged fence produces an empty next interval");
}

static void
gpu_family_and_firmware(void)
{
	char name[32];

	phone();
	CHECK(!adreno_is_a630() && strcmp(adreno_fw("gmu.bin", name, sizeof(name)), "a660_gmu.bin") == 0,
	    "6.3.5.0 selects the A660-family firmware and register layout");
	for (unsigned patch = 0; patch < 4; patch++) {
		adreno_of_board.chip_id = 0x06030000 | patch;
		CHECK(adreno_is_a630() && strcmp(adreno_fw("gmu.bin", name, sizeof(name)), "a630_gmu.bin") == 0,
		    "6.3.0.%u selects the A630 firmware and register layout", patch);
	}
	adreno_of_board.chip_id = 0x06060001;
	CHECK(!adreno_is_a630(), "6.6.0.1 remains on the A660 path");
}

/* the GMU's report of an error: its text goes into the log without what is not a printable character */
static void
error_text(void)
{
	volatile uint32_t *data;
	uint32_t ignored = 0, message[8] = { HFI_ERROR | 8 << 8, 7u << 16 | 3 };

	queues();
	memcpy(&message[2], "\x1b[2Jbad\n\xff\x7fok", 13);
	data = (volatile uint32_t *)((vm_offset_t)hfi + HFI_QUEUE_AT(2));
	for (unsigned i = 0; i < 8; i++) {
		data[i] = message[i];
	}
	hfi->queue[2].write = 8;
	hfi_receive(2, ~0u, &ignored);
	CHECK(logged("THE GMU REPORTS AN ERROR: 7, 3, \"?[2Jbad???ok\""), "said, filtered: %s", log_text);
	CHECK(strchr(log_text, 0x1b) == NULL && strchr(log_text, 0x7f) == NULL && strchr(log_text, (char)0xff) == NULL,
	    "no escape, DEL or byte above 0x7e in the log");
}

/* a zap shader's header file of three bytes: refused, and no byte past its end is read (the sanitizers say so) */
static void
zap_header_short(void)
{
	uint8_t *file = malloc(3);
	uint64_t phys = 0;

	phone();
	memcpy(file, "\177EL", 3);
	image_data = file;
	image_size = 3;
	CHECK(!zap_header(&phys), "refused");
	CHECK(logged("that is not such a header"), "and said: %s", log_text);
	free(file);
}

/* display_probe=1 on an interface whose frame counter never holds still between two reads: it gives up, and does not hang */
static void
display_probe_bounded(void)
{
	phone();
	CHECK(display_layout_known(), "the test's phone has a display");
	*reg(GCC + GCC_DISP_AHB_CBCR) = CBCR_ENABLE;
	*reg(DISPCC + DISPCC_MDSS_CORE_GDSCR) = GDSC_POWER_ON;
	*reg(DISPCC + DISPCC_MDSS_AHB_CBCR) = CBCR_ENABLE;
	frames_run = true;
	display_probe();
	CHECK(frame_reads < 1000, "the frame counter was read %u times", frame_reads);
	CHECK(logged("the interface's counters"), "and the probe got to its end: %s", log_text);
}

/* FAULTS is consumed by Metal to distinguish reset-abandoned work from executed work. */
static void
recovery_generation(void)
{
	uint64_t value = ~0ull;

	phone();
	CHECK(hakios_gpu_parameter(0x09, &value) && value == 0, "no completed recovery yet");
	CHECK(!hakios_gpu_recover(), "recovery without ownership is refused");
	gpu_kept = true;
	gpu_recover = 0;
	CHECK(!hakios_gpu_recover(), "recovery stays opt-in");
	gpu_recoveries = 3; /* attempts, including unsuccessful ones, are not completed resets */
	CHECK(hakios_gpu_parameter(0x09, &value) && value == 0, "failed attempts must not authorize buffer reuse");
	gpu_reset_generation = 1;
	CHECK(hakios_gpu_parameter(0x09, &value) && value == 1, "completed reset must be visible to Metal");
	gpu_reset_generation = 2;
	CHECK(hakios_gpu_parameter(0x09, &value) && value == 2, "generation advances for each completed reset");
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "recovery_generation", recovery_generation },
		{ "quiesce_second_stream", quiesce_second_stream }, { "map_fails_between_levels", map_fails_between_levels },
		{ "unmap_makes_no_tables", unmap_makes_no_tables }, { "unmapped_tables_are_dropped", unmapped_tables_are_dropped },
		{ "blocks_given_back_in_any_order", blocks_given_back_in_any_order },
		{ "table_list_grows", table_list_grows }, { "table_growth_can_fail", table_growth_can_fail },
		{ "table_reuse_waits_for_tlb", table_reuse_waits_for_tlb },
		{ "address_guards_and_bad_ranges", address_guards_and_bad_ranges },
		{ "free_list_growth_can_fail", free_list_growth_can_fail },
		{ "stale_stop_measures_ahb", stale_stop_measures_ahb },
		{ "stale_stop_without_ahb", stale_stop_without_ahb }, { "stop_after_cx", stop_after_cx },
		{ "stop_as_asked_keeps_cx", stop_as_asked_keeps_cx },
		{ "stop_with_cx_not_ours", stop_with_cx_not_ours }, { "short_answer", short_answer }, { "error_text", error_text },
		{ "short_answer_a630", short_answer_a630 }, { "gpu_family_and_firmware", gpu_family_and_firmware },
		{ "beryllium_speed", beryllium_speed }, { "legacy_perf_words", legacy_perf_words },
		{ "legacy_delayed", legacy_delayed }, { "legacy_handshake", legacy_handshake },
		{ "legacy_shutdown", legacy_shutdown }, { "legacy_timeout", legacy_timeout },
		{ "counter_unavailable_a630", counter_unavailable_a630 },
		{ "cp_ring_time", cp_ring_time }, { "cp_ring_capacity", cp_ring_capacity },
		{ "cp_stale_slot", cp_stale_slot }, { "cp_bad_samples", cp_bad_samples }, { "cp_worked", cp_worked },
		{ "cp_gaps", cp_gaps },
		{ "zap_header_short", zap_header_short }, { "display_probe_bounded", display_probe_bounded },
	};

	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			if (freopen("/dev/null", "w", stdout) == NULL) {
				return 2;
			}
			scenarios[i].run();
			fprintf(stderr, "%-24s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
