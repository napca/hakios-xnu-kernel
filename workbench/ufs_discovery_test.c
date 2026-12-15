/*
 * Standalone ordinary-LUN discovery in the real ufs.c, with read-only capacity/GPT fixtures.
 * No loader page, controller, phone, or writable backing store. One scenario per process.
 * The controller/capacity command model and both command whitelists are tested separately.
 */
#include "fakekernel.h"

static void
ufs_discovery_log(const char *format, ...)
{
	char line[768];
	va_list args;

	va_start(args, format);
	vsnprintf(line, sizeof(line), format, args);
	va_end(args);
	for (const char *p = line; *p; p++) {
		loader_log_putc(*p);
	}
}

static kern_return_t discovery_thread_start(thread_continue_t fn, void *arg, thread_t *thread);
static void *discovery_alloc(size_t size);
static void discovery_free(void *ptr, size_t size);
static int discovery_cdevsw_add(int index, const struct cdevsw *sw, int bmajor);
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat"
#pragma GCC diagnostic ignored "-Wunused-but-set-variable"
#pragma GCC diagnostic ignored "-Wsign-compare"
#undef kalloc_data
#undef kfree_data
#define kalloc_data(size, flags) discovery_alloc(size)
#define kfree_data(ptr, size) discovery_free(ptr, size)
#define printf ufs_discovery_log
#define kernel_thread_start discovery_thread_start
#define cdevsw_add_with_bdev discovery_cdevsw_add
#include "board/ufs.c"
#undef cdevsw_add_with_bdev
#undef kernel_thread_start
#undef printf
#pragma GCC diagnostic pop

static int failures;
extern char log_text[];
#define CHECK(c, ...) do { if (!(c)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #c); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

#define BLK 4096u
#define MAX_TABLE (256 * 4096u)
static struct unit {
	uint64_t blocks;
	uint32_t block_size;
	uint8_t header[BLK], entries[MAX_TABLE];
	unsigned capacities, reads, table_reads;
	int read_error, table_error;
} units[8];
static struct hakios_board test_board = { .name = "test", .storage = { .ufs_hc = 0x1d84000 } };
const struct hakios_board *hakios_board(void) { return &test_board; }

static unsigned probe_count, switch_in_count, switch_out_count, proof_count, invalid_reads, thread_count, writes, windows;
static uint32_t lun_mask;
static bool available = true, list_in, only_probe;
static uint8_t last_lun, write_lun;
static uint64_t last_offset, last_length, write_first, write_end;
static unsigned allocations, frees, fail_allocation;
static bool fail_char_major;
static int dead_on_lun = -1;
static struct { void *ptr; size_t size; } allocated[32];

static void *
discovery_alloc(size_t size)
{
	unsigned n = allocations++;

	CHECK(n < 32, "bounded allocations");
	if (allocations == fail_allocation || n >= 32) { return NULL; }
	allocated[n].size = size;
	return allocated[n].ptr = calloc(1, size);
}
static void
discovery_free(void *ptr, size_t size)
{
	for (unsigned i = 0; i < allocations && i < 32; i++) {
		if (allocated[i].ptr == ptr && ptr != NULL) {
			CHECK(allocated[i].size == size, "free with exact allocated size");
			allocated[i].ptr = NULL;
			free(ptr);
			frees++;
			return;
		}
	}
	CHECK(false, "double/unknown free");
}
static int
discovery_cdevsw_add(int index, const struct cdevsw *sw, int bmajor)
{
	return fail_char_major ? -1 : cdevsw_add_with_bdev(index, sw, bmajor);
}

static uint8_t byte_at(uint8_t lun, uint64_t at) { return (uint8_t)(lun * 71 + at * 7 + at / BLK); }
static void le32(uint8_t *p, uint32_t n) { for (unsigned i = 0; i < 4; i++) { p[i] = (uint8_t)(n >> (8 * i)); } }
static void le64(uint8_t *p, uint64_t n) { for (unsigned i = 0; i < 8; i++) { p[i] = (uint8_t)(n >> (8 * i)); } }

