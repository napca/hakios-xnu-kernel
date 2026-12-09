/*
 * Small read-only FAT16 reader for the firmware partition. No mappings, writes, firmware fallback,
 * physical addresses or remote-processor calls. The caller supplies a bounded partition reader.
 * All scratch space belongs to the context (not the kernel stack); callers serialize a context.
 */
#ifndef HAKIOS_FIRMWARE_FAT_H
#define HAKIOS_FIRMWARE_FAT_H

#include <libkern/libkern.h>
#include <sys/errno.h>
#include <sys/param.h>

#define FWFAT_SECTOR 4096u
#define FWFAT_MAX_CLUSTERS 65518u       /* last data cluster below FAT16's reserved 0xfff0..0xfff7 */

typedef int (*fwfat_reader_t)(void *, uint64_t, void *, uint64_t);

struct fwfat_file {
	uint32_t first, size;
	bool dir;
};

struct fwfat {
	fwfat_reader_t read;
	void *cookie;
	uint64_t volume_bytes, fat_off, root_off, data_off;
	uint32_t cluster_bytes, clusters, root_entries, root_sectors, fat_sector;
	bool ok, fat_cached;
	uint8_t fat[FWFAT_SECTOR], directory[FWFAT_SECTOR], seen[8192];
};

static inline uint32_t
fwfat_le16(const uint8_t *p)
{
	return p[0] | (uint32_t)p[1] << 8;
}

static inline uint32_t
fwfat_le32(const uint8_t *p)
{
	return fwfat_le16(p) | fwfat_le16(p + 2) << 16;
}

static inline int
fwfat_read(struct fwfat *fs, uint64_t off, void *dst, uint64_t len)
{
	if (fs->read == NULL || off > fs->volume_bytes || len > fs->volume_bytes - off || (len != 0 && dst == NULL)) {
		return EINVAL;
	}
	return len == 0 ? 0 : fs->read(fs->cookie, off, dst, len);
}

static inline bool
fwfat_cluster(const struct fwfat *fs, uint32_t c)
{
	return c >= 2 && c < fs->clusters + 2 && c < 0xfff0;
}

static inline uint64_t
fwfat_cluster_off(const struct fwfat *fs, uint32_t c)
{
	return fs->data_off + (uint64_t)(c - 2) * fs->cluster_bytes;
}

/* A FAT link: zero only for a real end-of-chain; free, bad and reserved links are errors. */
static inline int
fwfat_next(struct fwfat *fs, uint32_t c, uint32_t *next)
{
	uint32_t sector = c * 2 / FWFAT_SECTOR, value;
	int error;

	if (!fs->ok || !fwfat_cluster(fs, c)) {
		return EIO;
	}
	if (!fs->fat_cached || fs->fat_sector != sector) {
		fs->fat_cached = false;
		if ((error = fwfat_read(fs, fs->fat_off + (uint64_t)sector * FWFAT_SECTOR, fs->fat, FWFAT_SECTOR)) != 0) {
			return error;
		}
		fs->fat_sector = sector;
		fs->fat_cached = true;
	}
	value = fwfat_le16(fs->fat + c * 2 % FWFAT_SECTOR);
	if (value >= 0xfff8) {
		*next = 0;
		return 0;
	}
	if (!fwfat_cluster(fs, value)) {
		return EIO;
	}
	*next = value;
	return 0;
}

