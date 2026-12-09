/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 yanei */
#include "mi8_hostsvc.h"
#include <stdbool.h>
#include <string.h>

#ifdef MI8_GLINK_HOST_TEST
#include <stdlib.h>
#include <errno.h>
#define HS_ALREADY EALREADY
#ifndef MI8_ALLOC
#define MI8_ALLOC(n) calloc(1, (n))
#define MI8_FREE(p, n) free(p)
#endif
#endif
#ifndef HS_ALREADY
#define HS_ALREADY 37
#endif
#if !defined(MI8_ALLOC) || !defined(MI8_FREE)
#error "Provide MI8_ALLOC(n) and MI8_FREE(p,n) through an integration header"
#endif

/* Keep this portable translation unit independent of XNU's include tree. */
#if !defined(_SYS_REDWOOD_QRTR_H_) && !defined(MI8_GLINK_H)
struct hakios_qrtr_ops {
	struct hakios_qrtr_port *(*open)(void (*)(void *, uint32_t, uint32_t, const void *, size_t),
	    void (*)(void *, bool, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t), void *);
	int (*send)(struct hakios_qrtr_port *, uint32_t, uint32_t, const void *, size_t);
	int (*lookup)(struct hakios_qrtr_port *, uint32_t, uint32_t, uint32_t);
	void (*close)(struct hakios_qrtr_port *);
};
#endif

enum { HS_NOMEM = 12, HS_IO = 5, HS_INVAL = 22 };
enum { Q_NONE = 0, Q_MALFORMED = 1, Q_NOMEM = 2, Q_INTERNAL = 3, Q_BAD_HANDLE = 9, Q_INVAL = 48, Q_UNSUPPORTED = 94 };
/* the real rmtfs QMI message numbers (EXP-0200: the modem asked for message 1 first); TASK-005 had guessed 0x20.. */
enum { R_OPEN = 1, R_CLOSE = 2, R_RW = 3, R_ALLOC = 4, R_DEVERR = 5, R_SYNC = 6 };
enum { LOG_OPEN, LOG_ALLOC, LOG_RW, LOG_RRQ, LOG_WRQ, LOG_PDM, LOG_OTHER, LOG_ERROR, LOG_CLASSES };
#define PART_LIMIT (16u * 1024u * 1024u)
#define MAX_REQUEST 8192u
#define TFTP_BLOCK 8188u
#define TFTP_WINDOW 16u
#define QMI_RESPONSE 4096u
#define HANDLES 32
#define SESSIONS 8
#define CACHES 16

static const char *const audio_services[] = { "avs/audio", "tms/servreg" };
static const char *const base_services[] = { "tms/servreg" };
static const char *const wlan_services[] = { "kernel/elf_loader", "wlan/fw", "tms/servreg" };
const struct mi8_pd_domain mi8_hostsvc_sdm845_domains[] = {
	{ "msm/adsp/audio_pd", 74, audio_services, 2 },
	{ "msm/adsp/root_pd", 74, base_services, 1 },
	{ "msm/cdsp/root_pd", 76, base_services, 1 },
	{ "msm/modem/root_pd", 180, base_services, 1 },
	{ "msm/modem/wlan_pd", 180, wlan_services, 3 },
	{ "msm/slpi/root_pd", 90, base_services, 1 },
	{ "msm/slpi/sensor_pd", 90, base_services, 1 }
};
const unsigned mi8_hostsvc_sdm845_n_domains = sizeof(mi8_hostsvc_sdm845_domains) / sizeof(mi8_hostsvc_sdm845_domains[0]);

struct tlv { const uint8_t *p; uint16_t n; };
struct builder { uint8_t *p; unsigned n, capacity; bool failed; };
struct shadow { uint8_t *data; uint32_t size; };
struct handle { uint32_t id, node, port; unsigned partition; bool live; };
struct replay {
	uint32_t node, port;
	uint8_t *request, *response;
	unsigned request_size, response_size;
};
struct tftp {
	bool live, write, done, oack;
	uint32_t node, port, blocksize, window;
	uint64_t size, acked, sent, final, dropped;
	char path[263];
	uint8_t request[1024], options[256];
	unsigned request_size, option_size;
};
struct endpoint { struct mi8_hostsvc *h; unsigned kind; struct hakios_qrtr_port *port; };
struct pending {
	struct pending *next;
	uint32_t node, port;
	unsigned kind, length;
	uint8_t bytes[];
};
struct mi8_hostsvc {
	struct mi8_hostsvc_cfg cfg;
	bool started, dispatching;
	struct endpoint endpoints[3];
	uint64_t logs[LOG_CLASSES];
	struct shadow partitions[6];
	struct handle handles[HANDLES];
	uint32_t next_handle;
	struct replay replays[CACHES];
	unsigned next_replay;
	struct tftp sessions[SESSIONS];
	struct pending *first, *last;
	unsigned queued;
};
/* The last two are not partitions of this phone: the modem opens them too (EXP-0200) and gives up if it cannot, so they are
 * empty, zero-filled memory copies (a blank EFS file system area), never backed by storage. */
