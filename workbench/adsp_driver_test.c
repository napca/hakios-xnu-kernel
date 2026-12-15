/*
 * The audio DSP's bring-up and its link (drivers/board/adsp.c), compiled as it is into a host program, its parts
 * that need no TrustZone and no running DSP called one at a time: against models of IPCC/APCS doorbells and of
 * the shared memory with GLINK's queues and the DSP's items in it, the DSP's side of them played by the test. What
 * is tested: an answer the DSP gives to a request for an intent on one channel is not taken for the answer on
 * another that has its number on our side; an intent of the DSP's told again is known once, at its new size;
 * once the DSP says it has given up, nothing sent to it waits for an intent or an answer of its; what the DSP
 * writes reaches the log only as printable text; and the DSP's QRTR hello on a channel it has closed and opened
 * again is answered, as the first one was.
 *
 *   adsp_driver_test SCENARIO      one scenario a process: the driver keeps its state in statics
 */
#include <unistd.h>

#include "fakekernel.h"
#include "board/rpmh_clock.h"
#ifdef ADSP_REAL_XO
#define rsc xo_model
#include "rsc_model.h"
#undef rsc
#define image xo_db_image
#include "cmd_db_image.h"
#undef image
#undef DB
#define DB (&xo_db_image.header)
static bool real_xo_vote(enum hakios_xo_client, bool, bool);
#endif
static unsigned xo_on, xo_off;
static bool xo_fail_on, xo_fail_off, xo_quiescing;
bool hakios_xo_vote(enum hakios_xo_client client, bool enable, bool quiescing)
{
	if (client != HAKIOS_XO_ADSP) abort();
	xo_quiescing = quiescing;
#ifdef ADSP_REAL_XO
	bool fail = enable ? xo_fail_on : xo_fail_off;
	xo_model.deaf = fail;
	if (enable) xo_on++; else xo_off++;
	return real_xo_vote(client, enable, quiescing);
#else
	if (enable) { xo_on++; return !xo_fail_on; }
	xo_off++; return !xo_fail_off;
#endif
}

extern char log_text[];

/* ---- the made-up SoC's blocks (workbench/devices/phone-video: ipc { }) ---------------------------------------- */

#define IPCC_AT         0x00408000u
#define AOSS_AT         0x0c300000u
#define APSS_AT         0x17990000u
#define SMEM_LOCK_AT    0x01f43000u
#define SMEM_BYTES      0x200000u

/* IPCC: the doorbells recorded, the one at the front named until it is cleared */
static uint32_t pending[16];
static unsigned pending_count;
static uint32_t aoss_regs[0x1000 / 4];
static bool run_apcs, mailbox_peer;
static unsigned ipcc_reads, ipcc_writes, apss_reads, apss_writes, power_accesses;
static uint32_t apss_bits, stop_value_at, stop_reply_at;
static unsigned mailbox_messages;
static uint32_t mutex_owner;
static bool mutex_busy;

static uint8_t *smem_bytes;                     /* the shared memory: the driver reads it as memory and through rd() */
static uint8_t *dsp_bytes;
static uint32_t dsp_phys, dsp_size;
static unsigned dsp_maps;
static bool dsp_map_fails;
static bool slim_powered, slim_active, slim_bad_map, slim_invalid_id;
static unsigned slim_maps, slim_reads, slim_unmaps;
static struct {
	char name[16];
	uint8_t *data;
	uint64_t size;
} firmware[49];
static unsigned firmware_count;

static bool
in_smem(vm_offset_t address)
{
	return smem_bytes != NULL && address >= (vm_offset_t)smem_bytes && address < (vm_offset_t)smem_bytes + SMEM_BYTES;
}

uint32_t
hakios_test_rd(vm_offset_t address)
{
	uint32_t value;
	if ((address >= 0x171c0000 && address < 0x171c2000) ||
	    (address >= 0x17184000 && address < 0x17186000)) {
		if (!slim_active) abort();
		slim_reads++;
		return slim_invalid_id ? ~0u : 0x10010001;
	}
	if (address >= IPCC_AT && address < IPCC_AT + 0x1000) ipcc_reads++;
	if (address >= APSS_AT && address < APSS_AT + 0x1000) apss_reads++;
	if (address >= 0x179e0000u && address < 0x179f0000u) power_accesses++;
#ifdef ADSP_REAL_XO
	if (xo_model.base && address >= xo_model.base && address < xo_model.base + 0x2a0) return rsc_model_rd(address);
#endif
	if (address == SMEM_LOCK_AT) return mutex_busy ? 2 : mutex_owner;

	if (in_smem(address)) {
		memcpy(&value, (const void *)address, 4);
		return value;
	}
	if (address == IPCC_AT + 0x10) {                                /* (IPCC_RECEIVED) */
		return pending_count ? pending[0] : 0xffffffffu;
	}
	if (address >= AOSS_AT && address < AOSS_AT + sizeof(aoss_regs)) {
		return aoss_regs[(address - AOSS_AT) / 4];
	}
	return 0;
}

void
hakios_test_wr(vm_offset_t address, uint32_t value)
{
#ifdef ADSP_REAL_XO
	if (xo_model.base && address >= xo_model.base && address < xo_model.base + 0x2a0) { rsc_model_wr(address, value); return; }
#endif
	if (address == SMEM_LOCK_AT) {
		if (!mutex_busy) mutex_owner = value;
		return;
	}
	if (address >= IPCC_AT && address < IPCC_AT + 0x1000) ipcc_writes++;
	if (address >= APSS_AT && address < APSS_AT + 0x1000) {
		apss_writes++;
		apss_bits |= value;
		if (address != APSS_AT + 0x0c || (value != 1 && value != 0x100 && value != 0x400)) abort();
		if (value == 1 && mailbox_peer) {
			aoss_regs[0x28 / 4] = aoss_regs[0x24 / 4];
			aoss_regs[0x14 / 4] = aoss_regs[0x2c / 4];
			aoss_regs[0x30 / 4] = aoss_regs[0x2c / 4];
			unsigned box = aoss_regs[0x38 / 4];
			if (box && aoss_regs[box / 4]) {
				mailbox_messages++;
				aoss_regs[box / 4] = 0;
			}
		}
		if (value == 0x400 && stop_value_at && stop_reply_at) {
			uint32_t stop, state;
			memcpy(&stop, smem_bytes + stop_value_at, 4);
			memcpy(&state, smem_bytes + stop_reply_at, 4);
			state = (state & ~8u) | ((stop & 1u) ? 8u : 0);
			memcpy(smem_bytes + stop_reply_at, &state, 4);
		}
		return;
	}
	if (address >= 0x179e0000u && address < 0x179f0000u) power_accesses++;
	if (address >= AOSS_AT && address < AOSS_AT + sizeof(aoss_regs)) {
		aoss_regs[(address - AOSS_AT) / 4] = value;
		return;
	}
	if (in_smem(address)) {
		memcpy((void *)address, &value, 4);
		return;
	}
	if (address == IPCC_AT + 0x1c) {                                /* (IPCC_CLEAR): that one heard, the next named */
		for (unsigned i = 0; i < pending_count; i++) {
			if (pending[i] == value) {
				memmove(&pending[i], &pending[i + 1], (pending_count - i - 1) * sizeof(pending[0]));
				pending_count--;
				break;
			}
		}
	}
}

vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size __unused) {
	if (phys == 0x171c0000 || phys == 0x17184000) {
		if (!slim_active || size != 0x2000) abort();
		slim_maps++;
		if (slim_bad_map && phys == 0x17184000) return 0;
	}
	return phys;
}
vm_offset_t ml_io_map_wcomb(vm_offset_t phys, vm_size_t size __unused) {
#ifdef ADSP_REAL_XO
	if (phys == 0x85fe0000) return (vm_offset_t)DB;
#endif
	return phys;
}
void ml_io_unmap(vm_offset_t address __unused, vm_size_t size __unused) {
	if (address == 0x171c0000 || address == 0x17184000) slim_unmaps++;
}