bool
ufshc_probe(const struct ufshc_loader *offer, bool only)
{
	probe_count++;
	only_probe = only;
	CHECK(offer->hc_pa == test_board.storage.ufs_hc && offer->area_pa == 0, "standalone offer from board data");
	return available;
}
bool ufshc_available(void) { return available; }
void ufshc_set_luns(uint32_t mask) { CHECK((mask & ~0xffu) == 0, "ordinary LUNs only"); lun_mask = mask & 0xff; }
int ufshc_switch_in(bool prove) { switch_in_count++; proof_count += prove; list_in = true; return 0; }
int ufshc_switch_out(const char *why __unused) { switch_out_count++; list_in = false; return 0; }
bool ufshc_list_in(void) { return list_in; }
int
ufshc_capacity(uint8_t lun, uint64_t *blocks, uint32_t *bs)
{
	CHECK(lun < 8 && (lun_mask & (1u << lun)) && list_in, "capacity confined to selected ordinary LUNs");
	if (lun >= 8) { return EPERM; }
	units[lun].capacities++;
	if (lun == dead_on_lun) { available = false; return EIO; }
	if (!units[lun].blocks) { return ENXIO; }
	*blocks = units[lun].blocks;
	*bs = units[lun].block_size;
	return 0;
}
int
ufshc_read(uint8_t lun, uint64_t offset, uint8_t *dst, uint64_t len)
{
	struct unit *u;

	CHECK(lun < 8 && (lun_mask & (1u << lun)) && list_in, "read confined to selected ordinary LUNs");
	if (lun >= 8) { return EPERM; }
	u = &units[lun];
	u->reads++;
	last_lun = lun;
	last_offset = offset;
	last_length = len;
	if (u->read_error) { return u->read_error; }
	if (u->block_size != BLK || offset > u->blocks * BLK || len > u->blocks * BLK - offset) {
		invalid_reads++;
		return EINVAL;
	}
	if (offset == BLK && len == BLK) {
		memcpy(dst, u->header, BLK);
	} else if (offset == 2 * BLK && len <= MAX_TABLE) {
		u->table_reads++;
		if (u->table_error) { return u->table_error; }
		memcpy(dst, u->entries, (size_t)len);
	} else {
		for (uint64_t i = 0; i < len; i++) { dst[i] = byte_at(lun, offset + i); }
	}
	return 0;
}
int ufshc_read_spin(uint8_t lun, uint64_t off, uint8_t *dst, uint64_t len, uint32_t us __unused) { return ufshc_read(lun, off, dst, len); }
int
ufshc_set_write_window(uint8_t lun, uint64_t first, uint64_t end)
{
	windows++;
	write_lun = lun;
	write_first = first;
	write_end = end;
	return 0;
}
static bool refuse_oops;
bool ufshc_allow_oops_write(uint8_t lun, uint64_t first, uint64_t blocks) {
	return !refuse_oops && ufshc_set_write_window(lun, first, first + blocks) == 0;
}
bool ufshc_can_write(void) { return false; }
int ufshc_write(uint8_t lun __unused, uint64_t off __unused, const uint8_t *src __unused, uint64_t len __unused) { writes++; return EROFS; }
int ufshc_flush(uint8_t lun __unused) { return 0; }
void ufshc_report(const char *when __unused) {}
void FlushPoC_DcacheRegion(vm_offset_t va __unused, size_t len __unused) {}
vm_offset_t ml_io_map_unmappable(vm_offset_t pa __unused, vm_size_t n __unused, unsigned int f __unused) { CHECK(false, "no loader mailbox to map"); return 0; }
void loader_return(void) { CHECK(false, "not a timed boot"); }
int hakios_media_publish(const char *name __unused, uint64_t bytes __unused, uint32_t bs __unused, int maj __unused, int min __unused) { return 0; }
void apfs_rw_sync_all(void) {}
static kern_return_t
discovery_thread_start(thread_continue_t fn, void *arg __unused, thread_t *thread)
{
	CHECK(fn == ufs_oops_thread, "workers disabled; only the explicitly requested logger may be started");
	thread_count++;
	*thread = (thread_t)(uintptr_t)1;
	return KERN_SUCCESS;                       /* note the logger, do not run or write anything */
}