static const char *const part_names[] = { "modemst1", "modemst2", "fsg", "fsc", "(blank)", "(blank)" };
static const char *const part_paths[] = { "/boot/modem_fs1", "/boot/modem_fs2", "/boot/modem_fsg", "/boot/modem_fsc", "/boot/modem_fsg_oem_1", "/boot/modem_fsg_oem_2" };
#define PARTS 6
#define BLANK_SIZE 0x100000u

static bool
log_due(struct mi8_hostsvc *h, unsigned category)
{
	uint64_t n = ++h->logs[category];
	return h->cfg.log && (n <= 20 || n % 20 == 0);
}
#define LOG(h, category, ...) do { if (log_due(h, category)) (h)->cfg.log((h)->cfg.ctx, __VA_ARGS__); } while (0)

static uint64_t
getle(const uint8_t *p, unsigned n)
{
	uint64_t v = 0;
	unsigned i;
	for (i = 0; i < n; i++) v |= (uint64_t)p[i] << (8 * i);
	return v;
}

static void
setle(uint8_t *p, uint64_t v, unsigned n)
{
	unsigned i;
	for (i = 0; i < n; i++) p[i] = (uint8_t)(v >> (8 * i));
}

static unsigned
getbe16(const uint8_t *p)
{
	return (unsigned)p[0] << 8 | p[1];
}

static void
setbe16(uint8_t *p, unsigned n)
{
	p[0] = (uint8_t)(n >> 8); p[1] = (uint8_t)n;
}

static void
append(struct builder *b, const void *p, unsigned n)
{
	if (n > b->capacity - b->n) { b->failed = true; return; }
	if (n) memcpy(b->p + b->n, p, n);
	b->n += n;
}

static void
scalar(struct builder *b, uint64_t v, unsigned n)
{
	uint8_t bytes[8];
	setle(bytes, v, n); append(b, bytes, n);
}

static void
add_tlv(struct builder *b, unsigned tag, const void *p, unsigned n)
{
	scalar(b, tag, 1); scalar(b, n, 2); append(b, p, n);
}

static void
add_number(struct builder *b, unsigned tag, uint64_t v, unsigned n)
{
	uint8_t bytes[8];
	setle(bytes, v, n); add_tlv(b, tag, bytes, n);
}

static bool
parse_tlvs(const uint8_t *p, unsigned n, struct tlv *out)
{
	memset(out, 0, sizeof(*out) * 256);
	while (n) {
		unsigned tag, len;
		if (n < 3) return false;
		tag = p[0]; len = (unsigned)getle(p + 1, 2);
		if (len > n - 3 || out[tag].p) return false;
		out[tag].p = p + 3; out[tag].n = (uint16_t)len;
		p += 3 + len; n -= 3 + len;
	}
	return true;
}

static bool
has(const struct tlv *t, unsigned tag, unsigned bytes)
{
	return t[tag].p && t[tag].n == bytes;
}

static bool
text(const uint8_t *p, unsigned n, char *out, unsigned capacity)
{
	if (!n || n >= capacity || memchr(p, 0, n)) return false;
	memcpy(out, p, n); out[n] = 0;
	return true;
}

static int
send_reply(struct mi8_hostsvc *h, unsigned endpoint, uint32_t node, uint32_t port, const void *p, unsigned n)
{
	int error = h->cfg.qrtr->send(h->endpoints[endpoint].port, node, port, p, n);
	if (error) LOG(h, LOG_ERROR, "mi8hs: ERROR send endpoint=%u errno=%d\n", endpoint, error);
	return error;
}

static struct handle *
find_handle(struct mi8_hostsvc *h, uint32_t id, uint32_t node, uint32_t port)
{
	unsigned i;
	/* the modem sends its requests from different QRTR ports (EXP-0200: open from one, read/write from port 17), so only the id counts */
	(void)node; (void)port;
	for (i = 0; i < HANDLES; i++) if (h->handles[i].live && h->handles[i].id == id) return &h->handles[i];
	return NULL;
}

