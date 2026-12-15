/*
 * How the kernel's own UFS driver reads (drivers/board/ufshc.c, ufshc_read()), against a model of the
 * controller: its registers memory of the test's own, and a thread that, when slot 0's doorbell bit is
 * set, does what the command in the slot says -- a READ(10) of a unit of made-up bytes, into the buffers
 * its PRD table names -- answers in the slot's response, and clears the bit, at once or a while later.
 * One slot only: the registers are memory here, and a doorbell written with one slot's bit would read as
 * every other slot done. What is tested: the bytes asked for and no others, a bufferful a command, the
 * doorbell rung only while this kernel's list is the one in and running, an answer that is not good taken
 * as an error, and a slow controller waited for by the poller.
 *
 *   ufs_native_read_test SCENARIO
 */
#include <stdarg.h>
#include <unistd.h>

#include "fakekernel.h"

static int probe_allocate(void *, vm_offset_t *, vm_size_t, vm_offset_t, int, int, int, int);
static void probe_release(void *, vm_offset_t, vm_size_t);
static kern_return_t probe_thread(thread_continue_t, void *, thread_t *);

/* what the driver says, kept where logged() looks */
void loader_log_putc(char c);

static void
said(const char *format, ...)
{
	char line[768];
	va_list arguments;

	va_start(arguments, format);
	vsnprintf(line, sizeof(line), format, arguments);
	va_end(arguments);
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
}

#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wformat"
#define printf said
#define HAKIOS_MMIO_TEST 1
#define kmem_alloc_contig probe_allocate
#define kmem_free probe_release
#define kernel_thread_start probe_thread
#include "board/ufshc.c"
#undef printf
#undef kmem_alloc_contig
#undef kmem_free
#undef kernel_thread_start

static vm_offset_t mapped_controller;
vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size __unused) { return mapped_controller ? mapped_controller : phys_addr; }
vm_offset_t ml_io_map_unmappable(vm_offset_t p, vm_size_t s __unused, unsigned int f __unused) { return p; }
uint64_t kvtophys(vm_offset_t va) { return va; }
boolean_t pmap_valid_address(uint64_t addr __unused) { return TRUE; }
void FlushPoC_DcacheRegion(vm_offset_t va __unused, size_t length __unused) { }
boolean_t ml_set_interrupts_enabled(boolean_t enable __unused) { return FALSE; }
unsigned int cpu_broadcast_xcall(uint32_t *s __unused, boolean_t x __unused, void (*f)(void *) __unused, void *p __unused) { return 0; }

extern char log_text[];
static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

/* Actual ufshc_probe allocation/thread failures, without starting a real poller in probe-only tests. */
static bool probing, refuse_poller;
static unsigned probe_allocations, probe_frees, probe_fail_at, probe_pollers;
static struct { vm_offset_t address; vm_size_t size; } probe_memory[SLOTS + 1];
static int
probe_allocate(void *map, vm_offset_t *address, vm_size_t size, vm_offset_t mask, int max, int pmask, int flags, int tag)
{
	if (!probing) { return kmem_alloc_contig(map, address, size, mask, max, pmask, flags, tag); }
	unsigned i = probe_allocations++;
	CHECK(i < SLOTS + 1, "bounded probe allocations");
	if (probe_allocations == probe_fail_at || i >= SLOTS + 1) { return KERN_FAILURE; }
	int error = kmem_alloc_contig(map, address, size, mask, max, pmask, flags, tag);
	if (error == KERN_SUCCESS) { probe_memory[i].address = *address; probe_memory[i].size = size; }
	return error;
}
static void
probe_release(void *map, vm_offset_t address, vm_size_t size)
{
	if (!probing) { kmem_free(map, address, size); return; }
	for (unsigned i = 0; i < SLOTS + 1; i++) {
		if (probe_memory[i].address == address && address != 0) {
			CHECK(size == probe_memory[i].size, "probe frees exact allocation size");
			probe_memory[i].address = 0;
			probe_frees++;
			kmem_free(map, address, size);
			return;
		}
	}
	CHECK(false, "unknown or duplicate probe free");
}
static kern_return_t
probe_thread(thread_continue_t fn, void *arg, thread_t *thread)
{
	if (!probing) { return kernel_thread_start(fn, arg, thread); }
	probe_pollers++;
	CHECK(fn == hc_poller && arg == NULL, "controller starts only its completion poller");
	if (refuse_poller) { return KERN_FAILURE; }
	fake_threads_started++;
	*thread = (thread_t)(uintptr_t)0x7e57;
	return KERN_SUCCESS;
}

/* ---- the controller ------------------------------------------------------------------------------------- */

#define LIST_PA         0x8a000000u
#define BUFFER          (16 * BLOCK)            /* a slot's buffer: sixteen blocks a command */
#define MOST            8                       /* slots this test gives the driver at most */

static volatile uint32_t registers[UFSHC_SIZE / 4];
static uint32_t utrd[MOST][8], ucd[MOST][(UCD_PRDT + 16 * 8) / 4];
static uint8_t data[MOST][BUFFER];
static volatile uint32_t take_back;
static volatile unsigned commands, delay_us, doorbells;
static volatile bool backwards;                 /* the commands waiting done the last rung first */
static volatile bool held;                      /* the controller does nothing (another's command in a slot, say) */
static volatile bool run_sticks;                /* the list does not stop when told to */
static volatile bool list_ignored;              /* the controller keeps the list it has, whatever is written */
static volatile uint8_t ocs_given;              /* the OCS the controller gives a command (0: success) */
static volatile unsigned clears;                /* writes to UTRLCLR */
static volatile uint8_t answer_status;          /* the SCSI status the unit answers with (0: good) */
static volatile uint32_t residual_given;         /* bytes the unit says it did not move (its response's residual, underflow) */
static struct { uint8_t lun, slot, op; uint32_t lba, blocks; } asked[64];
static uint64_t capacity_last = 30719999;
static uint32_t capacity_block = 4096;
static unsigned capacity_attentions;
static uint8_t capacity_sense_size = 18, capacity_sense_code = 0x70, capacity_sense_key = 0x06;
static int capacity_segment = -1;
static uint8_t capacity_ehs;
static unsigned capacity_bad_header;
static uint8_t capacity_bad_op = 0x25;

#define REG(r)          registers[(r) / 4]

/* the registers as the controller has them: a write to the doorbell rings the slots whose bits are set in it, and no others */
uint32_t
hakios_test_rd(vm_offset_t address)
{
	return __atomic_load_n(&registers[(address - hc) / 4], __ATOMIC_ACQUIRE);
}

