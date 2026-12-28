/*
 * HakiOS: the kernel's side of the Wi-Fi driver's object.
 *
 * The driver of the phone's radio is Linux's ath11k, compiled unmodified outside this tree on a
 * layer that gives it the kernel interfaces it expects, and tied into one object that the
 * kernel links when it is there (kernel/lx/build.sh and kernel/lx in the repository; the kernel
 * is built with that object when xnu-build.sh finds it). The object shows one name, lx_start(),
 * and asks for the calls of sys/board/lx.h, which are here: memory, time, threads, one lock
 * to sleep under, the kernel's options. What it asks of the radio itself -- its firmware's
 * files, its view of memory, the processor its firmware runs on -- is board/wifi.c's to
 * answer, which knows the phone.
 *
 * A kernel built without the object has the lx_start() at the end of this file, which says so.
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <os/atomic_private.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/random.h>
#include <sys/board/input.h>
#include <sys/board/lx.h>
#include <sys/board/net.h>
#include <sys/systm.h>
#include <vm/memory_types.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>  /* xnu-12377: the KMA flags and kmem_alloc moved to the internal header */

#include "kernel.h"
#include "cache.h"
#include "board.h"
#include "peripheral.h"
#include "mi8_lx.h"

#define say hakios_wifi_say

static LCK_GRP_DECLARE(lx_lock_group, "hakios-lx");
static LCK_MTX_DECLARE(lx_lock, &lx_lock_group);

/* ---- memory ------------------------------------------------------------------------------------------ */

void *
lx_os_alloc(unsigned long size)
{
	return kalloc_data(size, Z_WAITOK | Z_ZERO);
}

void
lx_os_free(void *memory, unsigned long size)
{
	kfree_data(memory, size);
}

/* A radio whose driver wants a large pool in one piece (ath11k on PCIe: 80 MiB, kernel/lx/src/lx_base.c)
 * has it kept from before userland fragments RAM: the board's wifi { } early_pool_mb says how much.
 * Only lx_os_radio_memory may map it to the radio, after PCIe and the SMMU have been initialized.
 * Boot lifetime, like the driver's pool itself. A failed reservation leaves the normal allocation
 * path available; no device or page table is touched here. */
static vm_offset_t lx_early_pool;
static unsigned long lx_early_pool_bytes;
/* Successful and uncertain DMA publication both retain their backing memory.
 * No release is safe until device drainage + exact unmap are connected. Keep
 * this separate from lx_lock: allocation/map callbacks may sleep or use it. */
#define LX_DMA_OWNERS 8
static LCK_MTX_DECLARE(lx_dma_lock, &lx_lock_group);
static bool lx_dma_failed;
static struct {
	vm_offset_t cached, uncached;
	unsigned long bytes, allocation_bytes;
	uint64_t physical, address;
	bool early, uncertain;
} lx_dma_owner[LX_DMA_OWNERS];