vm_offset_t
ml_io_map_unmappable(vm_offset_t phys, vm_size_t size, unsigned int flags __unused)
{
	if (phys == dsp_phys && size == dsp_size && dsp_size != 0) {
		dsp_maps++;
		return dsp_map_fails ? 0 : (vm_offset_t)dsp_bytes;
	}
	return size == SMEM_BYTES ? (vm_offset_t)smem_bytes : 0;
}

uint64_t kvtophys(vm_offset_t va) { return va; }

/* (what adsp.c calls elsewhere: these scenarios reach none of it, or nothing of it that answers) */
#ifndef ADSP_REAL_XO
struct fake_lock hakios_aop_mailbox_lock = { PTHREAD_MUTEX_INITIALIZER }, hakios_smem_alloc_lock = { PTHREAD_MUTEX_INITIALIZER };
#endif
void hakios_rpmh_lock(void) { }
void hakios_rpmh_unlock(void) { }
const uint8_t *hakios_image_file(const char *dir, const char *name, uint64_t *size, int *disk __unused)
{
	if (strcmp(dir, "fw") == 0) {
		for (unsigned i = 0; i < firmware_count; i++) {
			if (strcmp(firmware[i].name, name) == 0) {
				*size = firmware[i].size;
				return firmware[i].data;
			}
		}
	}
	return NULL;
}
struct hakios_battery_state;
void hakios_battery_report(const struct hakios_battery_state *state __unused) { }
void hakios_sound_dsp_up(void) { }
void hakios_sound_dsp_down(void) { }
void hakios_sound_quiesce(void) { }
void hakios_mic_dsp_up(void) { }
void hakios_mic_dsp_down(void) { }
/* the sensor hub's two drivers (board/ssc.c, board/fastrpc.c), with sensors=1: not under test here */
struct hakios_qrtr_ops;
void hakios_ssc_dsp_up(const struct hakios_qrtr_ops *transport __unused) { }
void hakios_ssc_dsp_down(void) { }
void hakios_fastrpc_dsp_up(void) { }
void hakios_fastrpc_dsp_down(void) { }
void hakios_fastrpc_input(const uint8_t *data __unused, uint32_t length __unused) { }
void loader_return(void) { }

#pragma GCC diagnostic ignored "-Wformat"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#define __offsetof offsetof
#define os_atomic_load(pointer, order)          __atomic_load_n((pointer), __ATOMIC_SEQ_CST)
#define VM_WIMG_IO 2
#define KERNEL 1
#define HAKIOS_MMIO_TEST 1
#include "board/board.c"
#include "board/scm.h"
static int scm_status;
static unsigned scm_calls;
static const uint8_t *expected_metadata;
static uint64_t expected_metadata_size;
static bool metadata_matched;
static bool ready_on_auth;
static int
adsp_test_scm(uint64_t function, uint64_t arguments, uint64_t first, uint64_t second, uint64_t third, uint64_t *answer)
{
	(void)function; (void)arguments; (void)first; (void)second; (void)third;
	scm_calls++;
	if ((function & 0xffff) == SCM_PAS_AUTH_AND_RESET && ready_on_auth) {
		uint32_t state = 6; /* ready + proxy handover */
		memcpy(smem_bytes + stop_reply_at, &state, 4);
	}
	if ((function & 0xffff) == SCM_PAS_INIT_IMAGE && expected_metadata != NULL) {
		metadata_matched = memcmp((const void *)(uintptr_t)second, expected_metadata, expected_metadata_size) == 0;
	}
	*answer = 0;
	return scm_status;
}
#define hakios_scm_call(...) adsp_test_scm(__VA_ARGS__)
static struct hakios_board apcs_board;
static const struct hakios_board *adsp_test_board(void) { return run_apcs ? &apcs_board : hakios_board(); }
#define hakios_board() adsp_test_board()
#ifdef ADSP_REAL_XO
#define hakios_xo_vote real_xo_vote
#include "board/soc.c"
#undef hakios_xo_vote
#endif
#define get adsp_get
#include "board/adsp.c"
#undef get
#undef hakios_board
#undef hakios_scm_call
#undef printf

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)
#define WAIT_FOR(cond, ms) do { for (int waited = 0; !(cond) && waited < (ms); waited += 5) usleep(5000); } while (0)

/* the phone, with the driver's blocks where hakios_adsp_init() and the first steps put them, and no pauses */
static void
phone(void)
{
	board = "phone-video";
	boot_args = "";
	fake_delay_divisor = 5;
	if (run_apcs) {
		apcs_board = *hakios_board();
		apcs_board.ipc.ipcc = 0;
		apcs_board.ipc.apss = APSS_AT;
		apcs_board.adsp.no_proxy_votes = true;
#ifdef ADSP_REAL_XO
		apcs_board.soc = "sdm845";
		apcs_board.rpmh.cmd_db = 0x85fe0000;
		apcs_board.rpmh.cmd_db_size = SIZE;
		xo_model.base = apcs_board.rpmh.rsc + apcs_board.rpmh.tcs_offset;
		xo_model.irq_enable = 6;
		empty();
		const struct resource xo[] = { { "xo.lvl", 0x30080, NULL, 0 } };
		slave(0, CMD_DB_ARC, xo, 1);
#endif
		apss.phys = APSS_AT;
		aoss.size = 0x1000;
	}
	aoss.phys = hakios_board()->ipc.aoss;
	ipcc.phys = hakios_board()->ipc.ipcc;
	smem_lock.phys = SMEM_LOCK_AT;
	need(&aoss);                            /* (as steps 3 and 7 leave them) */
	doorbell_map();
	pause_ms = 0;
	new_from = ~0u;
	step = 9;
}

/* ---- the shared memory, laid out as a boot loader does (workbench/smem_test.c) ---------------------------- */

#define TABLE           (SMEM_BYTES - 0x1000u)
#define OURS_WITH_ADSP  0x10000u                /* the partition of processors 0 and 2 */
static unsigned partitions;

static void
smem_partition_at(uint32_t offset, uint32_t size, uint16_t one, uint16_t other)
{
	struct smem_table_entry entry = { .offset = offset, .size = size, .host0 = one, .host1 = other, .cacheline = 64 };
	struct smem_partition header = { .magic = { '$', 'P', 'R', 'T' }, .host0 = one, .host1 = other, .size = size,
		                         .free_uncached = sizeof(header), .free_cached = size };
	struct smem_table table;

	memcpy(smem_bytes + TABLE + sizeof(table) + partitions * sizeof(entry), &entry, sizeof(entry));
	memcpy(&table, smem_bytes + TABLE, sizeof(table));
	table.count = ++partitions;
	memcpy(smem_bytes + TABLE, &table, sizeof(table));
	memcpy(smem_bytes + offset, &header, sizeof(header));
}

/* an item of the partition of us and the DSP, `length` bytes, from the bottom; where its bytes are */
static uint32_t
smem_item_made(uint16_t item, const void *data, uint32_t length)
{
	struct smem_partition header;
	uint32_t padded = (length + 7) & ~7u;
	struct smem_entry entry = { .canary = SMEM_CANARY, .item = item, .size = padded, .padding_data = (uint16_t)(padded - length) };
	uint32_t where;

	memcpy(&header, smem_bytes + OURS_WITH_ADSP, sizeof(header));
	where = OURS_WITH_ADSP + header.free_uncached + sizeof(entry);
	memcpy(smem_bytes + OURS_WITH_ADSP + header.free_uncached, &entry, sizeof(entry));
	if (data != NULL) {
		memcpy(smem_bytes + where, data, length);
	}
	header.free_uncached += sizeof(entry) + padded;
	memcpy(smem_bytes + OURS_WITH_ADSP, &header, sizeof(header));
	return where;
}

static void
shared_memory(void)
{
	struct smem_table table = { .magic = { '$', 'T', 'O', 'C' }, .version = 1 };

	smem_bytes = aligned_alloc(4096, SMEM_BYTES);
	memset(smem_bytes, 0, SMEM_BYTES);
	memcpy(smem_bytes + TABLE, &table, sizeof(table));
	smem_partition_at(OURS_WITH_ADSP, 0x40000, SMEM_US, SMEM_ADSP);
}