void
hakios_test_wr(vm_offset_t address, uint32_t value)
{
	switch (address - hc) {
	case UFSHC_UTRLDBR:
		doorbells++;
		__atomic_or_fetch(&REG(UFSHC_UTRLDBR), value, __ATOMIC_RELEASE);
		return;
	case UFSHC_UTRLCLR:                     /* a slot whose bit is written 0 is cleared */
		clears++;
		__atomic_and_fetch(&REG(UFSHC_UTRLDBR), value, __ATOMIC_RELEASE);
		return;
	case UFSHC_UTRLCNR:                     /* written with ones: those notifications taken */
		__atomic_and_fetch(&REG(UFSHC_UTRLCNR), ~value, __ATOMIC_RELEASE);
		return;
	case UFSHC_UTRLRSR:
		if (value == 0 && run_sticks) {
			return;
		}
		break;
	case UFSHC_UTRLBA:
	case UFSHC_UTRLBAU:
		if (list_ignored) {
			return;
		}
		break;
	}
	__atomic_store_n(&registers[(address - hc) / 4], value, __ATOMIC_RELEASE);
}

/* the made-up bytes of a unit, by their place in it */
static uint8_t
made_up(uint8_t lun, uint64_t at)
{
	return (uint8_t)(at * 7 + at / BLOCK + lun * 31);
}

/* the command in a slot done: its READ(10) into the buffers its PRD table names, its answer in its response */
static void
do_slot(unsigned slot)
{
	const uint8_t *u = (const uint8_t *)ucd[slot];
	uint8_t *r = (uint8_t *)ucd[slot] + UCD_RESPONSE;
	uint32_t lba = (uint32_t)u[18] << 24 | u[19] << 16 | u[20] << 8 | u[21], blocks = (uint32_t)u[23] << 8 | u[24];
	uint32_t entries = utrd[slot][7] & 0xffff;
	uint64_t at = (uint64_t)lba * BLOCK;
	uint32_t capacity_at = 0;

	if (commands < 64) {
		asked[commands].lun = u[2];
		asked[commands].slot = (uint8_t)slot;
		asked[commands].op = u[16];
		asked[commands].lba = lba;
		asked[commands].blocks = blocks;
	}
	commands++;
	for (uint32_t n = 0; n < entries; n++) {
		const uint32_t *prd = ucd[slot] + (UCD_PRDT + 16 * n) / 4;
		uint8_t *to = (uint8_t *)(uintptr_t)((uint64_t)prd[1] << 32 | prd[0]);

		for (uint32_t i = 0; i <= prd[3]; i++) {
			if (u[16] == 0x2a) {
				/* WRITE: consume DMA bytes, never overwrite the source buffer. */
				continue;
			} else if (u[16] == 0x25 || u[16] == 0x9e) {
				uint32_t pos = capacity_at++, width = u[16] == 0x25 ? 4 : 8;
				uint64_t last = u[16] == 0x25 && capacity_last >= UINT32_MAX ? UINT32_MAX : capacity_last;

				to[i] = pos < width ? (uint8_t)(last >> (8 * (width - 1 - pos))) :
				    pos < width + 4 ? (uint8_t)(capacity_block >> (8 * (width + 3 - pos))) : 0;
			} else {
				to[i] = made_up(u[2], at++);
			}
		}
	}
	memset(r, 0, 64);
	r[0] = UPIU_RESPONSE;
	r[2] = u[2];
	r[3] = u[3];
	r[7] = answer_status;
	if ((u[16] == 0x25 || u[16] == 0x9e) && capacity_attentions != 0) {
		unsigned segment = capacity_segment < 0 ? capacity_sense_size + 2u : (unsigned)capacity_segment;

		capacity_attentions--;
		r[7] = 0x02;
		r[8] = capacity_ehs;
		r[10] = (uint8_t)(segment >> 8);
		r[11] = (uint8_t)segment;
		r[33] = capacity_sense_size;
		r[34] = capacity_sense_code;
		r[36] = capacity_sense_key;
	}
	if (u[16] == capacity_bad_op && capacity_bad_header) {
		switch (capacity_bad_header) {
		case 1: r[8] = 1; break;              /* EHS */
		case 2: r[11] = 33; break;            /* segment larger than cached response */
		case 3: r[11] = 1; break;             /* cannot contain the sense length */
		case 4: r[11] = 5; r[33] = 18; break; /* sense exceeds segment */
		case 5: r[11] = 32; r[33] = 30; break;/* sense exceeds UFS fixed sense bound */
		case 6: r[0] |= 0x80; break;          /* reserved transaction bits */
		case 7: r[2] ^= 1; break;             /* wrong LUN */
		case 8: r[33] = 3; break;             /* sense with no segment */
		case 9: r[3] ^= 1; break;             /* wrong task tag */
		case 10: r[6] = 1; break;             /* response code */
		}
	}
	if (residual_given != 0) {
		r[1] = 0x20;                    /* (underflow) */
		r[12] = (uint8_t)(residual_given >> 24);
		r[13] = (uint8_t)(residual_given >> 16);
		r[14] = (uint8_t)(residual_given >> 8);
		r[15] = (uint8_t)residual_given;
	}
	utrd[slot][2] = ocs_given;
}

static void *
controller(void *unused __unused)
{
	for (;;) {
		uint32_t db;
		unsigned slot;

		/* (held looked at before the doorbell and after it: a scenario holds the controller before it rings for it, and
		 * lets go once the doorbell is as it wants it) */
		if (__atomic_load_n(&held, __ATOMIC_ACQUIRE) || (db = __atomic_load_n(&REG(UFSHC_UTRLDBR), __ATOMIC_ACQUIRE)) == 0 ||
		    __atomic_load_n(&held, __ATOMIC_ACQUIRE)) {
			usleep(5);
			continue;
		}
		if (delay_us != 0) {
			usleep(delay_us);       /* (more may be rung meanwhile) */
			db = __atomic_load_n(&REG(UFSHC_UTRLDBR), __ATOMIC_ACQUIRE);
		}
		slot = backwards ? 31 - (unsigned)__builtin_clz(db) : (unsigned)__builtin_ctz(db);
		do_slot(slot);
		__atomic_and_fetch(&REG(UFSHC_UTRLDBR), ~(1u << slot), __ATOMIC_RELEASE);
	}
	return NULL;
}

/* the driver as switch_in leaves it, its list in and running, with SLOTS slots; the controller and the poller started */
static bool threads_started;

/* the controller held: from here on it does nothing, whatever is rung */
static void
hold(void)
{
	__atomic_store_n(&held, true, __ATOMIC_SEQ_CST);
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
}

/* ... and let go of: what the scenario set in the registers before is what the controller sees after */
static void
let_go(void)
{
	__atomic_store_n(&held, false, __ATOMIC_RELEASE);
}