static void
lx_reserve_radio_pool(void)
{
    const struct hakios_board *board = hakios_board();

    if (board == NULL || board->wifi.early_pool_mb == 0 || lx_early_pool != 0) return;
    lx_early_pool_bytes = (unsigned long)board->wifi.early_pool_mb << 20;
    if (kmem_alloc_contig(kernel_map, &lx_early_pool, lx_early_pool_bytes,
        0, 0, 0, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
        lx_early_pool = 0;
        say("lx: early %u MiB radio pool reservation failed\n", board->wifi.early_pool_mb);
        return;
    }
    say("lx: reserved a %u MiB radio pool before userland; not mapped to the radio yet\n", board->wifi.early_pool_mb);
}

/* Which radio backend the linked object and this board describe together.
 * Anything short of that pairing is NONE: unknown or mixed boards never reach
 * another radio's callbacks. */
static unsigned
lx_radio_route(void)
{
	const struct hakios_board *board = hakios_board();
	unsigned backend = lx_backend_id();

	if (board == NULL || board->wifi.radio_model != 0)
		return LX_BACKEND_NONE;
	if (backend == LX_BACKEND_ATH10K) {
		if ((board->features & HAKIOS_HAS_WIFI_WCN6750) || board->wifi_snoc.present != 1 ||
		    board->wifi_snoc.model != HAKIOS_SNOC_WCN3990 || !hakios_wifi_snoc_described(board))
			return LX_BACKEND_NONE;
		return LX_BACKEND_ATH10K;
	}
	if (backend == LX_BACKEND_ATH11K) {
		if (board->wifi_snoc.present || board->wifi_snoc.model != HAKIOS_SNOC_NONE ||
		    !(board->features & HAKIOS_HAS_WIFI_WCN6750))
			return LX_BACKEND_NONE;
		return LX_BACKEND_ATH11K;
	}
	return LX_BACKEND_NONE;
}

/*
 * In one physical piece, so that it can be mapped a second time without this processor's cache
 * in between (as board/adreno.c does with what it shares with the GPU); the first, cached
 * view is written out and never used again.
 */
void *
lx_os_radio_memory(unsigned long size, unsigned long long *address)
{
	vm_offset_t cached = 0, uncached;
	uint64_t physical;
	unsigned long long device_address = 0;
	unsigned owner;
	unsigned route = lx_radio_route();
	bool early = false;

	/* Reject invalid requests before consuming the early pool or allocating.
	 * Page rounding must not wrap a large request into a small DMA buffer. */
	unsigned long rounded = round_page(size);
	if (address == NULL || size == 0 || rounded < size || route == LX_BACKEND_NONE) {
		return NULL;
	}
	size = rounded;
	lck_mtx_lock(&lx_dma_lock);
	for (owner = 0; owner < LX_DMA_OWNERS && lx_dma_owner[owner].cached != 0; owner++) {}
	if (owner == LX_DMA_OWNERS || lx_dma_failed) {
		lck_mtx_unlock(&lx_dma_lock);
		return NULL;
	}
    if (size <= lx_early_pool_bytes && lx_early_pool != 0) {
        /* (a pool as large as the board asked for, or larger: what the driver asks for fits in it) */
        cached = lx_early_pool;
        lx_early_pool = 0; /* exactly one consumer; the pool retains ownership */
        early = true;
        say("lx: using the early radio pool\n");
    } else if (kmem_alloc_contig(kernel_map, &cached, size, 0, 0, 0, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) !=
	    KERN_SUCCESS) {
		say("lx: no %lu bytes of memory in one piece\n", size);
		lck_mtx_unlock(&lx_dma_lock);
		return NULL;
	}
	physical = kvtophys(cached);
	bzero((void *)cached, size);
	hakios_cache_flush(cached, cached + size);
	uncached = ml_io_map_unmappable(physical, size, VM_WIMG_WCOMB);
	if (uncached == 0) {
		/* No device map was attempted, so this allocation can be returned. */
		say("lx: the radio cannot be shown %lu bytes of ours: given back\n", size);
		if (early) {
			lx_early_pool = cached;
		} else {
			kmem_free(kernel_map, cached, size);
		}
		lck_mtx_unlock(&lx_dma_lock);
		return NULL;
	}
	lx_dma_owner[owner].cached = cached;
	lx_dma_owner[owner].uncached = uncached;
	lx_dma_owner[owner].bytes = size;
	lx_dma_owner[owner].allocation_bytes = early ? lx_early_pool_bytes : size;
	lx_dma_owner[owner].physical = physical;
	lx_dma_owner[owner].early = early;
	/* A boolean refusal does not prove that no descriptors or stream writes
	 * happened. Publish ownership before the callback, and quarantine on any
	 * refusal instead of unmapping/freeing potentially device-visible memory. */
	lx_dma_owner[owner].uncertain = true;
	if (route == LX_BACKEND_ATH10K) {
		if (physical == 0 || physical != trunc_page(physical) || size > ~0ull - physical) {
			lx_dma_owner[owner].address = 0;
			lx_dma_failed = true;
			say("lx: invalid WCN3990 DMA physical range; backing memory retained, further allocation refused\n");
			lck_mtx_unlock(&lx_dma_lock);
			return NULL;
		}
		if (!mi8_wsmmu_map(physical, size)) {
			lx_dma_owner[owner].address = 0;
			lx_dma_failed = true;
			say("lx: WCN3990 WSMMU identity mapping refused; %lu bytes retained pending confirmed detach\n", size);
			lck_mtx_unlock(&lx_dma_lock);
			return NULL;
		}
		device_address = physical;
	} else if (!hakios_wifi_radio_map(physical, size, &device_address)) {
		lx_dma_owner[owner].address = device_address;
		lx_dma_failed = true;
		say("lx: DMA mapping refused; %lu bytes retained pending confirmed detach\n", size);
		lck_mtx_unlock(&lx_dma_lock);
		return NULL;
	}
	if (device_address == 0 || size > ~0ull - device_address) {
		lx_dma_owner[owner].address = device_address;
		lx_dma_failed = true;
		say("lx: invalid DMA address; backing memory retained, further allocation refused\n");
		lck_mtx_unlock(&lx_dma_lock);
		return NULL;
	}
	lx_dma_owner[owner].address = device_address;
	lx_dma_owner[owner].uncertain = false;
	*address = device_address;
	lck_mtx_unlock(&lx_dma_lock);
	return (void *)uncached;
}

/*
 * The driver maps whole VM pages. Check their entire span against the same SNOC
 * descriptor that supplies ath10k's membase, or the WCN6750 window for ath11k's
 * device-info reply. Identifying a window does not authorize hardware access.
 */
static unsigned
lx_register_route(uint64_t physical, unsigned long size, struct hakios_memory_range *span)
{
	const struct hakios_board *board = hakios_board();
	unsigned backend = lx_backend_id();
	uint64_t page = trunc_page(physical), end = physical + size, rounded = round_page(end);
	if (board == NULL || board->wifi.radio_model != 0 || size == 0 || end < physical || rounded < end)
		return LX_BACKEND_NONE;
	uint64_t bytes = rounded - page;
	if (backend == LX_BACKEND_ATH10K) {
		if ((board->features & HAKIOS_HAS_WIFI_WCN6750) || page < board->wifi_snoc.mmio_base ||
		    !hakios_wifi_snoc_mmio_contains(board, page - board->wifi_snoc.mmio_base, bytes))
			return LX_BACKEND_NONE;
	} else if (backend == LX_BACKEND_ATH11K) {
		uint64_t window, window_size;
		if (board->wifi_snoc.present || board->wifi_snoc.model != HAKIOS_SNOC_NONE ||
		    !hakios_wifi_radio_window(&window, &window_size) || page < window ||
		    page - window > window_size || bytes > window_size - (page - window))
			return LX_BACKEND_NONE;
	} else {
		return LX_BACKEND_NONE;
	}
	*span = (struct hakios_memory_range){ page, bytes };
	return backend;
}

/* The SNOC window has an explicit owner so that a mapping can never be made
 * just because an address happened to fall inside the descriptor. Mapping is
 * never unmapped (no unmap API); release therefore refuses after any mapping
 * and the caller must stop and drain every device user first. */
static struct {
	const struct hakios_board *board;
	uint64_t base, size;
	bool claimed, mapped;
} lx_snoc_mmio;
static LCK_MTX_DECLARE(lx_snoc_lock, &lx_lock_group);

bool
lx_snoc_mmio_claim(const struct hakios_board *board)
{
	bool same;

	if (board == NULL || lx_backend_id() != LX_BACKEND_ATH10K || board->wifi.radio_model != 0 ||
	    (board->features & HAKIOS_HAS_WIFI_WCN6750) || board->wifi_snoc.present != 1 ||
	    board->wifi_snoc.model != HAKIOS_SNOC_WCN3990 || !hakios_wifi_snoc_described(board))
		return false;
	lck_mtx_lock(&lx_snoc_lock);
	if (lx_snoc_mmio.claimed) {
		same = lx_snoc_mmio.board == board && lx_snoc_mmio.base == board->wifi_snoc.mmio_base &&
		    lx_snoc_mmio.size == board->wifi_snoc.mmio_size;
		lck_mtx_unlock(&lx_snoc_lock);
		return same;
	}
	lx_snoc_mmio.board = board;
	lx_snoc_mmio.base = board->wifi_snoc.mmio_base;
	lx_snoc_mmio.size = board->wifi_snoc.mmio_size;
	lx_snoc_mmio.claimed = true;
	lx_snoc_mmio.mapped = false;
	lck_mtx_unlock(&lx_snoc_lock);
	return true;
}

bool
lx_snoc_mmio_release(const struct hakios_board *board)
{
	lck_mtx_lock(&lx_snoc_lock);
	if (!lx_snoc_mmio.claimed || lx_snoc_mmio.board != board || lx_snoc_mmio.mapped) {
		lck_mtx_unlock(&lx_snoc_lock);
		return false;
	}
	lx_snoc_mmio.board = NULL;
	lx_snoc_mmio.base = 0;
	lx_snoc_mmio.size = 0;
	lx_snoc_mmio.claimed = false;
	lx_snoc_mmio.mapped = false;
	lck_mtx_unlock(&lx_snoc_lock);
	return true;
}

int
lx_os_snoc_mmio_claim(void)
{
	return lx_snoc_mmio_claim(hakios_board()) ? 1 : 0;
}

int
lx_os_snoc_mmio_release(void)
{
	return lx_snoc_mmio_release(hakios_board()) ? 1 : 0;
}

void *
lx_os_map_registers(unsigned long long physical, unsigned long size)
{
	struct hakios_memory_range span;
	unsigned route = lx_register_route(physical, size, &span);
	if (route == LX_BACKEND_NONE) {
		say("lx: %#lx bytes at %#llx are not where the radio's registers can be: not mapped\n", size, physical);
		return NULL;
	}
	if (route == LX_BACKEND_ATH10K) {
		const struct hakios_board *board = hakios_board();
		vm_offset_t mapped;

		lck_mtx_lock(&lx_snoc_lock);
		if (board == NULL || !lx_snoc_mmio.claimed || lx_snoc_mmio.board != board ||
		    board->wifi_snoc.mmio_base != lx_snoc_mmio.base || board->wifi_snoc.mmio_size != lx_snoc_mmio.size ||
		    span.base != lx_snoc_mmio.base || span.size != lx_snoc_mmio.size) {
			lck_mtx_unlock(&lx_snoc_lock);
			say("lx: WCN3990 SNOC MMIO has no owner; not mapped\n");
			return NULL;
		}
		mapped = ml_io_map_unmappable(span.base, span.size, VM_WIMG_IO);
		if (mapped == 0) {
			lck_mtx_unlock(&lx_snoc_lock);
			return NULL;
		}
		lx_snoc_mmio.mapped = true;
		lck_mtx_unlock(&lx_snoc_lock);
		return (void *)(mapped + (physical - span.base));
	}
	vm_offset_t mapped = ml_io_map_unmappable(span.base, span.size, VM_WIMG_IO);
	return mapped == 0 ? NULL : (void *)(mapped + (physical - span.base));
}

/* ---- saying things ----------------------------------------------------------------------------------- */

void
lx_os_print(const char *text)
{
	say("%s", text);
}

void
lx_os_tell(const char *text)
{
	hakios_wifi_tell("%s", text);
}

void
lx_os_panic(const char *text)
{
	panic("%s", text);
}

/* ---- time, threads, sleeping --------------------------------------------------------------------------- */

unsigned long long
lx_os_nanoseconds(void)
{
	uint64_t nanoseconds;

	absolutetime_to_nanoseconds(mach_absolute_time(), &nanoseconds);
	return nanoseconds;
}

void *
lx_os_thread_self(void)
{
	return current_thread();
}

struct lx_thread {
	void (*function)(void *);
	void *argument;
};

static void
lx_thread_runs(void *parameter, __unused wait_result_t result)
{
	struct lx_thread start = *(struct lx_thread *)parameter;

	kfree_type(struct lx_thread, parameter);
	start.function(start.argument);
	thread_terminate(current_thread());
}

int
lx_os_thread(const char *name, void (*function)(void *), void *argument)
{
	struct lx_thread *start = kalloc_type(struct lx_thread, Z_WAITOK | Z_ZERO);
	thread_t thread;

	if (start == NULL) {
		return ENOMEM;
	}
	start->function = function;
	start->argument = argument;
	if (kernel_thread_start(lx_thread_runs, start, &thread) != KERN_SUCCESS) {
		kfree_type(struct lx_thread, start);
		return EAGAIN;
	}
	thread_set_thread_name(thread, name);
	thread_deallocate(thread);
	return 0;
}

void
lx_os_lock(void)
{
	lck_mtx_lock(&lx_lock);
}

void
lx_os_unlock(void)
{
	lck_mtx_unlock(&lx_lock);
}

int
lx_os_sleep(const void *address, unsigned long long nanoseconds)
{
	uint64_t deadline;

	if (nanoseconds == 0) {
		return lck_mtx_sleep(&lx_lock, LCK_SLEEP_DEFAULT, (event_t)address, THREAD_UNINT) == THREAD_TIMED_OUT;
	}
	nanoseconds_to_absolutetime(nanoseconds, &deadline);
	deadline += mach_absolute_time();
	return lck_mtx_sleep_deadline(&lx_lock, LCK_SLEEP_DEFAULT, (event_t)address, THREAD_UNINT, deadline) == THREAD_TIMED_OUT;
}

void
lx_os_wakeup(const void *address)
{
	thread_wakeup((event_t)address);
}

/* ---- the rest of the machine ------------------------------------------------------------------------- */

void
lx_os_random(void *buffer, unsigned long size)
{
	read_random(buffer, (u_int)size);
}

unsigned
lx_os_option(const char *name)
{
	return hakios_wifi_option(name);
}

unsigned
lx_os_radio_model(void)
{
	const struct hakios_board *board = hakios_board();

	return board != NULL ? board->wifi.radio_model : 0;     /* the board's wifi { } radio_model */
}

int
lx_os_snoc_description(struct lx_snoc_description *out)
{
	const struct hakios_board *board = hakios_board();
	if (out == NULL) return EINVAL;
	if (lx_backend_id() != LX_BACKEND_ATH10K || !hakios_wifi_snoc_described(board)) return ENXIO;
	const struct hakios_wifi_snoc *radio = &board->wifi_snoc;
	struct lx_snoc_description result = {0};
	result.mmio_base = radio->mmio_base;
	result.mmio_size = radio->mmio_size;
	switch (radio->host_cap_policy) {
	case HAKIOS_HOST_CAP_STANDARD: result.host_cap_policy = LX_SNOC_HOST_CAP_STANDARD; break;
	case HAKIOS_HOST_CAP_SKIP: result.host_cap_policy = LX_SNOC_HOST_CAP_SKIP; break;
	case HAKIOS_HOST_CAP_8BIT: result.host_cap_policy = LX_SNOC_HOST_CAP_8BIT; break;
	default: return ENXIO;
	}
	memcpy(result.calibration_variant, radio->calibration_variant, strlen(radio->calibration_variant) + 1);
	*out = result;
	return 0;
}

int
lx_os_firmware(const char *name, const void **data, unsigned long *size)
{
	unsigned route = lx_radio_route();
	uint64_t length = 0;
	const uint8_t *file;

	if (route == LX_BACKEND_NONE) {
		return ENXIO;
	}
	if (route == LX_BACKEND_ATH10K) {
		return mi8_lx_firmware(name, data, size);
	}
	file = hakios_wifi_driver_file(name, &length);
	if (file == NULL) {
		return ENOENT;
	}
	*data = file;
	*size = (unsigned long)length;
	return 0;
}

int
lx_os_rproc_boot(void)
{
	unsigned route = lx_radio_route();

	if (route == LX_BACKEND_ATH10K) {
		return mi8_lx_fw_ready() ? 0 : ENXIO;
	}
	if (route == LX_BACKEND_ATH11K) {
		return hakios_wifi_dsp_is_up() ? 0 : ENXIO;
	}
	return ENXIO;
}

int
lx_os_radio_address(unsigned char *address)
{
	return hakios_wifi_radio_address(address);
}

int
lx_os_network(unsigned char *name, unsigned *name_length, unsigned char *passphrase, unsigned *passphrase_length)
{
	return hakios_wifi_network(name, name_length, passphrase, passphrase_length);
}

/* ---- frames: the radio as the link behind en0 (sys/board/net.h) ------------------------------------ */

/*
 * A frame from the network stack comes on whatever thread sends it, and the driver's side keeps
 * a record of every thread that enters it: so frames are put in a queue here, and one thread of
 * ours takes them to the driver. A queue that is full drops what comes (TCP sends it again).
 */
#define LX_QUEUE        256

struct lx_frame {
	uint16_t length;
	uint8_t bytes[HAKIOS_NET_FRAME_MAX];
};

static bool lx_link_attached;
static bool lx_queue_made;                      /* the queue and its thread: made once, whatever the link's attach said */
static LCK_MTX_DECLARE(lx_queue_lock, &lx_lock_group);
static struct lx_frame *lx_queue;
static uint32_t lx_queue_in, lx_queue_out;      /* frames put in and taken out, counted from the start */
static uint64_t lx_queue_dropped;

static void
lx_queue_runs(__unused void *parameter, __unused wait_result_t result)
{
	for (;;) {
		struct lx_frame *frame;

		lck_mtx_lock(&lx_queue_lock);
		while (lx_queue_in == lx_queue_out) {
			lck_mtx_sleep(&lx_queue_lock, LCK_SLEEP_DEFAULT, (event_t)&lx_queue_in, THREAD_UNINT);
		}
		frame = &lx_queue[lx_queue_out % LX_QUEUE];     /* (stays ours until lx_queue_out moves) */
		lck_mtx_unlock(&lx_queue_lock);
		lx_transmit(frame->bytes, frame->length);
		lck_mtx_lock(&lx_queue_lock);
		lx_queue_out++;
		lck_mtx_unlock(&lx_queue_lock);
	}
}

static bool
lx_link_transmit(mbuf_t packet, size_t length)
{
	struct lx_frame *frame;

	lck_mtx_lock(&lx_queue_lock);
	if (length > HAKIOS_NET_FRAME_MAX || lx_queue_in - lx_queue_out == LX_QUEUE) {
		lx_queue_dropped++;
		lck_mtx_unlock(&lx_queue_lock);
		return false;
	}
	frame = &lx_queue[lx_queue_in % LX_QUEUE];
	if (mbuf_copydata(packet, 0, length, frame->bytes) != 0) {
		lck_mtx_unlock(&lx_queue_lock);
		return false;
	}
	frame->length = (uint16_t)length;
	lx_queue_in++;
	lck_mtx_unlock(&lx_queue_lock);
	thread_wakeup((event_t)&lx_queue_in);
	return true;
}

static struct hakios_net_link lx_link = {
	.name = "the phone's radio (ath11k)",
	.wireless = true,
	.transmit = lx_link_transmit,
};

void
lx_os_net_attach(const unsigned char *address)
{
	thread_t thread;

	if (lx_link_attached) {
		return;
	}
	/*
	 * (a call after one whose attach was refused tries the attach again, and only that: a second queue would leave the
	 * first's memory behind, and a second thread would take frames out of the same queue as the first)
	 */
	if (!lx_queue_made) {
		if (lx_queue == NULL) {
			lx_queue = kalloc_data(LX_QUEUE * sizeof(*lx_queue), Z_WAITOK | Z_ZERO);
		}
		if (lx_queue == NULL || kernel_thread_start(lx_queue_runs, NULL, &thread) != KERN_SUCCESS) {
			say("lx: no memory or no thread for the frames to send: the radio's frames go nowhere\n");
			return;
		}
		thread_set_thread_name(thread, "wifi-send");
		thread_deallocate(thread);
		lx_queue_made = true;
	}
	memcpy(lx_link.address, address, sizeof(lx_link.address));
	lx_link_attached = hakios_net_attach(&lx_link);
	say("lx: %s\n", lx_link_attached ? "the radio is the link behind en0" : "EN0 HAS A LINK ALREADY: the radio's frames go "
	    "nowhere");
}

/*
 * With wifi=1 the interface is made when the kernel starts, before the radio is up: Darwin's Wi-Fi
 * side looks for it and for its registry entry as soon as it runs, once, and a radio that
 * turns up twelve seconds later is one it has already failed to open.
 */
void
hakios_lx_net_early(void)
{
	uint8_t address[6];

	if (hakios_wifi_radio_address(address)) {
        lx_reserve_radio_pool();
		lx_os_net_attach(address);
	}
}

void
lx_os_net_link(int up)
{
	if (lx_link_attached) {
		hakios_net_link_state(up != 0);
	}
}

void
lx_os_net_input(const unsigned char *frame, unsigned long length)
{
	if (lx_link_attached && length <= HAKIOS_NET_FRAME_MAX) {
		hakios_net_input(frame, length);
	}
}

/* ---- the radio's interrupts ------------------------------------------------------------------------------- */

extern kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context);
extern void gic_v3_spi_mask(uint32_t intid);
extern void gic_v3_spi_unmask(uint32_t intid);
extern void gic_v3_spi_detach(uint32_t intid);
extern uint64_t gic_v3_spi_count(uint32_t intid);

