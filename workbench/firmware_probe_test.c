/* Actual storage-only probe over an in-memory FAT16 partition, with deterministic time and allocations. */
#include "fakekernel.h"
#include "firmware_fixture.h"

static unsigned allocations, frees, mapping_calls, queries;
static bool fail_alloc;
static int mapping_error;
static uint64_t now, advance_per_read;
static void *scratch;
static size_t scratch_size;
static int failures;
extern char log_text[];
#define CHECK(c, ...) do { if (!(c)) { failures++; fprintf(stderr, "FAIL %d: ", __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static void *probe_alloc(size_t size) {
	allocations++;
	if (fail_alloc) { return NULL; }
	CHECK(scratch == NULL, "one bounded scratch allocation");
	scratch_size = size;
	return scratch = calloc(1, size);
}
static void probe_free(void *p, size_t size) {
	CHECK(p != NULL && p == scratch && size == scratch_size, "exact allocation freed once");
	scratch = NULL;
	frees++;
	free(p);
}
static uint64_t probe_time(void) { return now; }

#undef kalloc_data
#undef kfree_data
#define kalloc_data(size, flags) probe_alloc(size)
#define kfree_data(ptr, size) probe_free(ptr, size)
#define mach_absolute_time probe_time
#define KERNEL 1
#include "board/firmware_probe.c"
#undef mach_absolute_time

int
hakios_ufs_read_partition(const char *name, uint64_t off, uint8_t *dst, uint64_t len, uint64_t *bytes)
{
	CHECK(name != NULL && strcmp(name, "modem") == 0, "only named modem reads; no fallback interface linked");
	mapping_calls++;
	if (mapping_error) { return mapping_error; }
	if (bytes != NULL) { *bytes = FIX_BYTES; }
	if (len == 0) { queries++; return 0; }
	now += advance_per_read;
	return disk_read(NULL, off, dst, len);
}