/* GLINK's descriptor and two queues of 4K, found by the driver as step 8 finds them */
#define QUEUE_BYTES     0x1000u
static uint32_t descriptor_at, ours_at, theirs_at, ours_read;

static uint32_t
smem_u32(uint32_t offset)
{
	uint32_t value;

	memcpy(&value, smem_bytes + offset, 4);
	return value;
}

static void
smem_set_u32(uint32_t offset, uint32_t value)
{
	memcpy(smem_bytes + offset, &value, 4);
}

static void
glink_queues(void)
{
	descriptor_at = smem_item_made(ITEM_GLINK_DESCRIPTOR, NULL, 32);
	ours_at = smem_item_made(ITEM_GLINK_OUR_QUEUE, NULL, QUEUE_BYTES);
	theirs_at = smem_item_made(ITEM_GLINK_THEIR_QUEUE, NULL, QUEUE_BYTES);
	CHECK(glink_find(), "the driver finds GLINK's items");
	ours_read = 0;
}

/* a message of the DSP's into its queue, padded to eight, and its head moved (under the link's lock: a sender pumps) */
static void
dsp_says(uint16_t command, uint16_t param1, uint32_t param2, const void *more, uint32_t more_length)
{
	struct glink_message message = { command, param1, param2 };
	uint32_t head;

	lck_mtx_lock(&glink_lock);
	head = smem_u32(descriptor_at + GLINK_THEIR_HEAD);
	head += glink_queue_put(smem_bytes + theirs_at, QUEUE_BYTES, head, &message, sizeof(message), more, more_length);
	smem_set_u32(descriptor_at + GLINK_THEIR_HEAD, head % QUEUE_BYTES);
	lck_mtx_unlock(&glink_lock);
}

static void
dsp_opens(uint16_t channel, const char *name, uint32_t name_length)
{
	char padded[64] = { 0 };

	memcpy(padded, name, name_length);
	dsp_says(GLINK_OPEN, channel, name_length, padded, (name_length + 7) & ~7u);
}

/* a whole packet of the DSP's on its channel into our intent */
static void
dsp_sends(uint16_t channel, uint32_t intent, const void *data, uint32_t length)
{
	uint8_t more[512] = { 0 };
	uint32_t words[2] = { length, 0 };

	memcpy(more, words, sizeof(words));
	memcpy(more + 8, data, length);
	dsp_says(GLINK_DATA, channel, intent, more, 8 + length);
}

/* what the driver makes of it all */
static void
pump(void)
{
	lck_mtx_lock(&glink_lock);
	glink_pump();
	lck_mtx_unlock(&glink_lock);
}

/* our messages the DSP has not read yet, read now: how many of each command, and the last of each */
static struct glink_message last_of[16];

static void
dsp_reads(unsigned counts[16])
{
	uint32_t head;

	memset(counts, 0, 16 * sizeof(counts[0]));
	lck_mtx_lock(&glink_lock);
	head = smem_u32(descriptor_at + GLINK_OUR_HEAD);
	while (ours_read != head) {
		struct glink_message message;
		uint32_t words[2] = { 0, 0 };

		glink_queue_peek(smem_bytes + ours_at, QUEUE_BYTES, ours_read, 0, &message, sizeof(message));
		if (message.command == GLINK_DATA) {
			glink_queue_peek(smem_bytes + ours_at, QUEUE_BYTES, ours_read, 8, words, sizeof(words));
		}
		counts[message.command & 15]++;
		last_of[message.command & 15] = message;
		ours_read = glink_queue_after(ours_read, (uint32_t)glink_message_length(&message, words[0]), QUEUE_BYTES);
	}
	smem_set_u32(descriptor_at + GLINK_OUR_TAIL, ours_read);
	lck_mtx_unlock(&glink_lock);
}

/* the link as step 9 takes it up, without its thread */
static void
link_taken_up(void)
{
	glink.features = GLINK_INTENT_REUSE;
	glink.up = true;
}

/* a channel of ours opened both ways: the DSP's open (as its number `theirs') and its acknowledgement of ours */
static void
channel_opened(unsigned c, uint16_t theirs)
{
	unsigned counts[16];

	dsp_opens(theirs, glink.channel[c].name, (uint32_t)strlen(glink.channel[c].name) + 1);
	pump();
	dsp_says(GLINK_OPEN_ACK, (uint16_t)glink.channel[c].ours, 0, NULL, 0);
	pump();
	dsp_reads(counts);
	CHECK(glink.channel[c].open, "\"%s\" is open", glink.channel[c].name);
}

/* nothing in the log a terminal would take for anything but text */
static bool
log_printable(void)
{
	for (const char *c = log_text; *c != 0; c++) {
		if (*c != '\n' && (*c < 0x20 || *c > 0x7e)) {
			return false;
		}
	}
	return true;
}

/* ---- scenarios -------------------------------------------------------------------------------------- */

/* a message sent on a channel on a thread of its own, as the sound's and the battery's threads send */
static struct {
	struct glink_channel *channel;
	uint32_t length;
	int error;
	volatile bool done;
	uint64_t took_ms;
} sending;

static void *
send_thread(void *parameter __unused)
{
	static uint8_t data[0x800];
	uint64_t began = mach_absolute_time();

	sending.error = glink_send(sending.channel, data, sending.length);
	sending.took_ms = (mach_absolute_time() - began) / 1000000;
	__atomic_store_n(&sending.done, true, __ATOMIC_RELEASE);
	return NULL;
}

static pthread_t
send_begun(unsigned c, uint32_t length)
{
	pthread_t thread;

	sending.channel = &glink.channel[c];
	sending.length = length;
	sending.done = false;
	pthread_create(&thread, NULL, send_thread, NULL);
	return thread;
}

/*
 * Each side names a channel by its own number, and the DSP answers our request for an intent with its own (Linux's
 * qcom_glink_handle_intent_req_ack() looks the number up among the remote's): the DSP's "PMIC_RTR_ADSP_APPS" is its
 * channel 1, our "IPCRTR" ours 1. Its refusal of an intent on its channel 1 is not the answer to the request
 * "IPCRTR" waits on: that send goes on waiting, and goes out once the DSP grants it its intent.
 */
static void
intent_answer_own_channel(void)
{
	unsigned counts[16] = { 0 };
	uint32_t intent[2] = { 0x800, 9 };
	pthread_t thread;

	phone();
	shared_memory();
	glink_queues();
	link_taken_up();
	channel_opened(CHANNEL_PMIC, 1);
	channel_opened(CHANNEL_QRTR, 7);
	CHECK(glink.channel[CHANNEL_QRTR].ours == 1 && glink.channel[CHANNEL_PMIC].theirs == 1, "the numbers as said");

	thread = send_begun(CHANNEL_QRTR, 0x100);
	for (unsigned waited = 0; counts[GLINK_INTENT_REQUEST] == 0 && waited < 2000; waited += 5) {
		usleep(5000);
		dsp_reads(counts);
	}
	CHECK(counts[GLINK_INTENT_REQUEST] == 1 && last_of[GLINK_INTENT_REQUEST].param1 == 1, "IPCRTR asks for an intent");
	dsp_says(GLINK_INTENT_REQUEST_ACK, 1, 0, NULL, 0);                     /* (the DSP's channel 1: the PMIC's) */
	usleep(100000);
	CHECK(!__atomic_load_n(&sending.done, __ATOMIC_ACQUIRE), "the send on IPCRTR goes on waiting: it returned %d",
	    sending.error);
	dsp_says(GLINK_INTENT_REQUEST_ACK, 7, 1, NULL, 0);                     /* (its channel 7: IPCRTR) */
	dsp_says(GLINK_INTENT, 7, 1, intent, sizeof(intent));
	pthread_join(thread, NULL);
	CHECK(sending.error == 0, "and goes out into the intent granted: %d", sending.error);
	dsp_reads(counts);
	CHECK(counts[GLINK_DATA] == 1 && last_of[GLINK_DATA].param2 == 9, "%u data, into intent %u", counts[GLINK_DATA],
	    last_of[GLINK_DATA].param2);
}