#define LX_VECTORS      32

static struct {
	void (*function)(void *);
	void *argument;
	bool attached;
	bool enabled, draining;
	uint32_t generation;
} lx_vector[LX_VECTORS];
static uint32_t lx_irq_first;                   /* the GIC's number of vector 0; 0: no interrupts */
static uint32_t lx_irq_pending;                 /* the vectors that have fired and are not dealt with yet */
static uint32_t lx_irq_running;                 /* the vectors whose function the thread is in */
static thread_t lx_irq_thread;
static bool lx_irq_detaching;
static LCK_MTX_DECLARE(lx_irq_lock, &lx_lock_group);

/* In interrupt context: the vector masked, and the thread told. */
static void
lx_irq_arrived(__unused void *context, uint32_t intid)
{
	if (lx_irq_first == 0 || intid < lx_irq_first || intid - lx_irq_first >= LX_VECTORS) {
		return;
	}
	gic_v3_spi_mask(intid);
	os_atomic_or(&lx_irq_pending, 1u << (intid - lx_irq_first), relaxed);
	thread_wakeup((event_t)&lx_irq_pending);
}

static void
lx_irq_dispatch(unsigned v, uint32_t generation)
{
	lck_mtx_lock(&lx_irq_lock);
	if (!lx_vector[v].attached || !lx_vector[v].enabled || lx_vector[v].draining || lx_irq_detaching ||
	    lx_vector[v].generation != generation) {
		lck_mtx_unlock(&lx_irq_lock);
		return;
	}
	lx_irq_running |= 1u << v;
	void (*function)(void *) = lx_vector[v].function;
	void *argument = lx_vector[v].argument;
	lck_mtx_unlock(&lx_irq_lock);
	function(argument);
	lck_mtx_lock(&lx_irq_lock);
	lx_irq_running &= ~(1u << v);
	lck_mtx_unlock(&lx_irq_lock);
	thread_wakeup((event_t)&lx_irq_running);
}