static inline int
fwfat_mount(struct fwfat *fs, fwfat_reader_t read, void *cookie, uint64_t bytes)
{
	uint8_t *b;
	uint32_t bps, spc, reserved, nfats, roots, total16, total32, total, fatsz, metadata, media;
	int error;

	if (fs == NULL) {
		return EINVAL;
	}
	bzero(fs, sizeof(*fs));
	fs->read = read;
	fs->cookie = cookie;
	fs->volume_bytes = bytes;
	b = fs->directory;
	if ((error = fwfat_read(fs, 0, b, FWFAT_SECTOR)) != 0) {
		return error;
	}
	bps = fwfat_le16(b + 11);
	spc = b[13];
	reserved = fwfat_le16(b + 14);
	nfats = b[16];
	roots = fwfat_le16(b + 17);
	total16 = fwfat_le16(b + 19);
	total32 = fwfat_le32(b + 32);
	total = total16 ? total16 : total32;
	fatsz = fwfat_le16(b + 22);
	media = b[21];
	/* Bounds precede all subtraction, division and geometry-derived reads. FAT type text is not evidence. */
	if (b[510] != 0x55 || b[511] != 0xaa || bps != FWFAT_SECTOR || spc == 0 || spc > 128 || (spc & (spc - 1)) != 0 ||
	    reserved == 0 || (nfats != 1 && nfats != 2) || roots == 0 || fatsz == 0 || total == 0 ||
	    (total16 != 0 && total32 != 0) || media < 0xf0 || (uint64_t)total * bps > bytes) {
		return EINVAL;
	}
	fs->root_entries = roots;
	fs->root_sectors = (roots * 32 + bps - 1) / bps;
	metadata = reserved + nfats * fatsz + fs->root_sectors;
	if (metadata >= total) {
		return EINVAL;
	}
	fs->clusters = (total - metadata) / spc;
	if (fs->clusters < 4085 || fs->clusters > FWFAT_MAX_CLUSTERS || (uint64_t)fatsz * bps / 2 < fs->clusters + 2) {
		return EINVAL;
	}
	fs->cluster_bytes = spc * bps;
	fs->fat_off = (uint64_t)reserved * bps;
	fs->root_off = (uint64_t)(reserved + nfats * fatsz) * bps;
	fs->data_off = (uint64_t)metadata * bps;
	fs->volume_bytes = (uint64_t)total * bps;
	if ((error = fwfat_read(fs, fs->fat_off, fs->fat, FWFAT_SECTOR)) != 0) {
		return error;
	}
	/* FAT[1]'s two dirty/error bits may be clear; the remaining end marker must be intact. */
	if (fwfat_le16(fs->fat) != (0xff00u | media) || (fwfat_le16(fs->fat + 2) & 0x3fff) != 0x3fff) {
		return EINVAL;
	}
	fs->fat_cached = true;
	fs->fat_sector = 0;
	fs->ok = true;
	return 0;
}

/* Strict, lossless 8.3 conversion: never turn a different, longer path into an existing short name. */
static inline bool
fwfat_name(const char *name, uint8_t out[11])
{
	unsigned base = 0, ext = 0;
	bool dot = false;

	memset(out, ' ', 11);
	for (; *name; name++) {
		uint8_t c = (uint8_t)*name;

		if (c == '.' && !dot && base != 0) {
			dot = true;
			continue;
		}
		if (c <= 0x20 || c >= 0x7f || strchr("\"*+,./:;<=>?[\\]|", c) != NULL) {
			return false;
		}
		if (dot ? ext == 3 : base == 8) {
			return false;
		}
		out[dot ? 8 + ext++ : base++] = c >= 'a' && c <= 'z' ? c - ('a' - 'A') : c;
	}
	return base != 0 && (!dot || ext != 0);
}

/* Once per traversal; a cycle is rejected before reading the same cluster twice. */
static inline bool
fwfat_visit(struct fwfat *fs, uint32_t c)
{
	if (!fwfat_cluster(fs, c) || (fs->seen[c / 8] & (1u << (c % 8))) != 0) {
		return false;
	}
	fs->seen[c / 8] |= (uint8_t)(1u << (c % 8));
	return true;
}