/*
 * The DSP says it has given up while the link runs: a message to it then fails at once, instead of waiting five
 * seconds for an intent a dead DSP never gives, and a question over APR is not waited on for an answer that never
 * comes; the link is taken down, its thread ending.
 */
static void
dsp_gives_up(void)
{
	struct smp2p item = { .magic = SMP2P_MAGIC, .version = 1, .local = SMEM_ADSP, .remote = SMEM_US, .total = 16, .valid = 1 };
	uint32_t intent[2] = { 0x200, 3 }, item_at;
	uint64_t began;
	thread_t thread;
	pthread_t sender;
	bool answered;

	phone();
	shared_memory();
	memcpy(item.entry[0].name, "slave-kernel", 12);
	item.entry[0].value = DSP_READY;
	item_at = smem_item_made(ITEM_SMP2P_THEIRS, &item, sizeof(item));
	glink_queues();
	link_taken_up();
	channel_opened(CHANNEL_APR, 4);
	channel_opened(CHANNEL_QRTR, 5);
	dsp_says(GLINK_INTENT, 4, 1, intent, sizeof(intent));                  /* (one intent for APR, none for IPCRTR) */
	pump();
	link_wanted = link_runs = true;
	CHECK(kernel_thread_start(link_thread, NULL, &thread) == KERN_SUCCESS, "the link's thread");
	usleep(100000);                         /* (the thread has read the item as it was) */
	smem_set_u32(item_at + SMP2P_AT_VALUE(0), DSP_READY | DSP_FATAL);
	WAIT_FOR(logged("THE AUDIO DSP SAYS IT HAS GIVEN UP"), 2000);
	CHECK(logged("THE AUDIO DSP SAYS IT HAS GIVEN UP"), "the link's thread sees it: %s", log_text);

	sender = send_begun(CHANNEL_QRTR, 0x40);
	pthread_join(sender, NULL);
	CHECK(sending.error == ENOTCONN, "a message to a DSP that has given up is not sent: %d", sending.error);
	CHECK(sending.took_ms < 300, "and not waited for: %llu ms", (unsigned long long)sending.took_ms);

	began = mach_absolute_time();
	answered = hakios_adsp_apr(APR_SVC_ADSP_CORE, 0, 0, AVCS_CMD_ADSP_EVENT_GET_STATE, NULL, 0, 5000, NULL);
	CHECK(!answered && mach_absolute_time() - began < 300000000ull, "a question over APR is not waited on: %llu ms",
	    (unsigned long long)(mach_absolute_time() - began) / 1000000);
	link_stop();
	CHECK(!link_runs && !glink.up, "the link is down, its thread ended");
}

/* what the DSP writes -- its last words, its entries' names, the channels it opens -- reaches the log as text */
static void
dsp_text_filtered(void)
{
	static const char words[] = "fatal\x1b[2J\r\nerr:\x07";
	static const char channel[] = "\x1b[31mDIAG\x07";
	struct smp2p item = { .magic = SMP2P_MAGIC, .version = 1, .local = SMEM_ADSP, .remote = SMEM_US, .total = 16, .valid = 2 };

	phone();
	shared_memory();
	smem_item_made(ITEM_CRASH_REASON, words, sizeof(words));
	show_crash_reason();
	CHECK(logged("\"fatal?[2J??err:?\""), "the last words, every byte that is not text a '?': %s", log_text);

	memcpy(item.entry[0].name, "slave-kernel", 12);
	memcpy(item.entry[1].name, "\x1b]0;owned\x07\x1b[Kabc", 16);    /* (no zero: sixteen bytes of name) */
	show_words("the DSP's item", &item);
	CHECK(logged("slave-kernel = 0;") && logged(" ?]0;owned??[Kabc = 0;"), "the entries' names: %s", log_text);

	glink_queues();
	dsp_opens(9, channel, sizeof(channel));
	CHECK(step_queues(), "step 8 reads the DSP's queue");
	CHECK(logged("open 9 0xb ?[31mDIAG?"), "a channel's name in the DSP's queue: %s", log_text);
	link_taken_up();
	pump();
	CHECK(logged("the DSP opens \"?[31mDIAG?\" as its channel 9: left unanswered"), "a channel nobody here speaks: %s", log_text);
	CHECK(log_printable(), "nothing but text in the log");
}

/* the DSP's QRTR hello, from its node's control port to ours, on its channel `theirs' into our first intent */
static void
dsp_hello(uint16_t theirs)
{
	struct {
		struct qrtr_header header;
		struct qrtr_control control;
	} hello = { { 1, QRTR_HELLO, 5, QRTR_CONTROL, 0, sizeof(struct qrtr_control), QRTR_US, QRTR_CONTROL }, { QRTR_HELLO } };

	dsp_sends(theirs, 1, &hello, sizeof(hello));
}

/*
 * The DSP closes "IPCRTR" and opens it again -- the driver takes it up afresh, our open and our intents again --
 * and its router, on a channel new to it, says hello again, as it did on the first: that hello is answered as the
 * first was. Left unanswered, the DSP's router never takes us for a node that is there, and tells nothing more.
 */
static void
qrtr_hello_again(void)
{
	uint32_t intent[2] = { 0x800, 9 };
	unsigned counts[16] = { 0 }, answered = 0;
	thread_t thread;

	phone();
	shared_memory();
	glink_queues();
	link_taken_up();
	link_wanted = link_runs = true;
	CHECK(kernel_thread_start(link_thread, NULL, &thread) == KERN_SUCCESS, "the link's thread");
	for (uint16_t session = 0; session < 2; session++) {
		uint16_t theirs = (uint16_t)(5 + session);

		channel_opened(CHANNEL_QRTR, theirs);
		dsp_says(GLINK_INTENT, theirs, 1, intent, sizeof(intent));
		dsp_hello(theirs);
		for (unsigned waited = 0; counts[GLINK_DATA] == 0 && waited < 2000; waited += 5) {
			usleep(5000);
			dsp_reads(counts);
		}
		CHECK(counts[GLINK_DATA] == 1, "session %u: the DSP's hello answered: %u data", session, counts[GLINK_DATA]);
		answered += counts[GLINK_DATA];
		counts[GLINK_DATA] = 0;
		dsp_says(GLINK_CLOSE, theirs, 0, NULL, 0);
		WAIT_FOR(!glink.channel[CHANNEL_QRTR].open, 1000);
		dsp_reads(counts);
		CHECK(counts[GLINK_CLOSE] == 1, "session %u: closed from our side too", session);
		dsp_says(GLINK_CLOSE_ACK, (uint16_t)glink.channel[CHANNEL_QRTR].ours, 0, NULL, 0);
	}
	CHECK(answered == 2, "both hellos answered: %u", answered);
	CHECK(qrtr_hellos == 2, "two hellos heard: %u", qrtr_hellos);
	link_stop();
	CHECK(!link_runs, "the link's thread ended");
}

/*
 * The DSP tells of an intent of its again, under the number of one we know (its size now another): the one we
 * know is that intent, told anew, not a second beside it -- even when a place before it is free, the DSP having
 * taken back another intent. Kept twice, the old size stays, and a message too long for the intent as it is now
 * goes into it: the DSP drops it.
 */
