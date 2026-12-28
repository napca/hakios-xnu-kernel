/* Copyright (c) 2026 yanei */
/*
 * The Mi 8's (SDM845) remote processors -- modem (MPSS), audio DSP, sensors, compute -- and the shared memory they talk
 * through: the common ground under the Wi-Fi (the WCN3990's firmware is loaded and served by the modem, docs/wifi-plan.md)
 * and, later, the sound. Nothing here is touched unless the boot-arg mi8rp_step=N asks for it, and a step only does what
 * its line below says.
 *
 *   1  reads   SMEM (dt: qcom,smem@86000000, 2 MB): the table of contents at its end, the partitions between us and each
 *              remote processor, their items, the SMP2P and GLINK items of the modem and the audio DSP -- what XBL/ABL/UEFI
 *              left there, and whether any remote processor has run since the phone was started. Writes nothing.
 *
 *   2  reads   the SoC's locks for SMEM (dt: qcom,ipc-spinlock-sfpb@1f40000 = Linux's qcom,tcsr-mutex: a lock every 0x1000, SMEM
 *              uses the fourth): who holds each. This block is touched here for the first time.
 *   3  writes  takes SMEM's lock the way Linux's qcom_hwspinlock does (write 1, it reads back 1 when ours), and gives it back
 *              (write 0). Nothing in SMEM changes.
 *   4  writes  RAM only: our SMP2P item in the partition with the modem (428; theirs is 435) and with the audio DSP (429;
 *              theirs 443), made as Linux's qcom_smem_alloc_private() makes one, filled in and valid, with the entries Linux
 *              declares ("master-kernel" ...). No doorbell is rung, no remote processor is started: whoever starts later
 *              finds the item there, as it would after Linux.
 *
 *   5  reads   the firmware in the phone's own "modem" partition (FAT16, 4096-byte sectors; image/): adsp.mdt, mba.mbn, modem.mdt,
 *              wlanmdsp.mbn, the board data; checks the audio DSP's and the modem's headers against their segment files and
 *              against the memory the dt reserves for them. Read only, through redwood_ufs_read_named().
 *
 *   6  writes  the always-on processor's (AOP, which runs RPMh) mailbox, QMP in its message RAM at 0xc300000: opened as Linux's
 *              qmp_open() does, then "{class: image, res: load_state, name: adsp, val: on}" and straight after it "... val: off"
 *              (what qcom_q6v5_pas sends around a start); the doorbell is bit 0 of the APCS register 0x1799000c. Also reads the
 *              levels RPMh keeps for "cx.lvl". No remote processor is started.
 *   7  asks    TrustZone to take the audio DSP's header (PAS image 1) and where the image will be (0x8c500000, 30 MB); then
 *              writes the image's segments from the 'modem' partition into that memory and reads them back. Not started.
 *   8  starts  the audio DSP: RPMh asked for CX at its top level (Linux's proxy vote; never given back here: what the phone's
 *              own votes were is not known and a lower one could starve it), the AOP told "on", TrustZone asked to authenticate
 *              and release it; our SMP2P item answered; watched for mi8rp_wait seconds (default 10) for its "slave-kernel" word
 *              to say up (bit 1); then asked to stop (our "master-kernel" bit 0, its stop-ack bit 3), shut down by
 *              TrustZone, the AOP told "off". Refused when its SMP2P item (443) is already there (a start before this one)
 *              unless mi8rp_again=1.
 *
 *   boot-arg mi8rp_mss=N (independent of mi8rp_step), docs/modem-boot-plan.md:
 *   1  (W2a) reads   the GCC branch clocks the modem subsystem needs (enable and halt words), the RPMh levels of cx/mx/mss, the three
 *                    AXI halt ports in TCSR. Nothing of the modem subsystem itself is touched.
 *   2  (W2b) writes  QMP "modem on"; RPMh: cx and mx at their top, mss at its top; the seven GCC clocks on (each waited for, as
 *                    Linux's clk_branch2); read back; then the clocks it turned on off again, the mss rail given back (position 0),
 *                    QMP "modem off". The cx and mx votes stay, as in step 8. Still nothing of the modem subsystem is touched.
 *
 * Layout and constants are Linux's (drivers/soc/qcom/smem.c: "$TOC" version 1, "$PRT" partitions, entries with canary
 * 0xa5a5, host 0xfffe = global) and the dt of this phone (MI8-firmware/work/mi8-dtb/36.dts). redwood_adsp.c / redwood_wifi.c
 * have the same code for the POCO X5 Pro's memory at 0x80900000; the Mi 8's is at 0x86000000.
 *
 * Lines go to the loader's log (loader_log_putc) as well as the kernel's: it is the only log that comes back when the kernel
 * is stopped early (EXP-0137), and it holds 32 KB, so keep them few.
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <vm/memory_types.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>
#include <sys/errno.h>
#include <sys/param.h>
#include "mi8_glink.h"
#include "mi8_audio.h"
#include "mi8_tas2557.h"
#include "mi8_audio_pcm.h"
#include "mi8_audio_smmu.h"
#include "mi8_hostsvc.h"
#include "mi8_wlfw.h"
#include "mdt.h"
#include <sys/board/input.h>

extern void RedwoodOLYHALStart(void);
#include "mi8_audio_sink.h"
#include "mi8_audio_ring.h"
#include "mi8_lx.h"
#include "peripheral.h"
#include <sys/board/lx.h>
#include <sys/board/input.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
extern void loader_log_putc(char c);
extern uint64_t kvtophys(vm_offset_t va);
extern void ml_io_unmap(vm_offset_t addr, vm_size_t sz);
extern kern_return_t thread_terminate(thread_t thread);

void mi8_rproc_init(void);
void mi8_rproc_smmu_log(const char *);

/* Only the explicit playback worker uses the compact boot log and deadline.
 * Other threads (including Wi-Fi/modem) retain their existing logging/timing. */
static thread_t audio_play_thread;
static bool audio_play_brief, audio_play_locked;
static bool audio_ring_stream;
static bool audio_clip_stream;
static bool audio_session_stream;
static uint64_t audio_play_until;
static char audio_play_note[400];
/* audio=2: the worker's own lines, kept for the loader's return (the GPU desktop's log is far
 * longer than the 32 KiB the loader keeps). One writer (the worker); read after it has finished
 * or, at the return, with the other processors parked. */
static bool audio_tail_on;
static char audio_tail[16384];
static unsigned audio_tail_len;
static void audio_tail_append(const char *line,unsigned n) {
 unsigned capacity=audio_session_stream?sizeof(audio_tail):8192;
 if(audio_ring_stream || audio_session_stream){
  if(n>=capacity){line+=n-(capacity-1);n=capacity-1;}
  if(n>=capacity-audio_tail_len){
   unsigned discard=n-(capacity-audio_tail_len)+1;
   memmove(audio_tail,audio_tail+discard,audio_tail_len-discard);audio_tail_len-=discard;
  }
 }
 if(n<capacity-audio_tail_len){memcpy(audio_tail+audio_tail_len,line,n);audio_tail_len+=n;audio_tail[audio_tail_len]=0;}
}

const char *mi8_rproc_audio_tail(unsigned *length);
const char *
mi8_rproc_audio_tail(unsigned *length)
{
	*length = audio_tail_on ? audio_tail_len : 0;
	return audio_tail;
}
static bool audio_play_worker(void) { return audio_play_thread && current_thread() == audio_play_thread; }
static int say(const char *format, ...) __printflike(1, 2);
static uint64_t now_us(void);

static bool
says_dsp_state(const char *line)
{
	static const char *const marks[] = { "entry says", "last words", "LAST WORDS" };
	for (unsigned m = 0; m < sizeof(marks) / sizeof(marks[0]); m++) {
		size_t n = strlen(marks[m]);
		for (const char *c = line; *c != 0; c++) {
			if (strncmp(c, marks[m], n) == 0) return true;
		}
	}
	return false;
}

static int
say(const char *format, ...)
{
	char line[400];
	va_list list;
	int length;

	va_start(list, format);
	length = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	/* the DSP's own state (its SMP2P entry, its last words) is kept even in the compact log */
	if (audio_play_brief && audio_play_worker() && !says_dsp_state(line)) {
		strlcpy(audio_play_note, line, sizeof(audio_play_note)); return length;
	}
	/* the time since the kernel began, for the loader's log, which has none of its own (EXP-0221: where the minutes go) */
	if (line[0] == 'm' && line[1] == 'i') {
		uint64_t now = mach_absolute_time(), ns;
		char stamp[24];

		absolutetime_to_nanoseconds(now, &ns);
		for (const char *c = stamp; c < stamp + snprintf(stamp, sizeof(stamp), "%llu.%03llu ", ns / NSEC_PER_SEC, ns / NSEC_PER_MSEC % 1000); c++) {
			loader_log_putc(*c);
		}
	}
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
	if (audio_tail_on && audio_play_worker()) audio_tail_append(line,(unsigned)strnlen(line,sizeof(line)));
	printf("%s", line);
	return length;
}

/* ---- SMEM (as in redwood_adsp.c, with this phone's address) ----------------------------------------- */

#define SMEM_PHYS               0x86000000UL
#define SMEM_SIZE               0x00200000u
#define SMEM_US                 0
#define SMEM_MODEM              1               /* dt: qcom,remote-pid of qcom,smp2p-modem and qcom,glink-smem-native-xprt-modem */
#define SMEM_ADSP               2
#define SMEM_DSPS               3
#define SMEM_CDSP               5
#define SMEM_GLOBAL             0xfffe
#define SMEM_CANARY             0xa5a5
#define SMEM_VERSION_WORD       (0x40 + 4 * 7)  /* of the old header at the start: the boot loader's word, [31:16]; 12 = partitions */

struct smem_table_entry {
	uint32_t offset, size, flags;
	uint16_t host0, host1;
	uint32_t cacheline, reserved[7];
};
struct smem_table {
	uint8_t magic[4];
	uint32_t version, count, reserved[5];
};
struct smem_partition {
	uint8_t magic[4];
	uint16_t host0, host1;
	uint32_t size, free_uncached, free_cached, reserved[3];
};
struct smem_entry {
	uint16_t canary, item;
	uint32_t size;
	uint16_t padding_data, padding_header;
	uint32_t reserved;
};
struct smem_item {
	uint32_t item, offset, size;
};

/*
 * Items worth looking for (Linux: SMP2P, GLINK, SMEM users; dt: qcom,smem of qcom,smp2p-*). The modem's SMP2P pair is
 * <427 428> on the sdm845's dt of Android; Linux's sdm845.dtsi has <443 429> for every remote, each in its own partition.
 * GLINK's descriptor and FIFO are items 478 and 479 of the partition of the two hosts.
 */
#define ITEM_SMP2P_THEIRS       443
#define ITEM_SMP2P_OURS         429
#define ITEM_SMP2P_THEIRS_ALT   435             /* the modem's: Linux sdm845.dtsi qcom,smem = <435>, <428> for mpss */
#define ITEM_SMP2P_OURS_ALT     428
#define ITEM_GLINK_DESCRIPTOR   478
#define ITEM_GLINK_FIFO         479
#define ITEM_CRASH_REASON       421             /* 421 + remote pid: the reason a remote processor gave when it died */

static const volatile uint8_t *smem;

static bool
smem_peek(uint64_t offset, void *to, uint32_t size)
{
	if (smem == NULL) {
		smem = (const volatile uint8_t *)ml_io_map_unmappable(SMEM_PHYS, SMEM_SIZE, VM_WIMG_WCOMB);
	}
	if (offset + size > SMEM_SIZE) {
		return false;
	}
	for (uint32_t i = 0; i < size; i++) {
		((uint8_t *)to)[i] = smem[offset + i];
	}
	return true;
}

static uint32_t
smem_word(uint32_t offset)
{
	uint32_t value = 0;

	smem_peek(offset, &value, sizeof(value));
	return value;
}

static bool
smem_table(struct smem_table *table)
{
	return smem_peek(SMEM_SIZE - 0x1000, table, sizeof(*table)) && memcmp(table->magic, "$TOC", 4) == 0 && table->version == 1 &&
	       table->count <= 64;
}

/* The partition of two hosts: where it is (0: none), how big, and its cache line. */
static uint32_t
smem_partition(uint16_t one, uint16_t other, uint32_t *cacheline, uint32_t *size)
{
	struct smem_table table;
	struct smem_table_entry entry;
	struct smem_partition header;

	if (!smem_table(&table)) {
		return 0;
	}
	for (uint32_t i = 0; i < table.count; i++) {
		if (!smem_peek(SMEM_SIZE - 0x1000 + sizeof(table) + i * sizeof(entry), &entry, sizeof(entry)) || entry.offset == 0 ||
		    entry.size == 0) {
			continue;
		}
		if (!((entry.host0 == one && entry.host1 == other) || (entry.host0 == other && entry.host1 == one))) {
			continue;
		}
		if ((uint64_t)entry.offset + entry.size > SMEM_SIZE - 0x1000 || !smem_peek(entry.offset, &header, sizeof(header)) ||
		    memcmp(header.magic, "$PRT", 4) != 0 || header.size != entry.size) {
			return 0;
		}
		*cacheline = entry.cacheline;
		*size = entry.size;
		return entry.offset;
	}
	return 0;
}

static unsigned
smem_items(uint32_t partition, uint32_t cacheline, struct smem_item *found, unsigned max)
{
	struct smem_partition header;
	struct smem_entry entry;
	uint32_t at, step_back;
	unsigned count = 0;

	if (partition == 0 || !smem_peek(partition, &header, sizeof(header)) || header.free_uncached > header.size ||
	    header.free_cached > header.size) {
		return 0;
	}
	for (at = sizeof(header); at + sizeof(entry) <= header.free_uncached;) {
		if (!smem_peek(partition + at, &entry, sizeof(entry)) || entry.canary != SMEM_CANARY || entry.size > header.size) {
			break;
		}
		if (count < max) {
			found[count].item = entry.item;
			found[count].offset = partition + at + sizeof(entry) + entry.padding_header;
			found[count].size = entry.size - entry.padding_data;
		}
		count++;
		at += sizeof(entry) + entry.padding_header + entry.size;
	}
	if (cacheline == 0 || (cacheline & (cacheline - 1))) {
		return count;
	}
	step_back = ((uint32_t)sizeof(entry) + cacheline - 1) & ~(cacheline - 1);
	for (at = header.size - step_back; at > header.free_cached && at < header.size;) {
		if (!smem_peek(partition + at, &entry, sizeof(entry)) || entry.canary != SMEM_CANARY || entry.size > at) {
			break;
		}
		if (count < max) {
			found[count].item = entry.item;
			found[count].offset = partition + at - entry.size;
			found[count].size = entry.size - entry.padding_data;
		}
		count++;
		if (entry.size + step_back > at) {
			break;
		}
		at -= entry.size + step_back;
	}
	return count;
}

#define MAX_ITEMS 192

static struct smem_item found[MAX_ITEMS];

static const char *
host_name(uint16_t host)
{
	switch (host) {
	case 0: return "apps";
	case 1: return "modem";
	case 2: return "adsp";
	case 3: return "dsps";
	case 4: return "wcnss";
	case 5: return "cdsp";
	case SMEM_GLOBAL: return "global";
	default: return "?";
	}
}

static const struct smem_item *
find_item(unsigned count, uint32_t item)
{
	for (unsigned i = 0; i < count && i < MAX_ITEMS; i++) {
		if (found[i].item == item) {
			return &found[i];
		}
	}
	return NULL;
}

/* A SMP2P item (redwood_adsp.c: struct smp2p): its header and the named 32-bit entries. */
static void
show_smp2p(const char *who, uint32_t offset, uint32_t size)
{
	uint32_t magic = smem_word(offset), version = smem_word(offset + 4), pids = smem_word(offset + 8);
	uint32_t counts = smem_word(offset + 12), flags = smem_word(offset + 16);
	char line[320];
	int at = 0;

	say("mi8rp: 1:   smp2p %s at %#lx (%u bytes): magic %#x version %u pids %#x counts %#x flags %#x\n", who, SMEM_PHYS + offset, size,
	    magic, version, pids, counts, flags);
	if (magic != 0x504d5324) {
		return;
	}
	for (uint32_t i = 0; i < (counts >> 16) && i < 16; i++) {
		uint8_t name[17];

		smem_peek(offset + 20 + 20 * i, name, 16);
		name[16] = 0;
		at += snprintf(line + at, sizeof(line) - (size_t)at, " %s=%#x", name, smem_word(offset + 36 + 20 * i));
	}
	say("mi8rp: 1:     entries:%s\n", line);
}

static void
survey_partition(uint16_t other)
{
	struct smem_partition header;
	uint32_t cacheline = 0, size = 0, partition = other == SMEM_GLOBAL ? smem_partition(SMEM_GLOBAL, SMEM_GLOBAL, &cacheline, &size) :
	    smem_partition(SMEM_US, other, &cacheline, &size);
	unsigned count;
	char line[320];

	if (partition == 0 || !smem_peek(partition, &header, sizeof(header))) {
		say("mi8rp: 1: partition %s: none\n", host_name(other));
		return;
	}
	count = smem_items(partition, cacheline, found, MAX_ITEMS);
	say("mi8rp: 1: partition %s: at %#lx, %#x bytes, cacheline %u, free %#x, %u items\n", host_name(other),
	    SMEM_PHYS + partition, size, cacheline, header.free_cached - header.free_uncached, count);
	for (unsigned i = 0; i < count && i < MAX_ITEMS;) {
		int at = 0;

		for (unsigned n = 0; n < 12 && i < count && i < MAX_ITEMS; n++, i++) {
			at += snprintf(line + at, sizeof(line) - (size_t)at, " %u(%u)", found[i].item, found[i].size);
		}
		say("mi8rp: 1:   items(bytes):%s\n", line);
	}
	if (other != SMEM_GLOBAL) {
		const struct smem_item *item;

		if ((item = find_item(count, ITEM_SMP2P_THEIRS)) != NULL) {
			show_smp2p("theirs (443)", item->offset, item->size);
		}
		if ((item = find_item(count, ITEM_SMP2P_OURS)) != NULL) {
			show_smp2p("ours (429)", item->offset, item->size);
		}
		if ((item = find_item(count, ITEM_SMP2P_THEIRS_ALT)) != NULL) {
			show_smp2p("theirs (435)", item->offset, item->size);
		}
		if ((item = find_item(count, ITEM_SMP2P_OURS_ALT)) != NULL) {
			show_smp2p("ours (428)", item->offset, item->size);
		}
		say("mi8rp: 1:   glink descriptor (478): %s, fifo (479): %s\n", find_item(count, ITEM_GLINK_DESCRIPTOR) ? "there" : "none",
		    find_item(count, ITEM_GLINK_FIFO) ? "there" : "none");
	}
}

/* Step 1: read everything, write nothing. */
static void
step_survey(void)
{
	struct smem_table table;
	struct smem_table_entry entry;

	say("mi8rp: step 1: reads SMEM (%#lx, %#x bytes)\n", SMEM_PHYS, SMEM_SIZE);
	say("mi8rp: 1: old header: word 0 %#x, version word (at %#x) %#x (partitions when [31:16] is 12)\n", smem_word(0), SMEM_VERSION_WORD,
	    smem_word(SMEM_VERSION_WORD));
	if (!smem_table(&table)) {
		struct smem_table raw;

		smem_peek(SMEM_SIZE - 0x1000, &raw, sizeof(raw));
		say("mi8rp: 1: no table of contents at the end ('%c%c%c%c', version %u, %u entries): stops\n", raw.magic[0], raw.magic[1],
		    raw.magic[2], raw.magic[3], raw.version, raw.count);
		return;
	}
	say("mi8rp: 1: table of contents: %u partitions\n", table.count);
	for (uint32_t i = 0; i < table.count; i++) {
		if (smem_peek(SMEM_SIZE - 0x1000 + sizeof(table) + i * sizeof(entry), &entry, sizeof(entry))) {
			say("mi8rp: 1:   [%u] %s <-> %s at %#x, size %#x, flags %#x, cacheline %u\n", i, host_name(entry.host0),
			    host_name(entry.host1), entry.offset, entry.size, entry.flags, entry.cacheline);
		}
	}
	survey_partition(SMEM_GLOBAL);
	survey_partition(SMEM_MODEM);
	survey_partition(SMEM_ADSP);
	survey_partition(SMEM_DSPS);
	survey_partition(SMEM_CDSP);
	say("mi8rp: step 1 done: nothing was written\n");
}


/* ---- step 2, 3: the lock for SMEM ----------------------------------------------------------------- */

static uint32_t pause_ms = 1500;        /* mi8rp_pause: what the loader needs to note the last line before a first touch */

static void
announce(uint32_t step, const char *what)
{
	say("mi8rp: step %u: %s\n", step, what);
	if (pause_ms) {
		delay_for_interval(pause_ms, NSEC_PER_MSEC);
	}
}

static uint32_t __attribute__((noinline))
rd(vm_offset_t address)
{
	uint32_t value;

	__asm__ volatile ("ldr %w0, [%1]" : "=r" (value) : "r" (address) : "memory");
	return value;
}

static void __attribute__((noinline))
wr(vm_offset_t address, uint32_t value)
{
	__asm__ volatile ("str %w0, [%1]" : : "r" (value), "r" (address) : "memory");
}

static void
settle(void)
{
	__asm__ volatile ("dsb sy");
}

/* A VM_WIMG_WCOMB mapping is Device-class memory: every access must be aligned to its own size,
 * and bcopy() does not honour that. It ends a copy with an overlapping pair of 16-byte stores at
 * dst+len-32, which is 8-byte unaligned whenever len is not a multiple of 8, and that aborts here
 * (the "Unaligned kernel data abort" that stopped mss_w2e() writing modem.mdt's 8412-byte metadata
 * over mba.mbn; mba.mbn itself is a multiple of 16 so its copy survived). Linux does not see this
 * because its MBA region comes from dma_alloc_coherent(), which is normal non-cacheable memory, and
 * unaligned accesses are legal there. So the regions the modem reads back are written and checked
 * one aligned 8-byte word at a time, exactly as the ADSP image walk above does, with byte loops for
 * what a word cannot cover. `from`/`want` NULL means zero. */
static void
wcomb_fill(vm_offset_t io, const uint8_t *from, size_t length)
{
	size_t at = 0;

	while (at < length && ((io + at) & 7) != 0) {            /* the head, up to 8-aligned */
		*(volatile uint8_t *)(io + at) = from != NULL ? from[at] : 0;
		at++;
	}
	while (at + 8 <= length) {
		uint64_t word = 0;

		if (from != NULL) {
			memcpy(&word, from + at, 8);          /* normal memory: unaligned is fine */
		}
		*(volatile uint64_t *)(io + at) = word;
		at += 8;
	}
	while (at < length) {                                     /* the tail, up to 7 bytes */
		*(volatile uint8_t *)(io + at) = from != NULL ? from[at] : 0;
		at++;
	}
}

/* the same aligned walk, reading it back: false as soon as a byte differs from `want` */
static bool
wcomb_check(vm_offset_t io, const uint8_t *want, size_t length)
{
	size_t at = 0;

	while (at < length && ((io + at) & 7) != 0) {
		if (*(volatile uint8_t *)(io + at) != (want != NULL ? want[at] : 0)) return false;
		at++;
	}
	while (at + 8 <= length) {
		uint64_t word = *(volatile uint64_t *)(io + at), expect = 0;

		if (want != NULL) {
			memcpy(&expect, want + at, 8);
		}
		if (word != expect) return false;
		at += 8;
	}
	while (at < length) {
		if (*(volatile uint8_t *)(io + at) != (want != NULL ? want[at] : 0)) return false;
		at++;
	}
	return true;
}

#define MUTEX_PHYS              0x01f40000ul    /* dt: qcom,ipc-spinlock-sfpb@1f40000, 8 locks (Linux: syscon, stride 0x1000) */
#define MUTEX_SIZE              0x8000u
#define MUTEX_SMEM              3               /* Linux sdm845.dtsi: smem hwlocks = <&tcsr_mutex 3> */
#define MUTEX_STRIDE            0x1000u
#define LOCK_US                 1u              /* the application processor's number (qcom_hwspinlock.c) */

/* Only the explicit ADSP/GLINK experiment adds AP-thread serialization.
 * The hardware SMEM owner number alone cannot distinguish two AP threads. */
static bool adsp_shared_serial;
static LCK_GRP_DECLARE(remote_lock_group, "mi8-remote-shared");
static LCK_MTX_DECLARE(remote_shared_lock, &remote_lock_group);

static vm_offset_t mutex_base;

static vm_offset_t
mutex_map(void)
{
	if (mutex_base == 0) {
		mutex_base = ml_io_map(MUTEX_PHYS, MUTEX_SIZE);
	}
	return mutex_base;
}

static void
step_lock_read(void)
{
	char line[200];
	int at = 0;

	announce(2, "reads the 8 locks of the SoC's mutex block (0x1f40000..0x1f48000), one word each");
	for (uint32_t i = 0; i < 8; i++) {
		at += snprintf(line + at, sizeof(line) - (size_t)at, " %u:%u", i, rd(mutex_map() + i * MUTEX_STRIDE));
	}
	say("mi8rp: 2: owners (0 = free):%s\n", line);
}