static void
header_crc(struct unit *u)
{
	le32(u->header + 16, 0);
	le32(u->header + 16, crc32(0, u->header, 92));
}
static void
table_crc(struct unit *u)
{
	uint32_t bytes = ufs_le32(u->header + 80) * ufs_le32(u->header + 84);

	CHECK(bytes <= MAX_TABLE, "fixture bounded");
	le32(u->header + 88, crc32(0, u->entries, bytes));
	header_crc(u);
}
static uint8_t *entry(struct unit *u, unsigned i) { return u->entries + i * ufs_le32(u->header + 84); }
static void
part(struct unit *u, unsigned i, const char *name, uint64_t first, uint64_t last)
{
	uint8_t *e = entry(u, i);

	memset(e, 0, ufs_le32(u->header + 84));
	e[0] = 0x11;                             /* nonempty type GUID */
	e[16] = (uint8_t)(i + 1);
	le64(e + 32, first);
	le64(e + 40, last);
	for (unsigned c = 0; name[c] && c < 36; c++) { e[56 + 2 * c] = (uint8_t)name[c]; }
	table_crc(u);
}
static struct unit *
gpt(uint8_t lun, const char *name, uint32_t count, uint32_t size)
{
	struct unit *u = &units[lun];
	uint64_t table_blocks = ((uint64_t)count * size + BLK - 1) / BLK;

	u->blocks = 16384;
	u->block_size = BLK;
	memcpy(u->header, "EFI PART", 8);
	le32(u->header + 8, 0x00010000);
	le32(u->header + 12, 92);
	le64(u->header + 24, 1);
	le64(u->header + 32, u->blocks - 1);
	le64(u->header + 40, 2 + table_blocks);
	le64(u->header + 48, u->blocks - 2 - table_blocks);
	u->header[56] = lun + 1;
	le64(u->header + 72, 2);
	le32(u->header + 80, count);
	le32(u->header + 84, size);
	part(u, 0, name, 1024, 2047);
	return u;
}
static void start(void) { boot_args = "ufs_native=1 ufs_workers=0 ufs_write=1"; hakios_ufs_init(); }

static void
cross_lun(void)
{
	uint8_t data[101];
	uint64_t bytes = 0;
	size_t done = 0;

	gpt(0, "boot", 32, 128);
	gpt(4, "modem", 32, 128);
	gpt(7, "bluetooth", 32, 128);
	start();
	CHECK(ufs_ready && ufs_page == NULL && ufs_parts == 3 && ufs_native_luns == 3 && lun_mask == 0x91, "noncontiguous ordinary LUN inventory: %s", log_text);
	for (unsigned i = 0; i < 8; i++) { CHECK(units[i].capacities == 1, "probe all eight, no early end at absent LUN %u", i); }
	CHECK(proof_count == 1 && switch_in_count == 1 && switch_out_count == 0, "existing handoff proof retained");
	CHECK(hakios_ufs_read_partition("modem", 123, data, sizeof(data), &bytes) == 0 && bytes == 1024 * BLK, "named cross-LUN firmware read");
	CHECK(last_lun == 4 && last_offset == 1024 * BLK + 123 && last_length == sizeof(data), "LUN and byte offset, not inventory ordinal");
	for (unsigned i = 0; i < sizeof(data); i++) { CHECK(data[i] == byte_at(4, 1024 * BLK + 123 + i), "modem byte %u", i); }
	CHECK(fake_dev_pread("rufs_bluetooth", data, sizeof(data), 9, &done) == 0 && done == sizeof(data) && last_lun == 7, "devfs uses its partition's LUN");
	CHECK(hakios_ufs_read_partition("modem", UINT64_MAX, data, 2, NULL) == EINVAL, "overflow refused");
	CHECK(hakios_ufs_read_partition("modem", bytes - 1, data, 2, NULL) == EINVAL, "past-end refused");
	CHECK(hakios_ufs_read_partition(NULL, 0, data, 1, NULL) == EINVAL &&
	    hakios_ufs_read_partition("modem", 0, NULL, 1, NULL) == EINVAL, "invalid named-read inputs");
	CHECK(hakios_ufs_read_partition("", 0, data, 1, NULL) == ENOENT &&
	    hakios_ufs_read_partition("123456789012345678901234567890123456", 0, data, 1, NULL) == ENOENT, "unrepresentable names refused");
	CHECK(fake_dev_open("rufs_modem", FWRITE) == EROFS && ufs_write_part == -1 && windows == 0, "discovery and ufs_write do not authorize firmware writes");
	units[4].read_error = EIO;
	CHECK(hakios_ufs_read_partition("modem", 0, data, 1, NULL) == EIO && ufs_native_fallbacks == 0, "no mailbox fallback in standalone");
	hakios_ufs_report("standalone test");      /* no null loader-page dereference */
	hakios_ufs_close();
	CHECK(hakios_ufs_read_partition("modem", 0, data, 1, NULL) == ENXIO, "close also stops standalone reads");
	unsigned before = units[7].reads;
	CHECK(fake_dev_pread("rufs_bluetooth", data, 1, 0, &done) == ENXIO &&
	    ufs_read_native(2, 0, data, 1) == ENXIO && units[7].reads == before,
	    "devfs and direct native reads also stop before reaching controller");
}