static void
lx_irq_runs(__unused void *parameter, __unused wait_result_t result)
{
	for (;;) {
		uint32_t pending;
		uint32_t generation[LX_VECTORS];

		for (;;) {
			lck_mtx_lock(&lx_irq_lock);
			assert_wait((event_t)&lx_irq_pending, THREAD_UNINT);
			if ((pending = os_atomic_xchg(&lx_irq_pending, 0, acquire)) != 0) {
				for (unsigned v = 0; v < LX_VECTORS; v++) generation[v] = lx_vector[v].generation;
				clear_wait(current_thread(), THREAD_AWAKENED);
				lck_mtx_unlock(&lx_irq_lock);
				break;
			}
			lck_mtx_unlock(&lx_irq_lock);
			thread_block(THREAD_CONTINUE_NULL);
		}
		for (unsigned v = 0; v < LX_VECTORS; v++) {
			if (!(pending & 1u << v)) {
				continue;
			}
			lx_irq_dispatch(v, generation[v]);
		}
	}
}

int
lx_os_irq_msi(unsigned long long *address, unsigned *data)
{
	uint32_t first = 0;
	unsigned route = lx_radio_route();

	if (route == LX_BACKEND_ATH10K) {
		if (!mi8_lx_irq_lines(&first) || first == 0) {
			return 0;
		}
		if (address != NULL) {
			*address = 0;
		}
		if (data != NULL) {
			*data = 0;
		}
		lx_irq_first = first;
		return 1;
	}
	if (route != LX_BACKEND_ATH11K) {
		return 0;
	}
	if (!hakios_wifi_radio_msi(address, data, &first)) {
		return 0;
	}
	lx_irq_first = first;
	return 1;
}