static void
intent_told_again(void)
{
	uint32_t two[4] = { 0x100, 5, 0x1000, 6 }, again[2] = { 0x80, 6 };
	unsigned counts[16] = { 0 }, known = 0;
	pthread_t thread;

	phone();
	shared_memory();
	glink_queues();
	link_taken_up();
	channel_opened(CHANNEL_APR, 4);
	dsp_says(GLINK_INTENT, 4, 2, two, sizeof(two));
	dsp_says(GLINK_DONE, 4, 5, NULL, 0);                                   /* (its intent 5 taken back) */
	dsp_says(GLINK_INTENT, 4, 1, again, sizeof(again));                    /* (its intent 6, of 0x80 bytes now) */
	pump();
	for (unsigned n = 0; n < sizeof(glink.channel[CHANNEL_APR].their_intents) / sizeof(glink.channel[CHANNEL_APR].their_intents[0]);
	    n++) {
		known += glink.channel[CHANNEL_APR].their_intents[n].there;
	}
	CHECK(known == 1, "one intent of the DSP's known: %u", known);

	thread = send_begun(CHANNEL_APR, 0x200);
	for (unsigned waited = 0; counts[GLINK_INTENT_REQUEST] == 0 && counts[GLINK_DATA] == 0 && waited < 2000; waited += 5) {
		usleep(5000);
		dsp_reads(counts);
	}
	CHECK(counts[GLINK_DATA] == 0, "nothing sent into intent %u, of 0x80 bytes now", last_of[GLINK_DATA].param2);
	CHECK(counts[GLINK_INTENT_REQUEST] == 1, "an intent asked for instead");
	dsp_says(GLINK_INTENT_REQUEST_ACK, 4, 0, NULL, 0);
	pthread_join(thread, NULL);
	CHECK(sending.error == ENOBUFS, "and not sent when the DSP refuses it: %d", sending.error);
}

static void
apcs_mailbox_and_power(void)
{
	phone();
	aoss_regs[QMP_MAGIC / 4] = QMP_MAGIC_VALUE;
	aoss_regs[QMP_VERSION / 4] = 1;
	aoss_regs[QMP_THEIR_LINK / 4] = QMP_UP;
	aoss_regs[QMP_OUR_BOX / 4] = 0x800; /* beyond old 0x400 mapping */
	aoss_regs[QMP_OUR_BOX_SIZE / 4] = QMP_MESSAGE + 4;
	mailbox_peer = true;
	CHECK(step_mailbox(), "APCS link/channel handshake");
	CHECK(mailbox_send("{class: image, res: load_state, name: adsp, val: on}"), "APCS load-state on");
	CHECK(mailbox_send("{class: image, res: load_state, name: adsp, val: off}"), "APCS load-state off");
	CHECK(mailbox_messages == 2, "both messages consumed");
	CHECK(rails(384) && rails(0), "no proxy domains is a successful no-op");
	CHECK(cmd_db == NULL && rsc.base == 0 && power_accesses == 0, "no LCX/LMX lookup or RPMh MMIO");
	doorbells_listen(true);
	doorbells();
	doorbells_listen(false);
	CHECK(apss_bits == 1, "only AOP bit written; no fake incoming APCS enable/clear");
}

static void
apcs_smp2p_stop(void)
{
	struct smp2p ours = { .magic = SMP2P_MAGIC, .version = 1, .local = SMEM_US, .remote = SMEM_ADSP, .total = 16, .valid = 1 };
	struct smp2p theirs = { .magic = SMP2P_MAGIC, .version = 1, .local = SMEM_ADSP, .remote = SMEM_US, .total = 16, .valid = 1 };
	phone();
	shared_memory();
	strlcpy(ours.entry[0].name, OUR_ENTRY_STOP, sizeof(ours.entry[0].name));
	strlcpy(theirs.entry[0].name, "slave-kernel", sizeof(theirs.entry[0].name));
	theirs.entry[0].value = DSP_READY;
	our_item = smem_item_made(ITEM_SMP2P_OURS, &ours, sizeof(ours));
	uint32_t peer = smem_item_made(ITEM_SMP2P_THEIRS, &theirs, sizeof(theirs));
	stop_value_at = our_item + SMP2P_AT_VALUE(0);
	stop_reply_at = peer + SMP2P_AT_VALUE(0);
	CHECK(dsp_ask_to_stop(100), "stop request and acknowledgement over APCS bit10");
	CHECK(smem_u32(stop_value_at) == 0, "stop bit released");
	CHECK(apss_bits == 0x400 && apss_writes == 2, "request and release each ring only SMP2P");
}

static void
apcs_survey(void)
{
	phone();
	shared_memory();
	CHECK(step_survey(), "survey reads shared memory without nonexistent IPCC");
}

static void
apcs_pas_failure(void)
{
	phone();
	shared_memory();
	aoss_regs[QMP_MAGIC / 4] = QMP_MAGIC_VALUE;
	aoss_regs[QMP_VERSION / 4] = 1;
	aoss_regs[QMP_OUR_BOX / 4] = 0x800;
	aoss_regs[QMP_OUR_BOX_SIZE / 4] = QMP_MESSAGE + 4;
	mailbox_peer = true;
	image_written = true;
	scm_status = -1;
	CHECK(!step_start(), "failed PAS auth must not announce DSP ready");
	CHECK(scm_calls == 1 && !dsp_started && !rails_asked, "no running DSP/proxy vote after auth failure");
	CHECK(mailbox_messages == 2, "load-state on is followed by off on PAS failure");
	CHECK(cmd_db == NULL && rsc.base == 0, "SDM845 failure path never asks LCX/LMX");
}

static void
apcs_shutdown(void)
{
	apcs_smp2p_stop();
	aoss_regs[QMP_MAGIC / 4] = QMP_MAGIC_VALUE;
	aoss_regs[QMP_VERSION / 4] = 1;
	aoss_regs[QMP_OUR_BOX / 4] = 0x800;
	aoss_regs[QMP_OUR_BOX_SIZE / 4] = QMP_MESSAGE + 4;
	mailbox_peer = true;
	dsp_started = true;
	scm_status = -1;
	CHECK(!dsp_shutdown("test failed PAS shutdown") && dsp_started, "failed shutdown retains running state");
	CHECK(mailbox_messages == 0, "failed shutdown does not tell AOP image is off");
	scm_status = 0;
	CHECK(dsp_shutdown("test successful PAS shutdown"), "normal shutdown on APCS");
	CHECK(!dsp_started && stopped_by_its_word && scm_calls == 2, "successful shutdown clears running state");
	CHECK(mailbox_messages == 1 && cmd_db == NULL, "off message, no unwanted power vote");
}

static void
apcs_panic_stop(void)
{
	apcs_smp2p_stop();
	/* The panic path must use already mapped resources, never open a mailbox. */
	our_box = 0x800;
	aoss_regs[QMP_OUR_BOX / 4] = our_box;
	mailbox_peer = true;
	dsp_started = true;
	hakios_adsp_quiesce();
	CHECK(leaving && !dsp_started && stopped_by_its_word, "panic quiesce shuts down over APCS");
	CHECK(mailbox_messages == 1 && scm_calls == 1, "panic sends off only after PAS shutdown");
}

/* Exercise the production firmware planner/copy with the actual split files,
 * or synthetic files on any host. No TrustZone or device MMIO is used. */
static void
firmware_add(const char *name, const void *data, size_t size)
{
	if (firmware_count == sizeof(firmware) / sizeof(firmware[0])) abort();
	unsigned i = firmware_count++;
	strlcpy(firmware[i].name, name, sizeof(firmware[i].name));
	firmware[i].data = malloc(size ? size : 1);
	if (size) memcpy(firmware[i].data, data, size);
	firmware[i].size = size;
}

static void
synthetic_firmware(void)
{
	uint8_t header[52 + 3 * 32 + 16] = { 0 };
	struct elf_segment segments[3] = {
		{ .file_size = 52 + 3 * 32 },
		{ .offset = 0x1000, .file_size = 16, .flags = 2u << 24 },
		{ .type = MDT_LOAD, .paddr = 0x8c500000, .file_size = 13, .memory_size = 20 },
	};
	uint8_t data[13];
	memcpy(header, "\177ELF\1\1", 6);
	header[28] = 52;
	header[42] = 32;
	header[44] = 3;
	memcpy(header + 52, segments, sizeof(segments));
	for (unsigned i = 0; i < sizeof(data); i++) data[i] = i + 1;
	firmware_add("adsp.mdt", header, sizeof(header));
	firmware_add("adsp.b02", data, sizeof(data));
}