static void
slot_name(void)
{
	uint8_t data[8];

	gpt(4, "modem_a", 7, 128);
	start();
	CHECK(ufs_ready && lun_mask == 0x10 && hakios_ufs_read_partition("modem", 0, data, sizeof(data), NULL) == 0 && last_lun == 4, "slotted name resolves beyond absent LUNs");
}

static void
duplicate_names(void)
{
	uint8_t data[1];

	gpt(0, "modem", 32, 128);
	gpt(4, "modem", 32, 128);
	part(&units[4], 1, "unique", 2048, 3071);
	part(&units[4], 2, "modem_a", 3072, 4095);
	start();
	CHECK(ufs_ready && hakios_ufs_read_partition("modem", 0, data, 1, NULL) == ENOENT, "do not pick duplicate firmware by scan order");
	CHECK(fake_dev_open("rufs_modem", FREAD) == -1 && fake_dev_open("rufs_unique", FREAD) == 0, "no ambiguous devfs node");
}

static void
duplicate_slotted_names(void)
{
	uint8_t data[1];

	gpt(0, "modem_a", 32, 128);
	gpt(4, "modem_a", 32, 128);
	part(&units[4], 1, "modem_b", 2048, 3071);
	start();
	CHECK(ufs_ready && hakios_ufs_read_partition("modem", 0, data, 1, NULL) == ENOENT, "ambiguous _a does not fall through to _b");
}

static void
unsupported_geometry(void)
{
	for (uint8_t i = 0; i < 4; i++) { gpt(i, "bad", 32, 128); }
	units[0].block_size = 512;
	units[1].block_size = 0;
	units[2].blocks = 5;
	units[3].blocks = UINT64_C(0x100000000);
	gpt(4, "modem", 32, 128);
	start();
	CHECK(ufs_ready && ufs_parts == 1 && lun_mask == 0x10, "unsupported units skipped, later LUN still found");
	for (unsigned i = 0; i < 4; i++) { CHECK(units[i].reads == 0, "no GPT read with unsupported geometry %u", i); }
}

static void
malformed(void)
{
	struct unit *u = gpt(0, "boot", 32, 128);
	unsigned which = (unsigned)atoi(getenv("UFS_CASE"));
	bool fix_crc = true, table_read = false;

	gpt(4, "modem", 32, 128);              /* a broken LUN must not hide another unit's valid GPT */
	switch (which) {
	case 0: u->header[0] ^= 1; break;
	case 1: le32(u->header + 8, 0x20000); break;
	case 2: le32(u->header + 12, 91); break;
	case 3: le32(u->header + 12, BLK + 1); break;
	case 4: le32(u->header + 20, 1); break;
	case 5: u->header[16] ^= 1; fix_crc = false; break;
	case 6: le64(u->header + 24, 2); break;
	case 7: le64(u->header + 32, u->blocks); break;
	case 8: le64(u->header + 40, u->blocks); break;
	case 9: le64(u->header + 48, u->blocks - 1); break;
	case 10: le64(u->header + 72, 1); break;
	case 11: le64(u->header + 72, 3); break;
	case 12: le64(u->header + 72, UINT64_MAX); break;
	case 13: le64(u->header + 40, 2); break;
	case 14: le64(u->header + 48, u->blocks - 2); break;
	case 15: le32(u->header + 80, 0); break;
	case 16: le32(u->header + 80, 257); break;
	case 17: le32(u->header + 80, UINT32_MAX); break;
	case 18: le32(u->header + 84, 127); break;
	case 19: le32(u->header + 84, 129); break;
	case 20: le32(u->header + 84, 8192); break;
	case 21: le32(u->header + 84, UINT32_MAX); break;
	case 22: u->entries[16] ^= 1; table_read = true; break;
	case 23: part(u, 0, "boot", 1024, 1023); table_read = true; break;
	case 24: part(u, 0, "boot", 1, 1023); table_read = true; break;
	case 25: part(u, 0, "boot", 1024, u->blocks - 1); table_read = true; break;
	case 26: part(u, 0, "boot", UINT64_MAX, UINT64_MAX); table_read = true; break;
	case 27: part(u, 1, "overlap", 2047, 3071); table_read = true; break;
	case 28: part(u, 1, "overlap", 1025, 1030); table_read = true; break;
	case 29: u->read_error = EIO; break;
	case 30: le64(u->header + 48, UINT64_MAX); break;
	case 31: u->table_error = EIO; table_read = true; break;
	default: CHECK(false, "invalid fixture %u", which); return;
	}
	if (fix_crc) { header_crc(u); }
	start();
	CHECK(ufs_ready && ufs_parts == 1 && lun_mask == 0x10 && ufs_entry("boot") == BLOCK_MAX_PARTS && ufs_lun[0] == 4,
	    "reject complete malformed LUN, not the later valid one (case %u): %s", which, log_text);
	CHECK(u->table_reads == (unsigned)table_read, "invalid header must be rejected before table IO, case %u", which);
}