int
lx_os_irq_attach(unsigned vector, void (*function)(void *), void *argument)
{
	kern_return_t kr;
	unsigned route;

	if (vector >= LX_VECTORS || function == NULL) {
		return EINVAL;
	}
	route = lx_radio_route();
	if (route == LX_BACKEND_NONE) {
		return EINVAL;
	}
	if (route == LX_BACKEND_ATH10K) {
		const struct hakios_board *board = hakios_board();
		uint32_t first = lx_irq_first;

		if (board == NULL || vector >= HAKIOS_SNOC_CE_IRQS || !hakios_wifi_snoc_described(board)) {
			return EINVAL;
		}
		if (first == 0) {
			if (!mi8_lx_irq_lines(&first) || first == 0) {
				return EINVAL;
			}
			lx_irq_first = first;
		}
		if (board->wifi_snoc.ce_intids[vector] != first + vector) {
			return EINVAL;
		}
	} else if (lx_irq_first == 0) {
		return EINVAL;
	}
	lck_mtx_lock(&lx_irq_lock);
	if (lx_vector[vector].attached || lx_irq_detaching) {
		lck_mtx_unlock(&lx_irq_lock);
		return EBUSY;
	}
	if (lx_irq_thread == THREAD_NULL) {
		hakios_wifi_tell("lx: wifi_irq: THE GIC'S DISTRIBUTOR IS WRITTEN for the radio's interrupts: each vector's SPI (%u + v) edge-"
		    "triggered, group 1, routed to this processor, then enabled\n", lx_irq_first);
		if (kernel_thread_start(lx_irq_runs, NULL, &lx_irq_thread) != KERN_SUCCESS) {
			lx_irq_thread = THREAD_NULL;
			lck_mtx_unlock(&lx_irq_lock);
			return ENOMEM;
		}
		thread_set_thread_name(lx_irq_thread, "wifi-irq");
	}
	lx_vector[vector].function = function;
	lx_vector[vector].argument = argument;
	lx_vector[vector].enabled = false;
	lx_vector[vector].draining = false;
	/* Publish only after registration succeeds, under the same lock as
	 * enable/detach. A refused duplicate must not replace a live callback. */
	if ((kr = gic_v3_spi_attach(lx_irq_first + vector, true, lx_irq_arrived, NULL)) != KERN_SUCCESS) {
		lck_mtx_unlock(&lx_irq_lock);
		return kr == KERN_NAME_EXISTS ? EBUSY : EINVAL;
	}
	gic_v3_spi_mask(lx_irq_first + vector);
	lx_vector[vector].generation++;
	lx_vector[vector].attached = true;
	lck_mtx_unlock(&lx_irq_lock);
	return 0;
}