static void
in_with(unsigned slots)
{
	pthread_t thread;
	thread_t poller;

	hc = (vm_offset_t)registers;
	REG(UFSHC_UTRLBA) = LIST_PA;
	REG(UFSHC_UTRLBAU) = 0;
	REG(UFSHC_UTRLRSR) = 1;
	hc_list_lo = LIST_PA;
	hc_list_hi = 0;
	hc_loader.take_back = &take_back;
	for (unsigned i = 0; i < slots; i++) {
		hc_slots[i] = (struct hc_slot){ .number = i, .utrd = utrd[i], .ucd = ucd[i], .ucd_pa = (uint64_t)(uintptr_t)ucd[i],
			                        .data = data[i], .data_pa = (uint64_t)(uintptr_t)data[i] };
	}
	hc_free = slots == 32 ? ~0u : (1u << slots) - 1;
	hc_slot_buffer = BUFFER;
	ufshc_set_luns(1u << 0 | 1u << 3);
	hc_usable = hc_in = hc_proven = true;
	if (!threads_started) {                 /* (once a process, however many times a scenario sets the driver up) */
		threads_started = true;
		pthread_create(&thread, NULL, controller, NULL);
		if (kernel_thread_start(hc_poller, NULL, &poller) == KERN_SUCCESS) {
			thread_deallocate(poller);
		}
	}
}

static void
in(void)
{
	in_with(1);
}

/* ---- the switches: UEFI's list and this kernel's ---------------------------------------------------------- */

#define UEFI_LO         0x9b000000u
#define UEFI_UCD_PA     0x9b100000ull

static uint32_t uefi_list[8], uefi_ucd[256];
static uint32_t list_in, switched_in, switched_out, cnr_at_switch;

/* the controller as UEFI leaves it, its own list in and running, its slot 0 holding a read; this kernel's list not in */
static void
uefi_has_it(void)
{
	struct hc_cmd c;

	in_with(2);
	hc_in = false;
	REG(UFSHC_UTRLBA) = UEFI_LO;
	REG(UFSHC_UTRLBAU) = 0;
	REG(UFSHC_UTRLRSR) = 1;
	REG(UFSHC_HCS) = HCS_UTRLRDY;
	REG(UFSHC_UTRLCNR) = 0x1;
	hc_make_read(&c, 0, 0, 1000, 8);
	memcpy(uefi_ucd, c.upiu, sizeof(c.upiu));
	uefi_list[0] = c.dw0;
	uefi_list[4] = (uint32_t)UEFI_UCD_PA;
	uefi_list[5] = (uint32_t)(UEFI_UCD_PA >> 32);
	hc_uefi_list = uefi_list;
	hc_uefi_map_pa = UEFI_UCD_PA;
	hc_uefi_map_size = sizeof(uefi_ucd);
	hc_uefi_map_va = (vm_offset_t)uefi_ucd;
	hc_loader.uefi_lo = UEFI_LO;
	hc_loader.uefi_hi = 0;
	hc_loader.list_in = &list_in;
	hc_loader.switched_in = &switched_in;
	hc_loader.switched_out = &switched_out;
	hc_loader.cnr_at_switch = &cnr_at_switch;
}

static bool
is_unit(uint8_t lun, uint64_t at, const uint8_t *bytes, uint64_t length)
{
	for (uint64_t i = 0; i < length; i++) {
		if (bytes[i] != made_up(lun, at + i)) {
			return false;
		}
	}
	return true;
}

/* ---- scenarios ------------------------------------------------------------------------------------------ */

/* part of a block, then two more: one command for the three blocks that hold them, the bytes asked for and no others */
static void
a_read(void)
{
	static uint8_t out[10002];

	in();
	memset(out, 0x5a, sizeof(out));
	int error = ufshc_read(3, 5 * BLOCK + 100, out + 1, 10000);

	CHECK(error == 0, "read: %d: %s", error, log_text);
	CHECK(is_unit(3, 5 * BLOCK + 100, out + 1, 10000), "the bytes of unit 3 from there");
	CHECK(out[0] == 0x5a && out[10001] == 0x5a, "and nothing either side");
	CHECK(commands == 1 && asked[0].lun == 3 && asked[0].lba == 5 && asked[0].blocks == 3, "one command: unit %u, block %u, %u blocks",
	    asked[0].lun, asked[0].lba, asked[0].blocks);
	CHECK(hc_requests == 1 && hc_bytes == 3 * BLOCK && hc_errors == 0, "counted: %llu, %llu bytes", (unsigned long long)hc_requests,
	    (unsigned long long)hc_bytes);
	CHECK(hc_free == 1 && hc_in_flight == 0, "the slot free again");
}

/* more than a bufferful: a command a bufferful, one after another, all of it there */
static void
a_long_read(void)
{
	static uint8_t out[40 * BLOCK];

	in();
	CHECK(ufshc_read(0, 7 * BLOCK, out, sizeof(out)) == 0, "read: %s", log_text);
	CHECK(is_unit(0, 7 * BLOCK, out, sizeof(out)), "all of it");
	CHECK(commands == 3 && asked[0].lba == 7 && asked[0].blocks == 16 && asked[1].lba == 23 && asked[1].blocks == 16 &&
	    asked[2].lba == 39 && asked[2].blocks == 8, "16, 16 and 8 blocks: %u commands", commands);
	CHECK(hc_most_in_flight == 1, "one in flight at a time with one slot: %llu", (unsigned long long)hc_most_in_flight);
}

/* the doorbell only while this kernel's list is the one in and running and the loader does not take it back */
static void
rung_only_while_in(void)
{
	static uint8_t out[BLOCK];
	static const char *const ways[] = { "another list's address", "another list's high half", "the list not running",
		                            "the loader taking it back", "a doorbell bit set already" };

	in();
	hold();
	for (unsigned i = 0; i < sizeof(ways) / sizeof(ways[0]); i++) {
		REG(UFSHC_UTRLBA) = i == 0 ? LIST_PA + 0x1000 : LIST_PA;
		REG(UFSHC_UTRLBAU) = i == 1 ? 1 : 0;
		REG(UFSHC_UTRLRSR) = i == 2 ? 0 : 1;
		take_back = i == 3;
		hc_slots[0].number = i == 4 ? 1 : 0;    /* (its bit, 2, set below: as if another kernel's command were there) */
		REG(UFSHC_UTRLDBR) = i == 4 ? 2 : 0;
		CHECK(ufshc_read(0, 0, out, sizeof(out)) == ENXIO && commands == 0, "%s: not rung (%u commands)", ways[i], commands);
		CHECK(hc_free == 1 && hc_in_flight == 0, "%s: the slot free again", ways[i]);
	}
	hc_slots[0].number = 0;
	REG(UFSHC_UTRLDBR) = 0;
	let_go();
	REG(UFSHC_UTRLBA) = LIST_PA;
	REG(UFSHC_UTRLBAU) = 0;
	REG(UFSHC_UTRLRSR) = 1;
	take_back = 0;
	CHECK(ufshc_read(0, 0, out, sizeof(out)) == 0 && commands == 1, "and rung when all is as it should be");
	hc_in = false;
	CHECK(ufshc_read(0, 0, out, sizeof(out)) == ENXIO && commands == 1, "nor once the list is out");
}