static void
crc_padding(void)
{
	struct unit *u = gpt(4, "modem", 7, 128);

	memset(u->entries + 7 * 128, 0xa5, BLK - 7 * 128);
	memset(u->header + 92, 0x5a, BLK - 92);
	start();
	CHECK(ufs_ready && ufs_parts == 1, "CRC exactly header/table lengths, not rounded read padding: %s", log_text);
}

static void
large_entries(void)
{
	gpt(4, "modem", 256, 4096);
	start();
	CHECK(ufs_ready && ufs_parts == 1 && units[4].table_reads == 1, "largest supported table validated: %s", log_text);
}

static void
full_inventory(void)
{
	struct unit *u = gpt(0, "part0", 256, 128);

	for (unsigned i = 1; i < BLOCK_MAX_PARTS; i++) {
		char name[36];

		snprintf(name, sizeof(name), "part%u", i);
		part(u, i, name, 1024 + i, 1024 + i);
	}
	/* shrink the first partition too, so they do not overlap */
	part(u, 0, "part0", 1024, 1024);
	gpt(4, "modem", 32, 128);
	start();
	CHECK(!ufs_ready && ufs_parts == 0 && lun_mask == 0 && !list_in && switch_out_count == 1,
	    "incomplete inventory rejected globally, so omitted names cannot hide ambiguity: %s", log_text);
}

static void
allocation_failures(void)
{
	unsigned which = (unsigned)atoi(getenv("UFS_CASE"));

	gpt(0, "boot", 32, 128);
	gpt(4, "modem", 32, 128);
	fail_allocation = which + 1;
	start();
	if (which == 0) {
		CHECK(!ufs_ready && ufs_parts == 0 && lun_mask == 0 && !list_in && switch_out_count == 1, "header allocation failure fully unwinds");
	} else {
		CHECK(ufs_ready && ufs_parts == 1 && lun_mask == (which == 1 ? 0x10u : 1u), "failed table does not publish partial LUN; another valid unit remains");
	}
}

static void
controller_dies(void)
{
	gpt(0, "boot", 32, 128);
	gpt(4, "modem", 32, 128);
	dead_on_lun = 4;
	start();
	CHECK(!ufs_ready && ufs_parts == 0 && lun_mask == 0 && !list_in && switch_out_count == 1, "controller death does not publish earlier LUN or stale mappings");
	CHECK(units[5].capacities == 0 && ufs_lun[0] == 0xff && ufs_lun_offset[0] == 0, "stop after controller death, clear mapping");
}

static void
node_failure(void)
{
	gpt(4, "modem", 32, 128);
	fail_char_major = true;
	start();
	CHECK(!ufs_ready && ufs_parts == 0 && lun_mask == 0 && !list_in && switch_out_count == 1 && ufs_bmajor == -1,
	    "failed char-major registration unwinds standalone discovery");
	CHECK(bdevsw_add(-1, &ufs_bdevsw) == 8, "block major was returned, not leaked");
}

static void
unsafe_names(void)
{
	struct unit *u = gpt(4, "modem", 32, 128);

	part(u, 1, "../oops", 2048, 2050);
	part(u, 2, "oops", 2051, 2053);
	entry(u, 2)[57] = 1;                     /* UTF16 codepoint must not alias ASCII 'oops' */
	part(u, 3, "123456789012345678901234567890123456", 2054, 2056);
	part(u, 4, "", 2057, 2059);
	table_crc(u);
	start();
	CHECK(ufs_ready && ufs_parts == 1 && ufs_entry("modem") == 0, "unsafe, empty, unrepresentable names never aliased/truncated");
}