static unsigned
rmtfs(struct mi8_hostsvc *h, unsigned msg, uint32_t node, uint32_t port, const struct tlv *t, struct builder *b)
{
	struct handle *handle;
	unsigned i;
	if (msg == R_OPEN) {
		char path[256];
		unsigned index;
		uint64_t size;
		uint8_t *copy;
		if (!t[1].p || !text(t[1].p, t[1].n, path, sizeof(path))) return Q_MALFORMED;
		for (index = 0; index < PARTS; index++) if (!strcmp(path, part_paths[index])) break;
		LOG(h, LOG_OPEN, "mi8hs: rmtfs open path=%s -> %s\n", path, index < PARTS ? part_names[index] : "unknown");
		if (index == PARTS) return Q_INVAL;
		for (i = 0; i < HANDLES; i++) if (!h->handles[i].live) break;
		if (i == HANDLES || h->next_handle == UINT32_MAX) return Q_NOMEM;
		if (!h->partitions[index].data) {
			if (index >= 4) {
				size = BLANK_SIZE;
			} else if (h->cfg.part_size(h->cfg.ctx, part_names[index], &size)) {
				return Q_INTERNAL;
			}
			if (!size || size > PART_LIMIT || (size & 511)) return Q_INVAL;
			copy = MI8_ALLOC((size_t)size);
			if (!copy) return Q_NOMEM;
			if (index < 4 && h->cfg.part_read(h->cfg.ctx, part_names[index], 0, copy, size)) {
				MI8_FREE(copy, (size_t)size); return Q_INTERNAL;
			}
			h->partitions[index].data = copy; h->partitions[index].size = (uint32_t)size;
		}
		handle = &h->handles[i]; handle->id = ++h->next_handle; handle->live = true;
		handle->partition = index; handle->node = node; handle->port = port;
		add_number(b, 0x10, handle->id, 4);
		return Q_NONE;
	}
	if (msg < R_CLOSE || msg > R_SYNC) return Q_UNSUPPORTED;
	if (!has(t, 1, 4)) return Q_MALFORMED;
	handle = find_handle(h, (uint32_t)getle(t[1].p, 4), node, port);
	/* ALLOC_BUFF's first field is the shared memory's client id (the dt's qcom,client-id), not a handle of an OPEN (EXP-0200) */
	if (!handle && msg != R_ALLOC) {
		unsigned live = 0, first = 0;
		for (i = 0; i < HANDLES; i++) if (h->handles[i].live) { if (!live) first = h->handles[i].id; live++; }
		LOG(h, LOG_ERROR, "mi8hs: ERROR rmtfs msg=%u caller_id=%u from node %u port %u: %u handles live, first %u; tlv1 %u bytes, tlv2 %u, tlv3 %u, tlv4 %u\n",
		    msg, (uint32_t)getle(t[1].p, 4), node, port, live, first, t[1].n, t[2].n, t[3].n, t[4].n);
		return Q_BAD_HANDLE;
	}
	if (msg == R_RW) {
		uint32_t count, direction, sectors = 0;
		struct shadow *shadow = &h->partitions[handle->partition];
		if (!has(t, 2, 1) || !t[3].p || !t[3].n || (t[4].p && !has(t, 4, 1))) return Q_MALFORMED;
		direction = t[2].p[0]; count = t[3].p[0];
		if (direction > 1 || !count || t[3].n != 1 + 12 * count) return Q_INVAL;
		/* Preflight the entire batch so a bad last vector cannot partially apply a write. */
		for (i = 0; i < count; i++) {
			const uint8_t *v = t[3].p + 1 + 12 * i;
			uint64_t at = getle(v, 4) * 512, phys = getle(v + 4, 4), n = getle(v + 8, 4) * 512;
			if (at > shadow->size || n > shadow->size - at || phys < h->cfg.rmtfs_phys ||
			    phys - h->cfg.rmtfs_phys > h->cfg.rmtfs_size || n > h->cfg.rmtfs_size - (phys - h->cfg.rmtfs_phys)) return Q_INVAL;
			sectors += (uint32_t)(n / 512);
		}
		__sync_synchronize();
		for (i = 0; i < count; i++) {
			const uint8_t *v = t[3].p + 1 + 12 * i;
			uint32_t at = (uint32_t)getle(v, 4) * 512, n = (uint32_t)getle(v + 8, 4) * 512;
			uint8_t *shared = (uint8_t *)h->cfg.rmtfs_virt + (getle(v + 4, 4) - h->cfg.rmtfs_phys);
			if (direction) memcpy(shared, shadow->data + at, n);
			else memcpy(shadow->data + at, shared, n);
		}
		__sync_synchronize();
		LOG(h, LOG_RW, "mi8hs: rmtfs rw dir=%d sectors=%u\n", (int)direction, sectors);
	} else if (msg == R_ALLOC) {
		uint32_t n;
		if (!has(t, 2, 4)) return Q_MALFORMED;
		n = (uint32_t)getle(t[2].p, 4);
		LOG(h, LOG_ALLOC, "mi8hs: rmtfs alloc_buff size=%u client=%u\n", n, (uint32_t)getle(t[1].p, 4));
		if (n > h->cfg.rmtfs_size) return Q_INVAL;
		add_number(b, 0x10, h->cfg.rmtfs_phys, 8);
	} else {
		if (msg == R_CLOSE) handle->live = false;
		if (msg == R_DEVERR) add_number(b, 0x10, 0, 4);
		LOG(h, LOG_OTHER, "mi8hs: rmtfs request msg=%u handle=%u\n", msg, handle->id);
	}
	return Q_NONE;
}