/* several slots: as many reads in flight as there are slots, done in whatever order, the bytes in theirs */
static void
reads_in_flight(void)
{
	static uint8_t out[10 * BUFFER + 100];
	bool used[MOST] = { false };
	unsigned slots_used = 0;

	in_with(4);
	backwards = true;                       /* (the last rung done first) */
	delay_us = 2000;
	CHECK(ufshc_read(0, 3 * BLOCK + 100, out, sizeof(out)) == 0, "read: %s", log_text);
	CHECK(is_unit(0, 3 * BLOCK + 100, out, sizeof(out)), "all of it, in its order");
	CHECK(commands == 11, "a bufferful a command: %u", commands);
	for (unsigned i = 0; i < commands && i < 64; i++) {
		slots_used += !used[asked[i].slot];
		used[asked[i].slot] = true;
	}
	CHECK(hc_most_in_flight == 4 && slots_used == 4, "four in flight at once, through the four slots: %llu, %u",
	    (unsigned long long)hc_most_in_flight, slots_used);
	CHECK(asked[0].lba > asked[3].lba || asked[1].lba > asked[2].lba, "and done out of order: %u %u %u %u", asked[0].lba,
	    asked[1].lba, asked[2].lba, asked[3].lba);
	CHECK(doorbells == commands, "each slot rung once, by its own bit: %u doorbells", doorbells);
	CHECK(hc_free == 0xf && hc_in_flight == 0 && hc_waiting == 0, "all free again: %#x", hc_free);
}

/* two readers at once, with fewer slots than both would take: each gets its own bytes */
static void *
reader(void *lun)
{
	static uint8_t out[2][6 * BUFFER];
	uintptr_t n = (uintptr_t)lun;

	return ufshc_read((uint8_t)(n ? 3 : 0), n * BUFFER + 512, out[n ? 1 : 0], sizeof(out[0])) == 0 &&
	       is_unit((uint8_t)(n ? 3 : 0), n * BUFFER + 512, out[n ? 1 : 0], sizeof(out[0])) ? (void *)1 : NULL;
}

static void
two_readers(void)
{
	pthread_t a, b;
	void *ok_a, *ok_b;

	in_with(3);
	delay_us = 500;
	pthread_create(&a, NULL, reader, (void *)0);
	pthread_create(&b, NULL, reader, (void *)1);
	pthread_join(a, &ok_a);
	pthread_join(b, &ok_b);
	CHECK(ok_a != NULL && ok_b != NULL, "both read what they asked for: %s", log_text);
	CHECK(hc_most_in_flight <= 3 && hc_free == 0x7 && hc_in_flight == 0, "never more than the slots: %llu",
	    (unsigned long long)hc_most_in_flight);
}

/* an answer that is not good: an error, counted, and nothing copied */
static void
a_bad_answer(void)
{
	static uint8_t out[BLOCK];

	in();
	answer_status = 0x02;                   /* CHECK CONDITION */
	memset(out, 0x5a, sizeof(out));
	CHECK(ufshc_read(0, 0, out, sizeof(out)) == EIO, "an error");
	CHECK(hc_errors == 1 && hc_requests == 0 && out[0] == 0x5a && out[BLOCK - 1] == 0x5a, "counted, nothing copied");
	CHECK(logged("ufs: native: slot 0 (LUN 0, blocks 0..0)"), "said: %s", log_text);
	CHECK(hc_free == 1, "the slot free again");
}

/* a controller slower than the spin: the waiter sleeps, the poller sees the slot done and wakes it */
static void
a_slow_controller(void)
{
	static uint8_t out[3 * BLOCK];

	in();
	delay_us = 3000;
	CHECK(ufshc_read(0, BLOCK, out, sizeof(out)) == 0 && is_unit(0, BLOCK, out, sizeof(out)), "read: %s", log_text);
	CHECK(hc_sleeps >= 1 && hc_poller_rounds >= 1, "slept, and the poller looked: %llu, %llu", (unsigned long long)hc_sleeps,
	    (unsigned long long)hc_poller_rounds);
	CHECK(hc_waiting == 0 && hc_done == 0, "nobody left waiting: %#x, %#x", hc_waiting, hc_done);
}

/* nothing at all before the driver is usable, or once it is off */
static void
not_usable(void)
{
	static uint8_t out[BLOCK];

	in();
	hc_usable = false;
	CHECK(ufshc_read(0, 0, out, sizeof(out)) == ENXIO, "not usable");
	hc_usable = true;
	hc_dead = true;
	CHECK(ufshc_read(0, 0, out, sizeof(out)) == ENXIO, "off");
	hc_dead = false;
	hc_closed = true;
	CHECK(ufshc_read(0, 0, out, sizeof(out)) == ENXIO && commands == 0, "closed: nothing rung");
}

/* this kernel's list in and out again: the registers, and what the loader is told */
static void
switched_in_and_out(void)
{
	static uint8_t out[BLOCK];

	uefi_has_it();
	CHECK(ufshc_switch_in(false) == 0, "in: %s", log_text);
	CHECK(REG(UFSHC_UTRLBA) == LIST_PA && REG(UFSHC_UTRLBAU) == 0 && REG(UFSHC_UTRLRSR) == 1 && hc_in, "this kernel's list, running");
	CHECK(list_in == 1 && switched_in == 1 && cnr_at_switch == 0x1, "the loader told: %u, %u, %#x", list_in, switched_in, cnr_at_switch);
	CHECK(logged("transfer list switched from UEFI's 00000000:9b000000 to this kernel's 00000000:8a000000"), "said: %s", log_text);
	CHECK(ufshc_switch_in(false) == 0 && switched_in == 1, "in again: nothing more");
	CHECK(ufshc_read(0, 0, out, sizeof(out)) == 0, "read through it");
	REG(UFSHC_UTRLCNR) = 0x7;               /* (the notifications this kernel's reads left, beside UEFI's own) */
	CHECK(ufshc_switch_out("the test") == 0, "out: %s", log_text);
	CHECK(REG(UFSHC_UTRLBA) == UEFI_LO && REG(UFSHC_UTRLRSR) == 1 && !hc_in, "UEFI's list, running");
	CHECK(REG(UFSHC_UTRLCNR) == 0x1, "only this kernel's notifications taken: %#x", REG(UFSHC_UTRLCNR));
	CHECK(list_in == 0 && switched_out == 1 && clears == 0, "the loader told: %u, %u", list_in, switched_out);
	CHECK(logged("ufs: native: the test: transfer list back to UEFI's") && logged("at the switch 00000001, as it was)\n"),
	    "said whole, to its end: %s", log_text);
	CHECK(ufshc_read(0, 0, out, sizeof(out)) == ENXIO, "and no read through it once it is out");
}