static void
firmware_memory(void)
{
	adsp_memory = dsp_phys = 0x8c500000;
	adsp_memory_size = dsp_size = 0x1e00000;
	/* Nonzero sentinels expose missing zero fill and overlong tail writes. */
	dsp_bytes = malloc(dsp_size + 16);
	memset(dsp_bytes, 0xa5, dsp_size + 16);
}

static void
check_firmware_copy(void)
{
	uint8_t *expected = malloc(dsp_size + 16);
	memset(expected, 0xa5, dsp_size + 16);
	for (unsigned s = 0; s < image.segments; s++) {
		uint32_t at = image.segment[s].at;
		memset(expected + at, 0, image.segment[s].memory_size);
		if (image.segment[s].file_size) memcpy(expected + at, image.segment[s].file, image.segment[s].file_size);
	}
	expected_metadata = image.header;
	expected_metadata_size = image.header_size;
	CHECK(step_header(), "PAS header/memory setup on model");
	CHECK(metadata_matched && scm_calls == 2, "PAS receives the ORIGINAL packed metadata intact");
	CHECK(step_image(), "copy and verify every firmware segment");
	CHECK(memcmp(dsp_bytes, expected, dsp_size + 16) == 0, "files, BSS, gaps and region-end sentinel match independent oracle");
	CHECK(image_written && image.segments == 0, "copy commits written state and releases source plan");
	free(expected);
}

static void
firmware_split_and_tail(void)
{
	phone();
	shared_memory();
	firmware_memory();
	synthetic_firmware();
	CHECK(step_firmware(), "packed split metadata accepted");
	if (image.segments) check_firmware_copy();
}

static void
firmware_invalid_plan(void)
{
	phone();
	firmware_memory();
	synthetic_firmware();
	CHECK(step_firmware(), "valid starting copy plan");
	image.segment[1] = image.segment[0];
	image.segment[1].at = dsp_size - 8;
	image.segments = 2;
	image_written = true;
	CHECK(!step_image() && !image_written && dsp_maps == 0, "invalid LAST segment rejected before mapping/writing FIRST segment");
	CHECK(dsp_bytes[0] == 0xa5, "failed preflight leaves RAM untouched");
	image.segment[1].at = image.size - 8;
	CHECK(!step_header() && !scm_calls && !step_image() && !dsp_maps, "crossing PAS extent inside reservation refused");
	image.segment[1].at = 16;
	CHECK(!step_header() && !scm_calls && !step_image() && !dsp_maps, "overlap with first segment's zero tail refused");
	image.segments = MAX_SEGMENTS + 1;
	CHECK(!step_header() && !scm_calls && !step_image() && !dsp_maps, "invalid segment count refused before indexing");
	image.segments = 1;
	uint32_t extent = image.size;
	image.size = dsp_size + 4096;
	CHECK(!step_header() && !scm_calls && !step_image() && !dsp_maps, "PAS extent outside reservation refused");
	image.size = extent;
	dsp_map_fails = true;
	CHECK(!step_image() && !image_written && dsp_maps == 1, "mapping failure is handled without dereference");
}

static void
firmware_metadata_bounds(void)
{
	phone();
	shared_memory();
	firmware_memory();
	synthetic_firmware();
	CHECK(step_firmware(), "valid starting metadata plan");
	const uint8_t *header = image.header;
	uint64_t size = image.header_size;
	image.header = NULL;
	CHECK(!step_header() && scm_calls == 0, "NULL metadata rejected before PAS");
	image.header = header;
	image.header_size = 0;
	CHECK(!step_header() && scm_calls == 0, "empty metadata rejected before PAS");
	image.header_size = PAGE_SIZE + 1;
	CHECK(!step_header() && scm_calls == 0, "oversize metadata rejected before bounce-buffer copy/PAS");
	image.header_size = size;
	expected_metadata = header;
	expected_metadata_size = size;
	CHECK(step_header() && metadata_matched && scm_calls == 2, "valid metadata still accepted");
}

static void
firmware_poco(void)
{
	const char *dir = getenv("ADSP_FIRMWARE_DIR");
	if (dir == NULL) abort();
	phone();
	shared_memory();
	firmware_memory();
	for (unsigned i = 0; i <= 48; i++) {
		char name[16], path[4096];
		if (i == 0) strlcpy(name, "adsp.mdt", sizeof(name));
		else snprintf(name, sizeof(name), "adsp.b%02u", i - 1);
		if (snprintf(path, sizeof(path), "%s/%s", dir, name) >= (int)sizeof(path)) abort();
		FILE *file = fopen(path, "rb");
		if (file == NULL) continue;
		if (fseek(file, 0, SEEK_END) != 0) abort();
		long size = ftell(file);
		if (size < 0 || size > dsp_size || fseek(file, 0, SEEK_SET) != 0) abort();
		uint8_t *bytes = malloc(size ? (size_t)size : 1);
		if (fread(bytes, 1, size, file) != (size_t)size) abort();
		fclose(file);
		firmware_add(name, bytes, size);
		free(bytes);
	}
	CHECK(step_firmware(), "actual POCO MDT and split files accepted by production planner");
	CHECK(image.segments == 14 && image.size == 0x1e00000, "all 14 POCO load segments span the stock 30-MiB reservation");
	if (image.segments) check_firmware_copy();
}

static void
smem_host_items(void)
{
	phone();
	shared_memory();
	CHECK(step_our_item(), "fresh boot creates host GLINK/SMP2P items");
	uint32_t size = 0;
	uint32_t descriptor = smem_item(ITEM_GLINK_DESCRIPTOR, &size);
	CHECK(descriptor != 0 && size == 32, "host descriptor allocated at correct size");
	uint32_t queue = smem_item(ITEM_GLINK_OUR_QUEUE, &size);
	CHECK(queue != 0 && size == GLINK_OUR_QUEUE_BYTES, "host TX queue allocated as 16 KiB");
	CHECK(smem_item(ITEM_GLINK_THEIR_QUEUE, &size) == 0, "peer queue never allocated by host");
	for (uint32_t i = 0; i < GLINK_OUR_QUEUE_BYTES; i++) CHECK(smem_bytes[queue + i] == 0, "new TX queue zeroed");
	CHECK(mutex_owner == 0, "hardware lock released");
	uint32_t mark = smem_u32(OURS_WITH_ADSP + offsetof(struct smem_partition, free_uncached));
	smem_bytes[queue + 32] = 0x5a;
	CHECK(step_our_item(), "existing host items reused");
	CHECK(smem_u32(OURS_WITH_ADSP + offsetof(struct smem_partition, free_uncached)) == mark &&
	    smem_bytes[queue + 32] == 0x5a, "no duplicate allocations or payload clearing on reuse");
}

/* Exercise the complete production SLIMbus client through QRTR callbacks.
 * Independent wire oracle: SELECT MASTER, ACTIVE synchronous, INACTIVE sync. */
static hakios_qrtr_receive_t slim_cb;
static hakios_qrtr_server_t slim_srv;
static unsigned slim_sends, slim_closes, slim_opens, slim_attempt;
static const char *slim_fault;
static int slim_port_token;

static struct hakios_qrtr_port *
slim_test_open(hakios_qrtr_receive_t receive, hakios_qrtr_server_t server, void *context __unused)
{
	slim_opens++; slim_cb = receive; slim_srv = server;
	return strcmp(slim_fault, "open") == 0 ? NULL : (void *)&slim_port_token;
}

static void
slim_test_close(struct hakios_qrtr_port *port)
{
	CHECK(port == (void *)&slim_port_token, "private QRTR port closed");
	slim_closes++;
}