static void
long_names(void)
{
	static const char first[] = "1234567890123456789012345678901234a";
	static const char second[] = "1234567890123456789012345678901234b";
	struct unit *u = gpt(4, first, 32, 128);
	uint8_t data[1];
	size_t done = 0;

	part(u, 1, second, 2048, 2050);
	start();
	CHECK(ufs_ready && ufs_parts == 2 && ufs_entry(first) == 0 && ufs_entry(second) == 1, "35-character names remain distinct");
	CHECK(fake_disk_open("ufs_1234567890123456789012345678901234a", FREAD) == 0 &&
	    fake_disk_open("ufs_1234567890123456789012345678901234b", FREAD) == 0, "block node names keep their last character");
	CHECK(fake_dev_pread("rufs_1234567890123456789012345678901234a", data, 1, 0, &done) == 0 &&
	    done == 1 && last_offset == 1024 * BLK, "first raw node, no truncation");
	CHECK(fake_dev_pread("rufs_1234567890123456789012345678901234b", data, 1, 0, &done) == 0 &&
	    done == 1 && last_offset == 2048 * BLK, "second raw node, no aliasing");
}

static void
no_gpt(void)
{
	units[0].blocks = 16384;
	units[0].block_size = BLK;
	start();
	CHECK(!ufs_ready && !ufs_native_on && ufs_parts == 0 && lun_mask == 0 && switch_out_count == 1 && !list_in, "failed discovery leaves no devices/mappings and puts list out");
}

static void
probe_only(void)
{
	gpt(4, "modem", 32, 128);
	boot_args = "ufs_native=2 ufs_workers=0";
	hakios_ufs_init();
	CHECK(only_probe && !ufs_ready && switch_in_count == 0 && units[4].capacities == 0, "mode 2 only probes");
}

static void
dry_run(void)
{
	gpt(4, "modem", 32, 128);
	boot_args = "ufs_native=3 ufs_workers=0";
	hakios_ufs_init();
	CHECK(!only_probe && !ufs_ready && switch_in_count == 1 && switch_out_count == 1 && proof_count == 0 && units[4].capacities == 0,
	    "mode 3 switches list without commands/proof/discovery");
}

static void
oops_on_other_lun(void)
{
	gpt(4, "oops", 32, 128);
	boot_args = "ufs_native=1 ufs_workers=0 ufs_oops_log=1";
	hakios_ufs_init();
	CHECK(ufs_ready && windows == 1 && write_lun == 4 && write_first == 1024 && write_end == 2048 && thread_count == 1,
	    "oops uses actual LUN, and only the named partition's window");
	ufs_start_oops_log();
	CHECK(windows == 1 && thread_count == 1, "logger/window not started twice");
}

static void
oops_poco(void)
{
	unsigned which = (unsigned)atoi(getenv("UFS_CASE"));
	uint8_t lun = which == 7 ? 4 : 0;
	struct unit *u = gpt(lun, "oops", 32, 128);
	test_board.name = "beryllium";
	test_board.soc = "sdm845";
	u->blocks = 30038016;
	le64(u->header + 32, u->blocks - 1);
	le64(u->header + 48, u->blocks - 3);
	memset(u->header + 56, 0x55, 16);
	part(u, 0, "boot", 1024, 2047);
	part(u, 10, "oops", 4096, 8191);
	memset(entry(u, 10), 0x66, 32);
	table_crc(u);
	uint8_t *e = entry(u, 10);
	switch (which) {
	case 1: u->header[56] ^= 1; break;
	case 2: e[0] ^= 1; break;
	case 3: e[16] ^= 1; break;
	case 4: e[48] = 1; break;
	case 5: le64(e + 32, 4097); break;
	case 6: le64(e + 40, 8190); break;
	case 8: test_board.soc = "other"; break;
	case 9: gpt(4, "oops", 32, 128); break;
	case 10: refuse_oops = true; break;
	case 11: test_board.name = NULL; break;
	case 12: u->blocks++; le64(u->header + 32, u->blocks - 1); break;
	}
	if (which) table_crc(u); /* test identity even with valid CRCs */
	boot_args = "ufs_native=1 ufs_workers=0 ufs_write=0 ufs_oops_log=1";
	hakios_ufs_init();
	CHECK(ufs_ready && (lun_mask & (1u << lun)), "GPT discovery still valid: %s", log_text);
	CHECK(!windows && !thread_count && ufs_write_part == -1,
	    "unconfigured public POCO logger must refuse: %s", log_text);
}