/* not put in, and the controller as it was, when anything is not as UEFI leaves it */
static void
not_put_in(void)
{
	static const char *const ways[] = { "the loader has taken the controller back", "UEFI's slot 0 does not hold a read",
		                            "the controller's list is not UEFI's", "a request in flight", "the list is not running, or not ready",
		                            "the list is not running, or not ready" };

	for (unsigned i = 0; i < sizeof(ways) / sizeof(ways[0]); i++) {
		uefi_has_it();
		hold();
		take_back = i == 0;
		uefi_ucd[4] = i == 1 ? 0 : uefi_ucd[4];
		if (i == 1) {
			((uint8_t *)uefi_ucd)[16] = 0x2a;   /* (a WRITE(10) in UEFI's slot 0) */
		}
		REG(UFSHC_UTRLBA) = i == 2 ? UEFI_LO + 0x1000 : UEFI_LO;
		REG(UFSHC_UTRLDBR) = i == 3 ? 1 : 0;
		REG(UFSHC_UTRLRSR) = i == 4 ? 0 : 1;
		REG(UFSHC_HCS) = i == 5 ? 0 : HCS_UTRLRDY;
		CHECK(ufshc_switch_in(false) == EIO && !hc_in && list_in == 0 && switched_in == 0, "%s: not in", ways[i]);
		CHECK(logged(ways[i]), "%s: said: %s", ways[i], log_text);
		CHECK(REG(UFSHC_UTRLBA) == (i == 2 ? UEFI_LO + 0x1000 : UEFI_LO), "%s: the list as it was", ways[i]);
		take_back = 0;
		REG(UFSHC_UTRLDBR) = 0;
		let_go();
	}
}

/* a list that does not stop is left running, UEFI's; a controller that keeps its list is given UEFI's back */
static void
the_controller_refuses(void)
{
	uefi_has_it();
	run_sticks = true;
	CHECK(ufshc_switch_in(false) == EIO && logged("the list did not stop") && REG(UFSHC_UTRLBA) == UEFI_LO && REG(UFSHC_UTRLRSR) == 1,
	    "not stopped: %s", log_text);
	run_sticks = false;
	REG(UFSHC_UTRLBA) = 0x12340000u;        /* (a list the controller keeps, whatever is written) */
	REG(UFSHC_UTRLRSR) = 1;
	hc_loader.uefi_lo = 0x12340000u;
	uefi_list[0] = uefi_list[0];
	list_ignored = true;
	CHECK(ufshc_switch_in(false) == EIO && logged("the controller did not take this list") && logged("undoing") && !hc_in,
	    "not taken: %s", log_text);
}

/* proved: this list's slot 0 runs TEST UNIT READY before anything is read; a proof that fails puts UEFI's list back for good */
static void
proved(void)
{
	uefi_has_it();
	CHECK(ufshc_switch_in(true) == 0 && logged("proof: TEST UNIT READY in this list's slot 0 came back here"), "proved: %s", log_text);
	CHECK(commands == 1 && asked[0].slot == 0, "one command, in slot 0: %u", commands);
	CHECK(ufshc_switch_out("the test") == 0, "out");
	ocs_given = 0x0f;
	CHECK(ufshc_switch_in(true) != 0 && logged("proof FAILED") && logged("after the failed proof: transfer list back to UEFI's"),
	    "not proved: %s", log_text);
	CHECK(hc_dead && !hc_in && REG(UFSHC_UTRLBA) == UEFI_LO && list_in == 0, "UEFI's list, and this path off");
	ocs_given = 0;
	CHECK(ufshc_switch_in(false) == ENXIO, "for good");
}

/* a request that does not finish when the list goes out: this kernel's slots cleared, said, UEFI's list back */
static void
stuck_when_going_out(void)
{
	uefi_has_it();
	CHECK(ufshc_switch_in(false) == 0, "in");
	hold();
	REG(UFSHC_UTRLDBR) = 2;                 /* (slot 1 rung, and never done) */
	CHECK(ufshc_switch_out("the test") == 0, "out: %s", log_text);
	CHECK(clears == 1 && REG(UFSHC_UTRLDBR) == 0 && logged("did not clear in 1 s: this kernel's slots cleared"), "cleared: %s",
	    log_text);
	CHECK(REG(UFSHC_UTRLBA) == UEFI_LO && list_in == 0, "UEFI's list back");
}

/* a list that does not go back (the controller keeps this kernel's): it counts as in for good -- UEFI's driver is not to
 * be asked for anything, nor is this one -- and the loader's page says it is still in */
static void
lost_when_going_out(void)
{
	static uint8_t out[BLOCK];

	uefi_has_it();
	CHECK(ufshc_switch_in(false) == 0, "in");
	list_ignored = true;
	CHECK(ufshc_switch_out("the test") == EIO && logged("NOT BACK TO"), "not back: %s", log_text);
	CHECK(ufshc_list_in() && !hc_in && hc_dead, "counted as in, and off");
	CHECK(list_in == 1 && switched_out == 0, "the loader's page: still in (%u)", list_in);
	CHECK(logged("this kernel's list may still be in the controller: nothing more is asked of UEFI's driver"), "said: %s", log_text);
	list_ignored = false;
	CHECK(ufshc_switch_in(false) == ENXIO && ufshc_read(0, 0, out, sizeof(out)) == ENXIO, "nothing more, either way");
}

/* the unit says it moved fewer bytes than were asked for (a good status all the same): an error, nothing copied */
static void
a_short_read(void)
{
	static uint8_t out[2 * BLOCK];

	in();
	residual_given = BLOCK;
	memset(out, 0x5a, sizeof(out));
	CHECK(ufshc_read(0, 0, out, sizeof(out)) == EIO, "an error");
	CHECK(out[0] == 0x5a && out[sizeof(out) - 1] == 0x5a && hc_errors == 1, "nothing copied, counted");
	CHECK(logged("the device moved fewer bytes than asked for (flags 20, residual 4096): not taken"), "said: %s", log_text);
	residual_given = 0;
	CHECK(ufshc_read(0, 0, out, sizeof(out)) == 0 && is_unit(0, 0, out, sizeof(out)), "a whole one taken");
}