static bool
domain_matches(const struct mi8_pd_domain *d, const char *service)
{
	unsigned i;
	for (i = 0; i < d->n_services; i++) if (!strcmp(d->services[i], service)) return true;
	return false;
}

static unsigned
pdm(struct mi8_hostsvc *h, unsigned msg, const struct tlv *t, struct builder *b)
{
	char service[65];
	uint32_t offset = 0;
	unsigned i, total = 0, count = 0, start;
	if (msg == 0x24) {
		if (!t[1].p || !text(t[1].p, t[1].n, service, sizeof(service)) || !t[2].p || t[2].n > 256) return Q_MALFORMED;
		LOG(h, LOG_OTHER, "mi8hs: pdm PFR service=%s\n", service);
		return Q_NONE;
	}
	if (msg != 0x21) return Q_UNSUPPORTED;
	if (!t[1].p || !text(t[1].p, t[1].n, service, sizeof(service)) || (t[0x10].p && !has(t, 0x10, 4))) return Q_MALFORMED;
	if (t[0x10].p) offset = (uint32_t)getle(t[0x10].p, 4);
	for (i = 0; i < h->cfg.n_domains; i++) if (domain_matches(&h->cfg.domains[i], service)) total++;
	add_number(b, 0x10, total, 2); add_number(b, 0x11, 1, 2);
	start = b->n;
	scalar(b, 0x12, 1); scalar(b, 0, 2); scalar(b, 0, 1);
	total = 0;
	for (i = 0; i < h->cfg.n_domains; i++) {
		const struct mi8_pd_domain *d = &h->cfg.domains[i];
		unsigned n;
		if (!domain_matches(d, service)) continue;
		if (total++ < offset || count == 32) continue;
		n = (unsigned)strlen(d->name);
		scalar(b, n, 1); append(b, d->name, n); scalar(b, d->instance, 4);
		scalar(b, 0, 1); scalar(b, 0, 4); count++;
	}
	if (!b->failed) { setle(b->p + start + 1, b->n - start - 3, 2); b->p[start + 3] = (uint8_t)count; }
	LOG(h, LOG_PDM, "mi8hs: pdm domain list service=%s -> %u domains\n", service, count);
	return Q_NONE;
}

static void
save_replay(struct mi8_hostsvc *h, uint32_t node, uint32_t port, const uint8_t *req, unsigned rn, const uint8_t *rsp, unsigned sn)
{
	struct replay *c = &h->replays[h->next_replay++ % CACHES];
	uint8_t *request = MI8_ALLOC(rn), *response = MI8_ALLOC(sn);
	if (!request || !response) {
		if (request) MI8_FREE(request, rn);
		if (response) MI8_FREE(response, sn);
		return;
	}
	memcpy(request, req, rn); memcpy(response, rsp, sn);
	if (c->request) MI8_FREE(c->request, c->request_size);
	if (c->response) MI8_FREE(c->response, c->response_size);
	c->request = request; c->response = response; c->request_size = rn; c->response_size = sn; c->node = node; c->port = port;
}