static int
slim_test_lookup(struct hakios_qrtr_port *port __unused, uint32_t service, uint32_t version, uint32_t instance)
{
	CHECK(service == 0x301 && version == 1 && instance == 0, "lookup service 0x301 version1 instance0");
	if (strcmp(slim_fault, "lookup") == 0) return EIO;
	if (strcmp(slim_fault, "absent") == 0) return 0;
	slim_srv(NULL, true, 0x301, 2, 0, 2, 90); /* wrong version */
	slim_srv(NULL, true, 0x301, 1, 1, 2, 90); /* wrong instance */
	CHECK(!slim.server, "wrong service versions/instances ignored");
	slim_srv(NULL, true, 0x301, 1, 0, 2, 90);
	return 0;
}

static int
slim_test_send(struct hakios_qrtr_port *port, uint32_t node, uint32_t to, const void *bytes, size_t length)
{
	const uint8_t *p = bytes;
	uint16_t message = hakios_slim_u16(p + 3);
	bool select = message == 0x20, on = !select && p[10] == 2;
	uint8_t expected[21] = { 0, p[1], p[2], (uint8_t)message, 0, 14, 0,
	    1, 4, 0, select ? 0 : on ? 2 : 1, 0, 0, 0, 0x10, 4, 0, select ? 2 : 1, 0, 0, 0 };
	CHECK(port == (void *)&slim_port_token && node == 2 && to == 90, "request destination pinned");
	CHECK(length == sizeof(expected) && memcmp(p, expected, sizeof(expected)) == 0, "exact independently expected wire request");
	slim_sends++;
	if (select && strcmp(slim_fault, "select_send") == 0) return EIO;
	uint8_t reply[32] = { 2, p[1], p[2], p[3], p[4], 7, 0, 2, 4, 0, 0, 0, 0, 0 };
	if (select && strcmp(slim_fault, "select_refuse") == 0) reply[10] = 1;
	if (on) {
		slim_powered = true; /* firmware may act even when its reply is lost */
		if (strcmp(slim_fault, "active_timeout") == 0) return 0;
		if (strcmp(slim_fault, "active_refuse") == 0) reply[10] = 1;
		if (strcmp(slim_fault, "gone") == 0) {
			slim_srv(NULL, false, 0x301, 1, 0, 2, 90);
			return 0;
		}
	}
	if (!select && !on) {
		if (strcmp(slim_fault, "inactive_timeout") == 0 && slim_attempt == 0) return 0;
		slim_powered = slim_active = false;
	}
	/* Correct transaction from the wrong peer must not complete anything. */
	slim_cb(NULL, 3, 90, reply, 14);
	slim_cb(NULL, 2, 91, reply, 14);
	CHECK(!slim.answered, "wrong endpoint replies ignored");
	reply[1] ^= 0x80;
	slim_cb(NULL, 2, 90, reply, 14);
	reply[1] ^= 0x80;
	reply[3] ^= 1;
	slim_cb(NULL, 2, 90, reply, 14);
	reply[3] ^= 1;
	CHECK(!slim.answered, "wrong transaction and message ignored");
	/* Every truncated prefix and an otherwise valid envelope without result. */
	for (size_t i = 0; i < 14; i++) slim_cb(NULL, 2, 90, reply, i);
	reply[7] = 3;
	slim_cb(NULL, 2, 90, reply, 14);
	reply[7] = 2;
	CHECK(!slim.answered, "malformed/missing result rejected");
	if (on && strcmp(slim_fault, "malformed") == 0) return 0;
	/* Add a valid unknown TLV; exact envelope parsing must accept it. */
	reply[5] = 11; reply[14] = 0x80; reply[15] = 1; reply[16] = 0; reply[17] = 0x55;
	slim_cb(NULL, 2, 90, reply, 18);
	if (on && reply[10] == 0) slim_active = true;
	return 0;
}

static const struct hakios_qrtr_ops slim_test_ops = {
	.open = slim_test_open, .send = slim_test_send, .lookup = slim_test_lookup, .close = slim_test_close,
};

static void
slim_client(void)
{
	phone();
	struct hakios_board b = *adsp_test_board();
	b.soc = "sdm845";
	b.slimbus.ngd = 0x171c0000; b.slimbus.bam = 0x17184000;
	dsp_started = audio_up = true;
	slim_fault = getenv("SLIM_FAULT");
	if (slim_fault == NULL) slim_fault = "none";
	slim_bad_map = strcmp(slim_fault, "mapping") == 0;
	slim_invalid_id = strcmp(slim_fault, "identity") == 0;
	if (strcmp(slim_fault, "gating") == 0) {
		CHECK(!slimbus_probe(NULL, &slim_test_ops), "missing board refused");
		b.soc = "sm7325";
		CHECK(!slimbus_probe(&b, &slim_test_ops), "wrong SoC refused");
		b.soc = "sdm845"; b.slimbus.ngd++;
		CHECK(!slimbus_probe(&b, &slim_test_ops), "wrong address refused");
		b.slimbus.ngd--; audio_up = false;
		CHECK(!slimbus_probe(&b, &slim_test_ops), "APR readiness required");
		audio_up = true; dsp_started = false;
		CHECK(!slimbus_probe(&b, &slim_test_ops) && slim_opens == 0 && slim_maps == 0, "stopped DSP refused without effects");
		return;
	}
	bool ok = slimbus_probe(&b, &slim_test_ops);
	CHECK(ok == (strcmp(slim_fault, "none") == 0), "only completely successful probe returns success (%s)", slim_fault);
	bool read = strcmp(slim_fault, "none") == 0 || slim_bad_map || slim_invalid_id || strcmp(slim_fault, "inactive_timeout") == 0;
	CHECK(slim_maps == (read ? 2u : 0u) && slim_reads == (read && !slim_bad_map ? 3u : 0u), "no MMIO before confirmed ACTIVE");
	CHECK(slim_unmaps == (read ? slim_bad_map ? 1u : 2u : 0u), "all acquired mappings returned");
	if (strcmp(slim_fault, "inactive_timeout") == 0) {
		CHECK(slim.port != NULL && slim.power_maybe && slim_closes == 0, "unknown OFF retains cleanup state");
		CHECK(!slimbus_probe(&b, &slim_test_ops), "no re-entry with uncertain power");
		slim_attempt++;
		slimbus_stop();
		CHECK(!slim.power_maybe && !slim_powered && slim_closes == 1, "normal stop retries INACTIVE before close");
	} else if (strcmp(slim_fault, "gone") == 0) {
		CHECK(slim.power_maybe, "server loss preserves uncertain vote");
		slimbus_stop();
		slimbus_stopped();
		CHECK(!slim.power_maybe && slim.port == NULL, "confirmed PAS shutdown retires lost service state");
	} else {
		CHECK(slim.port == NULL && !slim.power_maybe, "clean session returned");
	}
	CHECK(slim_opens == 1 && slim_closes == (strcmp(slim_fault, "open") == 0 ? 0u : 1u), "port lifetime balanced");
}

static void
slim_wire_validation(void)
{
	uint8_t reply[32] = { 2, 1, 0, 0x21, 0, 7, 0, 2, 4, 0, 0, 0, 0, 0 };
	uint16_t result = 99, error = 99;
	CHECK(hakios_slim_response(reply, 14, 1, 0x21, &result, &error) && result == 0 && error == 0, "valid success");
	reply[5] = 14; memcpy(reply + 14, reply + 7, 7);
	CHECK(!hakios_slim_response(reply, 21, 1, 0x21, &result, &error), "duplicate result refused");
	reply[5] = 8;
	CHECK(!hakios_slim_response(reply, 15, 1, 0x21, &result, &error), "trailing malformed TLV after success refused");
	reply[5] = 7; reply[8] = 5;
	CHECK(!hakios_slim_response(reply, 14, 1, 0x21, &result, &error), "overlong result refused");
	uint8_t request[21];
	CHECK(hakios_slim_request(request, 0, 0x20, 0, true) == 0 &&
	    hakios_slim_request(request, 1, 0x99, 0, true) == 0, "invalid requests rejected");
}