/* slots cleared when the list went out are not used again (the device may yet finish their commands, and an answer with
 * their tag would be taken for a new command's); the proof's slot among them, the list is not put in again */
static void
cleared_slots_retired(void)
{
	static uint8_t out[BLOCK];

	uefi_has_it();
	CHECK(ufshc_switch_in(false) == 0, "in");
	hold();
	REG(UFSHC_UTRLDBR) = 2;                 /* (slot 1 rung, and never done) */
	CHECK(ufshc_switch_out("the test") == 0 && clears == 1, "out, cleared");
	let_go();
	CHECK(hc_retired == 2 && (hc_free & 2) == 0, "slot 1 retired: %#x, free %#x", hc_retired, hc_free);
	CHECK(ufshc_switch_in(false) == 0 && ufshc_read(0, 0, out, sizeof(out)) == 0, "in again, and a read");
	CHECK(commands == 1 && asked[0].slot == 0, "in another slot than 1: %u", asked[0].slot);
	hold();
	REG(UFSHC_UTRLDBR) = 1;                 /* (now slot 0, the proof's, rung and never done) */
	CHECK(ufshc_switch_out("the test") == 0, "out, cleared again");
	let_go();
	CHECK(ufshc_switch_in(true) == EIO && logged("the proof's slot was cleared once"), "not put in again: %s", log_text);
}

/* no read is rung before the proof has come back */
static void
no_read_before_the_proof(void)
{
	static uint8_t out[BLOCK];

	in_with(2);
	hc_free = 2;                            /* (a read's slot, 1: slot 0 is the proof's own) */
	hc_proven = false;
	CHECK(ufshc_read(0, 0, out, sizeof(out)) == ENXIO && commands == 0, "not rung");
	hc_proven = true;
	CHECK(ufshc_read(0, 0, out, sizeof(out)) == 0 && commands == 1, "rung once proven");
}

static void
capacity_ten(void)
{
	uint64_t blocks = 0;
	uint32_t bs = 0;
	struct hc_cmd c;

	in();
	hc_make_capacity(&c, 3, 0, false);
	CHECK(c.upiu[16] == 0x25 && c.upiu[15] == 8 && c.dw0 == (UTRD_CT_UFS | UTRD_DD_IN), "READ CAPACITY(10), 8 bytes in");
	CHECK(ufshc_capacity(3, &blocks, &bs) == 0 && blocks == capacity_last + 1 && bs == 4096, "geometry, big endian, last LBA plus one");
	CHECK(commands == 1 && asked[0].lun == 3 && asked[0].op == 0x25 && hc_free == 1 && hc_in_flight == 0, "one read-only command, slot freed");
	capacity_block = 512;
	CHECK(ufshc_capacity(0, &blocks, &bs) == 0 && bs == 512, "report the actual block size, not the data engine's assumption");
}

static void
capacity_sixteen(void)
{
	uint64_t blocks = 0;
	uint32_t bs = 0;
	struct hc_cmd c;

	in();
	capacity_last = UINT64_C(0x100000123);
	hc_make_capacity(&c, 0, 0, true);
	CHECK(c.upiu[16] == 0x9e && c.upiu[17] == 0x10 && c.upiu[15] == 32 && c.upiu[29] == 32, "READ CAPACITY(16), service action and allocation length");
	CHECK(ufshc_capacity(0, &blocks, &bs) == 0 && blocks == capacity_last + 1 && bs == 4096, "64-bit capacity");
	CHECK(commands == 2 && asked[0].op == 0x25 && asked[1].op == 0x9e, "saturated (10) followed by (16)");
	capacity_last = UINT64_MAX;
	CHECK(ufshc_capacity(0, &blocks, &bs) == EINVAL, "do not wrap a capacity of 2^64 blocks");
}

static void
capacity_retry(void)
{
	uint64_t blocks = 0;
	uint32_t bs = 0;

	in();
	capacity_attentions = 1;
	CHECK(ufshc_capacity(0, &blocks, &bs) == 0 && commands == 2 && blocks == capacity_last + 1, "one unit attention retried");
	capacity_attentions = 3;
	CHECK(ufshc_capacity(0, &blocks, &bs) == EIO && commands == 4 && capacity_attentions == 1, "persistent attention bounded to two attempts");
	CHECK(hc_free == 1 && hc_in_flight == 0 && !hc_dead, "a CHECK CONDITION does not poison the controller or leak a slot");
}

static void
capacity_errors(void)
{
	uint64_t blocks = 123;
	uint32_t bs = 456;

	in();
	CHECK(ufshc_capacity(0, NULL, &bs) == EINVAL && ufshc_capacity(0, &blocks, NULL) == EINVAL && commands == 0, "invalid output pointers");
	for (unsigned lun = 0; lun < 256; lun++) {
		if (lun != 0 && lun != 3) {
			CHECK(ufshc_capacity((uint8_t)lun, &blocks, &bs) == EPERM && commands == 0, "no command to unselected/well-known LUN %#x", lun);
		}
	}
	answer_status = 0x02;
	CHECK(ufshc_capacity(0, &blocks, &bs) == EIO && commands == 1 && blocks == 123 && bs == 456, "CHECK CONDITION without attention not retried, output unchanged");
	answer_status = 0;
	residual_given = 1;
	CHECK(ufshc_capacity(0, &blocks, &bs) == EIO && commands == 2 && blocks == 123 && bs == 456, "short capacity rejected");
	residual_given = 0;
	ocs_given = 1;
	CHECK(ufshc_capacity(0, &blocks, &bs) == EIO && commands == 3, "bad OCS rejected");
	ocs_given = 0;
	capacity_block = 0;
	CHECK(ufshc_capacity(0, &blocks, &bs) == EINVAL, "zero block size rejected");
	hc_in = false;
	CHECK(ufshc_capacity(0, &blocks, &bs) == ENXIO && commands == 4, "no capacity with the list out");
}