static inline int
fwfat_scan(struct fwfat *fs, uint32_t dir, const char *name, struct fwfat_file *out, void (*each)(const uint8_t *))
{
	uint8_t want[11];
	struct fwfat_file found = { 0 };
	uint32_t c = dir, root_at = 0;
	bool have = false;
	int error;

	if (name != NULL && out == NULL) {
		return EINVAL;
	}
	if (out != NULL) {
		bzero(out, sizeof(*out));
	}
	if (!fs->ok || (name != NULL && !fwfat_name(name, want))) {
		return EINVAL;
	}
	bzero(fs->seen, sizeof(fs->seen));
	do {
		uint32_t sectors = dir ? fs->cluster_bytes / FWFAT_SECTOR : fs->root_sectors;
		uint64_t off;

		if (dir && !fwfat_visit(fs, c)) {
			return EIO;
		}
		off = dir ? fwfat_cluster_off(fs, c) : fs->root_off;
		for (uint32_t s = 0; s < sectors; s++) {
			if ((error = fwfat_read(fs, off + (uint64_t)s * FWFAT_SECTOR, fs->directory, FWFAT_SECTOR)) != 0) {
				return error;
			}
			for (uint32_t i = 0; i < FWFAT_SECTOR; i += 32) {
				const uint8_t *e = fs->directory + i;

				if ((!dir && root_at++ == fs->root_entries) || e[0] == 0) {
					goto done;
				}
				if (e[0] == 0xe5 || (e[11] & 0x08) != 0) {
					continue;             /* deleted, volume-label and LFN records are not files */
				}
				if (each != NULL) {
					each(e);
				}
				if (name == NULL || memcmp(e, want, 11) != 0) {
					continue;
				}
				found.first = fwfat_le16(e + 26);
				found.size = fwfat_le32(e + 28);
				found.dir = (e[11] & 0x10) != 0;
				if (have || fwfat_le16(e + 20) != 0 || (e[11] & 0xc0) != 0 ||
				    ((found.dir || found.size != 0) ? !fwfat_cluster(fs, found.first) : found.first != 0) ||
				    (found.dir && found.size != 0) || (uint64_t)found.size > (uint64_t)fs->clusters * fs->cluster_bytes) {
					return EIO;
				}
				have = true;              /* scan to a real end as well: duplicate names never win by order */
			}
		}
		if (!dir) {
			break;
		}
		if ((error = fwfat_next(fs, c, &c)) != 0) {
			return error;
		}
	} while (c != 0);
done:
	if (name == NULL) {
		return 0;
	}
	if (!have) {
		return ENOENT;
	}
	*out = found;
	return 0;
}

static inline int
fwfat_find(struct fwfat *fs, uint32_t dir, const char *name, struct fwfat_file *out)
{
	return name == NULL ? EINVAL : fwfat_scan(fs, dir, name, out, NULL);
}

static inline int
fwfat_lookup(struct fwfat *fs, const char *path, struct fwfat_file *out)
{
	uint32_t dir = 0;
	unsigned depth = 0;
	char part[13];
	int error;

	if (path == NULL || out == NULL) {
		return EINVAL;
	}
	bzero(out, sizeof(*out));
	for (;;) {
		const char *slash = strchr(path, '/');
		size_t n = slash ? (size_t)(slash - path) : strlen(path);
		struct fwfat_file f;

		if (n == 0 || n >= sizeof(part) || ++depth > 8) {
			return EINVAL;
		}
		memcpy(part, path, n);
		part[n] = 0;
		if ((error = fwfat_find(fs, dir, part, &f)) != 0) {
			return error;
		}
		if (slash == NULL) {
			*out = f;
			return 0;
		}
		if (!f.dir) {
			return ENOENT;
		}
		dir = f.first;
		path = slash + 1;
	}
}

static inline int
fwfat_file_read(struct fwfat *fs, const struct fwfat_file *f, uint64_t off, void *dst, uint64_t len)
{
	uint32_t c, skip;
	uint8_t *p = dst;
	bool to_end;
	int error;

	if (!fs->ok || fs->cluster_bytes == 0 || f == NULL || f->dir || off > f->size || len > f->size - off ||
	    (len != 0 && dst == NULL) || (uint64_t)f->size > (uint64_t)fs->clusters * fs->cluster_bytes) {
		return EINVAL;
	}
	if (len == 0) {
		return 0;
	}
	to_end = len == f->size - off;
	c = f->first;
	skip = (uint32_t)(off / fs->cluster_bytes);
	off %= fs->cluster_bytes;
	bzero(fs->seen, sizeof(fs->seen));
	for (;;) {
		uint64_t take;

		if (!fwfat_visit(fs, c)) {
			return EIO;
		}
		if (skip != 0) {
			skip--;
		} else {
			take = MIN(len, fs->cluster_bytes - off);
			if ((error = fwfat_read(fs, fwfat_cluster_off(fs, c) + off, p, take)) != 0) {
				return error;
			}
			p += take;
			len -= take;
			off = 0;
			if (len == 0) {
				/* A prefix does not establish that the rest of a file's chain is valid. At EOF,
				 * require an actual end marker, not a cycle/free/bad/reserved/extra cluster. */
				if (!to_end) {
					return 0;
				}
				error = fwfat_next(fs, c, &c);
				return error != 0 ? error : c == 0 ? 0 : EIO;
			}
		}
		if ((error = fwfat_next(fs, c, &c)) != 0) {
			return error;
		}
	}
}

#endif /* HAKIOS_FIRMWARE_FAT_H */