/* Takes SMEM's lock (for a second at most), as Linux does: write our number until it reads back. */
static bool
lock_take_unserialized(void)
{
	vm_offset_t lock = mutex_map() + MUTEX_SMEM * MUTEX_STRIDE;
	uint32_t owner = ~0u;

	for (uint32_t ms = 0; ms <= 1000; ms++) {
		wr(lock, LOCK_US);
		owner = rd(lock);
		if (owner == LOCK_US) {
			return true;
		}
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	say("mi8rp: SMEM's lock is held by processor %u for a second: nothing is written\n", owner);
	return false;
}

static bool
lock_take(void)
{
	bool took;
	if (adsp_shared_serial) lck_mtx_lock(&remote_shared_lock);
	took = lock_take_unserialized();
	if (!took && adsp_shared_serial) lck_mtx_unlock(&remote_shared_lock);
	return took;
}

static void
lock_give(void)
{
	wr(mutex_map() + MUTEX_SMEM * MUTEX_STRIDE, 0);
	if (adsp_shared_serial) lck_mtx_unlock(&remote_shared_lock);
}

static void
step_lock_try(void)
{
	bool took;

	announce(3, "takes SMEM's lock (write 1 at 0x1f43000, reads back 1 when ours) and gives it back (write 0)");
	took = lock_take();
	if (took || !adsp_shared_serial) lock_give();
	say("mi8rp: 3: lock %s; after giving it back it reads %u\n", took ? "taken" : "NOT taken", rd(mutex_map() + MUTEX_SMEM * MUTEX_STRIDE));
}

/* ---- step 4: our SMP2P items ------------------------------------------------------------------------ */

struct smp2p {
	uint32_t magic;
	uint32_t version;
	uint16_t local, remote, total, valid;
	uint32_t flags;
	struct {
		char name[16];
		uint32_t value;
	} entry[16];
};
#define SMP2P_MAGIC             0x504d5324
#define SMP2P_VERSION           1
#define SMP2P_RESTART_ACKS      1u
#define SMP2P_AT_VERSION        4
#define SMP2P_AT_PROCESSORS     8
#define SMP2P_AT_COUNTS         12
#define SMP2P_AT_NAME(i)        (20 + 20 * (i))

static void
smem_poke(uint32_t offset, uint32_t value)
{
	wr((vm_offset_t)smem + offset, value);
}

/* Where an item is in a partition (0: not there). Keep this frame separate:
 * lookups may nest across ADSP/modem users, so its scratch must stay private. */
static uint32_t item_find(uint32_t, uint32_t, uint32_t, uint32_t *) __attribute__((noinline));
static uint32_t
item_find(uint32_t partition, uint32_t cacheline, uint32_t item, uint32_t *size)
{
	/* Concurrent edges must never share the survey's scratch array. */
	struct smem_item items[MAX_ITEMS];
	unsigned count = smem_items(partition, cacheline, items, MAX_ITEMS);

	for (unsigned i = 0; i < count && i < MAX_ITEMS; i++) {
		if (items[i].item == item) {
			*size = items[i].size;
			return items[i].offset;
		}
	}
	return 0;
}

/* Linux's qcom_smem_alloc_private() for an item at the bottom of the partition; the lock is ours when this is called. */
static bool
item_make_locked(uint32_t partition, uint32_t item, uint32_t item_size)
{
	struct smem_partition header;
	struct smem_entry entry;
	const uint32_t need = sizeof(entry) + item_size;
	uint32_t at;

	if (!smem_peek(partition, &header, sizeof(header)) || header.free_uncached > header.free_cached || header.free_cached > header.size) {
		say("mi8rp: the partition's marks make no sense: nothing is written\n");
		return false;
	}
	for (at = sizeof(header); at < header.free_uncached;) {
		if (!smem_peek(partition + at, &entry, sizeof(entry)) || entry.canary != SMEM_CANARY || entry.item == item || entry.size > header.size) {
			break;
		}
		at += sizeof(entry) + entry.padding_header + entry.size;
	}
	if (at != header.free_uncached) {
		say("mi8rp: the partition's entries do not end at its mark (+%#x, the mark is +%#x), or item %u has appeared: nothing is written\n", at,
		    header.free_uncached, item);
		return false;
	}
	if (at + need > header.free_cached) {
		say("mi8rp: no room for item %u: %u wanted, %u free: nothing is written\n", item, need, header.free_cached - at);
		return false;
	}
	/* the entry first, whole; only then the mark, in one store: nobody sees half of either */
	smem_poke(partition + at, SMEM_CANARY | item << 16);
	smem_poke(partition + at + 4, item_size);
	smem_poke(partition + at + 8, 0);               /* no padding either side: item_size is a multiple of 8 */
	smem_poke(partition + at + 12, 0);
	settle();
	smem_poke(partition + __offsetof(struct smem_partition, free_uncached), at + need);
	settle();
	return true;
}

static void
smp2p_fill(uint32_t at, uint16_t remote, const char *const *names, unsigned count)
{
	for (uint32_t off = 0; off < sizeof(struct smp2p); off += 4) {
		smem_poke(at + off, 0);
	}
	settle();
	smem_poke(at, SMP2P_MAGIC);
	smem_poke(at + SMP2P_AT_PROCESSORS, SMEM_US | (uint32_t)remote << 16);
	for (unsigned i = 0; i < count; i++) {
		uint32_t name[4] = { 0 };

		strlcpy((char *)name, names[i], sizeof(name));
		for (uint32_t w = 0; w < 4; w++) {
			smem_poke(at + SMP2P_AT_NAME(i) + 4 * w, name[w]);
		}
	}
	smem_poke(at + SMP2P_AT_COUNTS, 16 | count << 16);
	smem_poke(at + SMP2P_AT_VERSION, SMP2P_RESTART_ACKS << 8);
	settle();
	smem_poke(at + SMP2P_AT_VERSION, SMP2P_RESTART_ACKS << 8 | SMP2P_VERSION);     /* last: makes it valid */
	settle();
}

static void
make_our_item(uint16_t remote, uint32_t item, const char *const *names, unsigned count)
{
	uint32_t cacheline = 0, size = 0, partition = smem_partition(SMEM_US, remote, &cacheline, &size), at, item_size = 0;
	const uint32_t want = (sizeof(struct smp2p) + 7) & ~7u;

	if (partition == 0) {
		say("mi8rp: 4: no partition with %s\n", host_name(remote));
		return;
	}
	at = item_find(partition, cacheline, item, &item_size);
	if (at != 0) {
		say("mi8rp: 4: item %u is already there with %s at %#lx (%u bytes): left alone\n", item, host_name(remote), SMEM_PHYS + at, item_size);
		return;
	}
	if (!lock_take()) {
		return;
	}
	if (item_make_locked(partition, item, want)) {
		lock_give();
		at = item_find(partition, cacheline, item, &item_size);
		if (at == 0) {
			say("mi8rp: 4: ITEM %u IS NOT FOUND where it was just made\n", item);
			return;
		}
		smp2p_fill(at, remote, names, count);
		say("mi8rp: 4: item %u made with %s at %#lx (%u bytes) and filled in (%u entries, valid)\n", item, host_name(remote), SMEM_PHYS + at,
		    item_size, count);
		show_smp2p("ours, as written", at, item_size);
	} else {
		lock_give();
	}
}

static void
step_our_items(void)
{
	static const char *const modem[] = { "master-kernel", "ipa-ap-to-modem" };
	static const char *const adsp[] = { "master-kernel" };

	announce(4, "makes our SMP2P items in SMEM, with the modem (428) and with the audio DSP (429): RAM only, no doorbell");
	make_our_item(SMEM_MODEM, ITEM_SMP2P_OURS_ALT, modem, 2);
	make_our_item(SMEM_ADSP, ITEM_SMP2P_OURS, adsp, 1);
	say("mi8rp: step 4 done\n");
}


/* ---- the firmware: the phone's "modem" partition, FAT16 with 4096-byte sectors (EXP-0188) ---------------------------- */

#include "mi8_firmware.h"
#include "mi8_firmware_layout.h"

static uint32_t
fnv(const uint8_t *data, uint32_t size)
{
	uint32_t h = 2166136261u;

	for (uint32_t i = 0; i < size; i++) {
		h = (h ^ data[i]) * 16777619u;
	}
	return h;
}

struct elf_phdr {
	uint32_t type, offset, vaddr, paddr, file_size, memory_size, flags, align;
};

/* A Qualcomm split image's header file (ELF32 with its hash segment): list it and check each segment file's size. */
static void
check_image(const char *base, uint32_t region, uint32_t region_size)
{
	char path[40];
	struct elf_phdr ph;
	uint8_t *mdt;
	uint32_t size = 0, count, loaded = 0, lowest = ~0u, highest = 0;
	struct fs_file f;

	snprintf(path, sizeof(path), "image/%s.mdt", base);
	mdt = fs_slurp(path, &size);
	if (mdt == NULL) {
		say("mi8rp: 5: %s: not read\n", path);
		return;
	}
	count = mdt_segment_count(mdt, size, 128, 16u << 20);
	if (count == 0) {
		say("mi8rp: 5: %s: not an ELF32 header file (%u bytes)\n", path, size);
		kfree_data(mdt, size);
		return;
	}
	say("mi8rp: 5: %s: %u bytes (fnv %08x), %u program headers\n", path, size, fnv(mdt, size), count);
	for (uint32_t i = 0; i < count; i++) {
		bool hash, within;
		uint64_t file_bytes = 0;

		memcpy(&ph, mdt + 52 + 32 * i, sizeof(ph));
		hash = MDT_HASH(ph.flags);
		within = ph.paddr >= region && (uint64_t)ph.paddr + ph.memory_size <= (uint64_t)region + region_size;
		if (ph.type == 1 && !hash && ph.memory_size != 0) {
			loaded++;
			lowest = ph.paddr < lowest ? ph.paddr : lowest;
			highest = ph.paddr + ph.memory_size > highest ? ph.paddr + ph.memory_size : highest;
		}
		if (ph.file_size != 0) {
			snprintf(path, sizeof(path), "image/%s.b%02u", base, i);
			if (fs_lookup(path, &f)) {
				file_bytes = f.size;
			}
		}
		if (i < 6 || ph.file_size != file_bytes || (ph.type == 1 && !hash && ph.memory_size != 0 && !within)) {
			say("mi8rp: 5:   [%u] type %u paddr %#x file %#x mem %#x flags %#x%s; b%02u has %llu bytes%s%s\n", i, ph.type, ph.paddr,
			    ph.file_size, ph.memory_size, ph.flags, hash ? " (hashes)" : "", i, file_bytes, ph.file_size == file_bytes ? "" : " (WRONG)",
			    ph.type == 1 && !hash && ph.memory_size != 0 && !within ? " (OUTSIDE the reserved region)" : "");
		}
	}
	say("mi8rp: 5: %s: %u segments to load, %#x..%#x (%u MB) of the region %#x..%#x\n", base, loaded, lowest, highest,
	    (highest - lowest + 0xfffff) >> 20, region, region + region_size);
	kfree_data(mdt, size);
}

static void
list_image_entry(const uint8_t *e)
{
	static unsigned shown;
	uint32_t size = e[28] | e[29] << 8 | e[30] << 16 | (uint32_t)e[31] << 24;
	char name[16];
	unsigned n = 0;

	for (unsigned i = 0; i < 8 && e[i] != ' '; i++) {
		name[n++] = (char)e[i];
	}
	if (e[8] != ' ') {
		name[n++] = '.';
		for (unsigned i = 8; i < 11 && e[i] != ' '; i++) {
			name[n++] = (char)e[i];
		}
	}
	name[n] = 0;
	if (strncmp(name, "ADSP.B", 6) == 0 || strncmp(name, "MODEM.B", 7) == 0 || strncmp(name, "CDSP", 4) == 0 || strncmp(name, "SLPI", 4) == 0) {
		return;
	}
	if (shown++ < 80 && (strnstr(name, "MBA", 16) || strnstr(name, "WLAN", 16) || strnstr(name, "BDWLAN", 16) || strnstr(name, "BDF", 16) || strnstr(name, "MDT", 16) ||
	    strnstr(name, "QDSP", 16) || strnstr(name, "DATA", 16) || strnstr(name, "JSN", 16))) {
		say("mi8rp: 5:   image/%s (%u bytes)%s\n", name, size, (e[11] & 0x10) ? " [dir]" : "");
	}
}

static void __attribute__((noinline))
step_firmware(void)
{
	struct fs_file image_dir, f;
	static const char *const wanted[] = { "image/mba.mbn", "image/wlanmdsp.mbn", "image/bdwlan.102", "image/bdwlan.104", "image/qdsp6m.qdb" };

	say("mi8rp: step 5: reads the firmware in the 'modem' partition (read only)\n");
	if (!fs_mount() || !fs_lookup("image", &image_dir) || !image_dir.dir) {
		say("mi8rp: 5: no image/ directory: stops\n");
		return;
	}
	fs_dir_find(image_dir.first, NULL, NULL, list_image_entry);
	for (unsigned i = 0; i < sizeof(wanted) / sizeof(wanted[0]); i++) {
		if (fs_lookup(wanted[i], &f)) {
			uint8_t *head = kalloc_data(64, Z_WAITOK | Z_ZERO);

			if (head && fs_file_read(&f, 0, head, MIN(f.size, 64u)) == 0) {
				say("mi8rp: 5: %s: %u bytes, first cluster %u, starts %02x %02x %02x %02x\n", wanted[i], f.size, f.first, head[0],
				    head[1], head[2], head[3]);
			}
			if (head) {
				kfree_data(head, 64);
			}
		} else {
			say("mi8rp: 5: %s: NOT FOUND\n", wanted[i]);
		}
	}
	check_image("adsp", 0x8c500000u, 0x01e00000u);           /* dt: reserved-memory adsp_region@0x8c500000 */
	check_image("modem", 0x8e400000u, 0x07800000u);          /* dt: modem_region@0x8e400000 */
	say("mi8rp: step 5 done: nothing was written\n");
}


/* ---- step 6: the always-on processor's mailbox, and RPMh's levels ------------------------------------ */

#define APCS_PHYS               0x17990000ul    /* dt: irq-reg-base 0x1799000c of every remote (Linux sdm845: apcs offset 12) */
#define APCS_IPC                0x0c
#define IPC_AOP                 (1u << 0)       /* dt: qcom,qmp-aop qcom,irq-mask */
#define IPC_SMP2P_ADSP          (1u << 10)      /* dt: qcom,smp2p-adsp qcom,irq-bitmask 0x400 */
#define IPC_GLINK_ADSP          (1u << 8)       /* SDM845 lpass GLINK irq-mask 0x100 */
#define IPC_SMP2P_MODEM         (1u << 14)
#define IPC_GLINK_MODEM         (1u << 12)
#define AOSS_PHYS               0x0c300000ul
#define AOSS_SIZE               0x400u
#define QMP_MAGIC               0x00
#define QMP_MAGIC_VALUE         0x4d41494c
#define QMP_VERSION             0x04
#define QMP_THEIR_LINK          0x0c
#define QMP_THEIR_LINK_ACK      0x10
#define QMP_THEIR_CHANNEL       0x14
#define QMP_THEIR_CHANNEL_ACK   0x18
#define QMP_OUR_LINK            0x24
#define QMP_OUR_LINK_ACK        0x28
#define QMP_OUR_CHANNEL         0x2c
#define QMP_OUR_CHANNEL_ACK     0x30
#define QMP_OUR_BOX_SIZE        0x34
#define QMP_OUR_BOX             0x38
#define QMP_UP                  0x0000ffffu
#define QMP_DOWN                0xffff0000u
#define QMP_MESSAGE             64

static vm_offset_t apcs_base, aoss_base;
static uint32_t our_box;

static void
ring(uint32_t mask)
{
	if (apcs_base == 0) {
		apcs_base = ml_io_map(APCS_PHYS, 0x1000);
	}
	settle();
	wr(apcs_base + APCS_IPC, mask);
}

static bool
qmp_wait(uint32_t offset, uint32_t value, uint32_t ms)
{
	for (uint32_t i = 0; i < ms * 10; i++) {
		if (audio_play_worker() && now_us() >= audio_play_until) break;
		if (rd(aoss_base + offset) == value) {
			return true;
		}
		delay_for_interval(100, NSEC_PER_USEC);
	}
	return rd(aoss_base + offset) == value;
}

/* Linux's qmp_open(): link, channel, acknowledgements; what is open already is found open. */
static bool
qmp_open(void)
{
	uint32_t box, size;

	if (aoss_base == 0) {
		aoss_base = ml_io_map(AOSS_PHYS, AOSS_SIZE);
	}
	if (our_box != 0) {
		return true;
	}
	if (rd(aoss_base + QMP_MAGIC) != QMP_MAGIC_VALUE || rd(aoss_base + QMP_VERSION) != 1) {
		say("mi8rp: qmp: not a mailbox this knows (magic %#x, version %u)\n", rd(aoss_base + QMP_MAGIC), rd(aoss_base + QMP_VERSION));
		return false;
	}
	box = rd(aoss_base + QMP_OUR_BOX);
	size = rd(aoss_base + QMP_OUR_BOX_SIZE);
	say("mi8rp: qmp: our mailbox at +%#x, %u bytes; link %#x/%#x channel %#x/%#x (ours/their)\n", box, size, rd(aoss_base + QMP_OUR_LINK),
	    rd(aoss_base + QMP_THEIR_LINK), rd(aoss_base + QMP_OUR_CHANNEL), rd(aoss_base + QMP_THEIR_CHANNEL));
	if (size < QMP_MESSAGE + 4 || box < 0x3c || box + size > AOSS_SIZE || (box & 3)) {
		say("mi8rp: qmp: our mailbox is not where a message fits\n");
		return false;
	}
	if (rd(aoss_base + QMP_OUR_LINK) == QMP_UP && rd(aoss_base + QMP_OUR_LINK_ACK) == QMP_UP && rd(aoss_base + QMP_OUR_CHANNEL) == QMP_UP &&
	    rd(aoss_base + QMP_THEIR_CHANNEL) == QMP_UP && rd(aoss_base + QMP_OUR_CHANNEL_ACK) == QMP_UP) {
		say("mi8rp: qmp: the mailbox is open already\n");
		our_box = box;
		return true;
	}
	wr(aoss_base + QMP_THEIR_LINK_ACK, rd(aoss_base + QMP_THEIR_LINK));
	wr(aoss_base + QMP_OUR_LINK, QMP_UP);
	ring(IPC_AOP);
	if (!qmp_wait(QMP_OUR_LINK_ACK, QMP_UP, 1000)) {
		say("mi8rp: qmp: THE AOP DOES NOT ACKNOWLEDGE OUR LINK within a second; taken down again\n");
		wr(aoss_base + QMP_OUR_LINK, QMP_DOWN);
		ring(IPC_AOP);
		return false;
	}
	wr(aoss_base + QMP_OUR_CHANNEL, QMP_UP);
	ring(IPC_AOP);
	if (!qmp_wait(QMP_THEIR_CHANNEL, QMP_UP, 1000)) {
		say("mi8rp: qmp: THE AOP DOES NOT OPEN ITS CHANNEL within a second; ours is taken down again\n");
		wr(aoss_base + QMP_OUR_CHANNEL, QMP_DOWN);
		wr(aoss_base + QMP_OUR_LINK, QMP_DOWN);
		ring(IPC_AOP);
		return false;
	}
	wr(aoss_base + QMP_THEIR_CHANNEL_ACK, QMP_UP);
	ring(IPC_AOP);
	if (!qmp_wait(QMP_OUR_CHANNEL_ACK, QMP_UP, 1000)) {
		say("mi8rp: qmp: THE AOP DOES NOT ACKNOWLEDGE OUR CHANNEL within a second; taken down again\n");
		wr(aoss_base + QMP_OUR_CHANNEL, QMP_DOWN);
		wr(aoss_base + QMP_OUR_LINK, QMP_DOWN);
		ring(IPC_AOP);
		return false;
	}
	say("mi8rp: qmp: THE MAILBOX TO THE AOP IS OPEN\n");
	our_box = box;
	return true;
}

/* Linux's qmp_send(). */
static bool
qmp_send_unserialized(const char *text)
{
	uint32_t words[QMP_MESSAGE / 4] = { 0 };

	if (!qmp_open()) {
		return false;
	}
	strlcpy((char *)words, text, sizeof(words));
	say("mi8rp: qmp: telling the AOP \"%s\"\n", text);
	if (rd(aoss_base + our_box) != 0) {
		say("mi8rp: qmp: our mailbox still holds a message of %u bytes: not sent\n", rd(aoss_base + our_box));
		return false;
	}
	for (unsigned i = 0; i < QMP_MESSAGE / 4; i++) {
		wr(aoss_base + our_box + 4 + 4 * i, words[i]);
	}
	wr(aoss_base + our_box, QMP_MESSAGE);
	(void)rd(aoss_base + our_box);
	ring(IPC_AOP);
	if (!qmp_wait(our_box, 0, 1000)) {
		say("mi8rp: qmp: THE AOP DOES NOT TAKE THE MESSAGE within a second; taken back\n");
		wr(aoss_base + our_box, 0);
		return false;
	}
	say("mi8rp: qmp: the AOP has taken it\n");
	return true;
}

static bool
qmp_send(const char *text)
{
	bool ok;
	if (adsp_shared_serial) lck_mtx_lock(&remote_shared_lock);
	ok = qmp_send_unserialized(text);
	if (adsp_shared_serial) lck_mtx_unlock(&remote_shared_lock);
	return ok;
}

/* ---- RPMh: a rail's level, as Linux's rpmh-rsc.c asks for one (apps_rsc DRV 2; TCS 1: TCS 0 is mi8_ddr's) ---- */

#define CMD_DB_PHYS             0x85fe0000UL    /* EXP-0067: where the boot loader left the command database on this phone */
#define CMD_DB_SIZE             0x20000UL
#define RSC_PHYS                0x179e0000ul    /* dt: mailbox@179e0000 apps_rsc, drv-id 2 */
#define RSC_TCS_BASE            0xd00
#define RSC_TCS(n)              (RSC_TCS_BASE + 672 * (n))
#define RPMH_TCS                1

struct cmd_db_slave {
	uint16_t id, header_offset, data_offset, count, version, reserved[3];
};
struct cmd_db_header {
	uint32_t version;
	uint8_t magic[4];
	struct cmd_db_slave slave[8];
	uint32_t checksum, reserved;
	uint8_t data[];
};
struct cmd_db_entry {
	char id[8];
	uint32_t priority[2];
	uint32_t address;
	uint16_t length, offset;
};

static vm_offset_t cmd_db_base, rsc_base;

/* The position RPMh takes for rail `name` at the first of its levels that is at or above `level` (0: the lowest); -1: none. */
static int
rail_position(const char *name, uint32_t level, uint32_t *address, bool show)
{
	const struct cmd_db_header *db;
	char id[8] = { 0 };

	if (cmd_db_base == 0) {
		cmd_db_base = ml_io_map(CMD_DB_PHYS, CMD_DB_SIZE);
		if (cmd_db_base == 0) return -1;
	}
	db = (const struct cmd_db_header *)cmd_db_base;
	if (!(db->magic[0] == 0xdb && db->magic[1] == 0x30 && db->magic[2] == 0x03 && db->magic[3] == 0x0c)) {
		say("mi8rp: rpmh: no command database at %#lx\n", CMD_DB_PHYS);
		return -1;
	}
	strlcpy(id, name, sizeof(id));
	for (unsigned sl = 0; sl < 8; sl++) {
		const struct cmd_db_slave *slave = &db->slave[sl];
		const struct cmd_db_entry *entry = (const struct cmd_db_entry *)(db->data + slave->header_offset);

		if (slave->id == 0 || slave->header_offset >= CMD_DB_SIZE - 0x1000 || slave->count > 512) {
			continue;
		}
		for (unsigned i = 0; i < slave->count; i++) {
			const uint8_t *data;
			char levels[160];
			int at;

			if (memcmp(entry[i].id, id, sizeof(id)) != 0) {
				continue;
			}
			if ((unsigned)slave->data_offset + entry[i].offset + entry[i].length > CMD_DB_SIZE - 0x1000) {
				return -1;
			}
			data = db->data + slave->data_offset + entry[i].offset;
			if (show) {
				at = snprintf(levels, sizeof(levels), "%s at %#x, levels:", name, entry[i].address);
				for (unsigned l = 0; l < entry[i].length / 2u && l < 16; l++) {
					unsigned value = data[2 * l] | data[2 * l + 1] << 8;

					if (l > 0 && value == 0) {
						break;
					}
					at += snprintf(levels + at, sizeof(levels) - (size_t)at, " %u", value);
				}
				say("mi8rp: rpmh: %s\n", levels);
			}
			*address = entry[i].address;
			if (level == 0) {
				return 0;
			}
			if (level == 0xffffffffu) {             /* the top: the last level listed */
				unsigned top = 0;

				for (unsigned l = 0; l < entry[i].length / 2u && l < 16; l++) {
					if (l > 0 && (data[2 * l] | data[2 * l + 1] << 8) == 0) {
						break;
					}
					top = l;
				}
				return (int)top;
			}
			for (unsigned l = 0; l < entry[i].length / 2u && l < 16; l++) {
				if ((uint32_t)(data[2 * l] | data[2 * l + 1] << 8) >= level) {
					return (int)l;
				}
			}
			return -1;
		}
	}
	say("mi8rp: rpmh: no \"%s\"\n", name);
	return -1;
}

/* One request, one rail, through TCS 1 and waited for; true: RPMh said done. */
static bool
rpmh_write_unserialized(const char *what, uint32_t address, uint32_t data)
{
	vm_offset_t tcs;
	uint32_t done = 0;

	if (rsc_base == 0) {
		rsc_base = ml_io_map(RSC_PHYS, 0x10000);
		if (rsc_base == 0) return false;
	}
	tcs = rsc_base + RSC_TCS(RPMH_TCS);
	if (rd(tcs + 0x1c) != 0 || (rd(tcs + 0x14) & (1u << 24))) {
		say("mi8rp: rpmh: TCS %u is in use (control %#x, enable %#x): not touched\n", RPMH_TCS, rd(tcs + 0x14), rd(tcs + 0x1c));
		return false;
	}
	say("mi8rp: rpmh: asking, through TCS %u, for %s (%#x) = %u\n", RPMH_TCS, what, address, data);
	wr(rsc_base + RSC_TCS_BASE + 0x08, 1u << RPMH_TCS);                    /* IRQ_CLEAR */
	wr(tcs + 0x30, (1u << 16) | (1u << 8) | 8u);                            /* write, an answer wanted, four bytes + address */
	wr(tcs + 0x34, address);
	wr(tcs + 0x38, data);
	wr(tcs + 0x10, 1);                                                      /* WAIT_FOR_DONE */
	wr(tcs + 0x1c, 1);                                                      /* CMD_ENABLE */
	settle();
	wr(tcs + 0x14, rd(tcs + 0x14) & ~(1u << 24));
	wr(tcs + 0x14, rd(tcs + 0x14) | (1u << 16));                            /* active mode */
	wr(tcs + 0x14, rd(tcs + 0x14) | (1u << 24));                            /* trigger */
	for (unsigned t = 0; t < 20000; t++) {
		done = (rd(rsc_base + RSC_TCS_BASE + 0x04) & (1u << RPMH_TCS)) || (rd(tcs + 0x3c) & (1u << 16));     /* the IRQ bit, or the command's COMPL (EXP-0191) */
		if (done) {
			break;
		}
		delay_for_interval(10, NSEC_PER_USEC);
	}
	say("mi8rp: rpmh: %s; command status %#x\n", done ? "DONE" : "NOT SAID DONE", rd(tcs + 0x3c));
	wr(rsc_base + RSC_TCS_BASE + 0x08, 1u << RPMH_TCS);
	wr(tcs + 0x14, 0);
	wr(tcs + 0x1c, 0);
	settle();
	return done != 0;
}

static bool
rpmh_write(const char *what, uint32_t address, uint32_t data)
{
	bool ok;
	if (adsp_shared_serial) lck_mtx_lock(&remote_shared_lock);
	ok = rpmh_write_unserialized(what, address, data);
	if (adsp_shared_serial) lck_mtx_unlock(&remote_shared_lock);
	return ok;
}

static bool
rpmh_level(const char *name, uint32_t level)
{
	uint32_t address = 0;
	int position = rail_position(name, level, &address, true);

	if (position < 0 || address == 0) {
		say("mi8rp: rpmh: no position for %s at level %u\n", name, level);
		return false;
	}
	return rpmh_write(name, address, (uint32_t)position);
}

static bool
rpmh_level_pos(const char *name, uint32_t level)
{
	return rpmh_level(name, level);
}

static void __attribute__((noinline))
step_aop(void)
{
	uint32_t address = 0;

	announce(6, "opens the AOP mailbox (QMP, 0xc300000; doorbell: APCS 0x1799000c bit 0), sends load_state on and off for 'adsp'");
	rail_position("cx.lvl", 0, &address, true);
	if (qmp_send("{class: image, res: load_state, name: adsp, val: on}")) {
		qmp_send("{class: image, res: load_state, name: adsp, val: off}");
	}
	say("mi8rp: step 6 done\n");
}

/* ---- steps 7, 8: the audio DSP -------------------------------------------------------------------- */

#define ADSP_MEMORY             0x8c500000u
#define ADSP_MEMORY_SIZE        0x01e00000u
#define PAS_ADSP                1
#define SCM_64                  (1ull << 30)
#define SCM_SIP                 (2ull << 24)
#define SCM_CALL(service, command) ((uint64_t)(service) << 8 | (command))
#define SCM_PAS_INIT_IMAGE      SCM_CALL(2, 1)
#define SCM_PAS_MEM_SETUP       SCM_CALL(2, 2)
#define SCM_PAS_AUTH_AND_RESET  SCM_CALL(2, 5)
#define SCM_PAS_SHUTDOWN        SCM_CALL(2, 6)
#define SCM_ONE_VALUE           1
#define SCM_THREE_VALUES        3
#define SCM_VALUE_AND_BUFFER    (2 | 2 << 6)

static int32_t
scm(const char *what, uint64_t function, uint64_t arguments, uint64_t first, uint64_t second, uint64_t third, uint64_t fourth, uint64_t *answer)
{
	uint64_t session = 0;

	function |= SCM_64 | SCM_SIP;
	say("mi8rp: asking TrustZone %s: smc %#llx, arguments %#llx, %#llx, %#llx, %#llx\n", what, function, first, second, third, fourth);
	for (int i = 0; i < 100; i++) {
		register uint64_t x0 __asm__("x0") = i == 0 ? function : 1;
		register uint64_t x1 __asm__("x1") = arguments;
		register uint64_t x2 __asm__("x2") = first;
		register uint64_t x3 __asm__("x3") = second;
		register uint64_t x4 __asm__("x4") = third;
		register uint64_t x5 __asm__("x5") = fourth;
		register uint64_t x6 __asm__("x6") = session;
		register uint64_t x7 __asm__("x7") = 0;

		__asm__ volatile ("smc #0" : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3), "+r" (x4), "+r" (x5), "+r" (x6), "+r" (x7) : :
		    "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
		session = x6;
		if (x0 != 1) {
			say("mi8rp: TrustZone returns %d, answer %#llx\n", (int32_t)x0, x1);
			*answer = x1;
			return (int32_t)x0;
		}
	}
	say("mi8rp: TrustZone keeps saying the call was interrupted\n");
	return -1;
}

#define MAX_SEGMENTS MI8_FW_MAX_SEGMENTS
static struct {
	bool ready;                     /* header accepted by TrustZone and place told */
	bool written;                   /* the segments are in the DSP's memory */
	unsigned segments;
	struct {
		uint32_t at, file_size, memory_size, index;
	} segment[MAX_SEGMENTS];
	uint32_t size;
} adsp_image;

static bool adsp_started;
static bool adsp_last_stop_acked, adsp_last_aop_off;

static bool __attribute__((noinline))
step_header(void)
{
	uint8_t *mdt;
	uint32_t size = 0;
	struct mi8_fw_layout layout;
	vm_offset_t page = 0;
	uint64_t answer = ~0ull;
	int32_t result;

	announce(7, "hands adsp.mdt to TrustZone (PAS image 1) and tells it where the image will be");
	bzero(&adsp_image, sizeof(adsp_image));
	mdt = fs_slurp_limit("image/adsp.mdt", &size, PAGE_SIZE);
	if (!mi8_fw_layout_read(mdt, size, PAGE_SIZE, ADSP_MEMORY, ADSP_MEMORY_SIZE, false, 8, &layout) ||
	    layout.boot_addr != ADSP_MEMORY) {
		say("mi8rp: 7: adsp.mdt not read or invalid packed metadata/segment layout\n");
		if (mdt != NULL) {
			kfree_data(mdt, size);
		}
		return false;
	}
	if (kmem_alloc(kernel_map, &page, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		say("mi8rp: 7: no memory for the header\n");
		kfree_data(mdt, size);
		return false;
	}
	memcpy((void *)page, mdt, size);
	kfree_data(mdt, size);
	for (vm_offset_t line = page; line < page + PAGE_SIZE; line += 64) {
		__asm__ volatile ("dc civac, %0" : : "r" (line) : "memory");
	}
	settle();
	result = scm("to take the audio DSP's header", SCM_PAS_INIT_IMAGE, SCM_VALUE_AND_BUFFER, PAS_ADSP, kvtophys(page), 0, 0, &answer);
	/* PAS_INIT_IMAGE consumes/copies metadata synchronously, as in adsp.c and Linux. */
	kmem_free(kernel_map, page, PAGE_SIZE);
	if (result != 0 || answer != 0) {
		say("mi8rp: 7: TRUSTZONE DOES NOT TAKE THE HEADER (%d, %#llx)\n", result, answer);
		return false;
	}
	say("mi8rp: 7: TRUSTZONE ACCEPTS THE AUDIO DSP'S SIGNATURE\n");
	result = scm("where the image will be", SCM_PAS_MEM_SETUP, SCM_THREE_VALUES, PAS_ADSP, ADSP_MEMORY, layout.size, 0, &answer);
	if (result != 0 || answer != 0) {
		say("mi8rp: 7: TRUSTZONE DOES NOT TAKE THE PLACE (%d, %#llx)\n", result, answer);
		return false;
	}
	adsp_image.segments = layout.segments;
	adsp_image.size = layout.size;
	for (uint32_t i = 0; i < layout.segments; i++) {
		adsp_image.segment[i].at = layout.segment[i].at;
		adsp_image.segment[i].file_size = layout.segment[i].file_size;
		adsp_image.segment[i].memory_size = layout.segment[i].memory_size;
		adsp_image.segment[i].index = layout.segment[i].index;
	}
	say("mi8rp: 7: TrustZone takes the place: %#x bytes at %#x; %u segments to write\n", adsp_image.size, ADSP_MEMORY, adsp_image.segments);
	adsp_image.ready = true;
	return true;
}

static bool __attribute__((noinline))
step_image(void)
{
	volatile uint64_t *dsp;
	uint8_t *chunk;
	const uint32_t chunk_size = 256 * 1024;
	uint64_t written = 0, cleared = 0, wrong = 0;

	adsp_image.written = false;
	if (!adsp_image.ready) {
		return false;
	}
	announce(7, "writes the image's segments into the audio DSP's memory (0x8c500000, 30 MB) and reads them back");
	chunk = kalloc_data(chunk_size, Z_WAITOK);
	if (chunk == NULL) {
		say("mi8rp: 7: no buffer\n");
		return false;
	}
	dsp = (volatile uint64_t *)ml_io_map_unmappable(ADSP_MEMORY, ADSP_MEMORY_SIZE, VM_WIMG_WCOMB);
	if (dsp == NULL) {
		say("mi8rp: 7: no mapping\n");
		kfree_data(chunk, chunk_size);
		return false;
	}
	for (unsigned pass = 0; pass < 2; pass++) {           /* pass 0: write; pass 1: read back and compare with the files again */
		for (unsigned s = 0; s < adsp_image.segments; s++) {
			volatile uint64_t *to = dsp + adsp_image.segment[s].at / 8;
			char path[40];
			struct fs_file f;

			if (adsp_image.segment[s].file_size != 0) {
				snprintf(path, sizeof(path), "image/adsp.b%02u", adsp_image.segment[s].index);
				if (!fs_lookup(path, &f) || f.size != adsp_image.segment[s].file_size) {
					say("mi8rp: 7: %s missing or of another size\n", path);
					goto fail;
				}
			}
			for (uint32_t at = 0; at < adsp_image.segment[s].memory_size; at += chunk_size) {
				uint32_t take = MIN(chunk_size, adsp_image.segment[s].memory_size - at), from_file = 0;

				if (at < adsp_image.segment[s].file_size) {
					from_file = MIN(take, adsp_image.segment[s].file_size - at);
					if (fs_file_read(&f, at, chunk, from_file) != 0) {
						say("mi8rp: 7: %s: read error\n", path);
						goto fail;
					}
				}
				memset(chunk + from_file, 0, take - from_file);
				for (uint32_t i = 0; i < take; i += 8) {
					uint64_t word;

					memcpy(&word, chunk + i, 8);
					if (pass == 0) {
						to[(at + i) / 8] = word;
					} else {
						wrong += to[(at + i) / 8] != word;
					}
				}
				if (pass == 0) {
					written += from_file;
					cleared += take - from_file;
				}
			}
		}
		settle();
	}
	say("mi8rp: 7: %u segments, %llu bytes written and %llu cleared; read back, %llu words differ\n", adsp_image.segments, written, cleared, wrong);
	ml_io_unmap((vm_offset_t)dsp, ADSP_MEMORY_SIZE);
	kfree_data(chunk, chunk_size);
	adsp_image.written = wrong == 0;
	return adsp_image.written;
fail:
	ml_io_unmap((vm_offset_t)dsp, ADSP_MEMORY_SIZE);
	kfree_data(chunk, chunk_size);
	return false;
}

/* SMP2P with the audio DSP: its item (443), ours (429). */
struct mi8_remote {
	uint16_t remote;
	uint32_t theirs_item, doorbell, our_item;
	bool agreed, restart_acks, restart_acked;
};
static struct mi8_remote adsp_remote = {
	.remote = SMEM_ADSP, .theirs_item = ITEM_SMP2P_THEIRS, .doorbell = IPC_SMP2P_ADSP
};
static struct mi8_remote modem_remote = {
	.remote = SMEM_MODEM, .theirs_item = ITEM_SMP2P_THEIRS_ALT, .doorbell = IPC_SMP2P_MODEM
};
#define SMP2P_AT_FLAGS          16
#define SMP2P_AT_VALUE(i)       (36 + 20 * (i))
#define SMP2P_RESTART_DONE      (1u << 0)
#define SMP2P_RESTART_ACK       (1u << 1)
#define DSP_FATAL               (1u << 0)
#define DSP_READY               (1u << 1)
#define DSP_HANDOVER            (1u << 2)
#define DSP_STOP_ACK            (1u << 3)
#define DSP_SHUTDOWN_ACK        (1u << 7)
#define DSP_STOP                (1u << 0)

static uint32_t
remote_item(struct mi8_remote *r, uint32_t item, uint32_t *size)
{
	uint32_t cacheline = 0, psize = 0, partition = smem_partition(SMEM_US, r->remote, &cacheline, &psize);

	return partition ? item_find(partition, cacheline, item, size) : 0;
}

static bool
remote_words(struct mi8_remote *r, struct smp2p *words)
{
	uint32_t size = 0, at = remote_item(r, r->theirs_item, &size);

	if (at == 0 || size < sizeof(*words)) {
		return false;
	}
	return smem_peek(at, words, sizeof(*words)) && words->magic == SMP2P_MAGIC;
}

static int
smp2p_entry(const struct smp2p *words, const char *name)
{
	for (unsigned i = 0; i < words->valid && i < 16; i++) {
		if (strncmp(words->entry[i].name, name, sizeof(words->entry[i].name)) == 0) {
			return (int)i;
		}
	}
	return -1;
}

static uint32_t
dsp_state(const struct smp2p *words)
{
	int entry = smp2p_entry(words, "slave-kernel");

	return entry < 0 ? 0 : words->entry[entry].value;
}

static void
show_words(const char *prefix, const struct smp2p *words)
{
	char line[320];
	int at = 0;

	line[0] = 0;
	for (unsigned i = 0; i < words->valid && i < 16 && at < (int)sizeof(line) - 40; i++) {
		at += snprintf(line + at, sizeof(line) - (size_t)at, " %.16s = %#x;", words->entry[i].name, words->entry[i].value);
	}
	say("mi8rp: %s: SMP2P version %u, features %#x, processors %u->%u, flags %#x, %u of %u entries:%s\n", prefix, words->version & 0xff,
	    words->version >> 8, words->local, words->remote, words->flags, words->valid, words->total, line);
}

/* What Linux does when the DSP rings for SMP2P: agree on the features once, and answer a restart. */
static void
remote_listen(struct mi8_remote *r, const struct smp2p *theirs)
{
	struct smp2p ours;

	if (r->our_item == 0 || !smem_peek(r->our_item, &ours, sizeof(ours)) || ours.magic != SMP2P_MAGIC) {
		return;
	}
	if (!r->agreed) {
		uint32_t features = (ours.version >> 8) & (theirs->version >> 8);

		if ((theirs->version & 0xff) != (ours.version & 0xff)) {
			return;
		}
		if (features != ours.version >> 8) {
			smem_poke(r->our_item + SMP2P_AT_VERSION, features << 8 | (ours.version & 0xff));
		}
		r->restart_acks = features & SMP2P_RESTART_ACKS;
		r->agreed = true;
		say("mi8rp: 8: the DSP and we agree on SMP2P: version %u, features %#x\n", ours.version & 0xff, features);
	}
	if (r->restart_acks && ((theirs->flags & SMP2P_RESTART_DONE) != 0) != r->restart_acked) {
		r->restart_acked = !r->restart_acked;
		say("mi8rp: 8: the DSP's flags say it has restarted (%#x): answered in our flags (bit 1 = %u), and its doorbell\n", theirs->flags,
		    r->restart_acked);
		smem_poke(r->our_item + SMP2P_AT_FLAGS, (ours.flags & ~SMP2P_RESTART_ACK) | (r->restart_acked ? SMP2P_RESTART_ACK : 0));
		settle();
		ring(r->doorbell);
	}
}

/* Existing modem callers keep their call sites, messages and polling order. */
static uint32_t
adsp_item(uint32_t item, uint32_t *size)
{
	return remote_item(&modem_remote, item, size);
}

static bool
dsp_words(struct smp2p *words)
{
	return remote_words(&modem_remote, words);
}

static void
dsp_listen(const struct smp2p *words)
{
	remote_listen(&modem_remote, words);
}

static uint64_t
now_us(void)
{
	uint64_t nanoseconds;

	absolutetime_to_nanoseconds(mach_absolute_time(), &nanoseconds);
	return nanoseconds / 1000;
}

static void remote_crash_reason(struct mi8_remote *r);

/* Clear stale slave-kernel bits after a remote is shut down or held in reset. */
static void __attribute__((noinline))
remote_clear_theirs_state(struct mi8_remote *r)
{
	struct smp2p theirs;
	uint32_t cacheline = 0, psize = 0, size = 0, at;
	uint32_t partition = smem_partition(SMEM_US, r->remote, &cacheline, &psize);
	int entry;

	if (partition == 0 || (at = item_find(partition, cacheline, r->theirs_item, &size)) == 0) {
		return;
	}
	if (!smem_peek(at, &theirs, sizeof(theirs)) || theirs.magic != SMP2P_MAGIC) {
		return;
	}
	entry = smp2p_entry(&theirs, "slave-kernel");
	if (entry >= 0 && theirs.entry[entry].value != 0) {
		smem_poke(at + SMP2P_AT_VALUE((uint32_t)entry), 0);
		settle();
	}
}

/* Linux's qcom_q6v5_request_stop(): our bit "stop", the DSP's "stop ack" waited for, our bit taken back. */
static bool __attribute__((noinline))
remote_ask_to_stop(struct mi8_remote *r, const char *who, uint32_t bound_ms)
{
	struct smp2p ours, theirs;
	uint32_t state, value_at;
	uint64_t asked, now;
	int entry;

	if (r->our_item == 0 || !smem_peek(r->our_item, &ours, sizeof(ours)) || ours.magic != SMP2P_MAGIC || (entry = smp2p_entry(&ours, "master-kernel")) < 0) {
		say("mi8rp: %s is not asked to stop: there is no item of ours to ask it with\n", who);
		return false;
	}
	if (!remote_words(r, &theirs) || smp2p_entry(&theirs, "slave-kernel") < 0) {
		say("mi8rp: %s is not asked to stop: its item has no entry to answer in\n", who);
		return false;
	}
	state = dsp_state(&theirs);
	if (!(state & DSP_READY) || (state & DSP_FATAL)) {
		say("mi8rp: %s is not asked to stop first: its entry says %#x, not \"up\"\n", who, state);
		if (state & DSP_FATAL) remote_crash_reason(r);
		return false;
	}
	value_at = r->our_item + SMP2P_AT_VALUE((uint32_t)entry);
	say("mi8rp: asking %s to stop: bit 0 of our \"master-kernel\" at %#lx, and its doorbell\n", who, SMEM_PHYS + value_at);
	smem_poke(value_at, ours.entry[entry].value | DSP_STOP);
	settle();
	ring(r->doorbell);
	asked = now = now_us();
	while (now - asked < bound_ms * 1000ull) {
		if (remote_words(r, &theirs) && (dsp_state(&theirs) & (DSP_STOP_ACK | DSP_FATAL))) {
			break;
		}
		delay_for_interval(200, NSEC_PER_USEC);
		now = now_us();
	}
	state = remote_words(r, &theirs) ? dsp_state(&theirs) : 0;
	say("mi8rp: %s %s after %llu.%03llu ms; its entry says %#x\n", who, state & DSP_STOP_ACK ? "ACKNOWLEDGES THE STOP" :
	    "DOES NOT ACKNOWLEDGE THE STOP", (now - asked) / 1000, (now - asked) % 1000, state);
	smem_poke(value_at, ours.entry[entry].value & ~DSP_STOP);
	settle();
	ring(r->doorbell);
	return (state & DSP_STOP_ACK) != 0;
}

static bool
dsp_ask_to_stop(uint32_t bound_ms)
{
	return remote_ask_to_stop(&adsp_remote, "the audio DSP", bound_ms);
}

static void
remote_crash_reason(struct mi8_remote *r)
{
	char text[81];
	uint32_t size = 0, at = remote_item(r, ITEM_CRASH_REASON + r->remote, &size);     /* 421 + remote pid */

	if (at == 0) {
		uint32_t cacheline = 0, psize = 0, global = smem_partition(SMEM_GLOBAL, SMEM_GLOBAL, &cacheline, &psize);

		at = global ? item_find(global, cacheline, ITEM_CRASH_REASON + r->remote, &size) : 0;
	}
	if (at == 0 || size == 0) {
		say("mi8rp: item %u, the DSP's last words: not there\n", ITEM_CRASH_REASON + r->remote);
		return;
	}
	memset(text, 0, sizeof(text));
	smem_peek(at, text, size < sizeof(text) - 1 ? size : sizeof(text) - 1);
	say("mi8rp: THE AUDIO DSP'S LAST WORDS (item %u, %u bytes): \"%s\"\n", ITEM_CRASH_REASON + r->remote, size, text);
}

static void
show_crash_reason(void)
{
	remote_crash_reason(&modem_remote);
}

static bool
dsp_shutdown(const char *why)
{
	uint64_t answer = ~0ull;
	int32_t result;
	bool acked;

	say("mi8rp: %s: the audio DSP is asked to stop, then TrustZone to shut it down\n", why);
	uint32_t stop_ms=5000;
	if (audio_play_worker()) {
		uint64_t now=now_us();stop_ms=now>=audio_play_until?0:(uint32_t)((audio_play_until-now)/1000);
		if (stop_ms>3000) stop_ms=3000;
	}
	acked = dsp_ask_to_stop(stop_ms);
	adsp_last_stop_acked = acked;
	adsp_last_aop_off = false;
	result = scm("to shut the audio DSP down", SCM_PAS_SHUTDOWN, SCM_ONE_VALUE, PAS_ADSP, 0, 0, 0, &answer);
	if (result != 0 || answer != 0) {
		say("mi8rp: TRUSTZONE DOES NOT SHUT THE AUDIO DSP DOWN (%d, %#llx)\n", result, answer);
		return false;
	}
	say("mi8rp: THE AUDIO DSP IS SHUT DOWN (%s its stop)\n", acked ? "after it acknowledged" : "WITHOUT its acknowledgement of");
	adsp_started = false;
	adsp_last_aop_off = qmp_send("{class: image, res: load_state, name: adsp, val: off}");
	return true;
}

static bool __attribute__((noinline))
step_start(void)
{
	/* Only the selected ADSP worker starts ADSP; boot gates create one worker.
	 * All three snapshots are filled before use; last is reset below. */
	static struct smp2p words, last, ours;
	uint64_t answer = ~0ull, started, now, limit, ready_at = 0;
	uint32_t wait_seconds = 10, state = 0, again = 0, changes = 0, size = 0;
	int32_t result;
	bool have, handed_over = false, spoke = false;
	uint32_t cacheline = 0, psize = 0, partition;
	static const char *const names[] = { "master-kernel" };

	PE_parse_boot_argn("mi8rp_wait", &wait_seconds, sizeof(wait_seconds));
	PE_parse_boot_argn("mi8rp_again", &again, sizeof(again));
	if (!adsp_image.written) {
		say("mi8rp: 8: the image is not in place\n");
		return false;
	}
	if (remote_words(&adsp_remote, &words) && (dsp_state(&words) & DSP_READY) && !(dsp_state(&words) & DSP_STOP_ACK) && !again) {
		show_words("8: the DSP's item (443) is already up: active from an unstopped run", &words);
		say("mi8rp: 8: NOT STARTED: mi8rp_again=1 to try while active\n");
		return false;
	}
	/* our item: made in step 4 or now, and filled in afresh with the version last */
	partition = smem_partition(SMEM_US, SMEM_ADSP, &cacheline, &psize);
	if (partition == 0) {
		return false;
	}
	adsp_remote.our_item = item_find(partition, cacheline, ITEM_SMP2P_OURS, &size);
	if (adsp_remote.our_item == 0) {
		make_our_item(SMEM_ADSP, ITEM_SMP2P_OURS, names, 1);
		adsp_remote.our_item = item_find(partition, cacheline, ITEM_SMP2P_OURS, &size);
		if (adsp_remote.our_item == 0) {
			say("mi8rp: 8: our SMP2P item is not there\n");
			return false;
		}
	} else {
		smp2p_fill(adsp_remote.our_item, SMEM_ADSP, names, 1);
	}
	adsp_remote.agreed = adsp_remote.restart_acks = adsp_remote.restart_acked = false;
	/* GLINK's marks of ours to zero, if its descriptor is there from before (no descriptor yet is normal) */
	{
		uint32_t d = item_find(partition, cacheline, ITEM_GLINK_DESCRIPTOR, &size);

		if (d != 0 && size == 32) {
			smem_poke(d + 4, 0);
			smem_poke(d + 8, 0);
			settle();
		}
	}
	announce(8, "asks RPMh for CX at its top level, tells the AOP 'on', asks TrustZone to authenticate the image and release the DSP");
	if (!rpmh_level("cx.lvl", 384)) {
		return false;
	}
	if (!qmp_send("{class: image, res: load_state, name: adsp, val: on}")) {
		return false;
	}
	bzero(&last, sizeof(last));
	have = false;
	ring(IPC_SMP2P_ADSP);
	result = scm("to authenticate the audio DSP's image and start it", SCM_PAS_AUTH_AND_RESET, SCM_ONE_VALUE, PAS_ADSP, 0, 0, 0, &answer);
	started = now_us();
	adsp_image.written = false;
	if (result != 0 || answer != 0) {
		say("mi8rp: 8: TRUSTZONE DOES NOT START THE AUDIO DSP (%d, %#llx)\n", result, answer);
		qmp_send("{class: image, res: load_state, name: adsp, val: off}");
		return false;
	}
	adsp_started = true;
	say("mi8rp: 8: TRUSTZONE HAS AUTHENTICATED THE IMAGE AND LET THE AUDIO DSP OUT OF RESET; watching for %u s\n", wait_seconds);
	limit = started + wait_seconds * 1000000ull;
	if (audio_play_worker() && limit>audio_play_until-3000000) limit=audio_play_until-3000000;
	for (;;) {
		now = now_us();
		if (now >= limit) {
			break;
		}
		if (remote_words(&adsp_remote, &words) && (!have || memcmp(&words, &last, sizeof(words)) != 0)) {
			char when[64];

			snprintf(when, sizeof(when), "8: +%llu.%03llu ms: the DSP's item %s", (now - started) / 1000, (now - started) % 1000,
			    have ? "changes" : "APPEARS");
			if (changes++ < 40) {
				show_words(when, &words);
			}
			last = words;
			have = spoke = true;
			remote_listen(&adsp_remote, &words);
			state = dsp_state(&words);
			if ((state & DSP_READY) && ready_at == 0) {
				ready_at = now;
				limit = now + 3000000ull;
				if (audio_play_worker() && limit>audio_play_until-3000000) limit=audio_play_until-3000000;
				say("mi8rp: 8: THE AUDIO DSP SAYS IT IS UP: \"slave-kernel\" %#x, %llu.%03llu ms after the start\n", state,
				    (now - started) / 1000, (now - started) % 1000);
			}
			if ((state & DSP_HANDOVER) && !handed_over) {
				handed_over = true;
				say("mi8rp: 8: the DSP says it has asked for its own power (bit 2)\n");
			}
			if (state & DSP_FATAL) {
				say("mi8rp: 8: THE AUDIO DSP SAYS IT HAS GIVEN UP\n");
				remote_crash_reason(&adsp_remote);
				break;
			}
		}
		delay_for_interval(200, NSEC_PER_USEC);
	}
	say("mi8rp: 8: the watch is over after %llu ms\n", (now_us() - started) / 1000);
	if (adsp_remote.our_item != 0 && smem_peek(adsp_remote.our_item, &ours, sizeof(ours))) {
		show_words("8: our item (429) now", &ours);
	}
	if (ready_at == 0) {
		say("mi8rp: 8: %s\n", spoke ? "THE AUDIO DSP RUNS BUT HAS NOT SAID \"UP\"" : "NOT A WORD FROM THE AUDIO DSP");
		remote_crash_reason(&adsp_remote);
	}
	return ready_at != 0;
}


/* ---- boot-arg mi8rp_mss: the modem subsystem's clocks, rails and halt ports, before any of its registers (W2a, W2b) ---- */

#define GCC_PHYS                0x00100000ul
#define GCC_SIZE                0x000a0000u     /* the registers below are all under 0x8b000 */
#define GCC_VOTE                0x52004         /* the application processor's vote word (Linux: apcs_clk_en_reg) */
#define TCSR_HALT_PHYS          0x01f60000ul    /* dt: halt_q6 0x1f63000, halt_nc 0x1f64000, halt_modem 0x1f65000 */

struct gcc_clock {
	const char *name;
	uint32_t enable_reg, enable_bit;        /* the word and bit that turn it on */
	uint32_t halt_reg;                      /* its CLK_OFF word (bit 31); 0: none, Linux waits a moment instead */
};
/* in Linux's order: proxy (prng), reset (iface, snoc_axi), active (bus, mem, gpll0_mss, mnoc_axi); gcc-sdm845.c */
static const struct gcc_clock mss_clocks[] = {
	{ "prng_ahb",          GCC_VOTE, 13, 0x34004 },
	{ "mss_cfg_ahb",       0x8a000, 0, 0x8a000 },
	{ "mss_snoc_axi",      0x8a150, 0, 0x8a150 },
	{ "mss_q6_memnoc_axi", 0x8a154, 0, 0x8a154 },
	{ "boot_rom_ahb",      GCC_VOTE, 10, 0x38004 },
	{ "mss_gpll0_div",     GCC_VOTE, 17, 0 },
	{ "mss_mfab_axis",     0x8a004, 0, 0x8a004 },
};
#define MSS_CLOCKS ((unsigned)(sizeof(mss_clocks) / sizeof(mss_clocks[0])))

static vm_offset_t gcc_base;

static vm_offset_t
gcc(void)
{
	if (gcc_base == 0) {
		gcc_base = ml_io_map(GCC_PHYS, GCC_SIZE);
	}
	return gcc_base;
}

static bool
gcc_is_on(const struct gcc_clock *c)
{
	bool enabled = (rd(gcc() + c->enable_reg) >> c->enable_bit) & 1;

	return enabled && (c->halt_reg == 0 || !(rd(gcc() + c->halt_reg) & (1u << 31)));
}

static void
gcc_show(void)
{
	char line[300];
	int at = 0;

	for (unsigned i = 0; i < MSS_CLOCKS; i++) {
		const struct gcc_clock *c = &mss_clocks[i];

		at += snprintf(line + at, sizeof(line) - (size_t)at, " %s=%s", c->name, gcc_is_on(c) ? "on" : "off");
	}
	say("mi8rp: mss: clocks:%s; vote word %#x\n", line, rd(gcc() + GCC_VOTE));
}

/* Linux's clk_branch2 enable: set the bit, then wait for CLK_OFF to clear. */
static bool
gcc_enable(const struct gcc_clock *c)
{
	uint32_t was = rd(gcc() + c->enable_reg);

	wr(gcc() + c->enable_reg, was | (1u << c->enable_bit));
	settle();
	if (c->halt_reg == 0) {
		delay_for_interval(5, NSEC_PER_USEC);
		return true;
	}
	for (unsigned t = 0; t < 2000; t++) {
		if (!(rd(gcc() + c->halt_reg) & (1u << 31))) {
			return true;
		}
		delay_for_interval(1, NSEC_PER_USEC);
	}
	say("mi8rp: mss: clock %s does not come on: halt word %#x\n", c->name, rd(gcc() + c->halt_reg));
	return false;
}

static void
gcc_disable(const struct gcc_clock *c)
{
	wr(gcc() + c->enable_reg, rd(gcc() + c->enable_reg) & ~(1u << c->enable_bit));
	settle();
}

static void
mss_w2a(void)
{
	static const char *const rails[] = { "cx.lvl", "mx.lvl", "mss.lvl" };
	vm_offset_t tcsr;
	uint32_t address;

	announce(1, "(W2a) reads the modem subsystem's GCC clocks, RPMh rails and TCSR halt ports");
	gcc_show();
	for (unsigned i = 0; i < sizeof(rails) / sizeof(rails[0]); i++) {
		rail_position(rails[i], 0, &address, true);
	}
	announce(1, "(W2a) reads TCSR 0x1f63000.. (HALTREQ, HALTACK, IDLE of q6, nc, modem)");
	tcsr = ml_io_map(TCSR_HALT_PHYS, 0x10000);
	for (unsigned i = 0; i < 3; i++) {
		static const char *const names[] = { "q6", "nc", "modem" };
		vm_offset_t port = tcsr + 0x3000 + 0x1000 * i;

		say("mi8rp: mss: halt port %s: req %#x ack %#x idle %#x\n", names[i], rd(port), rd(port + 4), rd(port + 8));
	}
	say("mi8rp: mss: W2a done: nothing was written\n");
}

#define RMB_PHYS                0x04180000ul
#define RMB_PBL_STATUS          0x04
#define RMB_MBA_STATUS          0x0c
#define RMB_MSS_STATUS          0x40
#define RMB_ALT_RESET           0x44
#define PDC_PHYS                0x0b2e0000ul
#define PDC_SYNC_RESET          0x100           /* Linux reset-qcom-pdc.c, sdm845: bit 9 is the modem */
#define PDC_MODEM_BIT           (1u << 9)
#define AOSS_CC_PHYS            0x0c2b0000ul    /* AOSS_CC_MSS_RESTART: 1 holds the modem in reset, 0 lets go */

static void
us(uint32_t n)
{
	delay_for_interval(n, NSEC_PER_USEC);
}

/* Linux q6v5_reset_deassert, alt-reset path (qcom_q6v5_mss.c); each register is shown before it is written. */
static void
mss_reset_deassert(vm_offset_t rmb, vm_offset_t pdc, vm_offset_t restart)
{
	wr(pdc + PDC_SYNC_RESET, rd(pdc + PDC_SYNC_RESET) | PDC_MODEM_BIT);
	wr(rmb + RMB_ALT_RESET, 1);
	wr(restart, 1);
	settle();
	us(300);
	wr(restart, 0);
	settle();
	us(300);
	wr(rmb + RMB_ALT_RESET, 0);
	wr(pdc + PDC_SYNC_RESET, rd(pdc + PDC_SYNC_RESET) & ~PDC_MODEM_BIT);
	settle();
}

/* Linux q6v5_reset_assert, alt-reset path. */
static void
mss_reset_assert(vm_offset_t pdc, vm_offset_t restart)
{
	wr(pdc + PDC_SYNC_RESET, rd(pdc + PDC_SYNC_RESET) | PDC_MODEM_BIT);
	wr(restart, 1);
	settle();
	us(300);
	wr(restart, 0);
	settle();
	us(300);
	wr(pdc + PDC_SYNC_RESET, rd(pdc + PDC_SYNC_RESET) & ~PDC_MODEM_BIT);
	settle();
}

static bool
mss_clocks_on(unsigned from, unsigned to, bool *turned)
{
	for (unsigned i = from; i < to; i++) {
		if (gcc_is_on(&mss_clocks[i])) {
			continue;                       /* on already (someone else's): left as it is, and not turned off after */
		}
		turned[i] = true;
		if (!gcc_enable(&mss_clocks[i])) {
			return false;
		}
	}
	return true;
}

static void
mss_clocks_off(unsigned from, unsigned to, const bool *turned)
{
	for (unsigned i = to; i-- > from;) {
		if (turned[i]) {
			gcc_disable(&mss_clocks[i]);
		}
	}
}

/*
 * W2b (level 2): rails and clocks. W2c (level 3): between the reset clocks and the active clocks, as in Linux, take the
 * modem out of reset and read the RMB. The Q6 is never started (BOOT_CORE_START is not written).
 */
static void
mss_w2bc(uint32_t level)
{
	bool turned[MSS_CLOCKS] = { false };
	bool ok = true;
	uint32_t address;

	announce(2, "(W2b) QMP 'modem on', RPMh cx/mx/mss at their tops, then the GCC clocks on, read back, off again");
	if (!qmp_send("{class: image, res: load_state, name: modem, val: on}")) {
		return;
	}
	ok = rpmh_level_pos("cx.lvl", 0xffffffffu) && rpmh_level_pos("mx.lvl", 0xffffffffu) && rpmh_level_pos("mss.lvl", 0xffffffffu);
	if (!ok) {
		say("mi8rp: mss: a rail was not set: the clocks are not touched\n");
		goto out;
	}
	ok = mss_clocks_on(0, 3, turned);               /* proxy (prng), reset (iface, snoc_axi) */
	if (ok && level >= 3) {
		vm_offset_t rmb = ml_io_map(RMB_PHYS, 0x1000);
		vm_offset_t pdc = ml_io_map(PDC_PHYS, 0x1000);
		vm_offset_t restart = ml_io_map(AOSS_CC_PHYS, 0x1000);

		announce(3, "(W2c) reads RMB ALT_RESET (+0x44) with the reset clocks on, nothing written yet");
		say("mi8rp: mss: rmb alt_reset %#x; pdc sync_reset %#x; aoss mss_restart %#x\n", rd(rmb + RMB_ALT_RESET), rd(pdc + PDC_SYNC_RESET), rd(restart));
		announce(3, "(W2c) takes the modem out of reset: PDC bit 9 set, ALT_RESET 1, MSS_RESTART 1 then 0, ALT_RESET 0, PDC bit 9 clear");
		mss_reset_deassert(rmb, pdc, restart);
		say("mi8rp: mss: reset sequence done: rmb alt_reset %#x; pdc %#x; mss_restart %#x\n", rd(rmb + RMB_ALT_RESET), rd(pdc + PDC_SYNC_RESET), rd(restart));
		ok = mss_clocks_on(3, MSS_CLOCKS, turned);      /* active (bus, mem, gpll0_mss, mnoc_axi) */
		if (ok) {
			announce(3, "(W2c) reads RMB PBL_STATUS, MBA_STATUS, MSS_STATUS (the Q6 is not started)");
			say("mi8rp: mss: rmb pbl_status %#x mba_status %#x mss_status %#x image %#x\n", rd(rmb + RMB_PBL_STATUS), rd(rmb + RMB_MBA_STATUS), rd(rmb + RMB_MSS_STATUS), rd(rmb));
		}
		mss_clocks_off(3, MSS_CLOCKS, turned);
		announce(3, "(W2c) puts the modem back into reset (Linux q6v5_reset_assert) before the reset clocks go");
		mss_reset_assert(pdc, restart);
		say("mi8rp: mss: back in reset: pdc %#x; mss_restart %#x\n", rd(pdc + PDC_SYNC_RESET), rd(restart));
	} else if (ok) {
		ok = mss_clocks_on(3, MSS_CLOCKS, turned);
	}
	gcc_show();
	mss_clocks_off(0, 3, turned);
	mss_clocks_off(3, MSS_CLOCKS, turned);
	say("mi8rp: mss: the clocks it turned on are off again\n");
	gcc_show();
out:
	rpmh_level_pos("mss.lvl", 0);
	rail_position("mss.lvl", 0, &address, false);
	qmp_send("{class: image, res: load_state, name: modem, val: off}");
	say("mi8rp: mss: W2%c done: %s\n", level >= 3 ? 'c' : 'b', ok ? (level >= 3 ? "reset sequence and RMB read went through" : "all seven clocks came on and went off") : "A STEP FAILED");
}

/* ---- boot-arg mi8rp_mss=4 (W2d): hand the modem's memory to the MSS and take it back (SCM MP_ASSIGN) ---- */

#define SCM_MP_ASSIGN           SCM_CALL(0xc, 0x16)
#define SCM_MP_ASSIGN_ARGS      0x1117          /* QCOM_SCM_ARGS(7, RO, VAL, RO, VAL, RO, VAL, VAL) */
#define VMID_HLOS               3
#define VMID_MSS_MSA            15
#define PERM_RW                 6
#define PERM_RWX                7
#define MBA_MEMORY              0x96900000u
#define MBA_SIZE                0x00200000u
#define MPSS_MEMORY             0x8e400000u
#define MPSS_SIZE               0x07800000u

static vm_offset_t assign_page;
static LCK_GRP_DECLARE(assign_lock_group, "mi8-scm-assign");
static LCK_MTX_DECLARE(assign_lock, &assign_lock_group);

/* Linux q6v5_xfer_mem_ownership + qcom_scm_assign_mem: *current is the bit mask of VMIDs that own the region now. */
static bool
assign_owners_locked(const char *name, uint32_t address, uint32_t size, uint64_t *current, uint64_t next)
{
	struct {
		uint32_t vmid, perm;
		uint64_t ctx;
		uint32_t ctx_size, unused;
	} *dest;
	uint32_t *src;
	uint64_t *region, *extra, answer = ~0ull, phys;
	unsigned sources = 0, dests = 0;
	int32_t result;

	/* The fixed buffer reserves 0x40 bytes for source VMIDs and 0x180 for
	 * destinations. Validate even no-op transitions before touching the page. */
	if (current == NULL || address == 0 || size == 0 || ((address | size) & 4095u) ||
	    (uint64_t)size > (1ull << 32) - address || *current == 0 || next == 0) return false;
	for (unsigned b = 0; b < 64; b++) {
		sources += (*current >> b) & 1u;
		dests += (next >> b) & 1u;
	}
	if (sources > 0x40 / sizeof(*src) || dests > 0x180 / sizeof(*dest)) return false;
	sources = dests = 0;
	if (next == *current) {
		return true;
	}
	if (assign_page == 0 && kmem_alloc(kernel_map, &assign_page, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		say("mi8rp: mss: no memory for the assign call\n");
		return false;
	}
	memset((void *)assign_page, 0, PAGE_SIZE);
	src = (uint32_t *)assign_page;                          /* +0: the VMIDs that own it now */
	region = (uint64_t *)(assign_page + 0x40);              /* +0x40: address, size */
	dest = (void *)(assign_page + 0x80);                    /* +0x80: the owners to be */
	extra = (uint64_t *)(assign_page + 0x200);              /* +0x200: arguments 3..9 that do not fit in registers */
	for (unsigned b = 0; b < 64; b++) {
		if (*current & (1ull << b)) {
			src[sources++] = b;
		}
	}
	region[0] = address;
	region[1] = size;
	for (unsigned b = 0; b < 64; b++) {
		if (next & (1ull << b)) {
			dest[dests].vmid = b;
			dest[dests++].perm = b == VMID_HLOS ? PERM_RWX : PERM_RW;
		}
	}
	phys = kvtophys(assign_page);
	if (phys == 0 || phys > UINT64_MAX - PAGE_SIZE) return false;
	extra[0] = sources * 4;
	extra[1] = phys + 0x80;
	extra[2] = dests * (uint32_t)sizeof(*dest);
	extra[3] = 0;
	for (vm_offset_t line = assign_page; line < assign_page + PAGE_SIZE; line += 64) {
		__asm__ volatile ("dc civac, %0" : : "r" (line) : "memory");
	}
	settle();
	say("mi8rp: mss: %s %#x..%#x: owners %#llx -> %#llx\n", name, address, address + size, *current, next);
	result = scm("to assign the modem's memory", SCM_MP_ASSIGN, SCM_MP_ASSIGN_ARGS, phys + 0x40, 16, phys, phys + 0x200, &answer);
	if (result != 0 || answer != 0) {
		say("mi8rp: mss: MP_ASSIGN of %s FAILED (%d, %#llx): the owners stay %#llx\n", name, result, answer, *current);
		return false;
	}
	*current = next;
	return true;
}

static bool
assign_owners(const char *name, uint32_t address, uint32_t size, uint64_t *current, uint64_t next)
{
	/* Keep page construction, cache publication, synchronous SCM consumption
	 * and tracked-owner update in one transaction. Other remoteproc threads
	 * must not overwrite the shared argument page while firmware consumes it. */
	lck_mtx_lock(&assign_lock);
	bool ok = assign_owners_locked(name, address, size, current, next);
	lck_mtx_unlock(&assign_lock);
	return ok;
}

static bool
assign_mem(const char *name, uint32_t address, uint32_t size, uint64_t *current, bool local, bool remote)
{
	return assign_owners(name, address, size, current, (local ? 1ull << VMID_HLOS : 0) | (remote ? 1ull << VMID_MSS_MSA : 0));
}

static void
mss_w2d(void)
{
	uint64_t mba_owners = 1ull << VMID_HLOS, mpss_owners = 1ull << VMID_HLOS;
	volatile uint32_t *mba;
	bool ok = true, stuck = false;
	uint32_t before, after;

	announce(4, "(W2d) SCM MP_ASSIGN: MBA region HLOS -> MSS only -> HLOS; modem region HLOS -> HLOS+MSS -> MSS only -> HLOS. Nothing in them is touched while the MSS owns them");
	mba = (volatile uint32_t *)ml_io_map_unmappable(MBA_MEMORY, 0x1000, VM_WIMG_WCOMB);
	mba[0] = 0x4d424131;
	mba[1] = 0xa5a5a5a5;
	settle();
	say("mi8rp: mss: the first MBA word is written: %#x %#x\n", mba[0], mba[1]);
	if (assign_mem("mba", MBA_MEMORY, MBA_SIZE, &mba_owners, false, true)) {
		if (!assign_mem("mba", MBA_MEMORY, MBA_SIZE, &mba_owners, true, false) && !assign_mem("mba", MBA_MEMORY, MBA_SIZE, &mba_owners, true, false)) {
			stuck = true;
		}
	} else {
		ok = false;
	}
	if (!stuck && ok) {
		before = mba[0];
		after = mba[1];
		say("mi8rp: mss: back with the kernel, the first MBA words read %#x %#x\n", before, after);
		if (assign_mem("mpss", MPSS_MEMORY, MPSS_SIZE, &mpss_owners, true, true) &&
		    assign_mem("mpss", MPSS_MEMORY, MPSS_SIZE, &mpss_owners, false, true)) {
			if (!assign_mem("mpss", MPSS_MEMORY, MPSS_SIZE, &mpss_owners, true, false) && !assign_mem("mpss", MPSS_MEMORY, MPSS_SIZE, &mpss_owners, true, false)) {
				stuck = true;
			}
		} else {
			ok = false;
			/* a half-way step: try to give it back */
			if (mpss_owners != (1ull << VMID_HLOS) && !assign_mem("mpss", MPSS_MEMORY, MPSS_SIZE, &mpss_owners, true, false)) {
				stuck = true;
			}
		}
	}
	say("mi8rp: mss: W2d done: %s\n", stuck ? "A REGION IS STILL THE MODEM'S: DO NOT TOUCH IT" : ok ? "both regions went to the MSS and came back" : "A STEP FAILED, the regions are the kernel's");
}

/* ---- boot-arg mi8rp_mss=5 (W2e): start the modem's Q6 on the MBA and see it answer; no modem image is loaded ---- */

#define QDSP6SS_PHYS            0x04080000ul
#define QDSP6SS_SLEEP           0x3c
#define QDSP6SS_BOOT_CORE_START 0x400
#define QDSP6SS_BOOT_CMD        0x404
#define Q6SS_CBCR_CLKEN         (1u << 0)
#define Q6SS_CBCR_CLKOFF        (1u << 31)

/* Linux q6v5proc_halt_axi_port (it waits 100 ms for the ack; here 1 s, EXP-0198).
 * A requested halt needs both the acknowledgement and stable idle: a later
 * momentary idle alone isn't proof that a timed-out master stopped. */
static bool
halt_port(const char *name, vm_offset_t port)
{
	uint32_t ack = 0, waited = 0;

	if (rd(port + 8)) {
		say("mi8rp: mss: halt port %s is idle already\n", name);
		return true;
	}
	wr(port, 1);
	for (; waited < 1000 && !(ack = rd(port + 4)); waited++) {
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	uint32_t idle = rd(port + 8);
	wr(port, 0);
	uint32_t after = rd(port + 8);
	say("mi8rp: mss: halt port %s: ack %#x after %u ms, idle %#x -> %#x\n", name, ack, waited, idle, after);
	return ack != 0 && idle != 0 && after != 0;
}

#define MBA_META_OFFSET         0x00100000u     /* Linux puts the debug policy here, so the MBA leaves it free */
#define MBA_META_AUTH_OK        3
#define MBA_AUTH_COMPLETE       4
#define RMB_META_DATA           0x10
#define RMB_COMMAND             0x08
#define RMB_CODE_START          0x14
#define RMB_CODE_LENGTH         0x18

/* ---- the modem's GLINK/QRTR link and the host services it asks for (TASK-003, TASK-005) ---- */

extern int redwood_ufs_size_named(const char *name, uint64_t *size);

#define RMTFS_MEMORY            0x8bf00000u     /* dt camera_region (5 MB, unused here); Linux sdm845 puts rmtfs at 0x88f00000 */
#define RMTFS_SIZE              0x00200000u

static uint64_t
mi8_rmtfs_phys(void)
{
	const struct hakios_board *b = hakios_board();
	return (b != NULL && b->remoteproc_memory.rmtfs.size != 0) ? b->remoteproc_memory.rmtfs.base : RMTFS_MEMORY;
}

static uint64_t
mi8_rmtfs_size(void)
{
	const struct hakios_board *b = hakios_board();
	return (b != NULL && b->remoteproc_memory.rmtfs.size != 0) ? b->remoteproc_memory.rmtfs.size : RMTFS_SIZE;
}

static struct mi8_glink *modem_gl;
static struct mi8_hostsvc *modem_hs;
static volatile bool modem_svc_run;
static uint64_t rmtfs_owners = 1ull << VMID_HLOS;
static vm_offset_t rmtfs_map;
static bool rmtfs_ready, rmtfs_failed;

/* Prepare exactly the board reservation once, before exposing it to host
 * services. Never clear already shared/uncertain memory on a retry. */
static bool
modem_rmtfs_prepare(void)
{
	const struct hakios_board *board = hakios_board();
	const uint64_t physical = mi8_rmtfs_phys(), size = mi8_rmtfs_size();
	const uint64_t shared = (1ull << VMID_HLOS) | (1ull << VMID_MSS_MSA);
	if (board == NULL || !hakios_remoteproc_memory_valid(&board->remoteproc_memory) ||
	    physical > UINT32_MAX || size > UINT32_MAX || size > (1ull << 32) - physical ||
	    rmtfs_failed) return false;
	if (rmtfs_ready) return rmtfs_map != 0 && rmtfs_owners == shared;
	if (rmtfs_owners != (1ull << VMID_HLOS)) return false;
	if (rmtfs_map == 0) {
		uint64_t base = physical & ~(uint64_t)(PAGE_SIZE - 1);
		uint64_t offset = physical - base;
		uint64_t span = (offset + size + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
		vm_offset_t mapped = ml_io_map_unmappable(base, span, VM_WIMG_WCOMB);
		if (mapped == 0) return false;
		rmtfs_map = mapped + offset;
	}
	wcomb_fill(rmtfs_map, NULL, size);
	settle();
	if (!assign_mem("rmtfs", (uint32_t)physical, (uint32_t)size, &rmtfs_owners, true, true) ||
	    rmtfs_owners != shared) {
		rmtfs_failed = true;
		say("mi8rp: rmtfs: shared ownership unconfirmed; mapping retained, no services\n");
		return false;
	}
	rmtfs_ready = true;
	return true;
}

static void
svc_log(__unused void *ctx, const char *format, ...)
{
	char line[300];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	say("%s%s", line, line[0] != 0 && line[strlen(line) - 1] == '\n' ? "" : "\n");
}

static bool
svc_item(__unused void *ctx, uint32_t item, uint32_t *offset, uint32_t *size)
{
	uint32_t cacheline = 0, psize = 0, partition = smem_partition(SMEM_US, SMEM_MODEM, &cacheline, &psize), at;

	if (partition == 0 || (at = item_find(partition, cacheline, item, size)) == 0) {
		return false;
	}
	*offset = at;
	return true;
}

static void
svc_read(__unused void *ctx, uint32_t offset, void *dst, uint32_t n)
{
	if (!smem_peek(offset, dst, n)) {
		bzero(dst, n);
	}
}

static void
svc_write32(__unused void *ctx, uint32_t offset, uint32_t value)
{
	smem_poke(offset, value);
	settle();
}

static void
svc_ring(__unused void *ctx)
{
	ring(IPC_GLINK_MODEM);
}

static void
svc_sleep_us(__unused void *ctx, uint32_t us)
{
	delay_for_interval(us, NSEC_PER_USEC);
}

static uint64_t
svc_now_us(__unused void *ctx)
{
	return now_us();
}

static int
svc_publish(__unused void *ctx, struct hakios_qrtr_port *port, uint32_t service, uint32_t version, uint32_t instance)
{
	return mi8_glink_qrtr_publish(modem_gl, port, service, version, instance);
}

static int
svc_part_size(__unused void *ctx, const char *name, uint64_t *size)
{
	return redwood_ufs_size_named(name, size);
}

static int
svc_part_read(__unused void *ctx, const char *name, uint64_t offset, void *dst, uint64_t n)
{
	return redwood_ufs_read_named(name, offset, dst, n);
}

static int
svc_file_size(__unused void *ctx, const char *path, uint64_t *size)
{
	struct fs_file f;

	if (!fs_lookup(path, &f) || f.dir) {
		return ENOENT;
	}
	*size = f.size;
	return 0;
}

static int
svc_file_read(__unused void *ctx, const char *path, uint64_t offset, void *dst, uint64_t n)
{
	struct fs_file f;

	if (!fs_lookup(path, &f) || f.dir || offset + n > f.size) {
		return ENOENT;
	}
	return fs_file_read(&f, offset, dst, n);
}

/* ---- servreg-notifier client (QRTR service 66 instance 180; Linux pdr_interface.c / qcom_pdr_msg.c): on Android the service-notifier registers as a listener for the modem's
 * msm/modem/wlan_pd and ACKs its state changes, and only then does icnss reach WLFW (EXP-0204, Android dmesg 10.02 s); without it msa_info answered INCOMPATIBLE_STATE (EXP-0203) ---- */

#define SRN_SERVICE             66
#define SRN_INSTANCE            180
#define SRN_STATE_UP            0x1fffffffu
#define SRN_REGISTER_LISTENER   0x20
#define SRN_STATE_UPDATED_IND   0x22
#define SRN_SET_ACK             0x23

static const struct hakios_qrtr_ops *srn_ops;
static struct hakios_qrtr_port *srn_port;
static uint32_t srn_node, srn_remote;
static uint16_t srn_txn;
static volatile bool servreg_up, servreg_registered;
static uint64_t servreg_tried_us;

static unsigned
srn_tlv(uint8_t *b, unsigned n, uint8_t type, const void *v, unsigned len)
{
	b[n] = type;
	b[n + 1] = (uint8_t)len;
	b[n + 2] = (uint8_t)(len >> 8);
	memcpy(b + n + 3, v, len);
	return n + 3 + len;
}

/* a string that is a TLV of its own has no length byte: the TLV's length is the string's (Linux qmi_encdec.c, enc_level 1); with one, the modem answered INVALID_HANDLE (EXP-0203g) */
static unsigned
srn_string(uint8_t *b, unsigned n, uint8_t type, const char *name)
{
	return srn_tlv(b, n, type, name, (unsigned)strlen(name));
}

static void
srn_send(uint16_t msg, const uint8_t *tlvs, unsigned len)
{
	uint8_t pkt[7 + 100];
	uint16_t txn = ++srn_txn;
	int r;

	pkt[0] = 0;                     /* request */
	pkt[1] = (uint8_t)txn;
	pkt[2] = (uint8_t)(txn >> 8);
	pkt[3] = (uint8_t)msg;
	pkt[4] = (uint8_t)(msg >> 8);
	pkt[5] = (uint8_t)len;
	pkt[6] = (uint8_t)(len >> 8);
	memcpy(pkt + 7, tlvs, len);
	r = srn_ops->send(srn_port, srn_node, srn_remote, pkt, 7 + len);
	say("mi8rp: servreg: sent message %#x to %u:%u: %d\n", msg, srn_node, srn_remote, r);
}

static const char *srn_last;

/* error 9 for every try at "msm/modem/wlan_pd" (EXP-0203g): the retries walk through the names the modem might know */
static const char *const srn_names[] = { "msm/modem/wlan_pd" };

static void
srn_listen(const char *name)
{
	srn_last = name;
	uint8_t t[100];
	uint8_t one = 1;
	unsigned n = srn_tlv(t, 0, 0x01, &one, 1);

	n = srn_string(t, n, 0x02, name);
	srn_send(SRN_REGISTER_LISTENER, t, n);
}

static void
srn_receive(__unused void *ctx, __unused uint32_t node, __unused uint32_t port, const void *data, size_t length)
{
	const uint8_t *d = data;
	uint16_t msg, total;
	unsigned at = 7;

	if (length < 7) {
		return;
	}
	msg = (uint16_t)(d[3] | d[4] << 8);
	total = (uint16_t)(d[5] | d[6] << 8);
	if (7u + total > length) {
		total = (uint16_t)(length - 7);
	}
	if (d[0] == 2) {                /* a response */
		uint32_t state = 0;
		uint16_t result = 0xffff, error = 0xffff;
		bool have_state = false;

		while (at + 3 <= 7u + total) {
			uint16_t l = (uint16_t)(d[at + 1] | d[at + 2] << 8);
			const uint8_t *v = d + at + 3;

			if (at + 3 + l > 7u + total) {
				break;
			}
			if (d[at] == 0x02 && l >= 4) {
				result = (uint16_t)(v[0] | v[1] << 8);
				error = (uint16_t)(v[2] | v[3] << 8);
			} else if (d[at] == 0x10 && l >= 4) {
				state = (uint32_t)(v[0] | v[1] << 8 | v[2] << 16 | (uint32_t)v[3] << 24);
				have_state = true;
			}
			at += 3 + l;
		}
		say("mi8rp: servreg: response to %#x (\"%s\"): result %u error %u%s %#x\n", msg, srn_last ? srn_last : "?", result, error, have_state ? ", current state" : ", no state", state);
		{
			char hex[3 * 48 + 1];
			unsigned n = length < 48 ? (unsigned)length : 48;

			for (unsigned i = 0; i < n; i++) {
				snprintf(hex + 3 * i, 4, "%02x ", d[i]);
			}
			say("mi8rp: servreg: response bytes: %s\n", hex);
		}
		if (msg == SRN_REGISTER_LISTENER && result == 0) {
			servreg_registered = true;      /* error 9 before: the modem's wlan_pd was not there yet (EXP-0203f) */
			if (have_state && state == SRN_STATE_UP) {
				servreg_up = true;
			}
		}
	} else if (d[0] == 4 && msg == SRN_STATE_UPDATED_IND) {
		uint32_t state = 0;
		uint16_t transaction = 0;
		char name[65] = "";

		while (at + 3 <= 7u + total) {
			uint16_t l = (uint16_t)(d[at + 1] | d[at + 2] << 8);
			const uint8_t *v = d + at + 3;

			if (at + 3 + l > 7u + total) {
				break;
			}
			if (d[at] == 0x01 && l >= 4) {
				state = (uint32_t)(v[0] | v[1] << 8 | v[2] << 16 | (uint32_t)v[3] << 24);
			} else if (d[at] == 0x02 && l >= 1) {
				unsigned n = l > 64 ? 64 : l;

				memcpy(name, v, n);
				name[n] = 0;
			} else if (d[at] == 0x03 && l >= 2) {
				transaction = (uint16_t)(v[0] | v[1] << 8);
			}
			at += 3 + l;
		}
		say("mi8rp: servreg: %s changed to state %#x (transaction %u)\n", name, state, transaction);
		{
			uint8_t t[100];
			unsigned n = srn_string(t, 0, 0x01, name);

			n = srn_tlv(t, n, 0x02, &transaction, 2);
			srn_send(SRN_SET_ACK, t, n);
		}
		if (state == SRN_STATE_UP && strcmp(name, "msm/modem/wlan_pd") == 0) {
			servreg_up = true;
		}
	} else {
		say("mi8rp: servreg: type %u message %#x, %u bytes, ignored\n", d[0], msg, (unsigned)length);
	}
}

static void
srn_server(__unused void *ctx, bool arrived, uint32_t service, __unused uint32_t version, uint32_t instance, uint32_t node, uint32_t port)
{
	say("mi8rp: servreg: service %u instance %u %s at %u:%u\n", service, instance, arrived ? "is at" : "is gone from", node, port);
	if (arrived && service == SRN_SERVICE && instance == SRN_INSTANCE) {
		srn_node = node;
		srn_remote = port;
		servreg_tried_us = now_us();
		srn_listen("msm/modem/wlan_pd");
	}
}

static void
servreg_start(void)
{
	srn_ops = mi8_glink_qrtr_ops(modem_gl);
	srn_port = srn_ops->open(srn_receive, srn_server, NULL);
	if (srn_port == NULL) {
		say("mi8rp: servreg: no port\n");
		return;
	}
	say("mi8rp: servreg: lookup of service %u instance %u: %d\n", SRN_SERVICE, SRN_INSTANCE, srn_ops->lookup(srn_port, SRN_SERVICE, 1, SRN_INSTANCE));
}

/* ---- boot-arg mi8rp_wsmmu: the radio's stream 0x40/0x41 in the apps SMMU (EXP-0205, U-098) ----
 * EXP-0201: no match register covers it and an unmatched stream faults, while Android has the stream attached with
 * qcom,smmu-s1-bypass by the time FW_READY comes.
 *   1: read-only: the SMMU's global fault record (SGFSR; SGFSYNR1 [15:0] names the stream) when the supplies go on and
 *      whenever it changes after that, so the log tells whether the radio's requests are being refused.
 *   2: historical bypass experiment, now refused (no translation/ownership contract).
 *   3: board-admitted translation only. Never reclaim an inherited stream match;
 *      refuse masked aliases and nonempty/referenced contexts. These refusal
 *      checks do not establish a firmware handoff or DMA allocation ownership.
 * Layout from EXP-0201 (IDR1 0x5000002d): 4K pages, 64 of them before the contexts'; context n at 0x15040000 + n * 4K.
 */
#define WSMMU_PHYS              0x15000000ul
#define WSMMU_SGFAR             0x040
#define WSMMU_SGFSR             0x048           /* bit 1 USF: a stream nobody matches; bit 31: more than one fault */
#define WSMMU_SGFSYNR0          0x050
#define WSMMU_SGFSYNR1          0x054           /* [15:0] the stream of the recorded fault */
#define WSMMU_SMR(n)            (0x800 + 4 * (n))       /* bit 31 valid, [30:16] mask, [14:0] stream */
#define WSMMU_S2CR(n)           (0xc00 + 4 * (n))       /* [17:16] 0 translate, 1 bypass, 2 fault; [7:0] context */
#define WSMMU_CBAR(n)           (0x1000 + 4 * (n))      /* second page; [17:16] 1 = S1 translate, S2 bypass */
#define WSMMU_CONTEXTS          (WSMMU_PHYS + 0x40000)
#define WSMMU_CB_SCTLR          0x00
#define WSMMU_CB_FSR            0x58
#define WSMMU_CB_FAR            0x60
#define WSMMU_CB_FSYNR0         0x68
/* mi8rp_wsmmu=3: the context translates with page tables of ours, input address = physical address (identity), as
 * HackiOS redwood_wifi.c radio_space_on() does for the WCN6750 (the hypervisor granted it there); formats from Linux
 * io-pgtable-arm.c / arm-smmu.c. EXP-0209: the emulated bypass (SCTLR 0) gave the radio translation faults. */
#define WSMMU_CBA2R(n)          (0x1800 + 4 * (n))
#define WSMMU_CB_TCR2           0x10
#define WSMMU_CB_TTBR0          0x20
#define WSMMU_CB_TTBR1          0x28
#define WSMMU_CB_TCR            0x30
#define WSMMU_CB_MAIR0          0x38
#define WSMMU_CB_MAIR1          0x3c
#define WSMMU_CB_TLBIASID       0x610
#define WSMMU_CB_TLBSYNC        0x7f0
#define WSMMU_CB_TLBSTATUS      0x7f4
#define WSMMU_CBAR_S1           (1u << 16 | 3u << 8 | 0xfu << 12)       /* S1 translate S2 bypass; weakest defaults */
#define WSMMU_SCTLR_ON          (1u << 0 | 1u << 1 | 1u << 2 | 1u << 5 | 1u << 8 | 1u << 12)
#define WSMMU_TCR_39            (25u | 1u << 8 | 1u << 10 | 3u << 12 | 1u << 23)    /* T0SZ 25, walks WBWA inner-shareable, no TTBR1 */
#define WSMMU_TCR2_VAL          (1u | 1u << 4 | 7u << 15)       /* 36-bit PA, 16-bit ASID */
#define WSMMU_MAIR0_VAL         0xf404ff44u     /* Linux's: 0 non-cacheable, 1 write-back, 2 device */
#define WSMMU_PTE               (3ull | 1ull << 6 | 2ull << 8 | 1ull << 10 | 1ull << 11)  /* page, EL0+, outer-shareable, AF, nG; MAIR 0 */
#define WSMMU_TABLES            64              /* 4K each: root, level 2s, level 3s (2 MB of addresses each) */

static uint32_t wsmmu_level, wsmmu_last_sgfsr = ~0u, wsmmu_last_cbfsr, wsmmu_context = ~0u, wsmmu_slot = ~0u, wsmmu_cbs_count;
static vm_offset_t wsmmu, wsmmu_cb, wsmmu_cbs_map, wsmmu_tables;
static uint32_t wsmmu_table_count;
static bool wsmmu_translating, wsmmu_failed;
static LCK_GRP_DECLARE(wsmmu_lock_group, "mi8-wsmmu");
static LCK_MTX_DECLARE(wsmmu_lock, &wsmmu_lock_group);
/* Fixed before either worker starts; ordinary boots acquire no new lock. */
static bool audio_smmu_serial;
/* Immutable enable flags are set before either worker. Owner bit 0 reserves
 * CB43/SMR8 from boot; bit 1 publishes a live/retained mapping. A sticky bank
 * claim never becomes available to Wi-Fi, even after clean detach.
 * Lock order: wsmmu_lock is never nested with remote_shared_lock, audio_mutex
 * or a TAS operation. The TAS thread takes none of these. Playback holds no
 * allocation lock; only claim/table/route publication and detach take it. */
static unsigned audio_route_owner;
static uint64_t audio_lock_max_us,wifi_lock_wait_max_us;
static bool audio_route_reserved(unsigned slot,unsigned bank) {
 return __atomic_load_n(&audio_route_owner,__ATOMIC_ACQUIRE) && (slot==8 || bank==43);
}
static bool audio_wifi_target(unsigned slot,unsigned bank) {
 return !__atomic_load_n(&audio_route_owner,__ATOMIC_ACQUIRE) ||
     (!audio_route_reserved(slot,bank) && (bank==~0u || bank==44));
}
struct mi8_smmu_mapping *mi8_rproc_audio_smmu_begin(void) {
 if(!hakios_mi8_audio_startup_ready(hakios_board()))return NULL;
 lck_mtx_lock(&wsmmu_lock);uint64_t start=now_us();
 struct mi8_smmu_mapping *m=mi8_audio_smmu_begin();
 if(m || mi8_audio_smmu_reserved(8,~0u))__atomic_store_n(&audio_route_owner,3,__ATOMIC_RELEASE);
 uint64_t elapsed=now_us()-start;if(elapsed>audio_lock_max_us)audio_lock_max_us=elapsed;
 lck_mtx_unlock(&wsmmu_lock);return m;
}
bool mi8_rproc_audio_smmu_end(bool safe) {
 lck_mtx_lock(&wsmmu_lock);uint64_t start=now_us();
 bool clean=mi8_audio_smmu_end(safe);
 __atomic_store_n(&audio_route_owner,clean?1:3,__ATOMIC_RELEASE);
 uint64_t elapsed=now_us()-start;if(elapsed>audio_lock_max_us)audio_lock_max_us=elapsed;
 lck_mtx_unlock(&wsmmu_lock);return clean;
}
static unsigned audio_radio_state; /* acquire/release: 0 waiting, 1 READY, 2 failed */
static bool audio_wait_radio;
static unsigned audio_session_seconds=120;
static uint64_t audio_return_deadline;
/* Read only after both workers have been created; no locks held while waiting.
 * FW_READY is a protocol event, not merely modem SMP2P or a timer estimate.
 * A missing earlier failure event becomes a bounded timeout, never success. */
static uint64_t audio_session_stream_end(uint64_t now,unsigned seconds,uint64_t limit) {
 if(seconds>900)return 0;
 if(!seconds)return limit?(limit>now+1000000?limit:0):(~(uint64_t)0>>1);
 uint64_t need=(uint64_t)seconds*1000000+10000000;
 if(limit && (now>=limit || need>limit-now))return 0;
 return now+need;
}
static bool audio_session_dependency(void) {
 if(!audio_wait_radio)return true;
 uint64_t start=now_us(),end=start+90000000;
 if(audio_return_deadline && end>audio_return_deadline)end=audio_return_deadline;
 unsigned state;
 while(!(state=__atomic_load_n(&audio_radio_state,__ATOMIC_ACQUIRE)) && now_us()<end)delay_for_interval(100,NSEC_PER_MSEC);
 say("mi8rp: audio=5: wireless dependency wait=%llu ms state=%s\n",(now_us()-start)/1000,state==1?"FW_READY":state==2?"FAILED":"TIMEOUT");
 return state==1;
}


void
mi8_rproc_smmu_log(const char *text)
{
	say("mi8rp: audio SMMU: %s\n", text);
}

static void
wsmmu_watch(void)
{
	uint32_t sgfsr, cbfsr = 0;

	if (wsmmu == 0) {
		return;
	}
	sgfsr = rd(wsmmu + WSMMU_SGFSR);
	if (wsmmu_cb != 0) {
		cbfsr = rd(wsmmu_cb + WSMMU_CB_FSR);
	}
	if (sgfsr == wsmmu_last_sgfsr && cbfsr == wsmmu_last_cbfsr) {
		return;
	}
	wsmmu_last_sgfsr = sgfsr;
	wsmmu_last_cbfsr = cbfsr;
	say("mi8rp: wsmmu: sgfsr %#x sgfsynr0 %#x sgfsynr1 %#x sgfar %#llx%s; context fsr %#x\n", sgfsr, rd(wsmmu + WSMMU_SGFSYNR0),
	    rd(wsmmu + WSMMU_SGFSYNR1), (uint64_t)rd(wsmmu + WSMMU_SGFAR + 4) << 32 | rd(wsmmu + WSMMU_SGFAR),
	    sgfsr != 0 && ((rd(wsmmu + WSMMU_SGFSYNR1) & 0xfffe) == 0x40) ? ": THE RADIO'S STREAM WAS REFUSED" : "", cbfsr);
	if (cbfsr != 0) {
		/* FSR bit 1 TF translation, 2 AFF access flag, 3 PF permission; FAR the input address; FSYNR0 bit 4 WNR */
		say("mi8rp: wsmmu: CONTEXT %u FAULT: fsr %#x far %#llx fsynr0 %#x (EXP-0209: 0x2 with SCTLR 0)\n", wsmmu_context, cbfsr,
		    (uint64_t)rd(wsmmu_cb + WSMMU_CB_FAR + 4) << 32 | rd(wsmmu_cb + WSMMU_CB_FAR), rd(wsmmu_cb + WSMMU_CB_FSYNR0));
	}
}

static uint64_t *
wsmmu_table(uint32_t n)
{
	return (uint64_t *)(wsmmu_tables + 4096ul * n);
}

/* The next-level table an entry leads to; made when the entry is empty. */
static uint64_t *
wsmmu_next(uint64_t *entry)
{
	if (*entry & 1) {
		for (uint32_t i = 0; i < wsmmu_table_count; i++) {
			if (kvtophys((vm_offset_t)wsmmu_table(i)) == (*entry & 0x0000fffffffff000ull)) {
				return wsmmu_table(i);
			}
		}
		return NULL;
	}
	if (wsmmu_table_count == WSMMU_TABLES) {
		return NULL;
	}
	*entry = kvtophys((vm_offset_t)wsmmu_table(wsmmu_table_count)) | 3;
	return wsmmu_table(wsmmu_table_count++);
}

/* Never publish a successful mapping after an unconfirmed invalidation. Keep
 * the allocation pinned on failure; callers must not recycle its backing RAM. */
static bool
wsmmu_sync(void)
{
	wr(wsmmu_cb + WSMMU_CB_TLBIASID, wsmmu_context);
	wr(wsmmu_cb + WSMMU_CB_TLBSYNC, 1);
	for (unsigned n = 0; n < 1000; n++) {
		if (!(rd(wsmmu_cb + WSMMU_CB_TLBSTATUS) & 1)) return true;
		delay_for_interval(10, NSEC_PER_USEC);
	}
	return false;
}

static void
wsmmu_flush_tables(void)
{
	for (vm_offset_t line = wsmmu_tables; line < wsmmu_tables + 4096ul * WSMMU_TABLES; line += 64) {
		__asm__ volatile ("dc civac, %0" : : "r" (line));
	}
	__asm__ volatile ("dsb sy");
}

/* Validate existing descriptors and count every missing table before changing
 * any entry. Identity IOVA/PA must fit the configured 36-bit output address.
 * No sub-page request may expose unrelated bytes in a surrounding page. */
static bool
wsmmu_preflight(uint64_t physical, uint64_t size)
{
	const uint64_t limit = 1ull << 36;
	if (!size || (physical & 4095) || (size & 4095) || physical >= limit ||
	    size > limit - physical || size / 4096 > WSMMU_TABLES * 512ull ||
	    !wsmmu_tables || !wsmmu_table_count || wsmmu_table_count > WSMMU_TABLES) return false;
	for (unsigned i = 0; i < WSMMU_TABLES; i++) {
		uint64_t pa = kvtophys((vm_offset_t)wsmmu_table(i));
		if (!pa || (pa & 4095) || pa >= limit) return false;
		for (unsigned j = 0; j < i; j++)
			if (pa == kvtophys((vm_offset_t)wsmmu_table(j))) return false;
	}
	unsigned needed = 0;
	uint64_t last_root = ~0ull, last_middle = ~0ull;
	uint64_t *l2 = NULL, *l3 = NULL;
	for (uint64_t at = physical; at < physical + size; at += 4096) {
		if ((at >> 30) != last_root) {
			last_root = at >> 30;
			uint64_t entry = wsmmu_table(0)[last_root & 511];
			l2 = NULL;
			if (!entry) needed++;
			else {
				for (unsigned i = 1; i < wsmmu_table_count; i++)
					if (entry == (kvtophys((vm_offset_t)wsmmu_table(i)) | 3)) l2 = wsmmu_table(i);
				if (!l2) return false;
			}
		}
		if ((at >> 21) != last_middle) {
			last_middle = at >> 21;
			uint64_t entry = l2 ? l2[last_middle & 511] : 0;
			l3 = NULL;
			if (!entry) needed++;
			else {
				for (unsigned i = 1; i < wsmmu_table_count; i++)
					if (entry == (kvtophys((vm_offset_t)wsmmu_table(i)) | 3)) l3 = wsmmu_table(i);
				if (!l3 || l3 == l2) return false;
			}
		}
		if (needed > WSMMU_TABLES - wsmmu_table_count) return false;
		uint64_t entry = l3 ? l3[at >> 12 & 511] : 0;
		if (entry && entry != (at | WSMMU_PTE)) return false;
	}
	return true;
}

/* Memory of ours that the radio is to reach, at its own physical address (redwood_lx.c, lx_os_radio_memory). */
bool
mi8_wsmmu_map(uint64_t physical, uint64_t size)
{
	if (!hakios_wcn3990_startup_ready(hakios_board())) return false;
	bool ok = true;

	uint64_t waited=audio_session_stream?now_us():0;
 lck_mtx_lock(&wsmmu_lock);
 if(audio_session_stream)waited=now_us()-waited;
 if(audio_session_stream && waited>__atomic_load_n(&wifi_lock_wait_max_us,__ATOMIC_RELAXED))__atomic_store_n(&wifi_lock_wait_max_us,waited,__ATOMIC_RELEASE);
  if(!wsmmu_translating || wsmmu_failed || !wsmmu || !wsmmu_cb || wsmmu_slot>=256 || wsmmu_context>=wsmmu_cbs_count ||
      !audio_wifi_target(~0u,wsmmu_context) || !wsmmu_preflight(physical,size)) {
      lck_mtx_unlock(&wsmmu_lock);return false;
  }
	if (rd(wsmmu + WSMMU_SMR(wsmmu_slot)) != (1u << 31 | 1u << 16 | 0x40) ||
	    rd(wsmmu + WSMMU_S2CR(wsmmu_slot)) != wsmmu_context ||
	    rd(wsmmu_cb + WSMMU_CB_SCTLR) != WSMMU_SCTLR_ON) {
		lck_mtx_unlock(&wsmmu_lock);
		return false;
	}
	for (uint64_t at = physical; at < physical + size; at += 4096) {
		uint64_t *l2 = wsmmu_next(&wsmmu_table(0)[at >> 30 & 0x1ff]);
		uint64_t *l3 = l2 == NULL ? NULL : wsmmu_next(&l2[at >> 21 & 0x1ff]);

		if (l3 == NULL) {
			say("mi8rp: wsmmu: NO PAGE TABLE LEFT for %#llx\n", at);
			ok = false;
			break;
		}
		l3[at >> 12 & 0x1ff] = at | WSMMU_PTE;
	}
	wsmmu_flush_tables();
	if (!wsmmu_sync()) ok = false;
	if (!ok) wsmmu_failed = true;
	lck_mtx_unlock(&wsmmu_lock);
	say("mi8rp: wsmmu: mapping %#llx..%#llx (%u tables): %s\n", physical, physical + size, wsmmu_table_count, ok ? "synchronized" : "FAILED; memory retained");
	return ok;
}

/* Remove only exact identity leaves owned by this context. The caller must
 * first stop/drain the device's users of this range. No tables are reclaimed
 * here: an unconfirmed invalidation retains the allocation and poisons further
 * mappings until confirmed stream/context shutdown. Missing or changed leaves
 * reject the complete request before any mutation. */
bool
mi8_wsmmu_unmap(uint64_t physical, uint64_t size)
{
	if (!hakios_wcn3990_startup_ready(hakios_board())) return false;
	lck_mtx_lock(&wsmmu_lock);
	if (!wsmmu_translating || wsmmu_failed || !wsmmu || !wsmmu_cb ||
	    wsmmu_slot >= 256 || wsmmu_context >= wsmmu_cbs_count ||
	    !audio_wifi_target(~0u, wsmmu_context) || !wsmmu_preflight(physical, size) ||
	    rd(wsmmu + WSMMU_SMR(wsmmu_slot)) != (1u << 31 | 1u << 16 | 0x40) ||
	    rd(wsmmu + WSMMU_S2CR(wsmmu_slot)) != wsmmu_context ||
	    rd(wsmmu_cb + WSMMU_CB_SCTLR) != WSMMU_SCTLR_ON) {
		lck_mtx_unlock(&wsmmu_lock);
		return false;
	}
	for (uint64_t at = physical; at < physical + size; at += 4096) {
		uint64_t root = wsmmu_table(0)[at >> 30 & 511];
		uint64_t *l2 = NULL, *l3 = NULL;
		for (unsigned i = 1; i < wsmmu_table_count; i++)
			if (root == (kvtophys((vm_offset_t)wsmmu_table(i)) | 3)) l2 = wsmmu_table(i);
		if (l2) {
			uint64_t middle = l2[at >> 21 & 511];
			for (unsigned i = 1; i < wsmmu_table_count; i++)
				if (middle == (kvtophys((vm_offset_t)wsmmu_table(i)) | 3)) l3 = wsmmu_table(i);
		}
		if (!l3 || l3[at >> 12 & 511] != (at | WSMMU_PTE)) {
			lck_mtx_unlock(&wsmmu_lock);
			return false;
		}
	}
	/* Every branch was validated above, under this same lock. wsmmu_next
	 * cannot allocate a table on this pass. */
	for (uint64_t at = physical; at < physical + size; at += 4096) {
		uint64_t *l2 = wsmmu_next(&wsmmu_table(0)[at >> 30 & 511]);
		uint64_t *l3 = wsmmu_next(&l2[at >> 21 & 511]);
		l3[at >> 12 & 511] = 0;
	}
	wsmmu_flush_tables();
	bool ok = wsmmu_sync();
	if (!ok) wsmmu_failed = true;
	lck_mtx_unlock(&wsmmu_lock);
	return ok;
}

/* Level 3: the chosen context (wsmmu_cb, SCTLR already 0) translates with our tables. */
static bool
wsmmu_translate(void)
{
	uint64_t root;

	if (wsmmu_failed || wsmmu_tables || !wsmmu || !wsmmu_cb || wsmmu_context >= wsmmu_cbs_count) return false;
	if (kmem_alloc(kernel_map, &wsmmu_tables, 4096ul * WSMMU_TABLES, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		say("mi8rp: wsmmu: no memory for page tables: nothing written for the stream\n");
		return false;
	}
	wsmmu_table_count = 1;
	if (!wsmmu_preflight(0x1000, 0x1000)) {
		wsmmu_failed = true;
		return false;
	}
	root = kvtophys(wsmmu_tables) | (uint64_t)wsmmu_context << 48;   /* ASID = the context's number */
	wr(wsmmu + WSMMU_CBA2R(wsmmu_context), 1);                         /* 64-bit descriptors */
	wr(wsmmu + WSMMU_CBAR(wsmmu_context), WSMMU_CBAR_S1);
	wr(wsmmu_cb + WSMMU_CB_TCR2, WSMMU_TCR2_VAL);
	wr(wsmmu_cb + WSMMU_CB_TCR, WSMMU_TCR_39);
	wr(wsmmu_cb + WSMMU_CB_TTBR0, (uint32_t)root);
	wr(wsmmu_cb + WSMMU_CB_TTBR0 + 4, (uint32_t)(root >> 32));
	wr(wsmmu_cb + WSMMU_CB_TTBR1, 0);
	wr(wsmmu_cb + WSMMU_CB_TTBR1 + 4, 0);
	wr(wsmmu_cb + WSMMU_CB_MAIR0, WSMMU_MAIR0_VAL);
	wr(wsmmu_cb + WSMMU_CB_MAIR1, 0);
	wr(wsmmu_cb + WSMMU_CB_FSR, 0xc00001feu);                         /* clear old faults */
	wsmmu_flush_tables();
	if (!wsmmu_sync()) {
		wsmmu_failed = true;
		return false;
	}
	wr(wsmmu_cb + WSMMU_CB_SCTLR, WSMMU_SCTLR_ON);
	if (rd(wsmmu + WSMMU_CBA2R(wsmmu_context)) != 1 ||
	    rd(wsmmu + WSMMU_CBAR(wsmmu_context)) != WSMMU_CBAR_S1 ||
	    rd(wsmmu_cb + WSMMU_CB_TCR2) != WSMMU_TCR2_VAL ||
	    rd(wsmmu_cb + WSMMU_CB_TCR) != WSMMU_TCR_39 ||
	    rd(wsmmu_cb + WSMMU_CB_TTBR0) != (uint32_t)root ||
	    rd(wsmmu_cb + WSMMU_CB_TTBR0 + 4) != (uint32_t)(root >> 32) ||
	    rd(wsmmu_cb + WSMMU_CB_TTBR1) != 0 || rd(wsmmu_cb + WSMMU_CB_TTBR1 + 4) != 0 ||
	    rd(wsmmu_cb + WSMMU_CB_MAIR0) != WSMMU_MAIR0_VAL ||
	    rd(wsmmu_cb + WSMMU_CB_MAIR1) != 0 || rd(wsmmu_cb + WSMMU_CB_SCTLR) != WSMMU_SCTLR_ON) {
		wsmmu_failed = true;
		return false;
	}
	wsmmu_translating = true;
	say("mi8rp: wsmmu: context %u translates: root %#llx; read back cbar %#x cba2r %#x tcr %#x tcr2 %#x ttbr0 %#x:%#x sctlr %#x\n",
	    wsmmu_context, root & 0x0000fffffffff000ull, rd(wsmmu + WSMMU_CBAR(wsmmu_context)), rd(wsmmu + WSMMU_CBA2R(wsmmu_context)),
	    rd(wsmmu_cb + WSMMU_CB_TCR), rd(wsmmu_cb + WSMMU_CB_TCR2), rd(wsmmu_cb + WSMMU_CB_TTBR0 + 4), rd(wsmmu_cb + WSMMU_CB_TTBR0),
	    rd(wsmmu_cb + WSMMU_CB_SCTLR));
	return true;
}

/* Refuse inherited routes, including masked aliases. An apparently disabled
 * context is not proof of ownership: only an entirely empty candidate is
 * considered here, behind the board startup admission gate. This is still not
 * a firmware handoff contract. Bypass experiments are no longer admitted. */
static void
wsmmu_select_translation(void)
{
	bool used[256] = { false };
	uint32_t matches, contexts, n, slot = ~0u, s2cr, smr;
	vm_offset_t cbs = wsmmu_cbs_map;

	if (!hakios_wcn3990_startup_ready(hakios_board()) || wsmmu_level != 3 || wsmmu_failed ||
	    !wsmmu || wsmmu_tables || wsmmu_cb || wsmmu_slot != ~0u) return;
	matches = rd(wsmmu + 0x020) & 0xff;
	contexts = rd(wsmmu + 0x024) & 0xff;
	if (!matches || !contexts || contexts > 128) return;
	for (n = 0; n < matches; n++) {
		smr = rd(wsmmu + WSMMU_SMR(n));
		s2cr = rd(wsmmu + WSMMU_S2CR(n));
		if (smr >> 31) {
			uint32_t mask = (smr >> 16) & 0x7fff;
			if (((smr ^ 0x40) & ~(mask | 1u) & 0x7fff) == 0) {
				say("mi8rp: wsmmu: inherited stream match %u; no reclamation\n", n);
				return;
			}
			used[s2cr & 0xff] = true;
		} else if (!smr && !s2cr && slot == ~0u && audio_wifi_target(n,~0u) &&
		    !(audio_smmu_serial && mi8_audio_smmu_reserved(n,~0u))) {
			slot = n;
		}
		/* A disabled SMR with retained routing is not a free context either. */
		if (s2cr && ((s2cr >> 16) & 3) == 0) used[s2cr & 0xff] = true;
	}
	if (slot == ~0u) {
		say("mi8rp: wsmmu: NO FREE MATCH REGISTER: nothing written\n");
		return;
	}
	if (!cbs) {
		cbs = ml_io_map(WSMMU_CONTEXTS, 0x1000ul * contexts);
		if (!cbs) return;
		wsmmu_cbs_map = cbs;
		wsmmu_cbs_count = contexts;
	}
	if (wsmmu_cbs_count != contexts) return;
	for (n = contexts; n-- > 0;) {
		vm_offset_t cb = cbs + 0x1000ul * n;

		if (audio_wifi_target(slot,n) && !used[n] && !(audio_smmu_serial && mi8_audio_smmu_reserved(~0u, n)) &&
		    !rd(wsmmu + WSMMU_CBAR(n)) && !rd(wsmmu + WSMMU_CBA2R(n)) &&
		    !rd(cb + WSMMU_CB_SCTLR) && !rd(cb + WSMMU_CB_TTBR0) && !rd(cb + WSMMU_CB_TTBR0 + 4) &&
		    !rd(cb + WSMMU_CB_TTBR1) && !rd(cb + WSMMU_CB_TTBR1 + 4) &&
		    !rd(cb + WSMMU_CB_TCR) && !rd(cb + WSMMU_CB_TCR2) &&
		    !rd(cb + WSMMU_CB_MAIR0) && !rd(cb + WSMMU_CB_MAIR1) && !rd(cb + WSMMU_CB_TLBSTATUS)) {
			wsmmu_cb = cb;
			wsmmu_context = n;
			break;
		}
	}
	if (wsmmu_cb == 0) {
		say("mi8rp: wsmmu: no empty unreferenced context; nothing written\n");
		return;
	}
	if (!wsmmu_translate()) return;
	wsmmu_slot = slot;
	wr(wsmmu + WSMMU_S2CR(slot), wsmmu_context);
	if (rd(wsmmu + WSMMU_S2CR(slot)) != wsmmu_context) {
		wsmmu_failed = true;
		return;
	}
	wr(wsmmu + WSMMU_SMR(slot), 1u << 31 | 1u << 16 | 0x40);
	smr = rd(wsmmu + WSMMU_SMR(slot));
	if (smr != (1u << 31 | 1u << 16 | 0x40)) wsmmu_failed = true;
	say("mi8rp: wsmmu: translation route %s\n", wsmmu_failed ? "unconfirmed; retained" : "read back");
}

/* At MSA_READY, before the radio's supplies go on. */
static void
wsmmu_before_power_unserialized(void)
{
	if (wsmmu_level == 0 || wsmmu != 0) {
		return;
	}
	wsmmu = ml_io_map(WSMMU_PHYS, 0x2000);
	if (!wsmmu) return;
	wsmmu_watch();
	if (wsmmu_level == 3) {
		wsmmu_select_translation();
	}
}

static void
wsmmu_before_power(void)
{
	lck_mtx_lock(&wsmmu_lock);
	wsmmu_before_power_unserialized();
	lck_mtx_unlock(&wsmmu_lock);
}

/* ---- the radio's firmware service (WLFW, QRTR service 69; TASK-004): mi8rp_wlfw=1 goes up to FW_READY, 2 also powers the chip and sends WLAN_CFG + WLAN_MODE ---- */

#define WLAN_MSA_MEMORY         0x8c100000u     /* 1 MB of the unused dt camera_region (0x8bf00000..0x8c400000; rmtfs has the first 2 MB). Android icnss only gives a size (qcom,wlan-msa-memory) and DMA-allocates it; the modem answered error 90 to msa_info for wlan_fw_region 0x8e300000 (EXP-0203) */
#define WLAN_MSA_SIZE           0x00100000u

static uint64_t
mi8_wlan_msa_phys(void)
{
	const struct hakios_board *b = hakios_board();
	return (b != NULL && b->remoteproc_memory.wlan_msa.size != 0) ? b->remoteproc_memory.wlan_msa.base : WLAN_MSA_MEMORY;
}

static uint64_t
mi8_wlan_msa_size(void)
{
	const struct hakios_board *b = hakios_board();
	return (b != NULL && b->remoteproc_memory.wlan_msa.size != 0) ? b->remoteproc_memory.wlan_msa.size : WLAN_MSA_SIZE;
}

static bool wlan_power(bool on);

static struct mi8_wlfw *modem_wl;
static volatile bool modem_glink_up, wl_run, wl_fw_ready, wl_failed, wl_powered;
static volatile bool wl_thread_alive, modem_svc_thread_alive, mss_thread_alive, rproc_stopping;
static uint32_t wl_level;
static uint32_t wl_rf_vote;             /* attempted enable register, including uncertain completion */
static bool wl_early_power;             /* diagnostic levels 3/4: never substitutes for MSA_READY */
static volatile uint32_t wl_servreg;    /* mi8rp_servreg: 1 registers as a listener, 2 also holds WLFW back until wlan_pd is up */

static void
wl_event(__unused void *ctx, enum mi8_wlfw_event ev)
{
	static const char *const names[] = { "SERVER_ARRIVE", "MSA_READY", "FW_READY", "FW_DOWN", "SERVER_EXIT", "ERROR" };

	say("mi8rp: wlfw: event %s\n", ev < 6 ? names[ev] : "?");
	if ((ev == MI8_WLFW_MSA_READY || ev == MI8_WLFW_FW_READY) &&
	    __atomic_load_n(&rproc_stopping, __ATOMIC_ACQUIRE)) return;
	if (ev == MI8_WLFW_MSA_READY && !wl_powered) {
		if (wl_failed) return;
		/* Android icnss_driver_event_server_arrive: after CAP, icnss_hw_power_on, then FW_READY comes */
		wsmmu_before_power();
		/* with our page tables (wsmmu=3) the radio reaches only what is entered; Android's S1 bypass lets it reach the MSA */
		if (!mi8_wsmmu_map(mi8_wlan_msa_phys(), mi8_wlan_msa_size())) {
			wl_failed = true;
			if (audio_session_stream) __atomic_store_n(&audio_radio_state,2,__ATOMIC_RELEASE);
			say("mi8rp: wlfw: MSA mapping refused; radio power remains off\n");
			return;
		}
		/* Mark attempted power so partial supply failures still get cleanup. */
		wl_powered = true;
		bool powered = wl_early_power || wlan_power(true);
		say("mi8rp: wlfw: switching the radio's supplies on (as icnss does after CAP): %s\n", powered ? "on" : "NOT ALL ON");
		if (!powered) {
			wl_failed = true;
			if (audio_session_stream) __atomic_store_n(&audio_radio_state,2,__ATOMIC_RELEASE);
			return;
		}
		if (wl_level == 5) {
			uint32_t address = 0;

			/* Linux sdm845.dtsi wifi: clocks = <&rpmhcc RPMH_RF_CLK2> (cxo_ref_clk_pin); an RPMh VRM clock is on with +4 = 1 (clk-rpmh.c) */
			if (rail_position("rfclka2", 0, &address, false) == 0 && address && !(address & 3) && address <= ~0u - 4) {
				wl_rf_vote = address + 4;
			}
			if (!wl_rf_vote || !rpmh_write("rfclka2", wl_rf_vote, 1)) {
				wl_failed = true;
				if (audio_session_stream) __atomic_store_n(&audio_radio_state, 2, __ATOMIC_RELEASE);
				say("mi8rp: wlfw: rfclka2 enable unconfirmed; FW_READY blocked\n");
				return;
			}
		}
	}
	if (ev == MI8_WLFW_FW_READY) {
		if (wl_failed || !wl_powered) return;
		__atomic_store_n(&wl_fw_ready, true, __ATOMIC_RELEASE);
		if (audio_session_stream) __atomic_store_n(&audio_radio_state, wsmmu_translating && wsmmu_context == 44 ? 1 : 2, __ATOMIC_RELEASE);
	} else if (ev == MI8_WLFW_ERROR || ev == MI8_WLFW_FW_DOWN || ev == MI8_WLFW_SERVER_EXIT) {
		/* No restart/cancellation contract: a late READY cannot revive this session. */
		__atomic_store_n(&wl_fw_ready, false, __ATOMIC_RELEASE);
		wl_failed = true;
		if (audio_session_stream) __atomic_store_n(&audio_radio_state, 2, __ATOMIC_RELEASE);
	}
}

/* ---- boot-arg mi8rp_lx=1: the driver (Linux ath10k on the lx layer, TASK-006) over our WLFW client; sys/mi8_lx.h ----
 * After FW_READY, hakios_lx_start() runs on a thread of its own; the driver's qmi.c is replaced by lx_ath10k_qmi.c, which
 * asks here for mission mode (lx_os_wlfw_enable) and to hear of FW_READY (lx_os_wlfw_wait_ready). The WLFW client is not
 * safe to call from two threads (its replies are taken by modem_wlfw_thread's mi8_wlfw_process), so requests are handed to
 * that thread and waited for. mi8rp_lxirq=1: the copy engines' interrupts (SPI 414..425, Android dt qcom,icnss
 * interrupts 0x19e..0x1a9) instead of the bus looking at its rings. */
#define MI8_LX_FIRST_INTID      (414u + 32u)    /* GIC INTID of CE0's SPI */

bool mi8_lx_on;
static uint32_t mi8_lx_level, mi8_lx_irq;
static volatile int wl_req;                     /* 0 none, 1 enable, 2 disable; set by the driver, cleared by the thread */
static volatile int wl_req_mode, wl_req_rc;
static struct mi8_wlfw_wlan_cfg wl_req_cfg;
/* copies: the driver's arrays are its own, and a request that timed out may still be on its way (QMI_WLFW_MAX_NUM_CE/SVC/SHADOW 12/24/24) */
static struct mi8_wlfw_ce_tgt_pipe_cfg_s_v01 wl_req_tgt[12];
static struct mi8_wlfw_ce_svc_pipe_cfg_s_v01 wl_req_svc[24];
static struct mi8_wlfw_shadow_reg_cfg_s_v01 wl_req_shadow[24];
static void (*volatile wl_ready_fn)(void *);
static void *wl_ready_arg;
/* Publish before spawning: a queued but not-yet-entered worker owns its
 * dependencies too. These are single-session flags; restart is not admitted. */
static bool mi8_lx_started, mi8_lx_told;
static bool mi8_lx_start_alive, mi8_lx_ready_alive;
static LCK_GRP_DECLARE(wl_req_lock_group, "mi8-wlfw-request");
static LCK_MTX_DECLARE(wl_req_lock, &wl_req_lock_group);
static LCK_MTX_DECLARE(wl_ready_lock, &wl_req_lock_group);

bool
mi8_lx_fw_ready(void)
{
	if (!hakios_wcn3990_startup_ready(hakios_board())) return false;
	return !__atomic_load_n(&rproc_stopping, __ATOMIC_ACQUIRE) && __atomic_load_n(&wl_fw_ready, __ATOMIC_ACQUIRE);
}

bool
mi8_lx_irq_lines(uint32_t *first)
{
	if (!hakios_wcn3990_startup_ready(hakios_board()) || first == NULL) return false;
	if (!mi8_lx_irq) {
		return false;
	}
	*first = MI8_LX_FIRST_INTID;
	return true;
}

static int
wl_request_locked(const struct lx_wlfw_cfg *cfg, int mode)
{
	if (__atomic_load_n(&rproc_stopping, __ATOMIC_ACQUIRE)) return -ESHUTDOWN;
	if (modem_wl == NULL || !__atomic_load_n(&wl_fw_ready, __ATOMIC_ACQUIRE)) {
		say("mi8rp: lx: wlfw_enable mode %d before FW_READY\n", mode);
		return -ENXIO;
	}
	if (__atomic_load_n(&wl_req, __ATOMIC_ACQUIRE) != 0) {
		say("mi8rp: lx: wlfw_enable: the request before is still under way\n");
		return -EBUSY;
	}
	if (cfg != NULL) {
		if (cfg->n_tgt > 12 || cfg->n_svc > 24 || cfg->n_shadow > 24 || (cfg->n_tgt && !cfg->tgt) || (cfg->n_svc && !cfg->svc) ||
		    (cfg->n_shadow && !cfg->shadow)) {
			return -EINVAL;
		}
		/* the layouts are the same (sys/mi8_lx.h) */
		if (cfg->n_tgt) memcpy(wl_req_tgt, cfg->tgt, cfg->n_tgt * sizeof(wl_req_tgt[0]));
		if (cfg->n_svc) memcpy(wl_req_svc, cfg->svc, cfg->n_svc * sizeof(wl_req_svc[0]));
		if (cfg->n_shadow) memcpy(wl_req_shadow, cfg->shadow, cfg->n_shadow * sizeof(wl_req_shadow[0]));
		wl_req_cfg.num_ce_tgt_cfg = cfg->n_tgt;
		wl_req_cfg.num_ce_svc_pipe_cfg = cfg->n_svc;
		wl_req_cfg.num_shadow_reg_cfg = cfg->n_shadow;
		wl_req_cfg.ce_tgt_cfg = wl_req_tgt;
		wl_req_cfg.ce_svc_cfg = wl_req_svc;
		wl_req_cfg.shadow_reg_cfg = wl_req_shadow;
		say("mi8rp: lx: wlfw_enable mode %d: %u target pipes, %u services, %u shadow registers\n", mode, cfg->n_tgt, cfg->n_svc,
		    cfg->n_shadow);
	} else {
		say("mi8rp: lx: wlfw_disable\n");
	}
	wl_req_mode = mode;
	wl_req_rc = 0;
	__atomic_store_n(&wl_req, cfg != NULL ? 1 : 2, __ATOMIC_RELEASE);
	for (unsigned ms = 0; __atomic_load_n(&wl_req, __ATOMIC_ACQUIRE) != 0; ms += 10) {
		if (__atomic_load_n(&rproc_stopping, __ATOMIC_ACQUIRE)) return -ESHUTDOWN;
		if (ms >= 10000) {
			say("mi8rp: lx: wlfw_enable: no answer in 10 s\n");
			return -ETIMEDOUT;
		}
		delay_for_interval(10, NSEC_PER_MSEC);
	}
	say("mi8rp: lx: wlfw_enable rc=%d\n", wl_req_rc);
	return wl_req_rc;
}

int
lx_os_wlfw_enable(const struct lx_wlfw_cfg *cfg, int mode)
{
	if (!hakios_wcn3990_startup_ready(hakios_board())) return -ENXIO;
	/* Serialize producers through reply consumption, not just publication:
	 * otherwise the next caller can replace wl_req_rc before this one sees it.
	 * The consumer never takes this lock. A timeout leaves wl_req and its copied
	 * arrays pinned; subsequent callers refuse until that consumer completes. */
	lck_mtx_lock(&wl_req_lock);
	int rc = wl_request_locked(cfg, mode);
	lck_mtx_unlock(&wl_req_lock);
	return rc;
}

int
lx_os_wlfw_wait_ready(void (*ready)(void *), void *arg)
{
	if (!hakios_wcn3990_startup_ready(hakios_board())) return -ENXIO;
	if (ready == NULL) return -EINVAL;
	lck_mtx_lock(&wl_ready_lock);
	if (__atomic_load_n(&rproc_stopping, __ATOMIC_ACQUIRE)) {
		lck_mtx_unlock(&wl_ready_lock);
		return -ESHUTDOWN;
	}
	/* One accepted token owns this boot-lifetime registration. Replacing arg
	 * before/after delivery can leak the original callback reference or deliver
	 * the old function with a new token. No rearm without a cancellation ABI. */
	if (__atomic_load_n(&wl_ready_fn, __ATOMIC_ACQUIRE) != NULL) {
		lck_mtx_unlock(&wl_ready_lock);
		return -EBUSY;
	}
	wl_ready_arg = arg;
	__atomic_store_n(&wl_ready_fn, ready, __ATOMIC_RELEASE);
	lck_mtx_unlock(&wl_ready_lock);
	say("mi8rp: lx: the driver waits for FW_READY%s\n", __atomic_load_n(&wl_fw_ready, __ATOMIC_ACQUIRE) ? " (already here)" : "");
	return 0;
}

/* The modem's partition (image/<name>) first -- board files are there --, then fw/ of the small image (ath10k's
 * firmware-5.bin from linux-firmware, which says what the firmware can do; nothing of it runs). Kept: the driver
 * asks a few times and never gives them back. */
extern const uint8_t *hakios_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);

int
mi8_lx_firmware(const char *name, const void **data, unsigned long *size)
{
	/* Deny before even inspecting caller pointers, allocating, or probing storage.
	 * Storage-only firmware probing has a separate bounded interface. */
	if (!hakios_wcn3990_startup_ready(hakios_board())) return ENXIO;
	if (name == NULL || data == NULL || size == NULL) return EINVAL;
	static struct {
		char name[48];
		void *data;
		uint64_t size;
	} kept[8];
	const char *last = strrchr(name, '/');
	char path[64];
	uint64_t n = 0;
	const uint8_t *image;
	void *buffer;
	unsigned i;

	last = last == NULL ? name : last + 1;
	for (i = 0; i < 8 && kept[i].data != NULL; i++) {
		if (strcmp(kept[i].name, last) == 0) {
			*data = kept[i].data;
			*size = (unsigned long)kept[i].size;
			return 0;
		}
	}
	snprintf(path, sizeof(path), "image/%s", last);
	if (svc_file_size(NULL, path, &n) == 0 && n != 0 && n < (8u << 20) && i < 8 &&
	    (buffer = kalloc_data(n, Z_WAITOK)) != NULL) {
		if (svc_file_read(NULL, path, 0, buffer, n) != 0) {
			kfree_data(buffer, n);
		} else {
			strlcpy(kept[i].name, last, sizeof(kept[i].name));
			kept[i].data = buffer;
			kept[i].size = n;
			*data = buffer;
			*size = (unsigned long)n;
			say("mi8rp: lx: firmware %s: modem partition %s, %llu bytes\n", name, path, n);
			return 0;
		}
	}
	if ((image = hakios_image_file("fw", last, &n, NULL)) != NULL) {
		*data = image;
		*size = (unsigned long)n;
		say("mi8rp: lx: firmware %s: fw/%s of the small image, %llu bytes\n", name, last, n);
		return 0;
	}
	say("mi8rp: lx: firmware %s: NOT FOUND (image/%s, fw/%s)\n", name, last, last);
	return ENOENT;
}

extern int hakios_lx_start(void);

static void
mi8_lx_start_thread(__unused void *parameter, __unused wait_result_t wr)
{
	if (!hakios_wcn3990_startup_ready(hakios_board()) ||
	    !__atomic_load_n(&wl_fw_ready, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&rproc_stopping, __ATOMIC_ACQUIRE)) {
		__atomic_store_n(&mi8_lx_start_alive, false, __ATOMIC_RELEASE);
		thread_terminate(current_thread());
		return;
	}
	say("mi8rp: lx: starting the driver (hakios_lx_start)\n");
	say("mi8rp: lx: hakios_lx_start rc=%d\n", hakios_lx_start());
	__atomic_store_n(&mi8_lx_start_alive, false, __ATOMIC_RELEASE);
	thread_terminate(current_thread());
}

static void
mi8_lx_ready_thread(__unused void *parameter, __unused wait_result_t wr)
{
	if (!hakios_wcn3990_startup_ready(hakios_board()) ||
	    !__atomic_load_n(&wl_fw_ready, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&rproc_stopping, __ATOMIC_ACQUIRE)) {
		__atomic_store_n(&mi8_lx_ready_alive, false, __ATOMIC_RELEASE);
		thread_terminate(current_thread());
		return;
	}
	void (*fn)(void *) = __atomic_load_n(&wl_ready_fn, __ATOMIC_ACQUIRE);

	say("mi8rp: lx: FW_READY -> the driver\n");
	if (fn != NULL) fn(wl_ready_arg);
	__atomic_store_n(&mi8_lx_ready_alive, false, __ATOMIC_RELEASE);
	thread_terminate(current_thread());
}

/* In modem_wlfw_thread, every turn: start the driver once FW_READY is here, pass FW_READY on, serve its requests. */
static void
mi8_lx_turn(void)
{
	if (!hakios_wcn3990_startup_ready(hakios_board())) return;
	thread_t thread;
	int req;

	if (!mi8_lx_on || !__atomic_load_n(&wl_fw_ready, __ATOMIC_ACQUIRE) || __atomic_load_n(&rproc_stopping, __ATOMIC_ACQUIRE)) {
		return;
	}
	if (!mi8_lx_started) {
		__atomic_store_n(&mi8_lx_started, true, __ATOMIC_RELEASE);
		__atomic_store_n(&mi8_lx_start_alive, true, __ATOMIC_RELEASE);
		if (kernel_thread_start(mi8_lx_start_thread, NULL, &thread) == KERN_SUCCESS) {
			thread_deallocate(thread);
		} else {
			__atomic_store_n(&mi8_lx_start_alive, false, __ATOMIC_RELEASE);
			__atomic_store_n(&mi8_lx_started, false, __ATOMIC_RELEASE);
		}
	}
	if (!mi8_lx_told && __atomic_load_n(&wl_ready_fn, __ATOMIC_ACQUIRE) != NULL) {
		mi8_lx_told = true;
		__atomic_store_n(&mi8_lx_ready_alive, true, __ATOMIC_RELEASE);
		if (kernel_thread_start(mi8_lx_ready_thread, NULL, &thread) == KERN_SUCCESS) {
			thread_deallocate(thread);
		} else {
			__atomic_store_n(&mi8_lx_ready_alive, false, __ATOMIC_RELEASE);
			mi8_lx_told = false;
		}
	}
	if ((req = __atomic_load_n(&wl_req, __ATOMIC_ACQUIRE)) != 0) {
		wl_req_rc = req == 1 ? mi8_wlfw_enable(modem_wl, &wl_req_cfg, wl_req_mode) : mi8_wlfw_disable(modem_wl);
		__atomic_store_n(&wl_req, 0, __ATOMIC_RELEASE);
	}
}

/* Linux ath10k_qmi_map_msa_permission / Android icnss_setup_msa_permissions: a region goes to MSS_MSA and WLAN, and a region that is not secure to WLAN_CE too.
 * With MSS_MSA alone (EXP-0203k/l) everything up to CAP worked but FW_READY never came. */
#define VMID_WLAN               0x18
#define VMID_WLAN_CE            0x19
static struct {
	uint64_t physical, owners;
	uint32_t size;
	bool secure;
} wl_msa_owner[4];
static int
wl_msa_assign(__unused void *ctx, uint64_t phys, uint32_t size, bool secure, bool to_firmware)
{
	if (!hakios_wcn3990_startup_ready(hakios_board())) return ENXIO;
	const uint64_t base = mi8_wlan_msa_phys(), extent = mi8_wlan_msa_size();
	uint64_t next = !to_firmware ? 1ull << VMID_HLOS :
	    (1ull << VMID_MSS_MSA) | (1ull << VMID_WLAN) | (secure ? 0 : 1ull << VMID_WLAN_CE);
	unsigned k, free_slot = 4;

	if (size == 0 || ((phys | size) & 4095) || phys >= (1ull << 32) ||
	    size > (1ull << 32) - phys || phys < base || phys - base >= extent ||
	    size > extent - (phys - base)) return EINVAL;
	if (__atomic_load_n(&rproc_stopping, __ATOMIC_ACQUIRE)) {
		/* Retention is not successful ownership return. The WLFW object's
		 * assigned[] records must survive an unconfirmed warm-stop reclaim. */
		say("mi8rp: wlfw: msa reclaim deferred at stop; ownership retained\n");
		return EBUSY;
	}
	for (k = 0; k < 4; k++) {
		if (wl_msa_owner[k].physical == 0) {
			if (free_slot == 4) free_slot = k;
			continue;
		}
		if (wl_msa_owner[k].physical == phys) {
			if (wl_msa_owner[k].size != size || wl_msa_owner[k].secure != secure) return EINVAL;
			break;
		}
		if (hakios_memory_ranges_overlap((struct hakios_memory_range){ phys, size },
		    (struct hakios_memory_range){ wl_msa_owner[k].physical, wl_msa_owner[k].size })) return EINVAL;
	}
	if (k == 4) {
		if (!to_firmware) return ENOENT;
		if (free_slot == 4) return ENOSPC;
		k = free_slot;
		wl_msa_owner[k].physical = phys;
		wl_msa_owner[k].size = size;
		wl_msa_owner[k].secure = secure;
		wl_msa_owner[k].owners = 1ull << VMID_HLOS;
	}
	say("mi8rp: wlfw: msa %#llx +%#x secure=%d -> %s\n", phys, size, secure, to_firmware ? "firmware" : "host");
	if (!assign_owners("wlfw-msa", (uint32_t)phys, size, &wl_msa_owner[k].owners, next) ||
	    wl_msa_owner[k].owners != next) return EIO;
	return 0;
}

/* The board data file (bdwlan.<id>) the firmware wants; a wrong one would give wrong transmit limits, so an id with no file is an error, not a guess. */
static int
wl_board_name(__unused void *ctx, uint32_t board_id, uint32_t chip_id, char *name, unsigned n)
{
	struct fs_file f;
	char path[40];

	say("mi8rp: wlfw: the firmware reports board id %#x chip id %#x\n", board_id, chip_id);
	/* Android cnss-daemon (EXP-0206 disassembly): board 0xff with ro.boot.hwversion 3.x -> bdwlan.bin; below 0x100 bdwlan.bXX, else bdwlan.XXX */
	if (board_id == 0xff) {
		snprintf(path, sizeof(path), "image/bdwlan.bin");
	} else if (board_id < 0x100) {
		snprintf(path, sizeof(path), "image/bdwlan.b%02x", board_id);
	} else {
		snprintf(path, sizeof(path), "image/bdwlan.%03x", board_id);
	}
	if (!fs_lookup(path, &f) || f.dir) {
		say("mi8rp: wlfw: no board file %s for board id %#x\n", path, board_id);
		return ENOENT;
	}
	if (strlcpy(name, path, n) >= n) {
		return ENAMETOOLONG;
	}
	say("mi8rp: wlfw: board file %s\n", path);
	return 0;
}

static void
wl_pre_power(void)
{
	if (wl_failed || wl_powered || wl_early_power || __atomic_load_n(&rproc_stopping, __ATOMIC_ACQUIRE)) return;
	wl_early_power = true;
	if (!wlan_power(true)) wl_event(NULL, MI8_WLFW_ERROR);
	say("mi8rp: wlfw: early supply vote %s\n", wl_failed ? "unconfirmed" : "done");
}

/* mi8rp_wlfw=3: the chip is powered 3 s into the retries of msa_info (in case the modem's WLAN firmware waits for the chip), so that the log tells which of the two helped. */
static void
wl_sleep_ms(__unused void *ctx, uint32_t ms)
{
	static uint32_t slept;

	for (uint32_t waited = 0; waited < ms && !__atomic_load_n(&rproc_stopping, __ATOMIC_ACQUIRE); waited += 10) {
		uint32_t chunk = ms - waited < 10 ? ms - waited : 10;
		delay_for_interval(chunk, NSEC_PER_MSEC);
	}
	slept += ms;
	if (wl_level == 3 && slept >= 3000) wl_pre_power();
}

static void
modem_wlfw_thread(__unused void *parameter, __unused wait_result_t wr)
{
	bool started = false, enabled = false;
	uint64_t began = now_us();

	__atomic_store_n(&wl_thread_alive, true, __ATOMIC_RELEASE);
	while (wl_run && !__atomic_load_n(&rproc_stopping, __ATOMIC_ACQUIRE)) {
		if (!started && modem_glink_up && (wl_servreg != 2 || servreg_up || (now_us() - began) / 1000000 > 300)) {
			int r = mi8_wlfw_start(modem_wl);

			say("mi8rp: wlfw: start rc=%d\n", r);
			started = true;
		}
		if (started) {
			mi8_wlfw_process(modem_wl, 10000);
		}
		wsmmu_watch();
		mi8_lx_turn();
		if (__atomic_load_n(&wl_fw_ready, __ATOMIC_ACQUIRE) && wl_level == 2 && !enabled) {
			int r;

			enabled = true;
			announce(9, "(wlfw) supplies already confirmed at MSA_READY; sending WLAN_CFG and WLAN_MODE(on)");
			delay_for_interval(20, NSEC_PER_MSEC);
			if (__atomic_load_n(&rproc_stopping, __ATOMIC_ACQUIRE) || !__atomic_load_n(&wl_fw_ready, __ATOMIC_ACQUIRE)) continue;
			r = mi8_wlfw_enable(modem_wl, mi8_wlfw_wcn3990_default_cfg(), QMI_WLFW_MISSION_V01);    /* 0; EXP-0207/0208 sent 1 = FTM by mistake */
			say("mi8rp: wlfw: enable rc=%d\n", r);
		}
		if (!started && !modem_glink_up && (now_us() - began) / 1000000 > 400) {
			say("mi8rp: wlfw: the GLINK link never came up\n");
			break;
		}
		delay_for_interval(20, NSEC_PER_MSEC);
	}
	__atomic_store_n(&wl_thread_alive, false, __ATOMIC_RELEASE);
	thread_terminate(current_thread());
}

static void
modem_wlfw_start(uint32_t level)
{
	struct mi8_wlfw_cfg wc;
	thread_t thread;

	bzero(&wc, sizeof(wc));
	wc.qrtr = mi8_glink_qrtr_ops(modem_gl);
	wc.msa_phys = mi8_wlan_msa_phys();
	wc.msa_size = mi8_wlan_msa_size();
	wc.msa_assign = wl_msa_assign;
	wc.file_size = svc_file_size;
	wc.file_read = svc_file_read;
	wc.board_file_name = wl_board_name;
	wc.sleep_ms = wl_sleep_ms;
	wc.event = wl_event;
	wc.log = svc_log;
	wc.skip_bdf = true;              /* Android's icnss sends no BDF_DOWNLOAD (EXP-0203) -- but its cnss-daemon does (EXP-0206): mi8rp_bdf=1 sends it */
	{
		uint32_t bdf = 0;

		if (PE_parse_boot_argn("mi8rp_bdf", &bdf, sizeof(bdf)) && bdf != 0) {
			wc.skip_bdf = false;
		}
	}
	wc.skip_host_cap = true;         /* Android's icnss (icnss_driver_event_server_arrive) sends no HOST_CAP: ind_register, then msa_info; with it msa_info said INCOMPATIBLE_STATE (EXP-0203) */
	wc.host_cap_8bit = true;        /* the modem answered the 32-bit HOST_CAP with MALFORMED_MSG (EXP-0203); sdm845 boards in Linux set qcom,snoc-host-cap-8bit-quirk */
	if (hakios_board() != NULL && hakios_board()->wifi_snoc.present == 1) {
		wc.skip_host_cap = hakios_board()->wifi_snoc.host_cap_policy == HAKIOS_HOST_CAP_SKIP;
		wc.host_cap_8bit = hakios_board()->wifi_snoc.host_cap_policy == HAKIOS_HOST_CAP_8BIT;
	}
	modem_wl = mi8_wlfw_create(&wc);
	if (modem_wl == NULL) {
		say("mi8rp: wlfw: create failed\n");
		return;
	}
	wl_level = level;
	PE_parse_boot_argn("mi8rp_wsmmu", &wsmmu_level, sizeof(wsmmu_level));
	PE_parse_boot_argn("mi8rp_lx", &mi8_lx_level, sizeof(mi8_lx_level));
	PE_parse_boot_argn("mi8rp_lxirq", &mi8_lx_irq, sizeof(mi8_lx_irq));
	mi8_lx_on = mi8_lx_level != 0;
	wl_run = true;
	__atomic_store_n(&wl_thread_alive, true, __ATOMIC_RELEASE);
	if (kernel_thread_start(modem_wlfw_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		__atomic_store_n(&wl_thread_alive, false, __ATOMIC_RELEASE);
	}
}

/* The link is polled here; it starts when the modem has made its GLINK items (478..480), and the services start with it. */
static void
modem_svc_thread(__unused void *parameter, __unused wait_result_t wr)
{
	bool glink_up = false, hs_up = false;
	unsigned hs_tries = 0;

	__atomic_store_n(&modem_svc_thread_alive, true, __ATOMIC_RELEASE);
	while (modem_svc_run) {
		if (!glink_up && mi8_glink_start(modem_gl) == 0) {
			glink_up = true;
			modem_glink_up = true;
			say("mi8rp: mss: the GLINK link to the modem is started\n");
			if (wl_servreg) {
				servreg_start();
			}
		}
		if (glink_up) {
			if (!hs_up && hs_tries < 5) {
				hs_tries++;
				hs_up = mi8_hostsvc_start(modem_hs) == 0;
				say("mi8rp: mss: host services %s\n", hs_up ? "started" : "DID NOT START");
			}
			mi8_glink_poll_once(modem_gl);
			if (wl_servreg && srn_remote != 0 && !servreg_registered && now_us() - servreg_tried_us > 1000000) {
				static unsigned name_at;

				servreg_tried_us = now_us();
				srn_listen(srn_names[name_at++ % (sizeof(srn_names) / sizeof(srn_names[0]))]);
			}
		}
		delay_for_interval(glink_up ? 200 : 100000, NSEC_PER_USEC);
	}
	__atomic_store_n(&modem_svc_thread_alive, false, __ATOMIC_RELEASE);
	thread_terminate(current_thread());
}

static bool
modem_services_start(void)
{
	struct mi8_glink_cfg gc;
	struct mi8_hostsvc_cfg hc;
	thread_t thread;

	if (!modem_rmtfs_prepare()) return false;
	bzero(&gc, sizeof(gc));
	gc.name = "modem";
	gc.remote_pid = SMEM_MODEM;
	gc.smem_item = svc_item;
	gc.smem_read = svc_read;
	gc.smem_write32 = svc_write32;
	gc.ring = svc_ring;
	gc.sleep_us = svc_sleep_us;
	gc.now_us = svc_now_us;
	gc.log = svc_log;
	modem_gl = mi8_glink_create(&gc);
	if (modem_gl == NULL) {
		say("mi8rp: mss: mi8_glink_create failed\n");
		return false;
	}
	const uint64_t rmtfs_phys = mi8_rmtfs_phys();
	const uint64_t rmtfs_size = mi8_rmtfs_size();
	bzero(&hc, sizeof(hc));
	hc.qrtr = mi8_glink_qrtr_ops(modem_gl);
	hc.publish = svc_publish;
	hc.part_size = svc_part_size;
	hc.part_read = svc_part_read;
	hc.file_size = svc_file_size;
	hc.file_read = svc_file_read;
	hc.rmtfs_virt = (void *)rmtfs_map;
	hc.rmtfs_phys = rmtfs_phys;
	hc.rmtfs_size = rmtfs_size;
	hc.log = svc_log;
	modem_hs = mi8_hostsvc_create(&hc);
	if (modem_hs == NULL) {
		say("mi8rp: mss: mi8_hostsvc_create failed\n");
		return false;
	}
	modem_svc_run = true;
	{
		uint32_t wlfw = 0;

		uint32_t srv = 0;

		PE_parse_boot_argn("mi8rp_servreg", &srv, sizeof(srv));
		wl_servreg = srv;
		if (PE_parse_boot_argn("mi8rp_wlfw", &wlfw, sizeof(wlfw)) && wlfw != 0) {
			modem_wlfw_start(wlfw);
		}
	}
	__atomic_store_n(&modem_svc_thread_alive, true, __ATOMIC_RELEASE);
	if (kernel_thread_start(modem_svc_thread, NULL, &thread) != KERN_SUCCESS) {
		__atomic_store_n(&modem_svc_thread_alive, false, __ATOMIC_RELEASE);
		return false;
	}
	thread_deallocate(thread);
	return true;
}

/* Our SMP2P item for the modem, made before the Q6 starts so that the modem finds it when it comes up. */
static bool
modem_prepare_smp2p(void)
{
	static const char *const names[] = { "master-kernel", "ipa-ap-to-modem" };
	uint32_t cacheline = 0, psize = 0, size = 0, partition = smem_partition(SMEM_US, SMEM_MODEM, &cacheline, &psize);

	modem_remote.remote = SMEM_MODEM;
	modem_remote.theirs_item = ITEM_SMP2P_THEIRS_ALT;
	modem_remote.doorbell = IPC_SMP2P_MODEM;
	if (partition == 0) {
		return false;
	}
	modem_remote.our_item = item_find(partition, cacheline, ITEM_SMP2P_OURS_ALT, &size);
	if (modem_remote.our_item == 0) {
		make_our_item(SMEM_MODEM, ITEM_SMP2P_OURS_ALT, names, 2);
		modem_remote.our_item = item_find(partition, cacheline, ITEM_SMP2P_OURS_ALT, &size);
	} else {
		smp2p_fill(modem_remote.our_item, SMEM_MODEM, names, 2);
	}
	modem_remote.agreed = modem_remote.restart_acks = modem_remote.restart_acked = false;
	say("mi8rp: mss: our SMP2P item for the modem (428) is %s\n", modem_remote.our_item ? "ready" : "NOT THERE");
	/* Linux's qcom_glink_smem_register() allocates the GLINK descriptor (478, 32 bytes) and the first FIFO (479, 16 KB) itself;
	 * the modem makes 480 and waits for ours (EXP-0200: without 479 it gave up after 37 s). Made before the modem starts, zeroed. */
	{
		static const struct { uint32_t item, size; } glink[] = { { ITEM_GLINK_DESCRIPTOR, 32 }, { ITEM_GLINK_FIFO, 16384 } };

		for (unsigned i = 0; i < 2; i++) {
			uint32_t at = item_find(partition, cacheline, glink[i].item, &size);

			if (at == 0 && lock_take()) {
				bool made = item_make_locked(partition, glink[i].item, glink[i].size);

				lock_give();
				at = made ? item_find(partition, cacheline, glink[i].item, &size) : 0;
			}
			for (uint32_t off = 0; at != 0 && off + 4 <= size && off < glink[i].size; off += 4) {
				smem_poke(at + off, 0);
			}
			settle();
			say("mi8rp: mss: GLINK item %u of the modem: %s (%u bytes)\n", glink[i].item, at ? "ours, zeroed" : "NOT MADE", at ? size : 0);
		}
	}
	remote_clear_theirs_state(&modem_remote);
	return modem_remote.our_item != 0;
}

/* Wait for MBA_STATUS to be `want` (or negative): returns the status, or 0 on timeout. */
static int32_t
mba_wait(vm_offset_t rmb, int32_t want, uint32_t ms)
{
	int32_t status = 0;

	for (uint32_t t = 0; t < ms; t++) {
		status = (int32_t)rd(rmb + RMB_MBA_STATUS);
		if (status < 0 || status == want) {
			return status;
		}
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	return status == want ? status : 0;
}

/* Copy `length` bytes (or zeros) to physical memory in the modem's region through a short-lived mapping. */
static bool
put_phys(uint64_t phys, const void *from, uint32_t length)
{
	/* This writer is MPSS-only. Reject before mapping and use subtraction so an
	 * untrusted address/length cannot wrap out of the owned reservation. */
	if (length == 0 || phys < MPSS_MEMORY || phys - MPSS_MEMORY >= MPSS_SIZE ||
	    length > MPSS_SIZE - (phys - MPSS_MEMORY)) return false;
	uint64_t base = phys & ~(uint64_t)(PAGE_SIZE - 1);      /* the kernel's pages are 16 KB: a 4 KB-aligned map panics on unmap (EXP-0198) */
	uint32_t off = (uint32_t)(phys - base), span = (off + length + PAGE_SIZE - 1) & ~(uint32_t)(PAGE_SIZE - 1);
	vm_offset_t va = ml_io_map_unmappable((vm_offset_t)base, span, VM_WIMG_WCOMB);

	if (va == 0) {
		return false;
	}
	if (from != NULL) {
		wcomb_fill(va + off, from, length);
	} else {
		wcomb_fill(va + off, NULL, length);
	}
	settle();
	bool same = wcomb_check(va + off, from, length);      /* NULL = expect zeros */
	ml_io_unmap(va, span);
	return same;
}

static bool modem_kept;

static bool
modem_watch(uint32_t seconds, uint32_t after_ready_ms)
{
	struct smp2p words, last;
	uint64_t started = now_us(), limit = started + seconds * 1000000ull, now, ready_at = 0;
	uint32_t changes = 0, state, beat = 0;
	bool have = false;

	bzero(&last, sizeof(last));
	ring(modem_remote.doorbell);
	for (;;) {
		now = now_us();
		if (now >= limit || __atomic_load_n(&rproc_stopping, __ATOMIC_ACQUIRE)) {
			break;
		}
		if (ready_at != 0 && (now - ready_at) / 10000000ull >= beat + 1) {
			uint32_t size = 0;

			beat++;
			say("mi8rp: mss: +%u s after ready: \"slave-kernel\" %#x, GLINK items 478 %s, 479 %s, 480 %s\n", beat * 10, dsp_words(&words) ? dsp_state(&words) : 0,
			    adsp_item(ITEM_GLINK_DESCRIPTOR, &size) ? "yes" : "no", adsp_item(ITEM_GLINK_FIFO, &size) ? "yes" : "no", adsp_item(480, &size) ? "yes" : "no");
		}
		if (dsp_words(&words) && (!have || memcmp(&words, &last, sizeof(words)) != 0)) {
			char when[64];

			snprintf(when, sizeof(when), "mss: +%llu.%03llu ms: the modem's item %s", (now - started) / 1000, (now - started) % 1000, have ? "changes" : "APPEARS");
			if (changes++ < 40) {
				show_words(when, &words);
			}
			last = words;
			have = true;
			dsp_listen(&words);
			state = dsp_state(&words);
			if ((state & DSP_READY) && ready_at == 0) {
				ready_at = now;
				limit = now + after_ready_ms * 1000ull;
				say("mi8rp: mss: THE MODEM SAYS IT IS UP: \"slave-kernel\" %#x, %llu.%03llu ms after the wait began\n", state, (now - started) / 1000, (now - started) % 1000);
			}
			if (state & DSP_FATAL) {
				say("mi8rp: mss: THE MODEM SAYS IT HAS GIVEN UP\n");
				show_crash_reason();
				return false;
			}
		}
		delay_for_interval(200, NSEC_PER_USEC);
	}
	if (ready_at == 0) {
		say("mi8rp: mss: %s\n", have ? "THE MODEM RUNS BUT HAS NOT SAID \"UP\"" : "NOT A WORD FROM THE MODEM");
		show_crash_reason();
	}
	return ready_at != 0;
}

/* Linux q6v5_mpss_init_image + q6v5_mpss_load + qcom_q6v5_wait_for_start, then the stop request. The MBA is running already. */
static bool
modem_load_and_run(vm_offset_t rmb, uint64_t *mpss_owners, const struct mi8_fw_layout *layout)
{
	const struct mi8_fw_segment *seg = layout->segment;
	unsigned segments = layout->segments;
	uint8_t *chunk = NULL;
	uint32_t wait_seconds = 10, used = 0, hold = 0;
	uint64_t loaded = 0;
	bool ok = false;
	const uint32_t chunk_size = 256 * 1024;
	int32_t status;
	uint32_t boot_addr = layout->boot_addr;
	uint64_t started;

	PE_parse_boot_argn("mi8rp_wait", &wait_seconds, sizeof(wait_seconds));
	PE_parse_boot_argn("mi8rp_hold", &hold, sizeof(hold));
	announce(6, "(W2f) modem.mdt: the header and hashes go to the MBA, which authenticates them");
	/* Use the exact layout validated before copying metadata to MBA RAM, not a second
	 * filesystem read after the MBA has taken ownership of those bytes. */
	/* the metadata is in the MBA region already (+1 MB, written with the MBA image: TrustZone refuses MP_ASSIGN of a page of ours, EXP-0198) */
	wr(rmb + RMB_CODE_LENGTH, 0);
	wr(rmb + RMB_META_DATA, MBA_MEMORY + MBA_META_OFFSET);
	wr(rmb + RMB_COMMAND, 1);
	status = mba_wait(rmb, MBA_META_AUTH_OK, 1000);
	say("mi8rp: mss: after META_DATA_READY the MBA says %d (3 is: %s)\n", status, "header authenticated");
	if (status != MBA_META_AUTH_OK) {
		goto done;
	}
	/* the image: shared between us and the MSS while it is written */
	announce(6, "(W2f) writes the modem's segments (28 files) into its 120 MB, telling the MBA after each one");
	if (!assign_mem("mpss", MPSS_MEMORY, MPSS_SIZE, mpss_owners, true, false)) {
		goto done;
	}
	if (!assign_mem("mpss", MPSS_MEMORY, MPSS_SIZE, mpss_owners, true, true)) {
		goto done;
	}
	if (*mpss_owners != ((1ull << VMID_HLOS) | (1ull << VMID_MSS_MSA))) {
		say("mi8rp: mss: shared memory ownership unconfirmed; no segment write\n");
		goto done;
	}
	chunk = kalloc_data(chunk_size, Z_WAITOK);
	if (chunk == NULL) {
		goto done;
	}
	started = now_us();
	for (unsigned i = 0; i < segments; i++) {
		struct fs_file f;
		char path[40];

		if (seg[i].file_size) {
			snprintf(path, sizeof(path), "image/modem.b%02u", seg[i].index);
			if (!fs_lookup(path, &f) || f.size != seg[i].file_size) {
				say("mi8rp: mss: %s missing or of another size\n", path);
				goto done;
			}
		}
		say("mi8rp: mss: segment %u: %#x, %u bytes in memory, %u from %s\n", seg[i].index, seg[i].paddr, seg[i].memory_size, seg[i].file_size, seg[i].file_size ? path : "nothing");
		for (uint32_t at = 0; at < seg[i].memory_size; at += chunk_size) {
			uint32_t take = MIN(chunk_size, seg[i].memory_size - at), from_file = 0;

			if (at < seg[i].file_size) {
				from_file = MIN(take, seg[i].file_size - at);
				if (fs_file_read(&f, at, chunk, from_file) != 0) {
					say("mi8rp: mss: %s: read error\n", path);
					goto done;
				}
			}
			memset(chunk + from_file, 0, take - from_file);
			if (!put_phys((uint64_t)MPSS_MEMORY + seg[i].at + at, chunk, take)) {
				say("mi8rp: mss: no mapping for segment %u\n", seg[i].index);
				goto done;
			}
		}
		loaded += seg[i].memory_size;
		used += seg[i].file_size;
		if (rd(rmb + RMB_CODE_LENGTH) == 0) {
			wr(rmb + RMB_CODE_START, boot_addr);
			wr(rmb + RMB_COMMAND, 2);
		}
		wr(rmb + RMB_CODE_LENGTH, (uint32_t)loaded);
		status = (int32_t)rd(rmb + RMB_MBA_STATUS);
		if (status < 0) {
			say("mi8rp: mss: THE MBA REJECTS SEGMENT %u (status %d)\n", seg[i].index, status);
			goto done;
		}
	}
	say("mi8rp: mss: %u segments, %llu bytes of memory (%u from files) written in %llu ms; MBA status %d\n", segments, loaded, used,
	    (now_us() - started) / 1000, (int32_t)rd(rmb + RMB_MBA_STATUS));
	if (!assign_mem("mpss", MPSS_MEMORY, MPSS_SIZE, mpss_owners, false, true)) {
		goto done;
	}
	status = mba_wait(rmb, MBA_AUTH_COMPLETE, 10000);
	say("mi8rp: mss: %s (MBA status %d)\n", status == MBA_AUTH_COMPLETE ? "THE MBA HAS AUTHENTICATED THE MODEM IMAGE AND STARTED IT" : "THE MBA DOES NOT REPORT AUTH COMPLETE", status);
	if (status != MBA_AUTH_COMPLETE) {
		goto done;
	}
	{
		uint32_t services = 0;

		PE_parse_boot_argn("mi8rp_svc", &services, sizeof(services));
		if (services) {
			announce(6, "(W2f) starts the GLINK link and the host services (rmtfs, tqftpserv, pd-mapper) for the modem");
			modem_services_start();
		}
	}
	announce(6, "(W2f) waits for the modem's SMP2P 'up' (bit 1 of slave-kernel), then watches a few seconds more");
	ok = modem_watch(wait_seconds, hold ? hold * 1000 : 4000);
	modem_kept = ok && hold;
	{
		uint32_t size = 0;

		say("mi8rp: mss: SMEM items now: 435 (SMP2P) %s, 478 (GLINK descriptor) %s, 479 (GLINK fifo) %s\n", adsp_item(ITEM_SMP2P_THEIRS_ALT, &size) ? "yes" : "no",
		    adsp_item(ITEM_GLINK_DESCRIPTOR, &size) ? "yes" : "no", adsp_item(ITEM_GLINK_FIFO, &size) ? "yes" : "no");
	}
	if (ok && !hold) {
		remote_ask_to_stop(&modem_remote, "the modem", 5000);
	}
done:
	if (chunk) {
		kfree_data(chunk, chunk_size);
	}
	return ok;
}

struct mss_runtime {
	bool active, released, rails, turned[MSS_CLOCKS];
	bool halt_unconfirmed;
	uint64_t mba_owners, mpss_owners;
	vm_offset_t pdc, restart, tcsr;
};
static struct mss_runtime mss_kept;

/* the three AXI halt ports, in the order Linux's q6v5_mba_reclaim asks them (qcom,halt-regs: q6 0x3000, modem 0x5000, nc 0x4000) */
static const struct { const char *name; vm_offset_t port; } mss_ports[3] = {
	{ "q6", 0x3000 }, { "modem", 0x5000 }, { "nc", 0x4000 }
};

static void
mss_ports_show(struct mss_runtime *rt, const char *when)
{
	for (unsigned i = 0; i < 3; i++) {
		vm_offset_t port = rt->tcsr + mss_ports[i].port;
		say("mi8rp: mss: %s: halt port %s: req %#x ack %#x idle %#x\n",
		    when, mss_ports[i].name, rd(port), rd(port + 4), rd(port + 8));
	}
}

/* A PDC reset asserted while the modem's AXI master is still transacting faults the whole SoC (the mss=6 crash
 * loop).  The stop only did the first handshake (STOP -> STOP_ACK); the modem's AXI master is still clocked
 * because its always-on power domain (AOP load_state) is still on, so the modem port's idle bit stays 0 and its
 * halt never ACKs.  Linux's modem reclaim takes that power domain down around the reset; do the same: take the
 * modem's AOP power domain off so its AXI master quiesces, then poll the modem port's idle bit.  Returns true when
 * the modem port is idle (whether it quiesced here or was already idle). */
static bool
mss_modem_quiesce(struct mss_runtime *rt)
{
	vm_offset_t port = rt->tcsr + mss_ports[1].port;   /* the modem AXI port */
	unsigned waited;

	announce(5, "(W2e) back 3b: takes the modem's power domain off so its AXI master quiesces before the PDC reset");
	if (!qmp_send("{class: image, res: load_state, name: modem, val: off}")) {
		say("mi8rp: mss: the AOP would not take the modem's power domain off; the port may stay busy\n");
	}
	settle();
	for (waited = 0; waited < 2000 && !rd(port + 8); waited++) {
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	if (rd(port + 8)) {
		say("mi8rp: mss: the modem port quiesced (idle after %u ms)\n", waited);
		return true;
	}
	say("mi8rp: mss: THE MODEM PORT IS STILL BUSY after its power domain went off\n");
	return false;
}

static bool __attribute__((noinline))
mss_halt_and_clocks_off(struct mss_runtime *rt)
{
	bool halted = true;

	if (rt->released) {
		announce(5, "(W2e) back 1: halts the q6 AXI port (after half a second for the modem to settle after its stop-ack)");
		delay_for_interval(500, NSEC_PER_MSEC);
		for (unsigned i = 0; i < 3; i++) {
			announce(5, i == 0 ? "(W2e) back 1: halts the q6 AXI port" :
			    (i == 1 ? "(W2e) back 2: halts the modem AXI port" : "(W2e) back 3: halts the nc AXI port"));
			halted &= halt_port(mss_ports[i].name, rt->tcsr + mss_ports[i].port);
		}
		rt->halt_unconfirmed = !halted;
		if (!halted) {
			/* Linux does not stop here: q6v5proc_halt_axi_port prints "port failed halt" and
			 * q6v5_mba_reclaim goes on to the MSS reset, which is what actually takes the
			 * masters down (a cleared halt request leaves the port halted until reset, and
			 * the clocks go off a step later).  The ports are therefore read again after
			 * the reset and after the clocks are off, so the log says whether the memory
			 * was handed back to a quiet subsystem or not; what is still proved before it
			 * is given back is the owner mask, in mss_finish_reclaim. */
			say("mi8rp: mss: a port did not answer the halt; going on as Linux does: the reset, not the halt port, is what stops the subsystem\n");
		}
		/* Quiesce the modem (its power domain off) before the PDC reset: the modem port is still busy
		 * (its halt did not answer) only when its AXI master is still transacting, and that is exactly
		 * the state in which the PDC reset faults the whole SoC.  When it is idle the reset proceeds
		 * as before; when it would not quiesce the reset is skipped (the SoC would reset) and the modem
		 * is still powered off and its memory still reclaimed. */
		if (rt->halt_unconfirmed && !mss_modem_quiesce(rt)) {
			say("mi8rp: mss: THE MODEM PORT WOULD NOT QUIESCE: the PDC reset is skipped (the SoC would reset); the modem is off and its memory is still reclaimed\n");
		} else {
			announce(5, "(W2e) back 4: puts the modem into reset");
			mss_reset_assert(rt->pdc, rt->restart);
		}
		rt->released = false;
		if (!halted) {
			mss_ports_show(rt, "right after the reset");
		}
	}
	announce(5, "(W2e) back 5: turns the clocks off");
	mss_clocks_off(1, 3, rt->turned);
	mss_clocks_off(3, MSS_CLOCKS, rt->turned);
	mss_clocks_off(0, 1, rt->turned);
	if (rt->halt_unconfirmed) {
		mss_ports_show(rt, "after the reset and the clocks off");
		for (unsigned i = 0; i < 3; i++) {
			if (!rd(rt->tcsr + mss_ports[i].port + 8)) {
				say("mi8rp: mss: port %s STILL BUSY after the reset and the clocks off: the halt was not confirmed\n",
				    mss_ports[i].name);
			}
		}
	}
	return true;
}

static bool __attribute__((noinline))
mss_finish_reclaim(struct mss_runtime *rt, uint32_t back, bool show_gcc)
{
	announce(5, "(W2e) back 6: gives the MBA and modem memory back to the kernel");
	if (rt->released) return false;
	if (rt->mba_owners != (1ull << VMID_HLOS)) {
		if (!assign_mem("mba", MBA_MEMORY, MBA_SIZE, &rt->mba_owners, true, false) ||
		    rt->mba_owners != (1ull << VMID_HLOS)) return false;
	}
	if (rt->mpss_owners != (1ull << VMID_HLOS)) {
		if (!assign_mem("mpss", MPSS_MEMORY, MPSS_SIZE, &rt->mpss_owners, true, false) ||
		    rt->mpss_owners != (1ull << VMID_HLOS)) return false;
	}
	announce(5, "(W2e) back 7: rails and QMP");
	if (back < 7) {
		say("mi8rp: mss: mi8rp_back=%u: stops before the rails and QMP\n", back);
		return false;
	}
	if (show_gcc) {
		gcc_show();
	}
	if (rt->rails) {
		if (!rpmh_level_pos("mss.lvl", 0)) return false;
		rt->rails = false;
	}
	return qmp_send("{class: image, res: load_state, name: modem, val: off}");
}

static void
mss_w2e(bool load)
{
	bool qmp = false, ok = false;
	vm_offset_t rmb = 0, pdc = 0, restart = 0, q6 = 0, tcsr = 0, image;
	uint8_t *mba_file, *meta = NULL;
	uint32_t file_size = 0, meta_size = 0, value;
	struct mi8_fw_layout layout;
	uint32_t back = 7;

	if (mss_kept.active) {
		say("mi8rp: mss: prior runtime still retained; no restart or ownership reset\n");
		return;
	}
	memset(&mss_kept, 0, sizeof(mss_kept));
	mss_kept.mba_owners = 1ull << VMID_HLOS;
	mss_kept.mpss_owners = 1ull << VMID_HLOS;
	PE_parse_boot_argn("mi8rp_back", &back, sizeof(back));
	announce(5, "(W2e) writes mba.mbn into the MBA region, then brings the modem up as Linux q6v5_mba_load does and starts its Q6 (no modem image)");
	/* In the full load path the MBA must not overlap metadata staged at +1 MB.
	 * Reject sizes before allocating/slurping, and validate BOTH inputs before the first RAM write. */
	mba_file = fs_slurp_limit("image/mba.mbn", &file_size, load ? MBA_META_OFFSET : MBA_SIZE);
	if (mba_file == NULL) {
		say("mi8rp: mss: mba.mbn not read or too big\n");
		return;
	}
	if (load) {
		meta = fs_slurp_limit("image/modem.mdt", &meta_size, MIN(PAGE_SIZE, MBA_SIZE - MBA_META_OFFSET));
		if (!mi8_fw_layout_read(meta, meta_size, PAGE_SIZE, MPSS_MEMORY, MPSS_SIZE, true, 1, &layout)) {
			say("mi8rp: mss: modem.mdt not read or invalid packed metadata/segment layout\n");
			goto staging_out;
		}
	}
	image = ml_io_map_unmappable(MBA_MEMORY, MBA_SIZE, VM_WIMG_WCOMB);
	if (image == 0) {
		say("mi8rp: mss: no MBA mapping\n");
		goto staging_out;
	}
	wcomb_fill(image, mba_file, file_size);
	settle();
	if (!wcomb_check(image, mba_file, file_size)) {
		say("mi8rp: mss: THE MBA IMAGE READS BACK DIFFERENTLY: stops\n");
		ml_io_unmap(image, MBA_SIZE);
		goto staging_out;
	}
	say("mi8rp: mss: mba.mbn (%u bytes) is in the MBA region and reads back the same\n", file_size);
	if (load) {
		wcomb_fill(image + MBA_META_OFFSET, meta, meta_size);
		settle();
		if (!wcomb_check(image + MBA_META_OFFSET, meta, meta_size)) {
			say("mi8rp: mss: THE METADATA READS BACK DIFFERENTLY: stops\n");
			ml_io_unmap(image, MBA_SIZE);
			goto staging_out;
		}
		say("mi8rp: mss: modem.mdt (%u bytes) is in the MBA region at +1 MB\n", meta_size);
	}
	ml_io_unmap(image, MBA_SIZE);                   /* the region goes to the MSS: nothing of ours may touch it */
	if (meta != NULL) {
		kfree_data(meta, meta_size);
		meta = NULL;
	}
	kfree_data(mba_file, file_size);

	rmb = ml_io_map(RMB_PHYS, 0x1000);
	pdc = mss_kept.pdc = ml_io_map(PDC_PHYS, 0x1000);
	restart = mss_kept.restart = ml_io_map(AOSS_CC_PHYS, 0x1000);
	q6 = ml_io_map(QDSP6SS_PHYS, 0x1000);
	tcsr = mss_kept.tcsr = ml_io_map(TCSR_HALT_PHYS, 0x10000);
	if (rmb == 0 || pdc == 0 || restart == 0 || q6 == 0 || tcsr == 0) {
		say("mi8rp: mss: control mapping failed; no power/reset/clock changes\n");
		return;
	}

	qmp = qmp_send("{class: image, res: load_state, name: modem, val: on}");
	if (!qmp) {
		return;
	}
	mss_kept.rails = rpmh_level_pos("cx.lvl", 0xffffffffu) && rpmh_level_pos("mx.lvl", 0xffffffffu) && rpmh_level_pos("mss.lvl", 0xffffffffu);
	if (!mss_kept.rails || !mss_clocks_on(0, 3, mss_kept.turned)) {
		goto out;
	}
	announce(5, "(W2e) takes the modem out of reset");
	mss_reset_deassert(rmb, pdc, restart);
	mss_kept.released = true;
	if (!mss_clocks_on(3, MSS_CLOCKS, mss_kept.turned)) {
		goto out;
	}
	announce(5, "(W2e) hands the modem region and the MBA region to the MSS");
	if (!assign_mem("mpss", MPSS_MEMORY, MPSS_SIZE, &mss_kept.mpss_owners, false, true) ||
	    !assign_mem("mba", MBA_MEMORY, MBA_SIZE, &mss_kept.mba_owners, false, true)) {
		goto out;
	}
	if (load && !modem_prepare_smp2p()) {
		goto out;
	}
	wr(rmb, MBA_MEMORY);
	announce(5, "(W2e) starts the Q6: SLEEP clock, BOOT_CORE_START, BOOT_CMD; waits for the boot FSM, the PBL and the MBA");
	wr(q6 + QDSP6SS_SLEEP, rd(q6 + QDSP6SS_SLEEP) | Q6SS_CBCR_CLKEN);
	settle();
	for (unsigned t = 0; t < 2000 && (rd(q6 + QDSP6SS_SLEEP) & Q6SS_CBCR_CLKOFF); t++) {
		delay_for_interval(1, NSEC_PER_USEC);
	}
	value = rd(q6 + QDSP6SS_SLEEP);
	say("mi8rp: mss: QDSP6SS sleep clock word %#x (%s)\n", value, value & Q6SS_CBCR_CLKOFF ? "STILL OFF" : "on");
	if (value & Q6SS_CBCR_CLKOFF) {
		goto out;
	}
	wr(q6 + QDSP6SS_BOOT_CORE_START, 1);
	wr(q6 + QDSP6SS_BOOT_CMD, 1);
	settle();
	for (unsigned t = 0; t < 2000 && !(rd(rmb + RMB_MSS_STATUS) & 1); t++) {
		delay_for_interval(10, NSEC_PER_USEC);
	}
	say("mi8rp: mss: boot FSM: MSS_STATUS %#x\n", rd(rmb + RMB_MSS_STATUS));
	if (!(rd(rmb + RMB_MSS_STATUS) & 1)) {
		say("mi8rp: mss: THE BOOT FSM DID NOT COMPLETE\n");
		goto out;
	}
	for (unsigned t = 0; t < 1000 && rd(rmb + RMB_PBL_STATUS) == 0; t++) {
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	value = rd(rmb + RMB_PBL_STATUS);
	say("mi8rp: mss: PBL_STATUS %#x (1 is success)\n", value);
	if (value != 1) {
		goto out;
	}
	for (unsigned t = 0; t < 5000 && (value = rd(rmb + RMB_MBA_STATUS)) == 0; t++) {
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	say("mi8rp: mss: MBA_STATUS %d (1 or 2: XPU unlocked), PBL %#x, MSS_STATUS %#x\n", (int32_t)value, rd(rmb + RMB_PBL_STATUS), rd(rmb + RMB_MSS_STATUS));
	ok = value == 1 || value == 2;
	if (ok) {
		say("mi8rp: mss: THE MBA RUNS ON THE MODEM'S Q6 AND SAYS IT UNLOCKED THE XPU\n");
		if (load) {
			ok = modem_load_and_run(rmb, &mss_kept.mpss_owners, &layout);
			if (modem_kept) {
				mss_kept.active = true;
				say("mi8rp: mss: mi8rp_hold: the modem is LEFT RUNNING until orderly stop\n");
				return;
			}
		} else {
			delay_for_interval(1000, NSEC_PER_MSEC);
			say("mi8rp: mss: a second later MBA_STATUS %d, PBL %#x\n", (int32_t)rd(rmb + RMB_MBA_STATUS), rd(rmb + RMB_PBL_STATUS));
		}
	}
out:
	announce(5, "(W2e) takes it all back as Linux q6v5_mba_reclaim does: halt the AXI ports, reset, clocks, memory, rails, QMP");
	(void)mss_halt_and_clocks_off(&mss_kept);
	if (mss_kept.halt_unconfirmed) {
		say("mi8rp: mss: the halt was not confirmed on at least one port; the reset and clocks-off are what quiesced the subsystem\n");
	}
	if (back < 6) {
		mss_kept.active = true;
		say("mi8rp: mss: mi8rp_back=%u: stops before giving the memory back (the regions stay the modem's until the phone is reset)\n", back);
		return;
	}
	if (!mss_finish_reclaim(&mss_kept, back, true)) {
		mss_kept.active = true;
		say("mi8rp: mss: reclaim incomplete; runtime retained, no restart\n");
		return;
	}
	mss_kept.active = false;
	if (back >= 7) {
		say("mi8rp: mss: W2%c done: %s\n", load ? 'f' : 'e', ok ? (load ? "the modem came up and everything was taken back" : "the MBA ran and everything was taken back") : "A STEP FAILED, everything was taken back");
	}
	return;
staging_out:
	if (meta != NULL) {
		kfree_data(meta, meta_size);
	}
	kfree_data(mba_file, file_size);
}

static void
mss_w2e_thread(void *parameter, __unused wait_result_t wr)
{
	uint8_t probe;
	unsigned waited;

	__atomic_store_n(&mss_thread_alive, true, __ATOMIC_RELEASE);
	for (waited = 0; waited < 600 && !__atomic_load_n(&rproc_stopping, __ATOMIC_ACQUIRE); waited++) {
		if (redwood_ufs_read_named("modem", 0, &probe, 1) == 0) {
			break;
		}
		{
			uint64_t fw_sz = 0;
			if (hakios_image_file("fw", "mba.mbn", &fw_sz, NULL) != NULL) {
				break;
			}
		}
		delay_for_interval(100, NSEC_PER_MSEC);
	}
	say("mi8rp: mss: the modem partition is %s after %u ms of waiting\n", waited < 600 ? "readable" : "STILL NOT readable", waited * 100);
	if (!__atomic_load_n(&rproc_stopping, __ATOMIC_ACQUIRE)) {
		mss_w2e(parameter != NULL);
	}
 if(audio_session_stream && !modem_kept)__atomic_store_n(&audio_radio_state,2,__ATOMIC_RELEASE);
	__atomic_store_n(&mss_thread_alive, false, __ATOMIC_RELEASE);
	thread_terminate(current_thread());
}

/* Prepare the ADSP GLINK edge when ADSP is stopped or inactive; refuse if active unless mi8rp_again=1. */
static bool
adsp_glink_prepare(void)
{
	static const struct { uint32_t item, size; } items[] = { { 478, 32 }, { 479, 16384 } };
	struct smp2p words;
	uint32_t cacheline = 0, psize = 0, partition, size = 0, again = 0;
	bool active, ok = false;

	PE_parse_boot_argn("mi8rp_again", &again, sizeof(again));
	active = remote_words(&adsp_remote, &words) &&
	    (dsp_state(&words) & DSP_READY) && !(dsp_state(&words) & DSP_STOP_ACK);
	partition = smem_partition(SMEM_US, SMEM_ADSP, &cacheline, &psize);
	if (!partition || !lock_take()) return false;
	for (unsigned i = 0; i < 2; i++) {
		uint32_t offset = item_find(partition, cacheline, items[i].item, &size);
		if (offset) {
			if ((active && !again) || size != items[i].size) {
				say("mi8rp: 9: existing GLINK item %u active or size mismatch; reboot required\n", items[i].item);
				goto out;
			}
		} else {
			if (!item_make_locked(partition, items[i].item, items[i].size)) goto out;
			offset = item_find(partition, cacheline, items[i].item, &size);
			if (!offset || size != items[i].size) goto out;
		}
		for (uint32_t n = 0; n < size; n += 4) smem_poke(offset + n, 0);
	}
	settle();
	ok = true;
out:
	lock_give();
	if (ok) {
		remote_clear_theirs_state(&adsp_remote);
	}
	say("mi8rp: 9: ADSP GLINK descriptor/TX FIFO %s\n", ok ? "prepared" : "not prepared");
	return ok;
}

static bool
audio_item(void *ctx, uint32_t item, uint32_t *offset, uint32_t *size)
{
	*offset = remote_item(ctx, item, size);
	return *offset != 0;
}

static void
audio_ring(__unused void *ctx)
{
	ring(IPC_GLINK_ADSP);
}

static bool
audio_alive(void *ctx)
{
	struct mi8_remote *r = ctx;
	struct smp2p words;
	if (!remote_words(r, &words)) return false;
	remote_listen(r, &words);
	return (dsp_state(&words) & (DSP_READY | DSP_FATAL)) == DSP_READY;
}

static bool
audio_fatal(void *ctx)
{
	struct mi8_remote *r=ctx;
	struct smp2p words;
	if (!remote_words(r,&words)) return false;
	remote_listen(r,&words);
	return (dsp_state(&words)&DSP_FATAL)!=0;
}

static void
audio_ring_report(bool completed,const char *cleanup)
{
	bool closed=mi8_audio_ring_close();
	struct mi8_audio_ring_counts r;mi8_audio_ring_counts(&r);
	bool conserved=closed && !r.queued && r.accepted==r.consumed+r.discarded;
	/* The worker reports, or init reports a failed worker creation; never both. */
	static char line[768];
	snprintf(line,sizeof(line),"mi8rp: audio=3: ring stream %s cleanup=%s accepted=%llu consumed=%llu discarded=%llu dropped=%llu outside=%llu consumed_nonzero=%llu peak=%llu/%llu underflow_frames=%llu queued=%llu conservation=%s; output forced zero; amp untouched (reset low)\n",
	    completed && conserved?"completed":"FAILED",cleanup,(unsigned long long)r.accepted,(unsigned long long)r.consumed,
	    (unsigned long long)r.discarded,(unsigned long long)r.dropped,(unsigned long long)r.outside,
	    (unsigned long long)r.consumed_nonzero,(unsigned long long)r.peak_l,(unsigned long long)r.peak_r,
	    (unsigned long long)r.underflow_frames,(unsigned long long)r.queued,conserved?"ok":"FAILED");
	/* Worker creation failure is reported by init, outside the worker-only
	 * tail collector. Preserve that final failure for the loader as well. */
	if (audio_tail_on && !audio_play_worker()) {
		audio_tail_len=(unsigned)strlen(line);memcpy(audio_tail,line,audio_tail_len);
	}
	/* say has a 400-byte buffer; keep worst-case 64-bit counters intact. */
	for (const char *p=line;*p;p+=(strlen(p)>300?300:strlen(p))) say("%.300s",p);
}

static bool __attribute__((noinline))
adsp_audio_handshake(uint32_t last)
{
	uint64_t until = now_us() + 4000000ull;
	uint32_t offset = 0, size = 0;
	struct mi8_glink_cfg cfg;
	if (last >= 13 && until>audio_play_until-3000000) until=audio_play_until-3000000;
	while (!audio_item(&adsp_remote, 480, &offset, &size)) {
		if (now_us() >= until || !audio_alive(&adsp_remote)) {
			say("mi8rp: 9: ADSP RX FIFO missing or DSP stopped\n");
			return false;
		}
		delay_for_interval(1000, NSEC_PER_USEC);
	}
	bzero(&cfg, sizeof(cfg));
	cfg.name = "lpass"; cfg.remote_pid = SMEM_ADSP; cfg.ctx = &adsp_remote;
	cfg.smem_item = audio_item; cfg.smem_read = svc_read; cfg.smem_write32 = svc_write32;
	cfg.ring = audio_ring; cfg.sleep_us = svc_sleep_us; cfg.now_us = svc_now_us; cfg.log = svc_log;
	if (last >= 13) {
		/* Old diagnostic modes retain their lifetime lock. Session mode uses
   * the native begin/end bridge's short allocation critical sections. */
  if(!audio_session_stream){lck_mtx_lock(&wsmmu_lock);audio_play_locked=true;}
		/* Firmware loading has its own budget; playback starts with ADSP up. */
		/* Extra headroom for bounded amp transactions; the PCM window stays 3 s. */
		/* audio=2 (17): 60 s of zero periods plus setup and teardown. */
		audio_play_until = now_us() + (last==17?70000000:(last==15 || last==16)?20000000:15000000);
		if (audio_ring_stream && last==17) audio_play_until=now_us()+130000000;
  if(audio_session_stream){
   uint64_t end=audio_session_stream_end(now_us(),audio_session_seconds,audio_return_deadline);
   if(!end){say("mi8rp: audio=5: insufficient loader budget; no stream\n");return false;}
   audio_play_until=end;
  }
		bool okay = mi8_audio_run_play(&cfg, audio_alive, &adsp_remote, NULL, NULL, audio_play_until, last, audio_fatal);
		audio_play_until=mi8_audio_play_teardown_end();
		if (!mi8_audio_play_needs_finish() && audio_play_locked) {
			lck_mtx_unlock(&wsmmu_lock);audio_play_locked=false;
		}
		return okay;
	}
	return last >= 10 ? mi8_audio_run_afe(&cfg, audio_alive, &adsp_remote, NULL) :
	    mi8_audio_run(&cfg, audio_alive, &adsp_remote);
}

/* Independent of firmware/ADSP steps: only this worker may run for 11/12. */
static void
audio_smmu_thread(void *parameter, __unused wait_result_t wr)
{
	if (audio_smmu_serial) lck_mtx_lock(&wsmmu_lock);
	mi8_audio_smmu_run((unsigned)(uintptr_t)parameter);
	if (audio_smmu_serial) lck_mtx_unlock(&wsmmu_lock);
	thread_terminate(current_thread());
}

/* Step 14 is an independent, shutdown-only amplifier probe, not step 13 plus
 * another operation. Partition readiness has 10 s; the probe its own 20 s (the bus is driven by hand). */
static void
audio_amp_thread(__unused void *parameter, __unused wait_result_t wr)
{
	uint64_t deadline=now_us()+10000000;
	uint8_t probe;
	for (unsigned i=0;i<100 && now_us()+200000<deadline;i++) {
		if (redwood_ufs_read_named("modem",0,&probe,1)==0) {
			mi8_tas2557_probe(now_us()+20000000);
			thread_terminate(current_thread());return;
		}
		delay_for_interval(100,NSEC_PER_MSEC);
	}
	say("mi8rp: 14: partition readiness timeout; TAS2557 untouched\n");
	thread_terminate(current_thread());
}

static const struct mi8_pcm_amp audio_amp_ops = {
	mi8_tas2557_held,mi8_tas2557_tick,mi8_tas2557_stop,mi8_tas2557_audible,mi8_tas2557_tone_count
};

/* Stage helpers are noinline so temporary setup frames are released before
 * entering the long-lived stream. No shared scratch or new serialization. */
/* The partitions are there some time after the system starts; steps 5 and on run on a thread that waits for them. */
static void
steps_from_five(void *parameter, __unused wait_result_t wr)
{
	uint32_t last = (uint32_t)(uintptr_t)parameter;
	uint8_t probe;
	if (last >= 13) { audio_play_thread=current_thread();audio_play_until=now_us()+(last==17?90000000:45000000); /* partition readiness, firmware loading and ADSP start (a GPU desktop is starting beside audio=2) */ }

	for (unsigned i = 0; i < 600; i++) {
		if (last >= 13 && now_us()>=audio_play_until-3000000) {
			say("mi8rp: 13: Pending partition readiness deadline; ADSP not started\n");
			if (audio_ring_stream) audio_ring_report(false,"not started (partition deadline)");
			audio_play_thread=NULL;thread_terminate(current_thread());return;
		}
		if (redwood_ufs_read_named("modem", 0, &probe, 1) == 0) {
			break;
		}
		{
			uint64_t fw_sz = 0;
			if (hakios_image_file("fw", "mba.mbn", &fw_sz, NULL) != NULL) {
				break;
			}
		}
		delay_for_interval(100, NSEC_PER_MSEC);
	}
	if (last==15 || last==16) {
		uint64_t end=now_us()+20000000;
		if (end>audio_play_until-3000000) end=audio_play_until-3000000;
		if (last==16) mi8_tas2557_prepare_tone(end);else mi8_tas2557_prepare(end);
		mi8_audio_set_amp(&audio_amp_ops);
	}
	if (last >= 13) { audio_play_brief=true;*audio_play_note=0; }
	if (last >= 5) {
		step_firmware();
	}
	if (last >= 6) {
		step_aop();
	}
	bool image_ok=last >= 7 && step_header() && step_image();
	if (last >= 13) {
		audio_play_brief=false;say("mi8rp: 13: firmware/PAS prepare %s: %s",image_ok?"ok":"FAILED",audio_play_note);
		if (now_us()>=audio_play_until-3000000) image_ok=false;
	}
	if (image_ok && last >= 8) {
		bool up, apr = false, down = false, started_here;

		if (last >= 9 && !adsp_glink_prepare()) {
			say("mi8rp: 9: preparation failed; ADSP not started\n");
			qmp_send("{class: image, res: load_state, name: adsp, val: off}");
			if (last==15 || last==16) { mi8_tas2557_stop();mi8_tas2557_report("Pending (ADSP preparation)");mi8_audio_set_amp(NULL); }
			if (audio_ring_stream) audio_ring_report(false,"not started (ADSP preparation)");
			if (last >= 13) audio_play_thread=NULL;
			thread_terminate(current_thread());
			return;
		}
		if (last >= 13) { audio_play_brief=true;*audio_play_note=0; }
		up = step_start();
		if (last >= 13) { audio_play_brief=false;say("mi8rp: 13: ADSP start %s: %s",up?"ok":"FAILED",audio_play_note); }
		if (up && last >= 9) apr = adsp_audio_handshake(last);
		if (last==15 || last==16) mi8_tas2557_stop();
		started_here = adsp_started;
		if (adsp_started) {
			if (last >= 13) { audio_play_brief=true;*audio_play_note=0; }
			down = dsp_shutdown(up ? "the watch is over" : "it did not come up");
			if (last >= 13) { audio_play_brief=false;say("mi8rp: 13: ADSP shutdown %s: %s",down?"ok":"FAILED",audio_play_note); }
			/* The established step8 failure behavior is unchanged. Step9
			 * always also attempts AOP off when TrustZone refuses shutdown. */
			if (last >= 9 && !down) adsp_last_aop_off = qmp_send("{class: image, res: load_state, name: adsp, val: off}");
		} else if (last >= 9) {
			qmp_send("{class: image, res: load_state, name: adsp, val: off}");
		}
		if (last >= 13) {
			(void)mi8_audio_finish_play(down);
			if (audio_play_locked) { lck_mtx_unlock(&wsmmu_lock);audio_play_locked=false; }
			if (started_here && !adsp_last_stop_acked) say("mi8rp: 13: Pending ADSP stop-ack\n");
			if (started_here && !down) say("mi8rp: 13: Pending PAS shutdown\n");
			if (started_here && !adsp_last_aop_off) say("mi8rp: 13: Pending AOP off\n");
			if (audio_ring_stream && last==17) audio_ring_report(mi8_audio_play_completed() && down && adsp_last_stop_acked && adsp_last_aop_off,mi8_audio_play_cleanup());
			else if (last==17) say("mi8rp: audio=2: zero stream %s cleanup=%s%s%s; amp untouched (reset low)\n",
			    mi8_audio_play_completed()?"completed":"FAILED",mi8_audio_play_cleanup(),
			    started_here && !adsp_last_stop_acked?" (stop-ack missing)":"",
			    started_here && !adsp_last_aop_off?" (AOP off Pending)":"");
			else if (last!=15 && last!=16) say("mi8rp: step 13: PROVEN=%u cleanup=%s%s%s\n",mi8_audio_play_proven(),
			    mi8_audio_play_cleanup(),
			    started_here && !adsp_last_stop_acked?" (stop-ack missing)":"",
			    started_here && !adsp_last_aop_off?" (AOP off Pending)":"");
		} else if (last >= 10) {
			if (started_here && !adsp_last_stop_acked) say("mi8rp: 10: Pending ADSP stop-ack\n");
			if (started_here && !down) say("mi8rp: 10: Pending PAS shutdown\n");
			if (started_here && !adsp_last_aop_off) say("mi8rp: 10: Pending AOP off\n");
			if (apr && down && adsp_last_stop_acked && adsp_last_aop_off)
				say("mi8rp: step 10 completed (AFE/close/stop/PAS/AOP acknowledged)\n");
			else say("mi8rp: step 10 not completed; see failure/Pending results above\n");
		}
		if (last == 9) say("mi8rp: step 9 APR %s; see channel/stop/PAS results above\n", apr ? "completed" : "FAILED");
		if (last < 10) say("mi8rp: step 8 done%s\n", up ? ": the audio DSP came up and was stopped" : ": THE AUDIO DSP DID NOT COME UP");
	}
	if (last==15 || last==16) {
		mi8_tas2557_stop();
		mi8_tas2557_report(image_ok && adsp_last_stop_acked && adsp_last_aop_off ? mi8_audio_play_cleanup() : "Pending (ADSP/image/stop/AOP)");
		mi8_audio_set_amp(NULL);
	}
	if (last >= 13) {
		if (!image_ok && audio_ring_stream) audio_ring_report(false,"not started (image/deadline)");
		else if (!image_ok) say(last==17?"mi8rp: audio=2: FAILED before ADSP start (image/deadline)\n":"mi8rp: step 13: PROVEN=0 FAILED before ADSP start (image/deadline)\n");
		audio_play_brief=false;audio_play_thread=NULL;
	}
	thread_terminate(current_thread());
}

extern bool redwood_audio_muted(void);
static const struct mi8_pcm_clip_ops audio_clip_ops = {
 mi8_tas2557_held,mi8_tas2557_clip_warmup,mi8_tas2557_clip_audible,redwood_audio_muted,mi8_tas2557_stop,mi8_tas2557_clip_clean
};
static void audio_clip_report(bool completed,const char *cleanup) {
 bool closed=mi8_audio_ring_close();struct mi8_audio_ring_counts r;mi8_audio_ring_counts(&r);
 const struct mi8_pcm_clip_result *c=mi8_pcm_clip_result();
 bool conserved=closed && !r.queued && r.accepted==r.consumed+r.discarded;
 /* This worker, or init after worker creation fails; no concurrent writer. */
 static char line[768];char amp_status[96];mi8_tas2557_clip_status(amp_status,sizeof(amp_status));
 snprintf(line,sizeof(line),"mi8rp: audio=4: clip %s warmup=%llums blocks=%u out_peak=%u %s; ring accepted=%llu consumed=%llu discarded=%llu dropped=%llu conservation=%s; cleanup=%s\n",
     !completed || !conserved || c->failed?"FAILED":c->triggered?"played":"not triggered",
     (unsigned long long)(c->warmup_us/1000),c->blocks,c->peak,amp_status,(unsigned long long)r.accepted,
     (unsigned long long)r.consumed,(unsigned long long)r.discarded,(unsigned long long)r.dropped,conserved?"ok":"FAILED",cleanup);
 if (audio_tail_on && !audio_play_worker()) { audio_tail_len=(unsigned)strlen(line);memcpy(audio_tail,line,audio_tail_len); }
 for (const char *p=line;*p;p+=(strlen(p)>300?300:strlen(p))) say("%.300s",p);
}

/* Separate entry so the diagnostic and zero-stream worker remain unchanged. */
static void
steps_audio_clip(__unused void *parameter, __unused wait_result_t wr)
{
	uint8_t probe;
	bool ready=false, up=false, apr=false, down=false, completed=false;
	const char *cleanup="not started (partition deadline)";
	audio_play_thread=current_thread();audio_play_until=now_us()+90000000;
	mi8_audio_set_clip(&audio_clip_ops);
	for (unsigned i=0;i<600 && now_us()<audio_play_until-3000000;i++) {
		if (!redwood_ufs_read_named("modem",0,&probe,1) ||
		    hakios_image_file("fw", "adsp.mdt", &(uint64_t){0}, NULL) != NULL) { ready=true;break; }
		delay_for_interval(100,NSEC_PER_MSEC);
	}
	if (!ready) goto out;
	/* Same pre-firmware prepare position as the validated muted diagnostic. */
	uint64_t end=now_us()+20000000;
	if (end>audio_play_until-3000000) end=audio_play_until-3000000;
	mi8_tas2557_prepare_clip(end);
	audio_play_brief=true;*audio_play_note=0;
	step_firmware();step_aop();
	bool image_ok=step_header() && step_image();
	audio_play_brief=false;
	say("mi8rp: audio=4: firmware/PAS prepare %s: %s",image_ok?"ok":"FAILED",audio_play_note);
	cleanup="not started (image/deadline)";
	if (!image_ok || now_us()>=audio_play_until-3000000) goto out;
	cleanup="not started (ADSP preparation)";
	if (!adsp_glink_prepare()) {
		qmp_send("{class: image, res: load_state, name: adsp, val: off}");
		goto out;
	}
	audio_play_brief=true;*audio_play_note=0;
	up=step_start();audio_play_brief=false;
	say("mi8rp: audio=4: ADSP start %s: %s",up?"ok":"FAILED",audio_play_note);
	if (up) apr=adsp_audio_handshake(17); /* Same lock lifetime and 130 s budget. */
	mi8_tas2557_stop();
	bool started_here=adsp_started;
	if (started_here) {
		audio_play_brief=true;*audio_play_note=0;
		down=dsp_shutdown(up?"the watch is over":"it did not come up");
		audio_play_brief=false;
		say("mi8rp: audio=4: ADSP shutdown %s: %s",down?"ok":"FAILED",audio_play_note);
		if (!down) adsp_last_aop_off=qmp_send("{class: image, res: load_state, name: adsp, val: off}");
	} else qmp_send("{class: image, res: load_state, name: adsp, val: off}");
	(void)mi8_audio_finish_play(down);
	if (audio_play_locked) { lck_mtx_unlock(&wsmmu_lock);audio_play_locked=false; }
	if (started_here && !adsp_last_stop_acked) say("mi8rp: audio=4: Pending ADSP stop-ack\n");
	if (started_here && !down) say("mi8rp: audio=4: Pending PAS shutdown\n");
	if (started_here && !adsp_last_aop_off) say("mi8rp: audio=4: Pending AOP off\n");
	completed=apr && mi8_audio_play_completed() && down && adsp_last_stop_acked && adsp_last_aop_off;
	cleanup=up?mi8_audio_play_cleanup():"not started (ADSP start)";
out:
	mi8_tas2557_stop();
	audio_play_brief=false;
	audio_clip_report(completed,cleanup);
	mi8_audio_set_clip(NULL);
	audio_play_thread=NULL;thread_terminate(current_thread());
}


extern bool mi8_thermgov_last(int *mc);
static const struct mi8_pcm_session_ops audio_session_ops={
 mi8_tas_session_snapshot,mi8_tas_session_wake,mi8_tas_session_mute,mi8_tas_session_zero,
 mi8_tas_session_count,mi8_tas_session_stop_request,mi8_tas_session_join,redwood_audio_muted,mi8_tas_session_held,mi8_tas_session_fault,mi8_tas_session_panic_tick,
 mi8_thermgov_last
};
static void audio_session_report(bool complete,const char *cleanup) {
 const struct mi8_pcm_session_stats *t=mi8_pcm_session_stats();
 say("mi8rp: audio=5: LIVE underflow_periods=%llu zero_frames=%llu output_saturated_samples=%llu wake_flush_frames=%llu limit=%u\n",t->underflow_periods,t->zero_frames,t->saturated_samples,t->wake_flush_frames,mi8_pcm_session_limit());
 if(t->therm_lines){
  if(t->cpu_seen)say("mi8rp: audio=5: therm lines=%u cpu_max=%d.%dC at %u s\n",t->therm_lines,t->cpu_max_mc/1000,(t->cpu_max_mc<0?-t->cpu_max_mc:t->cpu_max_mc)%1000/100,t->cpu_max_s);
  else say("mi8rp: audio=5: therm lines=%u cpu_max=NA\n",t->therm_lines);
 }
 say("mi8rp: audio=5: coexist DONE_max_gap=%llu us latest_period=%u late=%llu us smmu_audio_hold_max=%llu us wifi_map_wait_max=%llu us\n",t->done_gap_us,t->late_period,t->late_us,audio_lock_max_us,__atomic_load_n(&wifi_lock_wait_max_us,__ATOMIC_ACQUIRE));
 bool closed=mi8_audio_ring_close();struct mi8_audio_ring_counts r;mi8_audio_ring_counts(&r);
 struct mi8_amp_snapshot a;mi8_tas_session_snapshot(&a);static char line[896];char status[320];
 mi8_tas_session_report(status,sizeof(status));
 snprintf(line,sizeof(line),"mi8rp: audio=5: %s; ring accepted=%llu consumed=%llu discarded=%llu dropped=%llu conservation=%s; cleanup=%s%s\n",status,
 (unsigned long long)r.accepted,(unsigned long long)r.consumed,(unsigned long long)r.discarded,(unsigned long long)r.dropped,
 closed && !r.queued && r.accepted==r.consumed+r.discarded?"ok":"FAILED",cleanup,complete && a.done && a.clean?"":" FAILED");
 say("%s",line);
}
static void
steps_audio_session(__unused void *parameter, __unused wait_result_t wr)
{
	uint8_t probe;
	bool ready=false, up=false, apr=false, down=false, completed=false;
	const char *cleanup="not started (partition deadline)";
	audio_play_thread=current_thread();audio_play_until=now_us()+90000000;
	mi8_audio_set_session(&audio_session_ops);
 cleanup="not started (wireless dependency)";
 if(!audio_session_dependency())goto out;
 audio_play_until=now_us()+90000000;
 if(audio_return_deadline && audio_play_until>audio_return_deadline)audio_play_until=audio_return_deadline;
 cleanup="not started (partition deadline)";
 if(audio_play_until<=now_us()+3000000)goto out;
	for (unsigned i=0;i<600 && now_us()<audio_play_until-3000000;i++) {
		if (!redwood_ufs_read_named("modem",0,&probe,1) ||
		    hakios_image_file("fw", "adsp.mdt", &(uint64_t){0}, NULL) != NULL) { ready=true;break; }
		delay_for_interval(100,NSEC_PER_MSEC);
	}
	if (!ready) goto out;
	/* Same pre-firmware prepare position as the validated muted diagnostic. */
	uint64_t end=now_us()+20000000;
	if (end>audio_play_until-3000000) end=audio_play_until-3000000;
	if (!mi8_tas_session_start(end)) {
		say("mi8rp: audio=5: TAS2557 session start failed\n");
		goto out;
	}
	mi8_audio_set_tas_power_claim(true);
	audio_play_brief=true;*audio_play_note=0;
	step_firmware();step_aop();
	bool image_ok=step_header() && step_image();
	audio_play_brief=false;
	say("mi8rp: audio=5: firmware/PAS prepare %s: %s",image_ok?"ok":"FAILED",audio_play_note);
	cleanup="not started (image/deadline)";
	if (!image_ok || now_us()>=audio_play_until-3000000) goto out;
	cleanup="not started (ADSP preparation)";
	if (!adsp_glink_prepare()) {
		qmp_send("{class: image, res: load_state, name: adsp, val: off}");
		goto out;
	}
	audio_play_brief=true;*audio_play_note=0;
	up=step_start();audio_play_brief=false;
	say("mi8rp: audio=5: ADSP start %s: %s",up?"ok":"FAILED",audio_play_note);
	if (up) apr=adsp_audio_handshake(17); /* Session begin/end take short locks; duration has its own budget. */
	(void)mi8_tas_session_join();
	bool started_here=adsp_started;
	if (started_here) {
		audio_play_brief=true;*audio_play_note=0;
		down=dsp_shutdown(up?"the watch is over":"it did not come up");
		audio_play_brief=false;
		say("mi8rp: audio=5: ADSP shutdown %s: %s",down?"ok":"FAILED",audio_play_note);
		if (!down) adsp_last_aop_off=qmp_send("{class: image, res: load_state, name: adsp, val: off}");
	} else qmp_send("{class: image, res: load_state, name: adsp, val: off}");
	(void)mi8_audio_finish_play(down);
	if (audio_play_locked) { lck_mtx_unlock(&wsmmu_lock);audio_play_locked=false; }
	if (started_here && !adsp_last_stop_acked) say("mi8rp: audio=5: Pending ADSP stop-ack\n");
	if (started_here && !down) say("mi8rp: audio=5: Pending PAS shutdown\n");
	if (started_here && !adsp_last_aop_off) say("mi8rp: audio=5: Pending AOP off\n");
	completed=apr && mi8_audio_play_completed() && down && adsp_last_stop_acked && adsp_last_aop_off;
	cleanup=up?mi8_audio_play_cleanup():"not started (ADSP start)";
out:
	(void)mi8_tas_session_join();
	audio_play_brief=false;
	audio_session_report(completed,cleanup);
	mi8_audio_set_session(NULL);
	audio_play_thread=NULL;thread_terminate(current_thread());
}

/* ---- boot-arg mi8rp_wlan=1: read-only look at what the radio (WCN3990) will need: its SMMU stream and the RPMh resources (docs/wifi-power-irq.md) ---- */

#define APPS_SMMU_PHYS          0x15000000ul    /* dt: apps-smmu@0x15000000, qsmmu-v500 (the hypervisor owns its setup: qcom,skip-init) */
#define SMMU_SCR0               0x000
#define SMMU_IDR0               0x020
#define SMMU_IDR1               0x024
#define SMMU_SMR(n)             (0x800 + 4 * (n))
#define SMMU_S2CR(n)            (0xc00 + 4 * (n))
#define WLAN_STREAM             0x40            /* dt: qcom,icnss iommus = <&apps_smmu 0x40 0x01> */
#define WLAN_STREAM_MASK        0x01

static void
wlan_look(void)
{
	static const char *const kinds[] = { "translated by context", "PASSED UNTRANSLATED (bypass)", "MADE TO FAULT", "of a reserved kind" };
	static const char *const rpmh[] = { "ldoa5", "ldoa7", "ldoa17", "ldoa25", "rfclka2", "smpa4" };
	vm_offset_t smmu;
	uint32_t scr0, idr0, idr1, matches, valid = 0, covering = 0, address;

	announce(9, "(wlan) reads the global registers of the application processors' SMMU (0x15000000): the first access of ours to that block");
	smmu = ml_io_map(APPS_SMMU_PHYS, 0x4000);
	scr0 = rd(smmu + SMMU_SCR0);
	idr0 = rd(smmu + SMMU_IDR0);
	idr1 = rd(smmu + SMMU_IDR1);
	matches = idr0 & 0xff;
	say("mi8rp: wlan: SCR0 %#x IDR0 %#x IDR1 %#x: the SMMU is %s; %u stream match registers, %u contexts; a stream nobody matches %s\n", scr0, idr0, idr1,
	    scr0 & 1 ? "OFF" : "on", matches, idr1 & 0xff, scr0 & (1u << 10) ? "faults" : "passes untranslated");
	for (uint32_t n = 0; n < matches && 0x800 + 4 * n < 0xc00; n++) {
		uint32_t smr = rd(smmu + SMMU_SMR(n)), s2cr = rd(smmu + SMMU_S2CR(n));
		bool wide = (scr0 & (1u << 3)) != 0;
		uint32_t stream = smr & (wide ? 0xffff : 0x7fff), mask = (smr >> 16) & (wide ? 0xffff : 0x7fff);

		if (!(wide ? s2cr & (1u << 10) : smr >> 31)) {
			continue;
		}
		valid++;
		if (((stream ^ WLAN_STREAM) & ~(mask | WLAN_STREAM_MASK)) != 0) {
			continue;
		}
		say("mi8rp: wlan: match register %u covers the radio's stream %#x: stream %#x mask %#x (smr %#x), %s (%u); s2cr %#x\n", n, WLAN_STREAM, stream, mask,
		    smr, kinds[(s2cr >> 16) & 3], s2cr & 0xff, s2cr);
		covering++;
	}
	say("mi8rp: wlan: %u of the %u match registers are in use; %u cover stream %#x%s\n", valid, matches, covering, WLAN_STREAM,
	    covering ? "" : ": NOTHING IS SET UP FOR THE RADIO'S STREAM");
	announce(9, "(wlan) looks the radio's RPMh resources up in the command database (nothing is sent)");
	for (unsigned i = 0; i < sizeof(rpmh) / sizeof(rpmh[0]); i++) {
		address = 0;
		if (rail_position(rpmh[i], 0, &address, false) == 0 || address != 0) {
			say("mi8rp: wlan: cmd-db \"%s\" is at %#x\n", rpmh[i], address);
		}
	}
	say("mi8rp: wlan: done: nothing was written\n");
}

/* The radio's five supplies (docs/wifi-power-irq.md §2): pm8998 LDOs through RPMh VRM registers: +0 voltage in mV, +4 enable, +8 mode (7 = HPM). */
static const struct wlan_supply {
	const char *name;
	uint32_t millivolts;
} wlan_supplies[] = { { "ldoa5", 800 }, { "ldoa7", 1800 }, { "ldoa17", 1304 }, { "ldoa25", 3300 }, { "ldoa23", 3300 } };    /* dt: cx-mx, xo (1.3 V rail), rfa (1.304 V), ch0, ch1 */

static bool
wlan_power(bool on)
{
	bool ok = true;
	unsigned n = sizeof(wlan_supplies) / sizeof(wlan_supplies[0]);

	for (unsigned k = 0; k < n; k++) {
		const struct wlan_supply *v = &wlan_supplies[on ? k : n - 1 - k];
		uint32_t address = 0;

		if (rail_position(v->name, 0, &address, false) != 0 || !address || (address & 3) || address > ~0u - 8) {
			say("mi8rp: wlan: no \"%s\" in the command database\n", v->name);
			return false;
		}
		if (on) {
			ok = rpmh_write(v->name, address + 0, v->millivolts) && ok;         /* voltage, mV */
			ok = rpmh_write(v->name, address + 8, 7) && ok;                     /* mode: HPM */
			ok = rpmh_write(v->name, address + 4, 1) && ok;                     /* enable */
		} else {
			ok = rpmh_write(v->name, address + 4, 0) && ok;
		}
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	return ok;
}

#define WLAN_PHYS               0x18800000ul    /* dt: qcom,icnss membase, 8 MB; the copy engines are at +0x240000 (ath10k hw.c wcn3990_regs) */

static void
wlan_power_experiment(uint32_t level)
{
	bool ok;

	announce(9, "(wlan) switches the radio's five supplies on through RPMh: 0.8 V (ldoa5), 1.8 V (ldoa7), 1.304 V (ldoa17), 3.3 V (ldoa25), 3.3 V (ldoa23)");
	ok = wlan_power(true);
	say("mi8rp: wlan: the supplies are %s\n", ok ? "ON (every RPMh command was said done)" : "NOT ALL ON");
	delay_for_interval(20, NSEC_PER_MSEC);
	if (ok && level >= 3) {
		vm_offset_t ce;

		announce(9, "(wlan) reads the radio's copy-engine registers (0x18a40000..): the first access of ours to the chip");
		ce = ml_io_map(WLAN_PHYS + 0x240000, 0x10000);
		for (unsigned i = 0; i < 6; i++) {
			say("mi8rp: wlan: chip +%#x = %#x\n", 0x240000 + 4 * i, rd(ce + 4 * i));
		}
		say("mi8rp: wlan: chip wrapper +0x24c000 = %#x\n", rd(ce + 0xc000));
	}
	announce(9, "(wlan) switches the supplies off again");
	ok = wlan_power(false);
	say("mi8rp: wlan: the supplies are %s\n", ok ? "OFF (every RPMh command was said done)" : "not all said off");
}

/* Called while the system starts (bsd/dev/redwood_input.c). */
void
mi8_rproc_init(void)
{
	uint32_t last = 0;

	uint32_t mss = 0;
	uint32_t shared_step = 0;

	uint32_t audio = 0;

	/* Before compatibility hooks, arguments, rail votes, firmware, maps, allocation or workers.
	 * These are independent permissions: an audio contract must never authorize a radio path. */
	const struct hakios_board *board = hakios_board();
	bool radio_ready = hakios_wcn3990_startup_ready(board);
	bool audio_ready = hakios_mi8_audio_startup_ready(board);
	if (!radio_ready && !audio_ready) return;
	RedwoodOLYHALStart();
	/* Set once before starting either worker; default calls take no new lock. */
	if (audio_ready) {
		PE_parse_boot_argn("mi8rp_step", &shared_step, sizeof(shared_step));
		PE_parse_boot_argn("audio", &audio, sizeof(audio));
	}
	if(audio==5) {
  if(!mi8_audio_ring_requested()){say("mi8rp: audio=5 refused: platform/step/owner conflict\n");audio=0;}
  else{audio_session_stream=true;audio_ring_stream=true;mi8_audio_set_ring(true);audio=2;}
 }
 if (audio==4) {
  if (!mi8_audio_ring_requested()) { say("mi8rp: audio=4 refused: platform/step/mss/owner conflict\n");audio=0; }
  else { audio_clip_stream=true;audio_ring_stream=true;mi8_audio_set_ring(true);audio=2; }
 }
	if (audio==3) {
		if (!mi8_audio_ring_requested()) { say("mi8rp: audio=3 refused: platform/step/mss/owner conflict\n");audio=0; }
		else { audio_ring_stream=true;mi8_audio_set_ring(true);audio=2; }
	}
	if (audio == 2 && shared_step == 0) {
 if(!audio_session_stream){
		uint32_t radio = 0;
		/* Not yet beside the modem/Wi-Fi start: they share the modem partition, SMEM, AOP and the SMMU. */
		if (radio_ready && PE_parse_boot_argn("mi8rp_mss", &radio, sizeof(radio)) && radio != 0) {
			say("mi8rp: audio=2 refused: not yet with mi8rp_mss (Wi-Fi)\n");
			audio = 0;
		} else {
			shared_step = 17;       /* the same serialization the diagnostics take */
		}
	}
	}
 /* Product session explicitly enables serialization, independent of the
  * diagnostic step. The internal dispatch value is not the lock policy. */
 adsp_shared_serial = shared_step >= 9;
 audio_smmu_serial = shared_step >= 12;
 if(audio_session_stream){
  adsp_shared_serial=true;audio_smmu_serial=true;
  __atomic_store_n(&audio_route_owner,1,__ATOMIC_RELEASE);
  int level=-30;
  PE_parse_boot_argn("audio_level_db",&level,sizeof(level));
  if(!mi8_pcm_session_level(level))say("mi8rp: audio=5: invalid audio_level_db; using -30 dB\n");
  unsigned duration=120,return_seconds=0,radio=0;
  PE_parse_boot_argn("audio_seconds",&duration,sizeof(duration));
  PE_parse_boot_argn("loader_return_after",&return_seconds,sizeof(return_seconds));
   if(radio_ready)PE_parse_boot_argn("mi8rp_mss",&radio,sizeof(radio));
  audio_wait_radio=radio!=0;
  audio_return_deadline=return_seconds>10?now_us()+(uint64_t)(return_seconds-10)*1000000:0;
  if(!mi8_pcm_session_seconds(duration) || (return_seconds && return_seconds<=10)){
   say("mi8rp: audio=5: invalid duration/loader budget; not started\n");audio=0;audio_session_stream=false;
   audio_ring_stream=false;mi8_audio_set_ring(false);
   adsp_shared_serial=shared_step>=9;audio_smmu_serial=shared_step>=12;
   __atomic_store_n(&audio_route_owner,0,__ATOMIC_RELEASE);
  }else{audio_session_seconds=duration;mi8_tas_session_seconds(duration);}
 }
	PE_parse_boot_argn("mi8rp_pause", &pause_ms, sizeof(pause_ms));
	{
		uint32_t pre = 0;

		/* mi8rp_wlfw=4: the radio's supplies are on before the modem starts (EXP-0203: msa_info said INCOMPATIBLE_STATE for 20 s with the chip off, and with it switched on 3 s late) */
		if (radio_ready && PE_parse_boot_argn("mi8rp_wlfw", &pre, sizeof(pre)) && pre == 4) {
			announce(9, "(wlfw) switches the radio's four supplies on before the modem is started, and leaves them on");
			wl_pre_power();
		}
	}
	{
		uint32_t wlan = 0;

		if (radio_ready && PE_parse_boot_argn("mi8rp_wlan", &wlan, sizeof(wlan)) && wlan != 0) {
			if (wlan == 1) {
				wlan_look();
			} else {
				wlan_power_experiment(wlan);
			}
		}
	}
	if (radio_ready && PE_parse_boot_argn("mi8rp_mss", &mss, sizeof(mss)) && mss != 0) {
		uint32_t lx = 0;

		/* FW_READY arrives after launchd has fragmented physical memory.
		 * Reserve the pool now; mapping still waits for the WLFW SMMU setup. */
		if (mss == 6 && PE_parse_boot_argn("mi8rp_lx", &lx, sizeof(lx)) && lx != 0) {
			hakios_lx_net_early();
		}
		say("mi8rp: mss steps up to %u\n", mss);
		if (mss == 5 || mss == 6) {
			thread_t thread;

			__atomic_store_n(&mss_thread_alive, true, __ATOMIC_RELEASE);
			if (kernel_thread_start(mss_w2e_thread, mss == 6 ? (void *)1 : NULL, &thread) == KERN_SUCCESS) {
				thread_deallocate(thread);
			} else {
				__atomic_store_n(&mss_thread_alive, false, __ATOMIC_RELEASE);
			}
		} else if (mss >= 4) {
			mss_w2d();
		} else {
			mss_w2a();
			if (mss >= 2) {
				mss_w2bc(mss);
			}
		}
	}
	if (audio == 2 && (shared_step == 17 || audio_session_stream)) {
		thread_t thread;
		/* audio=2: steps 5..13 without the canary, then 60 s of zero periods; the amp stays in reset. */
		audio_tail_on = true;
		if(audio_session_stream){if(!audio_session_seconds)say("mi8rp: audio=5: resident session\n");else say("mi8rp: audio=5: bounded session in a %u s ring stream\n",audio_session_seconds);}
		else if (audio_clip_stream) say("mi8rp: audio=4: one bounded clip in a 120 s ring stream\n");
		else if (audio_ring_stream) say("mi8rp: audio=3: ring stream for 120 s; output forced zero, amp untouched\n");
		else say("mi8rp: audio=2: zero stream to the DSP for 60 s, amp untouched\n");
		if (kernel_thread_start(audio_session_stream?steps_audio_session:audio_clip_stream?steps_audio_clip:steps_from_five, (void *)(uintptr_t)17, &thread) == KERN_SUCCESS) {
			thread_deallocate(thread);
		} else if(audio_session_stream)audio_session_report(false,"not started (worker unavailable)");
		else if (audio_clip_stream) audio_clip_report(false,"not started (worker unavailable)");
		else if (audio_ring_stream) audio_ring_report(false,"not started (worker unavailable)");
		return;
	}
	if (!audio_ready || !PE_parse_boot_argn("mi8rp_step", &last, sizeof(last)) || last == 0) {
		return;
	}
	PE_parse_boot_argn("mi8rp_pause", &pause_ms, sizeof(pause_ms));
	if (last == 14) {
		thread_t thread;
		if (kernel_thread_start(audio_amp_thread,NULL,&thread)==KERN_SUCCESS) thread_deallocate(thread);
		return;
	}
	say("mi8rp: steps up to %u\n", last);
	if (last >= 13) {
		thread_t thread;
		if (kernel_thread_start(steps_from_five, (void *)(uintptr_t)last, &thread) == KERN_SUCCESS) {
			thread_deallocate(thread);
		}
		return;
	}
	if (last >= 11) {
		thread_t thread;
		if (kernel_thread_start(audio_smmu_thread, (void *)(uintptr_t)last, &thread) == KERN_SUCCESS) {
			thread_deallocate(thread);
		}
		return;
	}
	if (last >= 1) {
		step_survey();
	}
	if (last >= 2) {
		step_lock_read();
	}
	if (last >= 3) {
		step_lock_try();
	}
	if (last >= 4) {
		step_our_items();
	}
	if (last >= 5) {
		thread_t thread;

		if (kernel_thread_start(steps_from_five, (void *)(uintptr_t)last, &thread) == KERN_SUCCESS) {
			thread_deallocate(thread);
		}
	}
}

static void __attribute__((noinline))
rproc_stop_audio(void)
{
	if (!audio_session_stream && __atomic_load_n(&audio_play_thread, __ATOMIC_ACQUIRE) == NULL) {
		return;
	}
	mi8_pcm_session_stop_request();
	if (__atomic_load_n(&audio_radio_state, __ATOMIC_ACQUIRE) == 0) {
		__atomic_store_n(&audio_radio_state, 2, __ATOMIC_RELEASE);
	}
	for (unsigned ms = 0; ms < 8000 && __atomic_load_n(&audio_play_thread, __ATOMIC_ACQUIRE) != NULL; ms += 10) {
		delay_for_interval(10, NSEC_PER_MSEC);
	}
	if (__atomic_load_n(&audio_play_thread, __ATOMIC_ACQUIRE) != NULL) {
		say("mi8rp: audio=5: session worker still active at stop deadline; forcing amp reset low\n");
		(void)mi8_tas_session_join();
	}
}

static bool __attribute__((noinline))
rproc_stop_wsmmu(void)
{
	lck_mtx_lock(&wsmmu_lock);
	wsmmu_translating = false;
	if (wsmmu != 0) {
		if (wsmmu_slot != ~0u) {
			uint32_t smr = rd(wsmmu + WSMMU_SMR(wsmmu_slot));
			uint32_t s2cr = rd(wsmmu + WSMMU_S2CR(wsmmu_slot));
			if ((smr && smr != (1u << 31 | 1u << 16 | 0x40)) || (s2cr && s2cr != wsmmu_context)) {
				wsmmu_failed = true;
				say("mi8rp: wsmmu: route changed; no detach writes, tables retained\n");
				lck_mtx_unlock(&wsmmu_lock);
				return false;
			}
			wr(wsmmu + WSMMU_SMR(wsmmu_slot), 0);
			__asm__ volatile ("dsb sy");
			if (rd(wsmmu + WSMMU_SMR(wsmmu_slot)) != 0) {
				wsmmu_failed = true;
				say("mi8rp: wsmmu: match still active; route and tables retained\n");
				lck_mtx_unlock(&wsmmu_lock);
				return false;
			}
			wr(wsmmu + WSMMU_S2CR(wsmmu_slot), 0);
			if (rd(wsmmu + WSMMU_SMR(wsmmu_slot)) != 0 || rd(wsmmu + WSMMU_S2CR(wsmmu_slot)) != 0) {
				wsmmu_failed = true;
				say("mi8rp: wsmmu: stream detach unconfirmed; page tables retained\n");
				lck_mtx_unlock(&wsmmu_lock);
				return false;
			}
		}
		if (wsmmu_cb != 0 && wsmmu_context != ~0u) {
			wr(wsmmu_cb + WSMMU_CB_SCTLR, 0);
			__asm__ volatile ("dsb sy");
			if (rd(wsmmu_cb + WSMMU_CB_SCTLR) != 0 || !wsmmu_sync()) {
				wsmmu_failed = true;
				say("mi8rp: wsmmu: stop unconfirmed; page tables retained\n");
				lck_mtx_unlock(&wsmmu_lock);
				return false;
			}
			wr(wsmmu_cb + WSMMU_CB_TTBR0, 0);
			wr(wsmmu_cb + WSMMU_CB_TTBR0 + 4, 0);
			wr(wsmmu_cb + WSMMU_CB_TTBR1, 0);
			wr(wsmmu_cb + WSMMU_CB_TTBR1 + 4, 0);
			wr(wsmmu_cb + WSMMU_CB_TCR, 0);
			wr(wsmmu_cb + WSMMU_CB_TCR2, 0);
			wr(wsmmu_cb + WSMMU_CB_MAIR0, 0);
			wr(wsmmu_cb + WSMMU_CB_MAIR1, 0);
			wr(wsmmu_cb + WSMMU_CB_FSR, 0xc00001feu);
			wr(wsmmu + WSMMU_CBAR(wsmmu_context), 0);
			wr(wsmmu + WSMMU_CBA2R(wsmmu_context), 0);
		}
		wsmmu_translating = false;
		wsmmu_slot = ~0u;
		wsmmu_context = ~0u;
		wsmmu_cb = 0;
	}
	if (wsmmu_tables != 0) {
		kmem_free(kernel_map, wsmmu_tables, 4096ul * WSMMU_TABLES);
		wsmmu_tables = 0;
		wsmmu_table_count = 0;
	}
	lck_mtx_unlock(&wsmmu_lock);
	return true;
}

static void __attribute__((noinline))
rproc_stop_mss_and_wlan(void)
{
	bool wl_done, threads_done;

	__atomic_store_n(&rproc_stopping, true, __ATOMIC_RELEASE);
	wl_run = false;
	for (unsigned ms = 0; ms < 1500 &&
	    (__atomic_load_n(&wl_thread_alive, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&mss_thread_alive, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&mi8_lx_start_alive, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&mi8_lx_ready_alive, __ATOMIC_ACQUIRE)); ms += 10) {
		delay_for_interval(10, NSEC_PER_MSEC);
	}
	wl_done = !__atomic_load_n(&wl_thread_alive, __ATOMIC_ACQUIRE) &&
	    !__atomic_load_n(&mss_thread_alive, __ATOMIC_ACQUIRE) &&
	    !__atomic_load_n(&mi8_lx_start_alive, __ATOMIC_ACQUIRE) &&
	    !__atomic_load_n(&mi8_lx_ready_alive, __ATOMIC_ACQUIRE);
	/* A start function returning does not drain the driver's NAPI/IRQ/work
	 * graph. Until a confirmed LX stop contract is connected, retain it all. */
	if (!wl_done || __atomic_load_n(&mi8_lx_started, __ATOMIC_ACQUIRE)) {
		modem_svc_run = false;
		say("mi8rp: mss: workers/driver not drained; transports, power and SMMU retained\n");
		return;
	}

	if (wl_done && modem_wl != NULL) {
		say("mi8rp: wlfw: closing WLFW client before stop\n");
		if (mi8_wlfw_destroy(modem_wl) == 0) {
			modem_wl = NULL;
		} else {
			say("mi8rp: wlfw: cleanup unconfirmed; client ownership records retained\n");
		}
	}

	extern void mi8_bt_stop(void);
	mi8_bt_stop();

	modem_svc_run = false;
	for (unsigned ms = 0; ms < 500 && __atomic_load_n(&modem_svc_thread_alive, __ATOMIC_ACQUIRE); ms += 10) {
		delay_for_interval(10, NSEC_PER_MSEC);
	}
	/* A failed WLFW destroy retains its QRTR transport pointers as well as
	 * assigned-region records. Keep the whole dependent graph, not a dangling
	 * client whose GLINK/host-service backing was freed below it. */
	threads_done = wl_done && modem_wl == NULL && !__atomic_load_n(&modem_svc_thread_alive, __ATOMIC_ACQUIRE);

	if (threads_done) {
		if (srn_port != NULL && srn_ops != NULL) {
			srn_ops->close(srn_port);
			srn_port = NULL;
			srn_ops = NULL;
		}
		if (modem_hs != NULL) {
			mi8_hostsvc_destroy(modem_hs);
			modem_hs = NULL;
		}
		if (modem_gl != NULL) {
			mi8_glink_destroy(modem_gl);
			modem_gl = NULL;
		}
	} else {
		say("mi8rp: mss: cleanup unconfirmed; transports, power and SMMU retained\n");
		return;
	}

	if (mss_kept.active) {
		(void)remote_ask_to_stop(&modem_remote, "the modem", 3000);
		(void)mss_halt_and_clocks_off(&mss_kept);
		if (mss_kept.halt_unconfirmed) {
			say("mi8rp: mss: the halt was not confirmed on at least one port; the reset and clocks-off are what quiesced the subsystem\n");
		}
		remote_clear_theirs_state(&modem_remote);
	}

	if (wl_powered || wl_early_power) {
		if (wl_rf_vote) {
			if (!rpmh_write("rfclka2", wl_rf_vote, 0)) {
				say("mi8rp: wlfw: RF clock stop unconfirmed; supplies, SMMU and MSS ownership retained\n");
				return;
			}
			wl_rf_vote = 0;
		}
		if (!wlan_power(false)) {
			say("mi8rp: wlfw: supply stop unconfirmed; SMMU and MSS ownership retained\n");
			return;
		}
		wl_powered = wl_early_power = false;
	}
	if (!rproc_stop_wsmmu()) {
		say("mi8rp: mss: WLAN detach unconfirmed; reclaim deferred\n");
		return;
	}

	if (mss_kept.active) {
		if (!mss_finish_reclaim(&mss_kept, 7, false)) {
			say("mi8rp: mss: reclaim incomplete at stop; runtime retained\n");
			return;
		}
		say("mi8rp: mss: orderly stop complete\n");
		mss_kept.active = false;
		modem_kept = false;
	}
}

void
mi8_rproc_stop(void)
{
	static bool stopped;

	if (stopped) {
		return;
	}
	stopped = true;
	pause_ms = 0;
	rproc_stop_audio();
	rproc_stop_mss_and_wlan();
}