static void
duplicate_oops(void)
{
	gpt(0, "oops", 32, 128);
	gpt(4, "oops", 32, 128);
	boot_args = "ufs_native=1 ufs_workers=0 ufs_oops_log=1";
	hakios_ufs_init();
	CHECK(ufs_ready && windows == 0 && thread_count == 0, "ambiguous oops never authorizes a write");
}

static void
firmware_isolation(void)
{
	gpt(4, "modem", 32, 128);
	boot_args = "firmware_probe=1 ufs_shared_pa=0x12345000 ufs_native=3 ufs_write=1 ufs_workers=16 ufs_bench=1 "
	    "ufs_check=1 ufs_native_check=1 ufs_native_bench=1 ufs_var_native=1";
	hakios_ufs_init();
	CHECK(ufs_ready && ufs_page == NULL && ufs_parts == 1 && lun_mask == 0x10 && proof_count == 1,
	    "probe ignores loader inventory/stale dry-run and uses capacity/GPT standalone discovery");
	CHECK(windows == 0 && writes == 0 && thread_count == 0 && !ufs_workers_on && ufs_write_part == -1,
	    "stale write, worker and stress args cannot expand diagnostic");
}

static void
firmware_oops(void)
{
	gpt(0, "oops", 32, 128);
	gpt(4, "modem", 32, 128);
	boot_args = "firmware_probe=1 ufs_shared_pa=0x12345000 ufs_native=0 ufs_write=1 ufs_workers=16 ufs_oops_log=1";
	hakios_ufs_init();
	CHECK(ufs_ready && windows == 1 && write_lun == 0 && write_first == 1024 && write_end == 2048 &&
	    thread_count == 1 && !ufs_workers_on && ufs_write_part == -1, "explicit logger is the only write window/thread");
}

static void
firmware_invalid_mode(void)
{
	boot_args = "firmware_probe=-1 ufs_shared_pa=0x12345000 ufs_native=1 ufs_write=1 ufs_oops_log=1";
	hakios_ufs_init();
	CHECK(probe_count == 0 && windows == 0 && !ufs_ready, "invalid nonzero mode cannot initialize storage");
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); unsigned cases; } tests[] = {
		{ "cross_lun", cross_lun, 1 }, { "slot_name", slot_name, 1 }, { "duplicate_names", duplicate_names, 1 },
		{ "duplicate_slotted_names", duplicate_slotted_names, 1 },
		{ "unsupported_geometry", unsupported_geometry, 1 }, { "malformed", malformed, 32 },
		{ "crc_padding", crc_padding, 1 }, { "large_entries", large_entries, 1 }, { "full_inventory", full_inventory, 1 },
		{ "unsafe_names", unsafe_names, 1 }, { "long_names", long_names, 1 },
		{ "no_gpt", no_gpt, 1 }, { "probe_only", probe_only, 1 }, { "dry_run", dry_run, 1 },
		{ "allocation_failures", allocation_failures, 3 }, { "controller_dies", controller_dies, 1 }, { "node_failure", node_failure, 1 },
		{ "oops_on_other_lun", oops_on_other_lun, 1 }, { "duplicate_oops", duplicate_oops, 1 },
		{ "oops_poco", oops_poco, 13 },
		{ "firmware_isolation", firmware_isolation, 1 }, { "firmware_oops", firmware_oops, 1 },
		{ "firmware_invalid_mode", firmware_invalid_mode, 1 },
	};

	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
			for (unsigned c = 0; c < tests[i].cases; c++) {
				if (tests[i].cases == 1) { printf("%s\n", tests[i].name); }
				else { printf("%s:%u\n", tests[i].name, c); }
			}
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
		size_t n = strlen(tests[i].name);

		if (strncmp(argv[1], tests[i].name, n) == 0 && (argv[1][n] == 0 || argv[1][n] == ':')) {
			if (argv[1][n] == ':') { setenv("UFS_CASE", argv[1] + n + 1, 1); }
			tests[i].run();
			CHECK(invalid_reads == 0 && writes == 0, "no out-of-geometry reads, no storage writes");
			for (unsigned a = 0; a < allocations && a < 32; a++) { CHECK(allocated[a].ptr == NULL, "discovery allocation %u freed", a); }
			fprintf(stderr, "%-30s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	return 2;
}
