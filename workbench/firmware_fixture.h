/* Host-only FAT16 volume. Every I/O is checked against its backing allocation, no hardware/files. */
#ifndef FIRMWARE_FIXTURE_H
#define FIRMWARE_FIXTURE_H

#include "board/firmware_fat.h"

#define FIX_SECTOR 4096u
#define FIX_CLUSTERS 8192u
#define FIX_DATA (12u * FIX_SECTOR)
#define FIX_BYTES (FIX_DATA + FIX_CLUSTERS * FIX_SECTOR)
#define FIX_MDT (52u + 3u * 32u + 32u)
static uint8_t *disk;
static unsigned disk_reads, disk_invalid, disk_fail_at;
static uint64_t disk_bytes;

static inline void put16(uint8_t *p, uint32_t n) { p[0] = (uint8_t)n; p[1] = (uint8_t)(n >> 8); }
static inline void put32(uint8_t *p, uint32_t n) { put16(p, n); put16(p + 2, n >> 16); }
static inline uint8_t *cluster(uint32_t n) { return disk + FIX_DATA + (n - 2) * FIX_SECTOR; }
static inline void link_cluster(uint32_t n, uint32_t next) { put16(disk + FIX_SECTOR + 2 * n, next); }
static inline void
entry83(uint8_t *e, const char *name, uint32_t first, uint32_t size, bool dir)
{
	bzero(e, 32);
	if (!fwfat_name(name, e)) { abort(); }
	e[11] = dir ? 0x10 : 0x20;
	put16(e + 26, first);
	put32(e + 28, size);
}
static inline void
elf_file(uint8_t *p)
{
	bzero(p, FIX_MDT);
	memcpy(p, "\177ELF\1\1\1", 7);
	put32(p + 28, 52);
	put16(p + 42, 32);
	put16(p + 44, 3);
	put32(p + 52 + 16, 52 + 3 * 32);           /* phdr 0 describes the header/table, not PT_LOAD */
	put32(p + 52 + 32 + 4, 0x1000);          /* hash offset in unsplit ELF, not this packed .mdt */
	put32(p + 52 + 32 + 16, 32);
	put32(p + 52 + 32 + 24, 2u << 24);
}
static inline void
fixture(void)
{
	disk = calloc(1, FIX_BYTES);
	if (disk == NULL) { abort(); }
	put16(disk + 11, FIX_SECTOR);
	disk[13] = 1;
	put16(disk + 14, 1);
	disk[16] = 2;
	put16(disk + 17, 128);
	put16(disk + 19, FIX_BYTES / FIX_SECTOR);
	disk[21] = 0xf8;
	put16(disk + 22, 5);
	disk[510] = 0x55; disk[511] = 0xaa;
	link_cluster(0, 0xfff8); link_cluster(1, 0xffff);
	for (unsigned c = 2; c <= 10; c++) {
		link_cluster(c, 0xffff);
		memset(cluster(c), c, FIX_SECTOR);
	}
	link_cluster(5, 6);
	bzero(cluster(2), FIX_SECTOR);
	entry83(disk + 11 * FIX_SECTOR, "image", 2, 0, true);
	entry83(cluster(2), "adsp.mdt", 3, FIX_MDT, false);
	entry83(cluster(2) + 32, "modem.mdt", 4, FIX_MDT, false);
	entry83(cluster(2) + 64, "mba.mbn", 5, 2 * FIX_SECTOR, false);
	entry83(cluster(2) + 96, "wlanmdsp.mbn", 7, FIX_SECTOR, false);
	entry83(cluster(2) + 128, "bdwlan.102", 8, 60, false);
	entry83(cluster(2) + 160, "bdwlan.104", 9, 60, false);
	entry83(cluster(2) + 192, "bdwlan.bin", 10, 60, false);
	elf_file(cluster(3)); elf_file(cluster(4));
	memcpy(disk + 6 * FIX_SECTOR, disk + FIX_SECTOR, 5 * FIX_SECTOR);
}
static inline int
disk_read(void *cookie __unused, uint64_t off, void *dst, uint64_t len)
{
	disk_reads++;
	disk_bytes += len;
	if (off > FIX_BYTES || len > FIX_BYTES - off || (len && dst == NULL)) {
		disk_invalid++;
		return EINVAL;
	}
	if (disk_fail_at && disk_reads == disk_fail_at) { return EIO; }
	memcpy(dst, disk + off, (size_t)len);
	return 0;
}
#endif