static void
valid(void)
{
	hakios_firmware_probe();
	CHECK(logged("7 files found / 7 read"), "all fixture files inspected: %s", log_text);
	CHECK(logged("ELF32 table 3 segments, metadata layout consistent"), "bounded table consumer: %s", log_text);
	CHECK(logged("file 8192 bytes, read 512 (prefix only)") && logged("not authentication"), "512-byte prefix/hash evidence labelled");
	CHECK(!logged("read 4096 (prefix only)"), "non-MDT files never use a whole-sector prefix");
	CHECK(allocations == 1 && frees == 1 && queries == 1 && scratch_size == sizeof(struct firmware_probe), "single scratch freed");
	CHECK(disk_reads <= FWPROBE_MAX_READS && disk_bytes <= FWPROBE_MAX_BYTES, "within read budgets");
}
static void
missing(void)
{
	mapping_error = ENOENT;
	hakios_firmware_probe();
	CHECK(mapping_calls == 1 && disk_reads == 0 && allocations == 0 && logged("mapping unavailable"), "missing mapping stops before allocation/I/O");
}
static void
allocation_failure(void)
{
	fail_alloc = true;
	hakios_firmware_probe();
	CHECK(allocations == 1 && frees == 0 && disk_reads == 0 && logged("scratch allocation failed"), "scratch refusal stops");
}
static void
mount_failure(void)
{
	disk[13] = 0;
	hakios_firmware_probe();
	CHECK(allocations == frees && frees == 1 && disk_reads == 1 && logged("FAT16 mount refused"), "bad geometry stops and frees");
}
static void
read_failure(void)
{
	disk_fail_at = 5;                         /* first MDT data after boot/FAT/root/image */
	hakios_firmware_probe();
	CHECK(disk_reads == 5 && disk_bytes == 4 * FIX_SECTOR + FIX_MDT, "failed data read charged");
	CHECK(logged("read refused") && logged("0 read;") && allocations == frees, "failed read stops and frees: %s", log_text);
}
static void
deadline(void)
{
	advance_per_read = 8 * 1000000000ULL;
	hakios_firmware_probe();
	CHECK(disk_reads == 2 && now == 16 * 1000000000ULL, "deadline tested between synchronous requests, cannot cancel one");
	CHECK(logged("lookup refused") && allocations == frees, "deadline stops and frees");
}
static void
short_mdts(void)
{
	static const uint32_t sizes[] = { 1, 4, 51, 52, 147, 148 };
	for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
		put32(cluster(2) + 28, sizes[i]);
		put32(cluster(2) + 32 + 28, sizes[i]);
		hakios_firmware_probe();
	}
	CHECK(logged("ELF32 table 0 segments") && logged("metadata layout not accepted"), "short metadata safely reported");
	CHECK(allocations == frees && allocations == sizeof(sizes) / sizeof(sizes[0]), "each short-header run frees scratch");
}
static void
oversized_mdt(void)
{
	put32(cluster(2) + 28, FWPROBE_MAX_FILE + 1);
	hakios_firmware_probe();
	CHECK(logged("not a nonempty bounded file (65537 bytes") && logged("7 files found / 6 read"), "oversize MDT skipped, never slurped");
	CHECK(allocations == frees, "scratch freed");
}
static void
duplicate(void)
{
	memcpy(cluster(2) + 224, cluster(2), 32);
	hakios_firmware_probe();
	CHECK(logged("lookup refused") && logged("0 files found / 0 read") && allocations == frees, "ambiguous short name stops");
}
static void
malformed_metadata(void)
{
	put32(cluster(3) + 52 + 16, 1); /* header segment may not underdescribe checked table */
	put32(cluster(4) + 52 + 64 + 24, 2u << 24); /* duplicate hash segment */
	hakios_firmware_probe();
	CHECK(logged("ELF32 table 3 segments, metadata layout not accepted") && !logged("metadata layout consistent"),
	    "whole-file reads are not treated as metadata validity");
	CHECK(logged("7 files found / 7 read") && allocations == frees, "structural refusal is reported without loading or leaking");
}
static void
limits(void)
{
	struct firmware_probe *p = calloc(1, sizeof(*p));
	uint8_t b[16];
	CHECK(p != NULL, "test context allocated");
	if (p == NULL) { return; }
	p->partition_bytes = FIX_BYTES;
	p->reads = FWPROBE_MAX_READS - 1;
	CHECK(firmware_probe_read(p, 0, b, 1) == 0 && p->reads == FWPROBE_MAX_READS, "last permitted read");
	CHECK(firmware_probe_read(p, 0, b, 1) == ETIMEDOUT && disk_reads == 1, "read limit before underlying request");
	p->reads = 0; p->bytes = FWPROBE_MAX_BYTES - sizeof(b);
	CHECK(firmware_probe_read(p, 0, b, sizeof(b)) == 0 && p->bytes == FWPROBE_MAX_BYTES, "exact byte cap permitted");
	CHECK(firmware_probe_read(p, 0, b, 1) == ETIMEDOUT && disk_reads == 2, "byte cap enforced before I/O");
	p->bytes = 0;
	CHECK(firmware_probe_read(p, UINT64_MAX, b, 2) == EINVAL &&
	    firmware_probe_read(p, FIX_BYTES - 1, b, 2) == EINVAL && disk_reads == 2, "overflow/past mapping before I/O");
	now = FWPROBE_SECONDS * 1000000000ULL - 1;
	CHECK(firmware_probe_read(p, 0, b, 1) == 0, "before exact deadline");
	now++;
	CHECK(firmware_probe_read(p, 0, b, 1) == ETIMEDOUT && disk_reads == 3, "exact deadline enforced");
	now = 0; disk_fail_at = disk_reads + 1;
	unsigned reads = p->reads; uint64_t bytes = p->bytes;
	CHECK(firmware_probe_read(p, 0, b, sizeof(b)) == EIO && p->reads == reads + 1 && p->bytes == bytes + sizeof(b), "failed requests charged");
	free(p);
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } cases[] = {
		{ "valid", valid }, { "missing", missing }, { "allocation_failure", allocation_failure },
		{ "mount_failure", mount_failure }, { "read_failure", read_failure }, { "deadline", deadline },
		{ "short_mdts", short_mdts }, { "oversized_mdt", oversized_mdt }, { "duplicate", duplicate }, { "limits", limits },
		{ "malformed_metadata", malformed_metadata },
	};
	if (argc == 1) {
		for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) { puts(cases[i].name); }
		return 0;
	}
	fixture();
	bool ran = false;
	for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		if (strcmp(argv[1], cases[i].name) == 0) { cases[i].run(); ran = true; }
	}
	CHECK(scratch == NULL && disk_invalid == 0, "no live scratch or out-of-bounds backing I/O");
	free(disk);
	fprintf(stderr, "%-28s %s\n", argv[1], failures || !ran ? "FAILED" : "ok");
	return !ran ? 2 : failures ? 1 : 0;
}