static void
qmi_request(struct mi8_hostsvc *h, unsigned kind, uint32_t node, uint32_t port, const uint8_t *req, unsigned n)
{
	struct tlv *t;
	struct builder b;
	uint8_t *response;
	unsigned error = Q_MALFORMED, i;
	if (n < 7 || req[0] != 0) { LOG(h, LOG_ERROR, "mi8hs: ERROR invalid QMI request header\n"); return; }
	if (kind == 0) for (i = 0; i < CACHES; i++) {
		struct replay *c = &h->replays[i];
		if (c->request && c->node == node && c->port == port && c->request_size == n && !memcmp(c->request, req, n)) {
			send_reply(h, kind, node, port, c->response, c->response_size);
			return;
		}
	}
	response = MI8_ALLOC(QMI_RESPONSE); t = MI8_ALLOC(sizeof(*t) * 256);
	if (!response || !t) {
		if (response) MI8_FREE(response, QMI_RESPONSE);
		if (t) MI8_FREE(t, sizeof(*t) * 256);
		LOG(h, LOG_ERROR, "mi8hs: ERROR QMI allocation\n"); return;
	}
	memset(response, 0, QMI_RESPONSE); response[0] = 2; memcpy(response + 1, req + 1, 4);
	b.p = response; b.n = 14; b.capacity = QMI_RESPONSE; b.failed = false;
	if (getle(req + 5, 2) == n - 7 && parse_tlvs(req + 7, n - 7, t))
		error = kind == 0 ? rmtfs(h, (unsigned)getle(req + 3, 2), node, port, t, &b) : pdm(h, (unsigned)getle(req + 3, 2), t, &b);
	if (b.failed) error = Q_INTERNAL;
	if (error) {
		b.n = 14;
		LOG(h, LOG_ERROR, "mi8hs: ERROR QMI service=%u msg=%u error=%u\n", kind == 0 ? 14 : 64, (unsigned)getle(req + 3, 2), error);
	}
	response[7] = 2; setle(response + 8, 4, 2); setle(response + 10, error ? 1 : 0, 2); setle(response + 12, error, 2);
	setle(response + 5, b.n - 7, 2);
	if (kind == 0) save_replay(h, node, port, req, n, response, b.n);
	send_reply(h, kind, node, port, response, b.n);
	MI8_FREE(t, sizeof(*t) * 256); MI8_FREE(response, QMI_RESPONSE);
}

static bool
ascii_equal(const char *a, const char *b)
{
	while (*a && *b) {
		unsigned x = (unsigned char)*a++, y = (unsigned char)*b++;
		if (x >= 'A' && x <= 'Z') x += 'a' - 'A';
		if (y >= 'A' && y <= 'Z') y += 'a' - 'A';
		if (x != y) return false;
	}
	return !*a && !*b;
}

static bool
field(const uint8_t **p, unsigned *n, char *out, unsigned cap)
{
	const uint8_t *end = memchr(*p, 0, *n);
	unsigned length;
	if (!end) return false;
	length = (unsigned)(end - *p);
	if (!text(*p, length, out, cap)) return false;
	*p += length + 1; *n -= length + 1;
	return true;
}

static bool
decimal(const char *p, uint64_t *value)
{
	uint64_t n = 0;
	if (!*p) return false;
	while (*p) {
		unsigned d = (unsigned char)*p++ - '0';
		if (d > 9 || n > (UINT64_MAX - d) / 10) return false;
		n = n * 10 + d;
	}
	*value = n;
	return true;
}

static void
option(struct builder *b, const char *name, uint64_t value)
{
	char reversed[20], result[21];
	unsigned i = 0, j;
	do { reversed[i++] = (char)('0' + value % 10); value /= 10; } while (value);
	for (j = 0; j < i; j++) result[j] = reversed[i - j - 1];
	result[i] = 0;
	append(b, name, (unsigned)strlen(name) + 1); append(b, result, i + 1);
}

static bool
file_path(const char *input, char *out)
{
	const char *p = input, *component;
	unsigned length;
	while (*p == '/') p++;
	if (!strncmp(p, "readonly/firmware/image/", 24)) p += 24;
	while (*p == '/') p++;
	if (!strncmp(p, "image/", 6)) p += 6;
	length = (unsigned)strlen(p);
	if (!length || length > 255) return false;
	component = p;
	for (;;) {
		const char *end = strchr(component, '/');
		unsigned n = end ? (unsigned)(end - component) : (unsigned)strlen(component), i;
		if (!n || (n == 1 && component[0] == '.') || (n == 2 && !memcmp(component, "..", 2))) return false;
		for (i = 0; i < n; i++) if ((unsigned char)component[i] < 32 || component[i] == '\\' || component[i] == ':') return false;
		if (!end) break;
		component = end + 1;
	}
	memcpy(out, "image/", 6); memcpy(out + 6, p, length + 1);
	return true;
}

static void
tftp_error(struct mi8_hostsvc *h, uint32_t node, uint32_t port, unsigned code, const char *message)
{
	uint8_t bytes[128];
	unsigned n = (unsigned)strlen(message);
	if (n > 122) n = 122;
	setbe16(bytes, 5); setbe16(bytes + 2, code); memcpy(bytes + 4, message, n); bytes[4 + n] = 0;
	send_reply(h, 1, node, port, bytes, n + 5);
	LOG(h, LOG_ERROR, "mi8hs: ERROR tftp code=%u %s\n", code, message);
}

