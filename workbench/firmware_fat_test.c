/* The actual FAT16 reader with valid, malformed and cyclic media; no remoteproc interface linked. */
#include "fakekernel.h"
#include "firmware_fixture.h"

static struct fwfat fs;
static int failures;
#define CHECK(c, ...) do { if (!(c)) { failures++; fprintf(stderr, "FAIL %d: ", __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)
static void mount_ok(void) { CHECK(fwfat_mount(&fs, disk_read, NULL, FIX_BYTES) == 0, "valid mount"); }

static void
valid(void)
{
	struct fwfat_file f;
	uint8_t b[8192];
	mount_ok();
	CHECK(fwfat_lookup(&fs, "IMAGE/MBA.MBN", &f) == 0 && f.size == sizeof(b), "case insensitive short names");
	CHECK(fwfat_file_read(&fs, &f, 0, b, sizeof(b)) == 0 && b[0] == 5 && b[4096] == 6, "whole chain");
	CHECK(fwfat_file_read(&fs, &f, 4091, b, 16) == 0 && b[4] == 5 && b[5] == 6, "unaligned cross cluster");
	CHECK(fwfat_file_read(&fs, &f, f.size, NULL, 0) == 0, "EOF empty");
	CHECK(fwfat_file_read(&fs, &f, UINT64_MAX, b, 2) == EINVAL, "overflowing off");
	CHECK(fwfat_file_read(&fs, &f, 1, b, UINT64_MAX) == EINVAL, "overflowing len");
	CHECK(fwfat_lookup(&fs, "image/missing.bin", &f) == ENOENT && f.size == 0, "not found clears output");
}
static void
strict_names(void)
{
	static const char *bad[] = { "", "/image", "image/", "image//adsp.mdt", "image/adsp.mdt1", "image/longer123.mdt", "image/..", "image/.", "image/adsp.", "image/a?sp.mdt", "image/a b.mdt" };
	struct fwfat_file f;
	mount_ok();
	for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		CHECK(fwfat_lookup(&fs, bad[i], &f) == EINVAL, "lossy path refused: %s", bad[i]);
	}
}
static void
duplicate(void)
{
	struct fwfat_file f;
	memcpy(cluster(2) + 224, cluster(2), 32);
	mount_ok();
	CHECK(fwfat_lookup(&fs, "image/adsp.mdt", &f) == EIO && f.size == 0, "duplicate not first-wins");
}
static void
cycle(void)
{
	struct fwfat_file f;
	uint8_t b[12288];
	link_cluster(6, 5);
	put32(cluster(2) + 64 + 28, sizeof(b));
	mount_ok();
	CHECK(fwfat_lookup(&fs, "image/mba.mbn", &f) == 0, "lookup");
	CHECK(fwfat_file_read(&fs, &f, 0, b, sizeof(b)) == EIO, "cycle fails before duplicate read");
	CHECK(fwfat_file_read(&fs, &f, 8192, b, 1) == EIO, "cycle while skipping");
}
static void
bad_links(void)
{
	static const uint16_t bad[] = { 0, 1, 0xfff0, 0xfff7, FIX_CLUSTERS + 2, 5 };
	struct fwfat_file f;
	uint8_t b[8192];
	for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		link_cluster(6, bad[i]);
		mount_ok();
		CHECK(fwfat_lookup(&fs, "image/mba.mbn", &f) == 0, "lookup");
		CHECK(fwfat_file_read(&fs, &f, 0, b, sizeof(b)) == EIO, "EOF needs true end marker (%x)", bad[i]);
		CHECK(fwfat_file_read(&fs, &f, 0, b, 1) == 0, "prefix only does not claim suffix validated");
	}
}
static void
directory_cycle(void)
{
	struct fwfat_file f;
	memset(cluster(2) + 224, 0xe5, FIX_SECTOR - 224);
	link_cluster(2, 2);
	mount_ok();
	CHECK(fwfat_lookup(&fs, "image/adsp.mdt", &f) == EIO, "must finish scan, cycle refused even after found");
}
static void
root_limit(void)
{
	struct fwfat_file f;
	put16(disk + 17, 1);
	entry83(disk + 11 * FIX_SECTOR + 32, "outside", 3, 1, false);
	mount_ok();
	CHECK(fwfat_lookup(&fs, "outside", &f) == ENOENT, "root entry limit respected in padded sector");
}
static void
file_validation(void)
{
	struct fwfat_file f;
	uint8_t *e = cluster(2);
	mount_ok();
	put16(e + 20, 1);
	CHECK(fwfat_lookup(&fs, "image/adsp.mdt", &f) == EIO, "FAT32 high cluster refused");
	put16(e + 20, 0); put16(e + 26, 0);
	CHECK(fwfat_lookup(&fs, "image/adsp.mdt", &f) == EIO, "nonempty zero cluster refused");
	put32(e + 28, 0);
	CHECK(fwfat_lookup(&fs, "image/adsp.mdt", &f) == 0 && fwfat_file_read(&fs, &f, 0, NULL, 0) == 0, "empty file");
}
static void
read_failure(void)
{
	struct fwfat_file f;
	disk_fail_at = 2;
	CHECK(fwfat_mount(&fs, disk_read, NULL, FIX_BYTES) == EIO && !fs.ok, "FAT read failure leaves unmounted");
	disk_fail_at = 0;
	mount_ok();
	disk_fail_at = disk_reads + 1;
	CHECK(fwfat_lookup(&fs, "image/adsp.mdt", &f) == EIO, "directory I/O failure propagates");
}
static void
malformed(unsigned n)
{
	switch (n) {
	case 0: disk[510] = 0; break;
	case 1: put16(disk + 11, 512); break;
	case 2: disk[13] = 0; break;
	case 3: disk[13] = 3; break;
	case 4: put16(disk + 14, 0); break;
	case 5: disk[16] = 0; break;
	case 6: disk[16] = 3; break;
	case 7: put16(disk + 17, 0); break;
	case 8: put16(disk + 22, 0); break;
	case 9: put32(disk + 32, 100); break;
	case 10: put16(disk + 19, 0); break;
	case 11: put16(disk + 19, 8); break;
	case 12: put16(disk + 19, 4000); break;
	case 13: put16(disk + 19, 65535); break;
	case 14: put16(disk + 22, 1); break;
	case 15: disk[21] = 0; break;
	case 16: link_cluster(0, 0); break;
	case 17: link_cluster(1, 0); break;
	default: abort();
	}
	CHECK(fwfat_mount(&fs, disk_read, NULL, FIX_BYTES) != 0 && !fs.ok, "malformed %u rejected", n);
}
int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } cases[] = {
		{ "valid", valid }, { "strict_names", strict_names }, { "duplicate", duplicate }, { "cycle", cycle },
		{ "bad_links", bad_links }, { "directory_cycle", directory_cycle }, { "root_limit", root_limit },
		{ "file_validation", file_validation }, { "read_failure", read_failure },
	};
	if (argc == 1) {
		for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) { puts(cases[i].name); }
		for (unsigned i = 0; i < 18; i++) { printf("malformed:%u\n", i); }
		return 0;
	}
	fixture();
	bool ran = false;
	if (strncmp(argv[1], "malformed:", 10) == 0) { malformed((unsigned)atoi(argv[1] + 10)); ran = true; }
	for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		if (strcmp(argv[1], cases[i].name) == 0) { cases[i].run(); ran = true; }
	}
	CHECK(disk_invalid == 0, "no out-of-bounds backing read");
	free(disk);
	fprintf(stderr, "%-28s %s\n", argv[1], failures || !ran ? "FAILED" : "ok");
	return !ran ? 2 : failures ? 1 : 0;
}