static void
smem_allocation_failures(void)
{
	phone();
	shared_memory();
	struct smem_partition header;
	memcpy(&header, smem_bytes + OURS_WITH_ADSP, sizeof(header));
	header.free_cached = header.free_uncached + 8;
	memcpy(smem_bytes + OURS_WITH_ADSP, &header, sizeof(header));
	CHECK(!step_our_item() && mutex_owner == 0, "no-space failure releases lock");
	CHECK(smem_u32(OURS_WITH_ADSP + offsetof(struct smem_partition, free_uncached)) == sizeof(header), "no-space leaves allocation mark intact");
	header.free_cached = header.size;
	header.free_uncached = header.size + 8;
	memcpy(smem_bytes + OURS_WITH_ADSP, &header, sizeof(header));
	CHECK(!our_item_make(OURS_WITH_ADSP, 479, 0x4000) && mutex_owner == 0, "malformed partition marks rejected");
	header.free_uncached = sizeof(header);
	memcpy(smem_bytes + OURS_WITH_ADSP, &header, sizeof(header));
	mutex_busy = true;
	CHECK(!our_item_make(OURS_WITH_ADSP, 479, 0x4000), "foreign hardware lock not stolen");
	CHECK(smem_u32(OURS_WITH_ADSP + offsetof(struct smem_partition, free_uncached)) == sizeof(header), "busy lock leaves partition intact");
}

static void
apcs_xo_failures(void)
{
	phone();
	shared_memory();
	apcs_board.adsp.rpmh_xo = true;
	image_written = true;
	xo_fail_on = true;
	CHECK(!step_start() && xo_on == 1 && xo_off == 1 && scm_calls == 0, "XO acquire failure aborts before PAS and attempts cleanup");
	xo_fail_on = false;
	xo_fail_off = true;
	CHECK(!step_start() && xo_asked && scm_calls == 0, "mailbox failure retains failed XO cleanup");
	xo_fail_off = false;
	steps_over(0);
	CHECK(!xo_asked && !dsp_started, "failed-start cleanup retried even with no running DSP");
	aoss_regs[QMP_MAGIC / 4] = QMP_MAGIC_VALUE;
	aoss_regs[QMP_VERSION / 4] = 1;
	aoss_regs[QMP_OUR_BOX / 4] = 0x800;
	aoss_regs[QMP_OUR_BOX_SIZE / 4] = QMP_MESSAGE + 4;
	mailbox_peer = true;
	scm_status = -1;
	CHECK(!step_start() && scm_calls == 1 && !xo_asked && !dsp_started, "PAS failure releases XO after OFF notification");
}

static void
apcs_xo_shutdown(void)
{
	apcs_smp2p_stop();
	apcs_board.adsp.rpmh_xo = true;
	xo_asked = true;
#ifdef ADSP_REAL_XO
	CHECK(real_xo_vote(HAKIOS_XO_ADSP, true, false), "real owner acquired before shutdown");
#endif
	dsp_started = true;
	scm_status = -1;
	CHECK(!dsp_shutdown("failed") && xo_off == 0 && xo_asked, "PAS shutdown failure must keep XO");
	scm_status = 0;
	xo_fail_off = true;
	CHECK(!dsp_shutdown("off vote failed") && !dsp_started && xo_asked, "failed OFF retains cleanup state despite stopped DSP");
	xo_fail_off = false;
	hakios_adsp_quiesce();
	CHECK(!xo_asked && xo_quiescing && xo_off == 2, "panic retries pending release without running DSP");
}

static void
apcs_xo_handover(void)
{
	apcs_smp2p_stop();
	apcs_board.adsp.rpmh_xo = true;
	aoss_regs[QMP_MAGIC / 4] = QMP_MAGIC_VALUE;
	aoss_regs[QMP_VERSION / 4] = 1;
	aoss_regs[QMP_OUR_BOX / 4] = 0x800;
	aoss_regs[QMP_OUR_BOX_SIZE / 4] = QMP_MESSAGE + 4;
	mailbox_peer = true;
	smem_set_u32(stop_reply_at, 0);
	ready_on_auth = true;
	image_written = true;
	CHECK(step_start() && dsp_started, "DSP readiness and handover after modeled PAS authentication");
	CHECK(xo_on == 1 && xo_off == 1 && !xo_asked, "handover releases host XO proxy exactly once");
	CHECK(dsp_shutdown("after handover") && xo_off == 1, "shutdown after handover never double releases");
#ifdef ADSP_REAL_XO
	CHECK(xo_model.sends == 2 && xo_model.sent[0].data == 3 && xo_model.sent[1].data == 0 && xo_users == 0,
	    "production ADSP handover drives production owner ON/OFF through RSC");
#endif
}

#ifdef ADSP_REAL_XO
static void
apcs_xo_other_owner(void)
{
	apcs_xo_handover();
	CHECK(real_xo_vote(HAKIOS_XO_WIFI, true, false), "Wi-Fi acquires shared XO");
	smem_set_u32(stop_reply_at, 0);
	image_written = true; /* model the image reload required for every PAS start */
	CHECK(step_start() && dsp_started && !xo_asked, "second DSP handover");
	CHECK(xo_model.sends == 3 && xo_users == (1u << HAKIOS_XO_WIFI), "DSP handover preserves Wi-Fi active vote");
	CHECK(dsp_shutdown("other owner") && xo_model.sends == 3, "DSP shutdown preserves Wi-Fi vote");
	CHECK(real_xo_vote(HAKIOS_XO_WIFI, false, false) && xo_model.sends == 4 && xo_users == 0, "last real owner sends OFF");
}
#endif

static const struct {
	const char *name;
	void (*run)(void);
} scenarios[] = {
#ifndef ADSP_REAL_XO
	{ "intent_answer_own_channel", intent_answer_own_channel },
	{ "intent_told_again", intent_told_again },
	{ "dsp_gives_up", dsp_gives_up },
	{ "dsp_text_filtered", dsp_text_filtered },
	{ "qrtr_hello_again", qrtr_hello_again },
	{ "apcs_mailbox_and_power", apcs_mailbox_and_power },
	{ "apcs_smp2p_stop", apcs_smp2p_stop },
	{ "apcs_survey", apcs_survey },
	{ "apcs_pas_failure", apcs_pas_failure },
	{ "apcs_shutdown", apcs_shutdown },
	{ "apcs_panic_stop", apcs_panic_stop },
	{ "firmware_split_and_tail", firmware_split_and_tail },
	{ "firmware_invalid_plan", firmware_invalid_plan },
	{ "firmware_metadata_bounds", firmware_metadata_bounds },
	{ "firmware_poco", firmware_poco },
	{ "smem_host_items", smem_host_items },
	{ "smem_allocation_failures", smem_allocation_failures },
	{ "slim_client", slim_client },
	{ "slim_wire_validation", slim_wire_validation },
#endif
	{ "apcs_xo_failures", apcs_xo_failures },
	{ "apcs_xo_shutdown", apcs_xo_shutdown },
	{ "apcs_xo_handover", apcs_xo_handover },
#ifdef ADSP_REAL_XO
	{ "apcs_xo_other_owner", apcs_xo_other_owner },
#endif
};

int
main(int argc, char **argv)
{
	/* Run the same production GLINK scenarios on BOTH transports. */
	if (argc >= 2 && strncmp(argv[1], "apcs_", 5) == 0) run_apcs = true;
	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
			if (strncmp(scenarios[i].name, "apcs_", 5) != 0) printf("apcs_%s\n", scenarios[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0 ||
		    (run_apcs && strcmp(argv[1] + 5, scenarios[i].name) == 0)) {
			if (freopen("/dev/null", "w", stdout) == NULL) {
				return 2;
			}
			scenarios[i].run();
#ifdef ADSP_REAL_XO
			CHECK(canary_whole() && xo_model.elsewhere == 0 && xo_model.changed_while_sent == 0 && xo_model.irq_enable == 6,
			    "integrated owner preserves command DB and RSC ownership");
#endif
			if (run_apcs) {
				CHECK(ipcc_reads == 0 && ipcc_writes == 0 && ipcc.base == 0, "APCS must never map/read/write IPCC");
				CHECK(apss_reads == 0, "APCS IPC register is write-only");
			}
			fprintf(stderr, "%-24s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