static void
tftp_ack(struct mi8_hostsvc *h, struct tftp *s)
{
	uint8_t bytes[4];
	setbe16(bytes, 4); setbe16(bytes + 2, (unsigned)s->acked);
	send_reply(h, 1, s->node, s->port, bytes, sizeof(bytes));
}

static void
tftp_window(struct mi8_hostsvc *h, struct tftp *s)
{
	uint8_t *bytes;
	uint64_t block, until = s->acked + s->window;
	if (s->oack) {
		int r = send_reply(h, 1, s->node, s->port, s->options, s->option_size);

		LOG(h, LOG_OTHER, "mi8hs: tftp oack %u bytes blocksize %u window %u -> %d\n", s->option_size, s->blocksize, s->window, r);
		return;
	}
	if (s->done) return;
	if (until > s->final) until = s->final;
	bytes = MI8_ALLOC(s->blocksize + 4);
	if (!bytes) { tftp_error(h, s->node, s->port, 0, "out of memory"); return; }
	for (block = s->acked + 1; block <= until; block++) {
		uint64_t offset = (block - 1) * s->blocksize, left = s->size - offset;
		unsigned n = left > s->blocksize ? s->blocksize : (unsigned)left;
		setbe16(bytes, 3); setbe16(bytes + 2, (unsigned)block);
		if (n && h->cfg.file_read(h->cfg.ctx, s->path, offset, bytes + 4, n)) {
			tftp_error(h, s->node, s->port, 0, "read failure"); s->done = true; break;
		}
		{
			int r = send_reply(h, 1, s->node, s->port, bytes, n + 4);

			LOG(h, LOG_OTHER, "mi8hs: tftp data block=%llu bytes=%u -> %d\n", (unsigned long long)block, n, r);
			if (r) break;
		}
		s->sent = block;
	}
	MI8_FREE(bytes, s->blocksize + 4);
}

static void
tftp_open(struct mi8_hostsvc *h, uint32_t node, uint32_t port, const uint8_t *request, unsigned length, bool write)
{
	struct tftp *s = NULL, *free_slot = NULL;
	const uint8_t *p = request + 2;
	unsigned left = length - 2, i, opts = 0;
	char filename[256], mode[16], key[32], val[32], path[263];
	uint32_t blksize = 512, window = 1, timeout = 0;
	const char *tname = "timeout", *wname = "windowsize";
	uint64_t size = 0, value;
	struct builder b;
	if (length > 1024 || !field(&p, &left, filename, sizeof(filename)) || !field(&p, &left, mode, sizeof(mode)) ||
	    !ascii_equal(mode, "octet") || !file_path(filename, path)) {
		tftp_error(h, node, port, 4, "bad request or path"); return;
	}
	while (left) {
		unsigned bit = 0;
		if (!field(&p, &left, key, sizeof(key)) || !field(&p, &left, val, sizeof(val))) goto bad_options;
		LOG(h, LOG_OTHER, "mi8hs: tftp option %s=%s\n", key, val);
		if (ascii_equal(key, "blksize")) bit = 1;
		else if (ascii_equal(key, "tsize")) bit = 2;
		else if (ascii_equal(key, "timeout")) bit = 4;
		else if (ascii_equal(key, "timeoutms")) { bit = 4; tname = "timeoutms"; }      /* Qualcomm's own names (EXP-0200) */
		else if (ascii_equal(key, "windowsize")) bit = 8;
		else if (ascii_equal(key, "wsize")) { bit = 8; wname = "wsize"; }
		if (!bit) continue;
		if ((opts & bit) || !decimal(val, &value)) goto bad_options;
		opts |= bit;
		if (bit == 1) {
			if (value < 8 || value > 65464) goto bad_options;
			blksize = value > TFTP_BLOCK ? TFTP_BLOCK : (uint32_t)value;
		} else if (bit == 2) {
			if (!write && value) goto bad_options;
		} else if (bit == 4) {
			if (value < 1 || value > 65535) goto bad_options;
			timeout = (uint32_t)value;
		} else {
			if (value < 1 || value > 65535) goto bad_options;
			window = value > TFTP_WINDOW ? TFTP_WINDOW : (uint32_t)value;
		}
	}
	for (i = 0; i < SESSIONS; i++) {
		struct tftp *v = &h->sessions[i];
		if (v->live && v->node == node && v->port == port) { s = v; break; }
		if (!free_slot && (!v->live || v->done)) free_slot = v;
	}
	if (s && s->request_size == length && !memcmp(s->request, request, length) && !s->done) {
		if (s->write) tftp_ack(h, s); else tftp_window(h, s);
		return;
	}
	if (!s) s = free_slot;
	if (!s) { tftp_error(h, node, port, 0, "session capacity"); return; }
	if (!write && h->cfg.file_size(h->cfg.ctx, path, &size)) { h->cfg.log(h->cfg.ctx, "mi8hs: tftp rrq file=%s not found\n", path); tftp_error(h, node, port, 1, "not found"); return; }
	memset(s, 0, sizeof(*s)); s->live = true; s->write = write; s->node = node; s->port = port;
	s->size = size; s->blocksize = write ? 512 : blksize; s->window = write ? 1 : window;
	s->final = size / s->blocksize + 1;
	memcpy(s->path, path, strlen(path) + 1); memcpy(s->request, request, length); s->request_size = length;
	if (write) {
		LOG(h, LOG_WRQ, "mi8hs: tftp wrq file=%s dropped %llu bytes\n", path, 0ull);
		tftp_ack(h, s); return;
	}
	LOG(h, LOG_RRQ, "mi8hs: tftp rrq file=%s size=%llu\n", path, (unsigned long long)size);
	b.p = s->options; b.n = 2; b.capacity = sizeof(s->options); b.failed = false;
	setbe16(s->options, 6);
	if (opts & 1) option(&b, "blksize", blksize);
	if (opts & 2) option(&b, "tsize", size);
	if (opts & 4) option(&b, tname, timeout);
	if (opts & 8) option(&b, wname, window);
	s->oack = opts != 0; s->option_size = b.n;
	tftp_window(h, s);
	return;
bad_options:
	tftp_error(h, node, port, 8, "bad options");
}