void
lx_os_irq_enable(unsigned vector)
{
	if (vector >= LX_VECTORS) {
		return;
	}
	/* (looked at under the lock: a vector being let go of is not unmasked again by a function that finishes meanwhile) */
	lck_mtx_lock(&lx_irq_lock);
	if (lx_vector[vector].attached && !lx_vector[vector].draining && !lx_irq_detaching) {
		lx_vector[vector].enabled = true;
		gic_v3_spi_unmask(lx_irq_first + vector);
	}
	lck_mtx_unlock(&lx_irq_lock);
}

void
lx_os_irq_disable(unsigned vector)
{
	if (vector >= LX_VECTORS) {
		return;
	}
	lck_mtx_lock(&lx_irq_lock);
	if (!lx_vector[vector].attached) {
		lck_mtx_unlock(&lx_irq_lock);
		return;
	}
	uint32_t generation = lx_vector[vector].generation;
	/* Serial drain owners: a second disable must not clear the first one's
	 * rearm exclusion while its callback is still running. A callback cannot
	 * wait for its own external drainer. */
	while (lx_vector[vector].draining) {
		if (current_thread() == lx_irq_thread) {
			lck_mtx_unlock(&lx_irq_lock);
			return;
		}
		lck_mtx_sleep(&lx_irq_lock, LCK_SLEEP_DEFAULT, (event_t)&lx_irq_running, THREAD_UNINT);
		if (lx_vector[vector].generation != generation) {
			/* Detach invalidates snapshots before the active callback has
			 * returned. Do not mistake that invalidation for drainage. */
			while (lx_irq_running & 1u << vector) {
				lck_mtx_sleep(&lx_irq_lock, LCK_SLEEP_DEFAULT, (event_t)&lx_irq_running, THREAD_UNINT);
			}
			lck_mtx_unlock(&lx_irq_lock);
			return;
		}
	}
	if (!lx_vector[vector].attached) {
		lck_mtx_unlock(&lx_irq_lock);
		return;
	}
	generation = ++lx_vector[vector].generation; /* cancel worker-local pre-disable events */
	lx_vector[vector].enabled = false;
	lx_vector[vector].draining = true;
	gic_v3_spi_mask(lx_irq_first + vector);
	/* Also reject the worker's already-local pending snapshot via enabled.
	 * The atomic clear cancels arrivals not yet consumed by that worker. */
	os_atomic_and(&lx_irq_pending, ~(1u << vector), relaxed);
	while ((lx_irq_running & 1u << vector) && current_thread() != lx_irq_thread) {
		lck_mtx_sleep(&lx_irq_lock, LCK_SLEEP_DEFAULT, (event_t)&lx_irq_running, THREAD_UNINT);
	}
	if (lx_vector[vector].generation == generation) lx_vector[vector].draining = false;
	lck_mtx_unlock(&lx_irq_lock);
	thread_wakeup((event_t)&lx_irq_running);
}

