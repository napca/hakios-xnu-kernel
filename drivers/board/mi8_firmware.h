/*
 * Imported remoteproc's read-only file interface, kept separate so the actual reader is host-tested.
 * Its historical small-image fallback remains here only; firmware_probe.c never calls this interface.
 * A single lock covers mount/cache/traversal scratch, including parallel audio and modem readers.
 */
#ifndef HAKIOS_MI8_FIRMWARE_H
#define HAKIOS_MI8_FIRMWARE_H

#include <kern/kalloc.h>
#include <kern/locks.h>
#include "firmware_fat.h"

extern int redwood_ufs_read_named(const char *name, uint64_t offset, void *dst, uint64_t len);
extern int redwood_ufs_size_named(const char *name, uint64_t *size);
extern const uint8_t *hakios_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);

static struct fwfat fs;
static LCK_GRP_DECLARE(mi8_firmware_group, "mi8-firmware");
static LCK_MTX_DECLARE(mi8_firmware_lock, &mi8_firmware_group);

struct fs_file {
	uint32_t first, size;
	bool dir;
	const uint8_t *img_data;
};

static int
fs_read_partition(void *cookie __unused, uint64_t off, void *dst, uint64_t len)
{
	return redwood_ufs_read_named("modem", off, dst, len);
}

/* Caller holds mi8_firmware_lock; failed attempts own no allocation and leave ok false. */
static bool
fs_mount_locked(void)
{
	uint64_t bytes = 0;
	int error;

	if (fs.ok) {
		return true;
	}
	if ((error = redwood_ufs_size_named("modem", &bytes)) == 0) {
		error = fwfat_mount(&fs, fs_read_partition, NULL, bytes);
	}
	if (error != 0) {
		say("mi8rp: fs: modem FAT16 unavailable or invalid (%d)\n", error);
		return false;
	}
	say("mi8rp: fs: modem FAT16 validated, %u clusters of %u bytes, %llu volume bytes\n",
	    fs.clusters, fs.cluster_bytes, (unsigned long long)fs.volume_bytes);
	return true;
}

static bool
fs_mount(void)
{
	bool ok;

	lck_mtx_lock(&mi8_firmware_lock);
	ok = fs_mount_locked();
	lck_mtx_unlock(&mi8_firmware_lock);
	return ok;
}

static void
fs_file_from_fat(struct fs_file *out, const struct fwfat_file *f)
{
	/* All fields, especially img_data: no uninitialized pointer from a stack directory result. */
	bzero(out, sizeof(*out));
	out->first = f->first;
	out->size = f->size;
	out->dir = f->dir;
}

static bool
fs_dir_find(uint32_t dir, const char *name, struct fs_file *out, void (*each)(const uint8_t *))
{
	struct fwfat_file f;
	int error = EINVAL;

	if (out != NULL) {
		bzero(out, sizeof(*out));
	}
	/* each sees temporary directory scratch under this lock: it must neither retain the
	 * pointer nor re-enter the fs_* interface. A failed scan may already have called each. */
	lck_mtx_lock(&mi8_firmware_lock);
	if (fs_mount_locked() && (name == NULL || out != NULL)) {
		error = fwfat_scan(&fs, dir, name, &f, each);
		if (error == 0 && name != NULL) {
			fs_file_from_fat(out, &f);
		}
	}
	lck_mtx_unlock(&mi8_firmware_lock);
	return error == 0;
}

static bool
fs_lookup(const char *path, struct fs_file *out)
{
	struct fwfat_file f;
	bool mounted;
	int error = EINVAL;

	if (path == NULL || out == NULL) {
		return false;
	}
	bzero(out, sizeof(*out));
	lck_mtx_lock(&mi8_firmware_lock);
	mounted = fs_mount_locked();
	if (mounted) {
		error = fwfat_lookup(&fs, path, &f);
		if (error == 0) {
			fs_file_from_fat(out, &f);
		}
	}
	lck_mtx_unlock(&mi8_firmware_lock);
	if (!mounted) {
		const char *name = strncmp(path, "image/", 6) == 0 ? path + 6 : path;
		uint64_t size = 0;
		const uint8_t *p = hakios_image_file("fw", name, &size, NULL);

		if (p != NULL && size > 0 && size <= UINT32_MAX) {
			out->size = (uint32_t)size;
			out->img_data = p;
			return true;
		}
	}
	return error == 0;
}

static int
fs_file_read(const struct fs_file *f, uint64_t off, void *dst, uint64_t len)
{
	int error;

	if (f == NULL || f->dir || off > f->size || len > f->size - off || (len != 0 && dst == NULL)) {
		return EINVAL;
	}
	/* Image fallback precedes any use of FAT geometry, including division by cluster_bytes. */
	if (f->img_data != NULL) {
		if (len != 0) {
			memcpy(dst, f->img_data + off, (size_t)len);
		}
		return 0;
	}
	struct fwfat_file file = { .first = f->first, .size = f->size, .dir = f->dir };
	lck_mtx_lock(&mi8_firmware_lock);
	error = fwfat_file_read(&fs, &file, off, dst, len);
	lck_mtx_unlock(&mi8_firmware_lock);
	return error;
}

static uint8_t *
fs_slurp_limit(const char *path, uint32_t *size, uint32_t largest)
{
	struct fs_file f;
	uint8_t *data;

	if (size == NULL) {
		return NULL;
	}
	*size = 0;
	if (!fs_lookup(path, &f) || f.dir || f.size == 0 || f.size > largest || f.size > (16u << 20)) {
		return NULL;
	}
	data = kalloc_data(f.size, Z_WAITOK);
	if (data == NULL) {
		return NULL;
	}
	if (fs_file_read(&f, 0, data, f.size) != 0) {
		kfree_data(data, f.size);
		return NULL;
	}
	*size = f.size;
	return data;
}

static uint8_t *
fs_slurp(const char *path, uint32_t *size)
{
	return fs_slurp_limit(path, size, 16u << 20);
}

#endif /* HAKIOS_MI8_FIRMWARE_H */