static void
tftp_request(struct mi8_hostsvc *h, uint32_t node, uint32_t port, const uint8_t *p, unsigned n)
{
	struct tftp *s = NULL;
	unsigned op, block, i;
	if (n < 2) { tftp_error(h, node, port, 4, "short opcode"); return; }
	op = getbe16(p);
	if (op == 1 || op == 2) { tftp_open(h, node, port, p, n, op == 2); return; }
	for (i = 0; i < SESSIONS; i++) if (h->sessions[i].live && h->sessions[i].node == node && h->sessions[i].port == port) {
		s = &h->sessions[i]; break;
	}
	if (op == 5) { if (s) s->live = false; return; }
	if (!s) { tftp_error(h, node, port, 5, "unknown transfer"); return; }
	if (n < 4 || (op == 4 && n != 4)) { tftp_error(h, node, port, 4, "short block"); return; }
	block = getbe16(p + 2);
	if (op == 4 && !s->write) {
		uint64_t ack;
		LOG(h, LOG_OTHER, "mi8hs: tftp ack file=%s block=%u\n", s->path, block);
		if (s->oack) {
			if (block) return;
			s->oack = false; tftp_window(h, s); return;
		}
		if (s->done) return;
		for (ack = s->acked; ack <= s->sent; ack++) if ((ack & 65535) == block) break;
		if (ack > s->sent) return;
		s->acked = ack;
		if (ack == s->final) s->done = true;
		else tftp_window(h, s);
	} else if (op == 3 && s->write) {
		if (n - 4 > s->blocksize) { tftp_error(h, node, port, 4, "oversized DATA"); return; }
		if (!s->done && block == ((s->acked + 1) & 65535)) {
			s->acked++; s->dropped += n - 4; s->done = n - 4 < s->blocksize;
		}
		LOG(h, LOG_WRQ, "mi8hs: tftp wrq file=%s dropped %llu bytes\n", s->path, (unsigned long long)s->dropped);
		tftp_ack(h, s);
	} else tftp_error(h, node, port, 4, "unexpected opcode");
}

static void
receive(void *ctx, uint32_t node, uint32_t port, const void *data, size_t n)
{
	struct endpoint *e = ctx;
	struct mi8_hostsvc *h = e->h;
	struct pending *p;
	if (!h->started) return;
	if (!n || n > MAX_REQUEST || h->queued == 64) { LOG(h, LOG_ERROR, "mi8hs: ERROR request queue or length\n"); return; }
	p = MI8_ALLOC(sizeof(*p) + n);
	if (!p) { LOG(h, LOG_ERROR, "mi8hs: ERROR request allocation\n"); return; }
	p->next = NULL; p->node = node; p->port = port; p->kind = e->kind; p->length = (unsigned)n;
	memcpy(p->bytes, data, n);
	if (h->last) h->last->next = p; else h->first = p;
	h->last = p; h->queued++;
	/* GLINK send may pump another request before the current response is sent. */
	if (h->dispatching) return;
	h->dispatching = true;
	while ((p = h->first) != NULL) {
		h->first = p->next; if (!h->first) h->last = NULL;
		if (p->kind == 1) tftp_request(h, p->node, p->port, p->bytes, p->length);
		else qmi_request(h, p->kind, p->node, p->port, p->bytes, p->length);
		h->queued--;
		MI8_FREE(p, sizeof(*p) + p->length);
	}
	h->dispatching = false;
}