static void
capacity_sense(void)
{
	uint64_t blocks = 123;
	uint32_t bs = 456;

	in();
	capacity_sense_size = 2;
	capacity_attentions = 2;
	CHECK(ufshc_capacity(0, &blocks, &bs) == EIO && commands == 1 && capacity_attentions == 1, "truncated fixed sense not retried");
	capacity_sense_size = 18;
	capacity_sense_code = 0x72;
	capacity_attentions = 2;
	CHECK(ufshc_capacity(0, &blocks, &bs) == EIO && commands == 2 && capacity_attentions == 1, "descriptor/unknown sense not misread as fixed attention");
	capacity_sense_code = 0x70;
	capacity_segment = 5;
	capacity_attentions = 2;
	CHECK(ufshc_capacity(0, &blocks, &bs) == EIO && commands == 3 && capacity_attentions == 1, "sense length exceeds declared segment, not retried");
	capacity_segment = 33;
	capacity_attentions = 2;
	CHECK(ufshc_capacity(0, &blocks, &bs) == EIO && commands == 4 && capacity_attentions == 1, "segment exceeds cached response, not retried");
	capacity_segment = -1;
	capacity_sense_size = 31;
	capacity_attentions = 2;
	CHECK(ufshc_capacity(0, &blocks, &bs) == EIO && commands == 5 && capacity_attentions == 1, "oversized UFS sense, not retried");
	capacity_sense_size = 18;
	capacity_ehs = 1;
	capacity_attentions = 2;
	CHECK(ufshc_capacity(0, &blocks, &bs) == EIO && commands == 6 && capacity_attentions == 1, "EHS must not be interpreted as fixed sense");
	capacity_ehs = 0;
	capacity_sense_key = 0x05;
	capacity_attentions = 2;
	CHECK(ufshc_capacity(0, &blocks, &bs) == EIO && commands == 7 && capacity_attentions == 1, "ILLEGAL REQUEST from absent LUN not retried");
	CHECK(blocks == 123 && bs == 456 && hc_free == 1 && hc_in_flight == 0, "failure preserves outputs and frees slot");
}

static void
read_headers(void)
{
	static uint8_t out[BLOCK];

	in();
	capacity_bad_op = 0x28;
	for (unsigned bad = 1; bad <= 10; bad++) {
		capacity_bad_header = bad;
		memset(out, 0x5a, sizeof(out));
		CHECK(ufshc_read(3, BLOCK, out, sizeof(out)) == EIO && commands == bad,
		    "malformed read response %u is not accepted or retried", bad);
		for (unsigned i = 0; i < sizeof(out); i++) { CHECK(out[i] == 0x5a, "no data copied from malformed response"); }
		CHECK(hc_errors == bad && hc_requests == 0 && hc_bytes == 0 && hc_free == 1 && hc_in_flight == 0 && !hc_dead,
		    "malformed response counted and slot returned");
	}
	capacity_bad_header = 0;
	CHECK(ufshc_read(3, BLOCK, out, sizeof(out)) == 0 && is_unit(3, BLOCK, out, sizeof(out)), "valid read still accepted");
}

static void
capacity_headers(void)
{
	uint64_t blocks = 123;
	uint32_t bs = 456;

	in();
	for (unsigned sixteen = 0; sixteen < 2; sixteen++) {
		capacity_last = sixteen ? UINT64_C(0x100000123) : 30719999;
		capacity_bad_op = sixteen ? 0x9e : 0x25;
		for (unsigned bad = 1; bad <= 10; bad++) {
			unsigned before = commands;
			capacity_bad_header = bad;
			CHECK(ufshc_capacity(3, &blocks, &bs) == EIO && commands == before + 1 + sixteen && blocks == 123 && bs == 456,
			    "good SCSI status with malformed header %u cannot publish geometry", bad);
			CHECK(hc_free == 1 && hc_in_flight == 0 && !hc_dead, "slot freed, no retries for malformed header");
		}
	}
	capacity_bad_header = 0;
	CHECK(ufshc_capacity(3, &blocks, &bs) == 0 && blocks == capacity_last + 1 && bs == 4096, "valid large capacity still accepted");
}

static struct ufshc_loader
probe_offer(void)
{
	probing = true;
	mapped_controller = (vm_offset_t)registers;
	REG(UFSHC_CAP) = CAP_64AS | 31;
	REG(UFSHC_VER) = 0x210;
	REG(UFSHC_HCE) = 1;
	REG(UFSHC_HCS) = HCS_DP | HCS_UTRLRDY;
	REG(UFSHC_UTRLRSR) = 1;
	REG(UFSHC_UTRLBA) = UEFI_LO;
	return (struct ufshc_loader){ .hc_pa = 0x1d84000 };
}
static void
probe_isolation_mode(int mode)
{
	struct ufshc_loader offer = probe_offer();
	boot_args = mode == 1 ?
	    "firmware_probe=1 ufs_native_hang=1 ufs_native_leave=1 ufs_native_slots=31 ufs_native_buffer=4194304 ufs_workers=16" :
	    "firmware_probe=-1 ufs_native_hang=1 ufs_native_leave=1 ufs_native_slots=31 ufs_native_buffer=4194304 ufs_workers=16";
	CHECK(ufshc_probe(&offer, false), "real controller probe accepts model");
	CHECK(hc_hang_after == 0 && hc_leave == 0 && hc_nslots == 1 && hc_free == 2 && hc_slot_buffer == SLOT_BUFFER_DEFAULT,
	    "probe mode overrides all stale fault/list/slot/buffer arguments");
	CHECK(probe_allocations == 2 && probe_pollers == 1 && fake_threads_started == fake_threads_released &&
	    hc_write_end == 0 && commands == 0 && doorbells == 0 && REG(UFSHC_UTRLBA) == UEFI_LO,
	    "one list, one data buffer and completion poller only; no command/write authority/list switch");
	for (unsigned i = 0; i < SLOTS; i++) { CHECK((hc_slots[i].data != NULL) == (i == 1), "only data slot 1 allocated"); }
	/* Model never installed this list or started the poller, so release its test-owned memory. */
	for (unsigned i = 0; i < SLOTS + 1; i++) {
		if (probe_memory[i].address) { probe_release(kernel_map, probe_memory[i].address, probe_memory[i].size); }
	}
}
static void probe_isolation(void) { probe_isolation_mode(1); }
/* Startup blocks this mode earlier; the controller's own override must also be conservative. */
static void probe_invalid_isolation(void) { probe_isolation_mode(-1); }
static void
probe_look_only(void)
{
	struct ufshc_loader offer = probe_offer();
	CHECK(!ufshc_probe(&offer, true) && probe_allocations == 0 && probe_pollers == 0 && !hc_usable && doorbells == 0,
	    "look-only does not allocate a standalone list or start a poller");
}
static void
probe_rejected(void)
{
	struct ufshc_loader offer = probe_offer();
	REG(UFSHC_HCE) = 0;
	CHECK(!ufshc_probe(&offer, false) && probe_allocations == 0 && probe_pollers == 0 && !hc_usable && doorbells == 0,
	    "rejected controller does not allocate a standalone list");
}
static void
probe_allocation_failure(unsigned which)
{
	struct ufshc_loader offer = probe_offer();
	boot_args = "ufs_native_slots=3";
	probe_fail_at = which;
	CHECK(!ufshc_probe(&offer, false) && probe_allocations == which && probe_frees + 1 == which && !hc_usable,
	    "failed allocation %u releases all earlier list/data allocations", which);
	CHECK(probe_pollers == 0 && doorbells == 0 && REG(UFSHC_UTRLBA) == UEFI_LO, "failed probe starts no poller and never installs its list");
	for (unsigned i = 0; i < SLOTS + 1; i++) { CHECK(probe_memory[i].address == 0, "no live probe allocation"); }
}
static void probe_list_failure(void) { probe_allocation_failure(1); }
static void probe_buffer_failure(void) { probe_allocation_failure(4); }
static void
probe_poller_failure(void)
{
	struct ufshc_loader offer = probe_offer();
	boot_args = "ufs_native_slots=3";
	refuse_poller = true;
	CHECK(!ufshc_probe(&offer, false) && probe_allocations == 4 && probe_frees == 4 && !hc_usable,
	    "poller creation failure frees list and all three buffers");
	CHECK(probe_pollers == 1 && doorbells == 0 && REG(UFSHC_UTRLBA) == UEFI_LO, "failure does not install a list");
	for (unsigned i = 0; i < SLOTS + 1; i++) { CHECK(probe_memory[i].address == 0, "no live probe allocation"); }
}

