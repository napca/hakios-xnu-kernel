/*
 * One bounded storage-only firmware inspection, selected before peripheral startup in drivers.c.
 * Reads validated named UFS partitions into ordinary kernel allocations, never remoteproc RAM.
 * No image fallback, PAS/SCM, MMIO, power votes, GLINK, LX or write-window API is reachable here.
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <libkern/libkern.h>
#include <sys/board/input.h>
#include <sys/errno.h>

#include "firmware_fat.h"
#include "log.h"
#include "mdt.h"

#define FWPROBE_MAX_READS 256u
#define FWPROBE_MAX_BYTES (2u << 20)
#define FWPROBE_MAX_FILE (64u << 10)
#define FWPROBE_PREFIX 512u
#define FWPROBE_SECONDS 15u

struct firmware_probe {
	struct fwfat fs;
	uint64_t partition_bytes, bytes, started;
	uint32_t reads;
	uint8_t data[FWPROBE_MAX_FILE];
};

void hakios_firmware_probe(void);

static int
firmware_probe_read(void *cookie, uint64_t off, void *dst, uint64_t len)
{
	struct firmware_probe *p = cookie;
	uint64_t ns;

	/* The deadline is checked before each synchronous request; it cannot cancel an in-flight UFS command. */
	absolutetime_to_nanoseconds(mach_absolute_time() - p->started, &ns);
	if (p->reads >= FWPROBE_MAX_READS || len > FWPROBE_MAX_BYTES - p->bytes || ns >= FWPROBE_SECONDS * 1000000000ULL) {
		return ETIMEDOUT;
	}
	if (off > p->partition_bytes || len > p->partition_bytes - off) {
		return EINVAL;
	}
	p->reads++;
	p->bytes += len;                       /* charge attempted, not just successful reads */
	return hakios_ufs_read_partition("modem", off, dst, len, NULL);
}

static uint32_t
firmware_probe_fnv(const uint8_t *data, uint32_t len)
{
	uint32_t hash = 2166136261u;

	for (uint32_t i = 0; i < len; i++) {
		hash = (hash ^ data[i]) * 16777619u;
	}
	return hash;
}

void
hakios_firmware_probe(void)
{
	static const struct { const char *path; bool mdt; } wanted[] = {
		{ "image/adsp.mdt", true }, { "image/modem.mdt", true }, { "image/mba.mbn", false },
		{ "image/wlanmdsp.mbn", false }, { "image/bdwlan.102", false }, { "image/bdwlan.104", false },
		{ "image/bdwlan.bin", false },
	};
	struct firmware_probe *p;
	uint64_t bytes = 0;
	unsigned found = 0, read = 0;
	int error;

	hakios_say("firmware-probe: storage-only; modem reads, no firmware fallback, no processor/RAM/power/write authorization\n");
	if ((error = hakios_ufs_read_partition("modem", 0, NULL, 0, &bytes)) != 0) {
		hakios_say("firmware-probe: modem mapping unavailable (%d); stops\n", error);
		return;
	}
	hakios_say("firmware-probe: mapped modem: %llu bytes; limits %u reads / %u bytes / %u s between requests\n",
	    (unsigned long long)bytes, FWPROBE_MAX_READS, FWPROBE_MAX_BYTES, FWPROBE_SECONDS);
	p = kalloc_data(sizeof(*p), Z_WAITOK | Z_ZERO);
	if (p == NULL) {
		hakios_say("firmware-probe: scratch allocation failed; stops\n");
		return;
	}
	p->partition_bytes = bytes;
	p->started = mach_absolute_time();
	if ((error = fwfat_mount(&p->fs, firmware_probe_read, p, bytes)) != 0) {
		hakios_say("firmware-probe: FAT16 mount refused (%d); stops\n", error);
		goto out;
	}
	hakios_say("firmware-probe: FAT16 validated: %u clusters of %u bytes, volume %llu bytes\n",
	    p->fs.clusters, p->fs.cluster_bytes, (unsigned long long)p->fs.volume_bytes);
	for (unsigned i = 0; i < sizeof(wanted) / sizeof(wanted[0]); i++) {
		struct fwfat_file f;
		uint32_t take;

		error = fwfat_lookup(&p->fs, wanted[i].path, &f);
		if (error == ENOENT) {
			hakios_say("firmware-probe: %s: not found\n", wanted[i].path);
			continue;
		}
		if (error != 0) {
			hakios_say("firmware-probe: %s: lookup refused (%d); stops\n", wanted[i].path, error);
			goto out;
		}
		found++;
		if (f.dir || f.size == 0 || (wanted[i].mdt && f.size > FWPROBE_MAX_FILE)) {
			hakios_say("firmware-probe: %s: not a nonempty bounded file (%u bytes, dir %u)\n", wanted[i].path, f.size, f.dir);
			continue;
		}
		take = wanted[i].mdt ? f.size : MIN(f.size, FWPROBE_PREFIX);
		if ((error = fwfat_file_read(&p->fs, &f, 0, p->data, take)) != 0) {
			hakios_say("firmware-probe: %s: read refused (%d); stops\n", wanted[i].path, error);
			goto out;
		}
		read++;
		hakios_say("firmware-probe: %s: file %u bytes, read %u (%s), fnv32 %08x (not authentication)\n",
		    wanted[i].path, f.size, take, take == f.size ? "whole" : "prefix only", firmware_probe_fnv(p->data, take));
		if (wanted[i].mdt) {
			uint32_t count = mdt_segment_count(p->data, take, 128, FWPROBE_MAX_FILE), hashes = 0;
			bool whole = count != 0 && mdt_split_metadata(p->data, count, take, &hashes);

			hakios_say("firmware-probe: %s: ELF32 table %u segments, metadata layout %s; reserved RAM NOT validated\n",
			    wanted[i].path, count, whole ? "consistent" : "not accepted");
		}
	}
out:
	hakios_say("firmware-probe: finished: %u files found / %u read; %u read calls, %llu bytes attempted; no firmware loaded or radio started\n",
	    found, read, p->reads, (unsigned long long)p->bytes);
	kfree_data(p, sizeof(*p));
}