struct mi8_hostsvc *
mi8_hostsvc_create(const struct mi8_hostsvc_cfg *cfg)
{
	struct mi8_hostsvc *h;
	unsigned i, j;
	if (!cfg || !cfg->qrtr || !cfg->qrtr->open || !cfg->qrtr->send || !cfg->qrtr->close || !cfg->publish ||
	    !cfg->part_size || !cfg->part_read || !cfg->file_size || !cfg->file_read || !cfg->rmtfs_virt ||
	    !cfg->rmtfs_size || cfg->rmtfs_phys > UINT64_MAX - cfg->rmtfs_size || (!cfg->domains && cfg->n_domains)) return NULL;
	h = MI8_ALLOC(sizeof(*h));
	if (!h) return NULL;
	memset(h, 0, sizeof(*h)); h->cfg = *cfg;
	if (!cfg->domains) { h->cfg.domains = mi8_hostsvc_sdm845_domains; h->cfg.n_domains = mi8_hostsvc_sdm845_n_domains; }
	if (h->cfg.n_domains > 65535) goto bad;
	for (i = 0; i < h->cfg.n_domains; i++) {
		const struct mi8_pd_domain *d = &h->cfg.domains[i];
		if (!d->name || !*d->name || strlen(d->name) > 64 || (!d->services && d->n_services)) goto bad;
		for (j = 0; j < d->n_services; j++) if (!d->services[j] || !*d->services[j] || strlen(d->services[j]) > 64) goto bad;
	}
	for (i = 0; i < 3; i++) { h->endpoints[i].h = h; h->endpoints[i].kind = i; }
	return h;
bad:
	MI8_FREE(h, sizeof(*h)); return NULL;
}

int
mi8_hostsvc_start(struct mi8_hostsvc *h)
{
	static const uint32_t services[3] = { 14, 4096, 64 }, instances[3] = { 1, 0, 1 };
	unsigned i;
	int error;
	if (!h) return HS_INVAL;
	if (h->started) return HS_ALREADY;
	for (i = 0; i < 3; i++) {
		h->endpoints[i].port = h->cfg.qrtr->open(receive, NULL, &h->endpoints[i]);
		if (!h->endpoints[i].port) { error = HS_NOMEM; goto fail; }
	}
	h->started = true;
	for (i = 0; i < 3; i++) {
		error = h->cfg.publish(h->cfg.ctx, h->endpoints[i].port, services[i], 1, instances[i]);
		if (error) { LOG(h, LOG_ERROR, "mi8hs: publish failed service=%u errno=%d\n", services[i], error); goto fail; }
		LOG(h, LOG_OTHER, "mi8hs: published service %u\n", services[i]);
	}
	return 0;
fail:
	mi8_hostsvc_stop(h);
	return error;
}

void
mi8_hostsvc_stop(struct mi8_hostsvc *h)
{
	unsigned i;
	struct pending *p;
	if (!h) return;
	/* Close is the transport's callback barrier; free state only after all ports close. */
	for (i = 0; i < 3; i++) if (h->endpoints[i].port) {
		h->cfg.qrtr->close(h->endpoints[i].port); h->endpoints[i].port = NULL;
	}
	h->started = false;
	for (i = 0; i < PARTS; i++) if (h->partitions[i].data) {
		MI8_FREE(h->partitions[i].data, h->partitions[i].size);
		h->partitions[i].data = NULL; h->partitions[i].size = 0;
	}
	for (i = 0; i < CACHES; i++) {
		struct replay *c = &h->replays[i];
		if (c->request) MI8_FREE(c->request, c->request_size);
		if (c->response) MI8_FREE(c->response, c->response_size);
	}
	while ((p = h->first) != NULL) { h->first = p->next; MI8_FREE(p, sizeof(*p) + p->length); }
	h->last = NULL; h->queued = 0;
	memset(h->handles, 0, sizeof(h->handles)); memset(h->replays, 0, sizeof(h->replays));
	memset(h->sessions, 0, sizeof(h->sessions));
}

void
mi8_hostsvc_destroy(struct mi8_hostsvc *h)
{
	if (h) { mi8_hostsvc_stop(h); MI8_FREE(h, sizeof(*h)); }
}