static void
snapshot_records(void)
{
	static uint8_t payload[256 * 1024], bounce[HC_PANIC_BYTES];
	in_with(2);
	hc_free = 2; /* only normal slot 1, as with ufs_native_slots=1 */
	hc_panic_data = bounce;
	ufshc_allow_oops_write(0, 4096, 4096);
	for (unsigned i = 0; i < 4; i++) {
		uint32_t lba = 4096 + 256 * i;
		CHECK(ufshc_write(0, lba * BLOCK, payload, sizeof(payload)) == 0, "snapshot %u", i);
		CHECK(commands == (i + 1) * 4, "four 64 KiB transfers per snapshot");
		for (unsigned j = 0; j < 4; j++) {
			unsigned n = i * 4 + j;
			CHECK(asked[n].op == 0x2a && asked[n].slot == 1 && asked[n].lun == 0 &&
			    asked[n].lba == lba + j * 16 && asked[n].blocks == 16, "snapshot transfer %u", n);
		}
	}
	CHECK(ufshc_write(0, 5120 * BLOCK, payload, BLOCK) == EPERM, "panic slot reserved");
	CHECK(ufshc_write(0, 5632 * BLOCK, payload, BLOCK) == EPERM, "loader log reserved");
	CHECK(ufshc_write(0, 4160 * BLOCK, payload, BLOCK) == EPERM, "record gap reserved");
	CHECK(commands == 16 && hc_free == 2 && !hc_write_end, "no extra commands or data grant");
}

static void
panic_record(void)
{
	static uint8_t bounce[HC_PANIC_BYTES], reason[HC_PANIC_BYTES + 100];
	in();
	hc_free = 0; /* slot 0 reserved; no free normal I/O slots needed */
	hc_panic_data = bounce;
	hc_panic_pa = (uint64_t)(uintptr_t)bounce;
	hc_oops_first = 1000;
	hc_oops_end = 1000 + 4096;
	hc_oops_lun = 0;
	memset(reason, 'X', sizeof(reason));
	memcpy(reason, "panic: diagnostic", 17);
	CHECK(ufshc_panic_oops(reason, 17, false) == 0, "first reason persisted");
	CHECK(commands == 1 && asked[0].op == 0x2a && asked[0].slot == 0 &&
	    asked[0].lba == 2024 && asked[0].blocks == 1, "fixed first record in oops");
	CHECK(memcmp(bounce, "HPNC0001", 8) == 0 && bounce[8] == 17 &&
	    memcmp(bounce + 16, reason, 17) == 0 && bounce[33] == 0, "header, payload and padding");
	CHECK(((uint8_t *)ucd[0])[17] == 8, "FUA enabled");
	CHECK(ufshc_panic_oops(reason, sizeof(reason), true) == 0, "final tail persisted");
	CHECK(asked[1].lba == 2280 && asked[1].blocks == 16 && bounce[8] == 0xf0 &&
	    bounce[9] == 0xff && bounce[16] == 'X', "bounded 64 KiB tail at 5 MiB");
	unsigned sent = commands;
	hc_oops_end = 2024;
	CHECK(ufshc_panic_oops(reason, 17, false) == ENXIO, "small partition refused");
	hc_oops_end = 5096;
	take_back = 1;
	CHECK(ufshc_panic_oops(reason, 17, false) == ENXIO, "loader reclaim refused");
	take_back = 0;
	REG(UFSHC_UTRLBA) = 0;
	CHECK(ufshc_panic_oops(reason, 17, false) == ENXIO, "foreign list refused");
	REG(UFSHC_UTRLBA) = LIST_PA;
	hc_panic_busy = 1;
	CHECK(ufshc_panic_oops(reason, 17, false) == EBUSY, "recursive writer refused");
	hc_panic_busy = 0;
	CHECK(commands == sent, "refused requests never rung");
	hold();
	CHECK(ufshc_panic_oops(reason, 17, false) == ETIMEDOUT, "bounded timeout");
	CHECK(hc_panic_busy == 1, "timeout retains DMA buffer ownership");
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "panic_record", panic_record },
		{ "snapshot_records", snapshot_records },
		{ "a_read", a_read }, { "a_long_read", a_long_read }, { "rung_only_while_in", rung_only_while_in },
		{ "a_bad_answer", a_bad_answer }, { "switched_in_and_out", switched_in_and_out }, { "not_put_in", not_put_in },
		{ "the_controller_refuses", the_controller_refuses }, { "proved", proved }, { "stuck_when_going_out", stuck_when_going_out }, { "reads_in_flight", reads_in_flight }, { "two_readers", two_readers }, { "a_slow_controller", a_slow_controller }, { "not_usable", not_usable },
		{ "lost_when_going_out", lost_when_going_out }, { "a_short_read", a_short_read },
		{ "cleared_slots_retired", cleared_slots_retired }, { "no_read_before_the_proof", no_read_before_the_proof },
		{ "capacity_ten", capacity_ten }, { "capacity_sixteen", capacity_sixteen },
		{ "capacity_retry", capacity_retry }, { "capacity_errors", capacity_errors },
		{ "capacity_sense", capacity_sense }, { "capacity_headers", capacity_headers }, { "read_headers", read_headers },
		{ "probe_isolation", probe_isolation }, { "probe_invalid_isolation", probe_invalid_isolation },
		{ "probe_look_only", probe_look_only }, { "probe_rejected", probe_rejected },
		{ "probe_list_failure", probe_list_failure }, { "probe_buffer_failure", probe_buffer_failure },
		{ "probe_poller_failure", probe_poller_failure },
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
			fprintf(stderr, "%-20s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