void
lx_os_irq_detach_all(void)
{
	bool was[LX_VECTORS];

	/*
	 * Not attached any more first, and the functions running finished: only then are the lines let go of, so that none
	 * finishing in between unmasks a line that has no handler left (lx_os_irq_enable())
	 */
	lck_mtx_lock(&lx_irq_lock);
	/* Hold the exclusion until physical GIC detach and pending cancellation,
	 * not merely until callback drainage: registration must not race cleanup. */
	while (lx_irq_detaching) {
		if (current_thread() == lx_irq_thread) {
			lck_mtx_unlock(&lx_irq_lock);
			return;
		}
		lck_mtx_sleep(&lx_irq_lock, LCK_SLEEP_DEFAULT, (event_t)&lx_irq_running, THREAD_UNINT);
	}
	lx_irq_detaching = true;
	for (unsigned v = 0; v < LX_VECTORS; v++) {
		was[v] = lx_vector[v].attached;
		lx_vector[v].attached = false;
		lx_vector[v].enabled = false;
		lx_vector[v].generation++; /* cancel already-local worker snapshots */
	}
	while (lx_irq_running != 0 && current_thread() != lx_irq_thread) {
		lck_mtx_sleep(&lx_irq_lock, LCK_SLEEP_DEFAULT, (event_t)&lx_irq_running, THREAD_UNINT);
	}
	lck_mtx_unlock(&lx_irq_lock);
	for (unsigned v = 0; v < LX_VECTORS; v++) {
		if (was[v]) {
			gic_v3_spi_mask(lx_irq_first + v);
			gic_v3_spi_detach(lx_irq_first + v);
		}
	}
	os_atomic_store(&lx_irq_pending, 0, relaxed);
	lck_mtx_lock(&lx_irq_lock);
	lx_irq_detaching = false;
	lck_mtx_unlock(&lx_irq_lock);
	thread_wakeup((event_t)&lx_irq_running);
}

unsigned long long
lx_os_irq_count(unsigned vector)
{
	return vector < LX_VECTORS && lx_irq_first != 0 ? gic_v3_spi_count(lx_irq_first + vector) : 0;
}

/* ---- the station (sys/board/sta.h) --------------------------------------------------------------------- */

void
lx_os_station(const struct hakios_sta_ops *ops)
{
	hakios_sta_attach(ops);
}

void
lx_os_station_lost(int error)
{
	hakios_sta_lost(error);
}

/* ---- the driver ---------------------------------------------------------------------------------------- */

/* The object has its own; this is the one of a kernel built without it. */
__attribute__((weak)) unsigned
lx_backend_id(void)
{
	return LX_BACKEND_NONE;
}

__attribute__((weak)) int
lx_start(void)
{
	say("lx: THE DRIVER IS NOT BUILT IN: its object was not there when this kernel was built (kernel/lx/build.sh, then "
	    "build the kernel again)\n");
	return ENXIO;
}

__attribute__((weak)) void
lx_stop(void)
{
}

__attribute__((weak)) int
lx_prepare(void)
{
	return 0;
}

__attribute__((weak)) int
lx_transmit(__unused const unsigned char *frame, __unused unsigned long length)
{
	return ENXIO;
}

static bool
lx_backend_matches_board(void)
{
	const struct hakios_board *board = hakios_board();
	unsigned wanted = LX_BACKEND_NONE;
	unsigned linked = lx_backend_id();
	if (board != NULL) {
		if (board->wifi_snoc.present == 1 && board->wifi_snoc.model == HAKIOS_SNOC_WCN3990)
			wanted = LX_BACKEND_ATH10K;
		else if ((board->features & HAKIOS_HAS_WIFI_WCN6750) != 0 || board->wifi.radio_model == 1)
			wanted = LX_BACKEND_ATH11K;
	}
	if (wanted == LX_BACKEND_NONE || linked != wanted) {
		say("lx: backend mismatch: linked %u, board requires %u; no prepare/start\n", linked, wanted);
		return false;
	}
	return true;
}

int
hakios_lx_start(void)
{
	if (!lx_backend_matches_board()) return ENXIO;
	return lx_start();
}

void
hakios_lx_stop(void)
{
	lx_stop();
}

int
hakios_lx_prepare(void)
{
	if (!lx_backend_matches_board()) return ENXIO;
	return lx_prepare();
}
