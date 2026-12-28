/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 yanei */
/* Mi 8 ADSP core handshake over APR. Independently written from protocol
 * descriptions in Linux apr.h/q6core.c and the existing redwood APR client.
 * The explicit AFE entry controls MI2S; the play entry additionally owns a bounded
 * ASM/ADM stream. Neither entry controls the amplifier. */
#include "mi8_audio.h"
#include "mi8_audio_pcm.h"
#ifdef MI8_GLINK_HOST_TEST
#include <string.h>
#include <errno.h>
#include <stdio.h>
#else
#include <libkern/libkern.h>
#include <sys/errno.h>
#include "peripheral.h"
#endif

#define GET_STATE       0x0001290cu
#define STATE_REPLY     0x0001290du
#define GET_FWK         0x0001292cu
#define FWK_REPLY       0x0001292du
#define GET_VERSIONS    0x00012905u
#define VERSIONS_REPLY  0x00012906u
#define BASIC_REPLY     0x000110e8u

struct mi8_apr_header {
	uint16_t field, bytes;
	uint8_t source_service, source_domain;
	uint16_t source_port;
	uint8_t target_service, target_domain;
	uint16_t target_port;
	uint32_t token, opcode;
} __attribute__((packed));
_Static_assert(sizeof(struct mi8_apr_header) == 20, "APR v2 header must be 20 bytes");

static uint32_t
read32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void
write32(uint8_t *p, uint32_t value)
{
	p[0] = value; p[1] = value >> 8; p[2] = value >> 16; p[3] = value >> 24;
}

static uint32_t
response_for(uint32_t request)
{
	switch (request) {
	case GET_STATE: return STATE_REPLY;
	case GET_FWK: return FWK_REPLY;
	case GET_VERSIONS: return VERSIONS_REPLY;
	default: return 0;
	}
}

int
mi8_apr_encode_request(uint8_t packet[20], uint32_t token, uint32_t opcode)
{
	if (!packet || !token || !response_for(opcode)) return EINVAL;
	memset(packet, 0, 20);
	packet[0] = 0x50; packet[1] = 2; packet[2] = 20;
	packet[4] = packet[8] = 3; /* core service */
	packet[5] = 5; packet[9] = 4; /* APPS -> ADSP */
	write32(packet + 12, token); write32(packet + 16, opcode);
	return 0;
}

void
mi8_apr_begin(struct mi8_apr_reply *reply, uint32_t request, uint32_t token)
{
	memset(reply, 0, sizeof(*reply));
	reply->request = request; reply->response = response_for(request); reply->token = token;
}

int
mi8_apr_receive(struct mi8_apr_reply *reply, const void *data, size_t length)
{
	const uint8_t *p = data;
	uint32_t opcode, count, base, width, hl;
	if (!reply || !p || reply->done || !reply->token || !reply->response) return EINVAL;
	/* The DSP's replies carry a header of 8 words (hdr_field 0x0081, EVENT, version 1), longer than our 5-word requests
	 * (0x0250): the header length is in bits 4..7 of hdr_field, in words. The payload follows it. */
	if (length < 20 || length > 4096) return EPROTO;
	hl = (uint32_t)(p[0] >> 4) * 4;
	if ((p[0] & 0xf) != 1 || hl < 20 || hl > length ||
	    ((size_t)p[2] | (size_t)p[3] << 8) != length ||
	    p[4] != 3 || p[5] != 4 || p[6] || p[7] ||
	    p[8] != 3 || p[9] != 5 || p[10] || p[11] || read32(p + 12) != reply->token) return EPROTO;
	opcode = read32(p + 16);
	if (opcode == BASIC_REPLY) {
		if (length != hl + 8 || read32(p + hl) != reply->request) return EPROTO;
		/* A successful basic ACK is not the requested state/version payload. */
		if (!read32(p + hl + 4)) return 0;
		reply->dsp_status = read32(p + hl + 4);
		reply->error = reply->dsp_status == 3 ? ENOTSUP : EIO;
		reply->done = true;
		return 0;
	}
	if (opcode != reply->response) return EPROTO;
	if (opcode == STATE_REPLY) {
		if (length != hl + 4) return EPROTO;
		reply->state = read32(p + hl); reply->done = true;
		return 0;
	}
	base = hl + (opcode == FWK_REPLY ? 20 : 8);
	width = opcode == FWK_REPLY ? 12 : 8;
	if (length < base) return EPROTO;
	count = read32(p + base - 4);
	/* Check division before multiplication; never accept a truncated list. */
	if (!count || count > MI8_APR_MAX_SERVICES || count != (length - base) / width ||
	    (length - base) % width) return EPROTO;
	for (uint32_t i = 0; i < count; i++) {
		const uint8_t *entry = p + base + width * i;
		/* Duplicate service IDs make the version ambiguous. Validate the
		 * entire list before publishing any entry into the result. */
		for (uint32_t j = 0; j < i; j++)
			if (read32(p + base + width * j) == read32(entry)) return EPROTO;
	}
	for (uint32_t i = 0; i < count; i++) {
		const uint8_t *entry = p + base + width * i;
		reply->services[i].id = read32(entry);
		reply->services[i].version = read32(entry + 4);
		reply->services[i].branch = width == 12 ? read32(entry + 8) : 0;
	}
	reply->num_services = count; reply->done = true;
	return 0;
}

/* Generic APPS/ADSP transactions. The response ports reverse the request. */
int
mi8_apr_encode_service(uint8_t service, uint16_t local, uint16_t remote,
    uint32_t token, uint32_t opcode, const void *payload, size_t length,
    uint8_t *packet, size_t capacity, size_t *bytes)
{
	if (!service || !token || !opcode || !packet || !bytes || (!payload && length) ||
	    length > 65535 - 20 || capacity < length + 20) return EINVAL;
	memset(packet, 0, length + 20);
	packet[0] = 0x50; packet[1] = 2;
	packet[2] = (uint8_t)(length + 20); packet[3] = (uint8_t)((length + 20) >> 8);
	packet[4] = packet[8] = service; packet[5] = 5; packet[9] = 4;
	packet[6] = local; packet[7] = local >> 8; packet[10] = remote; packet[11] = remote >> 8;
	write32(packet + 12, token); write32(packet + 16, opcode);
	if (length) memcpy(packet + 20, payload, length);
	*bytes = length + 20;
	return 0;
}

int
mi8_apr_expect(struct mi8_apr_pending *p, uint8_t service, uint16_t local, uint16_t remote,
    uint32_t token, uint32_t command, uint32_t response, size_t minimum, size_t maximum)
{
	if (!p || !service || !token || !command || !response || minimum > maximum || maximum > sizeof(p->payload)) return EINVAL;
	memset(p, 0, sizeof(*p));
	p->service = service; p->local_port = local; p->remote_port = remote;
	p->token = token; p->command = command; p->response = response;
	p->minimum = minimum; p->maximum = maximum; p->dsp_status = UINT32_MAX;
	return 0;
}

int
mi8_apr_receive_service(struct mi8_apr_pending *pending, const void *data, size_t length)
{
	const uint8_t *p = data;
	size_t hl, n;
	uint32_t opcode, status = UINT32_MAX;
	if (!pending || !p || pending->done || !pending->token) return EINVAL;
	if (length < 20 || length > 4096) return EPROTO;
	hl = (size_t)(p[0] >> 4) * 4;
	if ((p[0] & 15) != 1 || hl < 20 || hl > length ||
	    ((size_t)p[2] | (size_t)p[3] << 8) != length ||
	    p[4] != pending->service || p[5] != 4 || p[8] != pending->service || p[9] != 5 ||
	    ((uint16_t)p[6] | (uint16_t)p[7] << 8) != pending->remote_port ||
	    ((uint16_t)p[10] | (uint16_t)p[11] << 8) != pending->local_port ||
	    read32(p + 12) != pending->token) return EPROTO;
	opcode = read32(p + 16); n = length - hl;
	if (opcode == BASIC_REPLY) {
		if (n != 8 || read32(p + hl) != pending->command) return EPROTO;
		status = read32(p + hl + 4);
		if (!status && pending->response != BASIC_REPLY) return 0;
	} else if (opcode != pending->response) return EPROTO;
	if (n > sizeof(pending->payload) || (opcode != BASIC_REPLY && (n < pending->minimum || n > pending->maximum))) return EPROTO;
	/* For a requested basic response, its exact eight bytes are mandatory. */
	if (opcode == BASIC_REPLY && pending->response == BASIC_REPLY && (n < pending->minimum || n > pending->maximum)) return EPROTO;
	memcpy(pending->payload, p + hl, n); pending->payload_length = n;
	pending->dsp_status = status;
	pending->error = opcode != BASIC_REPLY || !status ? 0 : status == 3 ? ENOTSUP : EIO;
	pending->done = true;
	return 0;
}

int
mi8_apr_service_version(const struct mi8_apr_reply *core, uint32_t service, uint32_t expected)
{
	if (!core || core->num_services > MI8_APR_MAX_SERVICES) return EINVAL;
	for (uint32_t i = 0; i < core->num_services; i++)
		if (core->services[i].id == service) return core->services[i].version == expected ? 0 : EPROTONOSUPPORT;
	return ENOENT;
}

/* Protocol field layouts, independently encoded below (no compiler padding on wire). */
struct mi8_afe_i2s {
	uint32_t minor;
	uint16_t bits, line, stereo, ws;
	uint32_t rate;
	uint16_t format, reserved;
} __attribute__((packed));
struct mi8_afe_clock {
	uint32_t version, id, frequency;
	uint16_t attribute, root;
	uint32_t enable;
} __attribute__((packed));
_Static_assert(sizeof(struct mi8_afe_i2s) == 20, "I2S config is 20 bytes");
_Static_assert(sizeof(struct mi8_afe_clock) == 20, "AFE clock is 20 bytes");

int
mi8_afe_encode(unsigned action, uint32_t token, uint8_t *packet, size_t capacity, size_t *bytes)
{
	uint8_t payload[48] = { 0 };
	uint32_t opcode;
	size_t n = 48;
	if (action == MI8_AFE_START || action == MI8_AFE_STOP) {
		opcode = action == MI8_AFE_START ? 0x100e5 : 0x100e6;
		payload[0] = 6; payload[1] = 0x10; n = 4;
	} else if (action == MI8_AFE_CONFIG) {
		opcode = 0x100ef;
		payload[0] = 6; payload[1] = 0x10; payload[2] = 32;
		write32(payload + 16, 0x1020c); write32(payload + 20, 0x1020d); payload[24] = 20;
		write32(payload + 28, 1); payload[32] = 24; payload[34] = 1;
		payload[36] = 2; payload[38] = 1; write32(payload + 40, 48000);
	} else if (action == MI8_AFE_CLOCK_ON || action == MI8_AFE_CLOCK_OFF) {
		opcode = 0x100f3; write32(payload, 32);
		write32(payload + 16, 0x1028f); write32(payload + 20, 0x10290); payload[24] = 20;
		write32(payload + 28, 1); write32(payload + 32, 0x106); write32(payload + 36, 1536000);
		payload[40] = 1; write32(payload + 44, action == MI8_AFE_CLOCK_ON);
	} else return EINVAL;
	return mi8_apr_encode_service(4, 0, 0, token, opcode, payload, n, packet, capacity, bytes);
}

static bool play_ring;
static const struct mi8_pcm_session_ops *play_session_ops;
void mi8_audio_set_session(const struct mi8_pcm_session_ops *ops){play_session_ops=ops;}
static const struct mi8_pcm_clip_ops *play_clip;
void mi8_audio_set_clip(const struct mi8_pcm_clip_ops *ops) { play_clip=ops;if (ops) mi8_pcm_clip_reset(); }
void mi8_audio_set_ring(bool enabled) { play_ring=enabled; }
static const struct mi8_pcm_amp *play_amp;
void mi8_audio_set_amp(const struct mi8_pcm_amp *amp) { play_amp=amp; }

/* Rail/reset/clock handoff ownership claims.
 * Each resource tracked separately; cleanup only releases owned resources. */
struct audio_resource_claims {
	bool gpio_pins_58_61;
	bool gpio_pins_76_87_30;
	bool afe_clock_root;
	bool afe_port_0x1006;
	bool smmu_mapping;
	bool glink_channel;
	bool tas2557_power;
};

struct audio_session {
	const struct mi8_glink_cfg *io;
	struct mi8_glink *link;
	struct mi8_apr_reply reply;
	struct mi8_apr_pending *pending;
	bool afe_active, afe_event, play, canary, fatal_seen, muted, tone;
	const struct mi8_pcm_amp *amp;
	bool (*fatal)(void *);
	struct mi8_pcm_state *pcm;
	struct mi8_pcm_ops play_ops;
	const struct mi8_pcm_ops *memory_ops;
	uint64_t play_deadline, request_deadline;
	unsigned zero_periods; /* audio=2 (internal step 17): a long zero stream, no amp */
	bool (*alive)(void *);
	void *alive_ctx;
	uint32_t token, rejected;

	/* Lease/cancellation/containment (mirroring poco_tas_runtime/poco_tas_bus) */
	unsigned busy;
	bool stop_requested;
	bool quarantined;
	const char *quarantine_fault;
	struct audio_resource_claims claims;
};

static void
receive(void *ctx, const void *packet, size_t length)
{
	struct audio_session *session = ctx;
	if (session->play && session->pcm && mi8_pcm_receive(session->pcm, packet, length)) return;
	if (session->afe_active && !session->pending) session->afe_event = true;
	if (session->pending ? mi8_apr_receive_service(session->pending, packet, length) : mi8_apr_receive(&session->reply, packet, length)) {
		/* One bounded diagnostic for the first rejected packet. */
		if (!session->rejected) {
			const uint8_t *q = packet; uint32_t w[8] = { 0 };
			memcpy(w, q, length < 32 ? length : 32);
			if (session->io->log) session->io->log(session->io->ctx, "mi8au: rx rejected len=%u %08x %08x %08x %08x %08x %08x %08x %08x\n", (unsigned)length, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
		}
		session->rejected++;
	}
}

static bool
still_alive(struct audio_session *session)
{
	return !session->alive || session->alive(session->alive_ctx);
}

static uint64_t
time_us(struct audio_session *session)
{
	return session->io->now_us(session->io->ctx);
}

static int
ask(struct audio_session *session, uint32_t request, uint64_t deadline)
{
	uint8_t packet[20];
	int error;
	uint64_t now = time_us(session);
	uint32_t ms;
	if (now >= deadline || !still_alive(session)) return ETIMEDOUT;
	ms = (uint32_t)((deadline - now) / 1000);
	if (!ms) return ETIMEDOUT;
	if (ms > 1000) ms = 1000;
	mi8_apr_begin(&session->reply, request, ++session->token);
	mi8_apr_encode_request(packet, session->token, request);
	error = mi8_glink_raw_send(session->link, packet, sizeof(packet), ms);
	if (error) return error;
	while (!session->reply.done && time_us(session) < deadline && still_alive(session)) {
		struct mi8_glink_channel_status status;
		mi8_glink_poll_once(session->link);
		error = mi8_glink_raw_status(session->link, &status);
		if (error) return error;
		if (!session->reply.done) session->io->sleep_us(session->io->ctx, 1000);
	}
	return session->reply.done ? session->reply.error : ETIMEDOUT;
}

#define TELL(s, ...) do { if ((s).io->log) (s).io->log((s).io->ctx, __VA_ARGS__); } while (0)

static bool
teardown_fatal(struct audio_session *s)
{
	if (!s->play || !s->fatal || !s->fatal(s->alive_ctx)) return false;
	if (!s->fatal_seen) TELL((*s),"mi8rp: 13: ADSP fatal; APR teardown skipped, PAS shutdown required\n");
	s->fatal_seen=true;
	return true;
}

static int
service_request(struct audio_session *s, const uint8_t *packet, size_t bytes,
    struct mi8_apr_pending *pending, bool cleanup, bool *submitted)
{
	uint64_t deadline = time_us(s) + (s->play && cleanup ? 500000 : 1000000);
	if (s->play && !cleanup) {
		uint64_t limit = s->play_deadline;
		if (deadline > limit) deadline = limit;
	}
	if (s->request_deadline && deadline > s->request_deadline) deadline = s->request_deadline;
	int error;
	*submitted = false;
	s->pending = pending;
	uint32_t send_ms = 500;
	if (s->play || s->request_deadline) {
		uint64_t now = time_us(s);
		if (now >= deadline || deadline - now < 1000) { error = ETIMEDOUT; goto out; }
		if ((deadline-now)/1000 < send_ms) send_ms = (uint32_t)((deadline-now)/1000);
	}
	if (cleanup && teardown_fatal(s)) { error=EHOSTDOWN;goto out; }
	error = mi8_glink_raw_send(s->link, packet, bytes, send_ms);
	if (error) goto out;
	*submitted = true;
	while (!pending->done && time_us(s) < deadline) {
		struct mi8_glink_channel_status status;
		if (cleanup && teardown_fatal(s)) { error=EHOSTDOWN;goto out; }
		if (!cleanup && !still_alive(s)) { error = ENOTCONN; goto out; }
		mi8_glink_poll_once(s->link);
		error = mi8_glink_raw_status(s->link, &status);
		if (error) goto out;
		if (!pending->done) s->io->sleep_us(s->io->ctx, 1000);
	}
	error = pending->done ? pending->error : ETIMEDOUT;
out:
	s->pending = NULL;
	return error;
}

static int
afe_command(struct audio_session *s, unsigned action, bool cleanup, bool *uncertain)
{
	static const char *const names[] = { "invalid", "set i2s cfg", "clock 1536000 on", "port 0x1006 start", "port 0x1006 stop", "clock off" };
	uint8_t packet[68];
	struct mi8_apr_pending pending;
	size_t bytes;
	bool submitted = false;
	int error = mi8_afe_encode(action, ++s->token, packet, sizeof(packet), &bytes);
	*uncertain = false;
	if (error) return error;
	error = mi8_apr_expect(&pending, 4, 0, 0, s->token, read32(packet + 16), BASIC_REPLY, 8, 8);
	if (error) return error;
	error = service_request(s, packet, bytes, &pending, cleanup, &submitted);
	*uncertain = submitted && !pending.done;
	if (!error) TELL((*s), "mi8rp: 10: afe %s status=0\n", names[action]);
	else TELL((*s), "mi8rp: 10: afe %s errno=%d status=%#x%s\n", names[action], error, pending.dsp_status, *uncertain ? " Pending completion" : "");
	return error;
}

static uint64_t pcm_now(void *ctx) { return time_us(ctx); }
static void pcm_sleep(void *ctx, uint32_t us) { struct audio_session *s=ctx; s->io->sleep_us(s->io->ctx,us); }
static void pcm_tell(void *ctx, const char *text) { struct audio_session *s=ctx; TELL((*s), "mi8rp: 13: %s\n",text); }
static int
pcm_exchange(void *ctx, const uint8_t *packet, size_t bytes, struct mi8_apr_pending *pending,
    bool cleanup, uint64_t until, bool *submitted)
{
	struct audio_session *s=ctx; s->request_deadline=until;
	int error=service_request(s,packet,bytes,pending,cleanup,submitted);
	s->request_deadline=0; return error;
}
static int
pcm_send(void *ctx, const uint8_t *packet, size_t bytes, uint64_t until)
{
	struct audio_session *s=ctx; uint64_t now=time_us(s);
	if (!still_alive(s)) return ENOTCONN;
	if (now>=until || until-now<1000) return ETIMEDOUT;
	uint64_t ms=(until-now)/1000; if (ms>500) ms=500;
	return mi8_glink_raw_send(s->link,packet,bytes,(uint32_t)ms);
}
static int
pcm_poll(void *ctx)
{
	struct audio_session *s=ctx; struct mi8_glink_channel_status status;
	if (!still_alive(s)) return ENOTCONN;
	mi8_glink_poll_once(s->link); return mi8_glink_raw_status(s->link,&status);
}
static bool
pcm_begin(void *ctx, struct mi8_pcm_memory *memory)
{
	struct audio_session *s=ctx;
	if (s->memory_ops) return s->memory_ops->begin(s->memory_ops->ctx,memory);
#ifndef MI8_GLINK_HOST_TEST
	struct mi8_smmu_mapping *map=play_session_ops?mi8_rproc_audio_smmu_begin():mi8_audio_smmu_begin();
	if (!map) { TELL((*s), "mi8rp: 13: smmu begin refused: %s\n",mi8_audio_smmu_problem()); return false; }
	memory->buffer=map->mem.buffer; memory->address=MI8_PCM_ADDRESS;
	memcpy(memory->pages,map->mem.pages,sizeof(memory->pages)); memory->slot=map->slot;memory->bank=map->bank;
	s->claims.smmu_mapping = true;
	return true;
#else
	return false;
#endif
}
static void pcm_cache(void *ctx, size_t at, size_t bytes) {
	struct audio_session *s=ctx;
	if (s->memory_ops) s->memory_ops->cache(s->memory_ops->ctx,at,bytes);
#ifndef MI8_GLINK_HOST_TEST
	else mi8_audio_smmu_cache(at,bytes);
#endif
}
static bool pcm_fault(void *ctx, struct mi8_smmu_fault *fault) {
	struct audio_session *s=ctx;
	if (s->memory_ops) return s->memory_ops->fault(s->memory_ops->ctx,fault);
#ifndef MI8_GLINK_HOST_TEST
	/* begin returns the same persistent native mapping; do not re-enter it. */
	return mi8_audio_smmu_faults(fault);
#else
	return false;
#endif
}
static bool pcm_clear(void *ctx, uint32_t observed) {
	struct audio_session *s=ctx;
	if (s->memory_ops) return s->memory_ops->clear(s->memory_ops->ctx,observed);
#ifndef MI8_GLINK_HOST_TEST
	return mi8_audio_smmu_clear_faults(observed);
#else
	return false;
#endif
}
static bool pcm_end(void *ctx, bool safe) {
	struct audio_session *s=ctx;
	if (s->memory_ops) return s->memory_ops->end(s->memory_ops->ctx,safe);
#ifndef MI8_GLINK_HOST_TEST
	bool clean=play_session_ops?mi8_rproc_audio_smmu_end(safe):mi8_audio_smmu_end(safe);
	if (!clean) TELL((*s), "mi8rp: 13: smmu Pending: %s\n",mi8_audio_smmu_problem());
	return clean;
#else
	return false;
#endif
}
/* Lease/cancellation/containment model mirroring poco_tas_runtime/poco_tas_bus.
 * One global audio domain lease (atomic, never released on fault).
 * Owner/reentry gates, cancellation, first-fault quarantine retaining resources. */
static uintptr_t audio_domain;
static bool audio_lease_held;
static uintptr_t audio_lease_owner;

static bool
audio_lease_enter(struct audio_session *s)
{
	unsigned expected = 0;
	return __atomic_compare_exchange_n(&s->busy, &expected, 1, false,
		__ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}

static void
audio_lease_leave(struct audio_session *s)
{
	__atomic_store_n(&s->busy, 0, __ATOMIC_RELEASE);
}

static void
audio_request_stop(struct audio_session *s)
{
	if (s) __atomic_store_n(&s->stop_requested, 1, __ATOMIC_RELEASE);
}

static bool
audio_cancelled(struct audio_session *s)
{
	return __atomic_load_n(&s->stop_requested, __ATOMIC_ACQUIRE) != 0;
}

/* First-fault quarantine: on any fault, retain all resources for this boot.
 * No automatic retries. Cleanup only acts on resources this session acquired. */
static bool
audio_quarantine(struct audio_session *s, const char *fault)
{
	if (!s->quarantined) {
		s->quarantined = true;
		s->quarantine_fault = fault;
		TELL((*s), "mi8rp: audio quarantine: %s\n", fault);
	}
	return false;
}

static struct audio_resource_claims play_claims, last_play_claims;

/* One serialized play worker owns this state through the outer PAS shutdown.
 * Copy callback tables: the caller's cfg and AFE stack frames may have returned. */
static struct audio_session play_session;
static struct mi8_pcm_state play_pcm;
static struct mi8_glink_cfg play_cfg;
static struct mi8_pcm_ops play_memory_ops;
static bool play_live, last_play_clean, last_play_proven, last_afe_clean, last_smmu_clean;
static char last_cleanup[160];
const char *mi8_audio_play_cleanup(void) { return last_cleanup; }
static uint64_t last_play_teardown;
uint64_t mi8_audio_play_teardown_end(void) { return last_play_teardown; }
bool mi8_audio_play_proven(void) { return last_play_proven; }
/* All periods returned without error and the stream closed and unmapped (before the SMMU end). */
bool mi8_audio_play_completed(void) { return play_pcm.result.completed; }
bool mi8_audio_play_needs_finish(void) { return play_live; }

bool
mi8_audio_finish_play(bool pas_shutdown)
{
	if (play_live) {
		bool inert=mi8_pcm_finish(&play_pcm,pas_shutdown);
		last_smmu_clean=inert;
		/* After reset there is no peer to ACK a close. Destroy sends one
		 * best-effort CLOSE and drops only the local GLINK allocations. */
		mi8_glink_destroy(play_session.link);
		play_session.link=NULL;
		TELL(play_session,"mi8rp: 9: channel close local after PAS shutdown %s; peer ACK not awaited\n",pas_shutdown?"ok":"FAILED");
		play_live=false;
	}
	/* Release TAS2557 power claim after session completion */
	play_session.claims.tas2557_power = false;
	last_play_clean=last_afe_clean && last_smmu_clean;
	char missing[96]={0};size_t used=0;
	if (!last_afe_clean) used=(size_t)snprintf(missing,sizeof(missing),"%s",play_session.fatal_seen?"AFE: DSP fatal":"AFE");
	if (!pas_shutdown) used+=(size_t)snprintf(missing+used,sizeof(missing)-used,"%sPAS",used?", ":"");
	if (!last_smmu_clean) (void)snprintf(missing+used,sizeof(missing)-used,"%sSMMU",used?", ":"");
	if (*missing) snprintf(last_cleanup,sizeof(last_cleanup),"Pending (%s)",missing);
	else snprintf(last_cleanup,sizeof(last_cleanup),"complete");
	return last_play_clean;
}

void
mi8_audio_set_tas_power_claim(bool claim)
{
	play_session.claims.tas2557_power = claim;
}

static bool
afe_sequence(struct audio_session *s, const struct mi8_audio_pin_ops *pins)
{
	uint32_t cfg[4], io[4], at_cfg, at_io, amp[3];
	static const unsigned amp_pins[] = { 76, 87, 30 };
	s->play_ops = (struct mi8_pcm_ops){s,pcm_now,pcm_sleep,pcm_exchange,pcm_send,pcm_poll,pcm_tell,
	    pcm_begin,pcm_cache,pcm_fault,pcm_clear,pcm_end};
	unsigned changed = 0;
	bool clock_attempted = false, started = false, uncertain = false;
	bool success = false, clean = true, pins_clean = true;
	int error = mi8_apr_service_version(&s->reply, 4, 2);
	if (error) { TELL((*s), "mi8rp: 10: AFE version mismatch/missing errno=%d; no pins touched\n", error); return false; }
	if (s->play && (mi8_apr_service_version(&s->reply, 7, 1) || mi8_apr_service_version(&s->reply, 8, 2))) {
		TELL((*s), "mi8rp: 13: ASM/ADM version mismatch/missing; no pins touched\n"); return false;
	}
	if (!pins || !pins->read || !pins->write) return false;
	for (unsigned i = 0; i < 3; i++) {
		if (!pins->read(pins->ctx, amp_pins[i], &at_cfg, &amp[i])) {
			TELL((*s), "mi8rp: 10: amp pin %u read failed; no pins touched\n", amp_pins[i]); return false;
		}
	}
	TELL((*s), "mi8rp: 10: amp pins: reset76=%u spkid87=%u irq30=%u (read only)\n", amp[0] & 1, amp[1] & 1, amp[2] & 1);
	if ((amp[0] & 1) && !((s->muted && s->amp && s->amp->held()) || (play_clip && play_clip->held()) || (play_session_ops && play_session_ops->held()))) { TELL((*s), "mi8rp: 10: amp reset is not low; AFE skipped\n"); return false; }
	for (unsigned i = 0; i < 4; i++) {
		if (!pins->read(pins->ctx, 58 + i, &cfg[i], &io[i])) {
			TELL((*s), "mi8rp: 10: pin %u read failed; no pins touched\n", 58 + i); return false;
		}
	}
	TELL((*s), "mi8rp: 10: pins 58..61 before CFG=%#x/%#x/%#x/%#x IO=%#x/%#x/%#x/%#x\n",
	    cfg[0], cfg[1], cfg[2], cfg[3], io[0], io[1], io[2], io[3]);

	/* Claim ownership of rail/reset/clock resources */
	s->claims.gpio_pins_58_61 = true;
	s->claims.gpio_pins_76_87_30 = true;

	/* Claim GLINK channel */
	s->claims.glink_channel = true;
	s->afe_active = true;
	for (unsigned i = 0; i < 4; i++) {
		/* DT: no pull, function1, 8mA; only clocks have output-high.
		 * The data nodes do not request an OE change; preserve theirs. */
		uint32_t next = (cfg[i] & ~(3u | (15u << 2) | (7u << 6))) | 4u | (3u << 6);
		uint32_t level = io[i];
		if (i < 2) { next |= 1u << 9; level |= 2; }
		changed = i + 1; /* A failed write may have partially reached hardware. */
		if (!pins->write(pins->ctx, 58 + i, next, level) ||
		    !pins->read(pins->ctx, 58 + i, &at_cfg, &at_io) || at_cfg != next || ((at_io ^ level) & 2)) {
			TELL((*s), "mi8rp: 10: pin %u qua_mi2s write/readback failed\n", 58 + i); goto out;
		}
	}
	TELL((*s), "mi8rp: 10: pins 58..61 qua_mi2s readback verified; MCLK57 unchanged\n");
	/* Linux machine startup enables IBIT before q6afe_port_start configures I2S. */
	clock_attempted = true;
	s->claims.afe_clock_root = true;
	if (afe_command(s, MI8_AFE_CLOCK_ON, false, &uncertain)) goto out;
	s->claims.afe_port_0x1006 = true;
	if (afe_command(s, MI8_AFE_CONFIG, false, &uncertain)) goto out;
	error = afe_command(s, MI8_AFE_START, false, &uncertain);
	started = !error || uncertain;
	if (error) goto out;
	if (s->play) {
		if(s->zero_periods && play_session_ops) success=mi8_pcm_run_session(s->pcm,&s->play_ops,s->play_deadline,play_session_ops);
		else if (s->zero_periods && play_clip) success=mi8_pcm_run_clip(s->pcm,&s->play_ops,s->play_deadline,play_clip);
		else if (s->tone) success=mi8_pcm_run_tone(s->pcm,&s->play_ops,s->play_deadline,s->amp);
		else if (s->muted) success=mi8_pcm_run_muted(s->pcm,&s->play_ops,s->play_deadline,s->amp);
		else if (s->zero_periods && play_ring) success=mi8_pcm_run_ring(s->pcm,&s->play_ops,s->play_deadline);
		else if (s->zero_periods) success=mi8_pcm_run_zero(s->pcm,&s->play_ops,s->play_deadline,s->zero_periods);
		else success=mi8_pcm_run(s->pcm,&s->play_ops,s->play_deadline,s->canary);
		goto out;
	}
	{
		uint64_t until = time_us(s) + 2000000;
		while (time_us(s) < until) {
			struct mi8_glink_channel_status status;
			if (!still_alive(s)) { TELL((*s), "mi8rp: 10: DSP stopped during hold\n"); goto out; }
			mi8_glink_poll_once(s->link);
			if (s->afe_event) { TELL((*s), "mi8rp: 10: unexpected APR event during hold\n"); goto out; }
			if (mi8_glink_raw_status(s->link, &status)) { TELL((*s), "mi8rp: 10: channel lost during hold\n"); goto out; }
			s->io->sleep_us(s->io->ctx, 1000);
		}
	}
	success = true;
out:
	if(play_session_ops){if(!success && play_session_ops->fault)play_session_ops->fault();play_session_ops->stop();(void)play_session_ops->join();}
	if (play_clip) play_clip->stop();
	if (s->amp) s->amp->stop();
	if (started && afe_command(s, MI8_AFE_STOP, true, &uncertain)) {
		clean = false; TELL((*s), "mi8rp: 10: Pending DEVICE_STOP; DSP shutdown still required\n");
	}
	if (clock_attempted && afe_command(s, MI8_AFE_CLOCK_OFF, true, &uncertain)) {
		clean = false; TELL((*s), "mi8rp: 10: Pending clock disable; DSP shutdown still required\n");
	}
	while (changed) {
		unsigned i = --changed;
		if (!pins->write(pins->ctx, 58 + i, cfg[i], io[i]) ||
		    !pins->read(pins->ctx, 58 + i, &at_cfg, &at_io) || at_cfg != cfg[i] || ((at_io ^ io[i]) & 2)) {
			clean = pins_clean = false; TELL((*s), "mi8rp: 10: Pending pin %u CFG/output latch restore\n", 58 + i);
		}
	}
	if (s->play) {
		/* A refused begin may itself have retained a prior reservation. */
		last_afe_clean=clean;
		last_smmu_clean=!s->pcm->io || s->pcm->mapped;
		if (s->pcm->mapped && !s->pcm->result.deferred) {
			if (!mi8_pcm_finish(s->pcm,false)) clean=last_smmu_clean=false;
		}
		last_play_clean=last_afe_clean && last_smmu_clean;
		last_play_proven=s->pcm->result.proven;
		last_play_claims = s->claims;
	}
	if (clean || (s->play && pins_clean)) TELL((*s), "mi8rp: 10: pins restored (CFG and output latches)\n");
	TELL((*s), s->play ? "mi8rp: 13: AFE %s\n" : "mi8rp: step 10 AFE %s\n", success && clean ? "completed" : clean ? "FAILED; cleanup acknowledged" : "FAILED; cleanup Pending");
	s->afe_active = false;
	return success && clean;
}

static bool
audio_run(const struct mi8_glink_cfg *cfg, bool (*alive)(void *), void *alive_ctx, const struct mi8_audio_pin_ops *pins, bool play, const struct mi8_pcm_ops *memory_ops, uint64_t play_until, unsigned step, bool (*fatal)(void *))
{
	static const uint32_t intents[20] = {
		512, 512, 512, 512, 512, 512, 512, 512, 512, 512,
		512, 512, 512, 512, 512, 512, 512, 512, 512, 512
	};
	/* Only the single ADSP diagnostic/playback worker enters audio_run.
	 * Non-play sessions are cleared on every entry, just like play_session. */
	static struct audio_session local_session;
	struct audio_session *session=play?&play_session:&local_session;
	struct mi8_glink_cfg transport;
	struct mi8_glink_channel_status status = { 0 };
	uint64_t deadline, core_end, now;
	int error, closed;
	bool success = false;
	const char *phase = "create";
	unsigned found = 0;
	if (!cfg || !cfg->now_us || !cfg->sleep_us) return false;
	if (play && play_live) return false;
	if (play) {
		play_cfg=*cfg;cfg=&play_cfg;
		if (memory_ops) { play_memory_ops=*memory_ops;memory_ops=&play_memory_ops; }
	}
	memset(session, 0, sizeof(*session));
	session->io = cfg; session->alive = alive; session->alive_ctx = alive_ctx;
	if (play) {
		memset(&play_pcm,0,sizeof(play_pcm));last_play_proven=false;last_play_clean=false;
		last_afe_clean=last_smmu_clean=true;*last_cleanup=0;
		session->canary=step==13;session->fatal=fatal;
		session->tone=step==16;session->muted=step==15 || session->tone;session->amp=session->muted?play_amp:NULL;
		session->zero_periods=step==17?3000:0;
		session->play=true;session->pcm=&play_pcm;session->memory_ops=memory_ops;
		session->play_deadline=play_until>3000000?play_until-3000000:0;
		last_play_teardown=play_until;
	}
	transport = *cfg;
	/* Low-level per-intent logs would fill the loader's 32 KiB log. Report
	 * the phase and status here once; never print a packet in a retry loop. */
	transport.log = cfg->log; /* Raw GLINK filters to errors and bounded summaries. */
	transport.raw.name = "apr_audio_svc"; transport.raw.local_cid = 2;
	transport.raw.intent_sizes = intents; transport.raw.intent_count = 20;
	transport.raw.receive = receive; transport.raw.ctx = session;
	session->link = mi8_glink_create(&transport);
	if (!session->link) { TELL((*session), "mi8rp: 9: create failed\n"); return false; }
	error = mi8_glink_start(session->link);
	if (error) goto out;
	phase = "GLINK version/open";
	deadline = time_us(session) + 8000000ull;
	if (play && deadline>session->play_deadline) deadline=session->play_deadline;
	do {
		mi8_glink_poll_once(session->link);
		error = mi8_glink_raw_status(session->link, &status);
		if (error != EAGAIN || !still_alive(session)) break;
		cfg->sleep_us(cfg->ctx, 1000);
	} while (time_us(session) < deadline);
	if (error || !still_alive(session)) { if (!error || error == EAGAIN) error = ETIMEDOUT; goto out; }
	TELL((*session), "mi8rp: 9: apr_audio_svc open both ways (local %u remote %u)\n", status.local_cid, status.remote_cid);
	core_end = time_us(session) + 5000000ull;
	if (play && core_end>session->play_deadline) core_end=session->play_deadline;
	phase = "GET_STATE/intent";
	if (play && (core_end <= time_us(session) || core_end-time_us(session)<2000000)) { error=ETIMEDOUT;goto out; }
	do {
		now = time_us(session);
		deadline = now + 500000;
		if (deadline > core_end - 2000000) deadline = core_end - 2000000;
		error = ask(session, GET_STATE, deadline);
		if (!error && session->reply.state == 1) break;
		if (error && error != ETIMEDOUT) goto out;
		if (time_us(session) + 200000 >= core_end - 2000000) break;
		cfg->sleep_us(cfg->ctx, 200000);
	} while (still_alive(session));
	if (error || session->reply.state != 1) { if (!error) error = ETIMEDOUT; goto out; }
	TELL((*session), "mi8rp: 9: core state=1\n");
	phase = "GET_FWK_VERSION/intent";
	deadline = time_us(session) + 1000000;
	if (deadline > core_end) deadline = core_end;
	error = ask(session, GET_FWK, deadline);
	if (error == ENOTSUP && !play) {
		phase = "GET_VERSIONS/intent";
		error = ask(session, GET_VERSIONS, core_end);
	}
	if (error) goto out;
	for (uint32_t i = 0; i < session->reply.num_services; i++) {
		const struct mi8_audio_service *service = &session->reply.services[i];
		const char *name = service->id == 4 ? "AFE" : service->id == 7 ? "ASM" : service->id == 8 ? "ADM" : NULL;
		if (!name) continue;
		TELL((*session), "mi8rp: 9: service %s=%u version=%#x branch=%#x\n", name, service->id, service->version, service->branch);
		found++;
	}
	if (found != 3) { phase = "required services missing"; error = ENOENT; goto out; }
	TELL((*session), "mi8rp: 9: parsed %u complete service entries, rejected %u unrelated/bad packets\n", session->reply.num_services, session->rejected);
	success = true;
	if (pins && !afe_sequence(session, pins)) { success = false; phase = "AFE step10"; error = EIO; }
out:
	if (!success) TELL((*session), "mi8rp: 9: failed at %s errno=%d version=%u peer=%u rejected=%u\n", phase, error, status.negotiated, status.remote_cid, session->rejected);
	uint32_t close_ms=1000;
	if (play) {
		/* Independent stop-ack/PAS/AOP budget after bounded service cleanup. */
		last_play_teardown=time_us(session)+4000000;
		if (play_pcm.mapped && play_pcm.result.deferred) {
			play_live=true;
			return success;
		}
		close_ms=500;
	}
	closed = mi8_glink_raw_close(session->link, close_ms);
	if (pins && closed) TELL((*session), "mi8rp: 10: Pending GLINK_CLOSE_ACK errno=%d; DSP shutdown follows\n", closed);
	TELL((*session), "mi8rp: 9: channel close errno=%d; DSP shutdown follows\n", closed);
	mi8_glink_destroy(session->link);
	return success && !closed;
}

/* The step9 entry and its log/timing policy remain unchanged. */
bool
mi8_audio_run(const struct mi8_glink_cfg *cfg, bool (*alive)(void *), void *ctx)
{
#ifndef MI8_GLINK_HOST_TEST
	if (!hakios_mi8_audio_startup_ready(hakios_board())) return false;
#endif
	return audio_run(cfg, alive, ctx, NULL, false, NULL, 0, 0, NULL);
}

#ifndef MI8_GLINK_HOST_TEST
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <vm/vm_kern.h>
extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
struct native_audio_pins { vm_offset_t pages[7]; };
static struct native_audio_pins native;
static const unsigned native_pin_numbers[] = { 58, 59, 60, 61, 76, 87, 30 };

static vm_offset_t
native_pin_page(struct native_audio_pins *p, unsigned pin)
{
	for (unsigned i = 0; i < 7; i++) if (pin == native_pin_numbers[i]) {
		/* Same per-pin TLMM mapping as mi8_fts; Linux SDM845 tiles. */
		if (!p->pages[i]) p->pages[i] = ml_io_map(0x03400000ul +
		    (i < 4 ? 0x00500000ul : 0x00100000ul) + pin * 0x1000ul, 0x1000);
		return p->pages[i];
	}
	return 0;
}

static bool
native_pin_read(void *ctx, unsigned pin, uint32_t *cfg, uint32_t *io)
{
	vm_offset_t at = native_pin_page(ctx, pin);
	if (!at) return false;
	*cfg = pin >= 58 && pin <= 61 ? *(volatile uint32_t *)at : 0;
	*io = *(volatile uint32_t *)(at + 4);
	return true;
}

static bool
native_pin_write(void *ctx, unsigned pin, uint32_t cfg, uint32_t io)
{
	vm_offset_t at;
	if (pin < 58 || pin > 61) return false;
	at = native_pin_page(ctx, pin);
	if (!at) return false;
	/* Output latch first, then OE/mux, like mi8_fts:pin_set. */
	*(volatile uint32_t *)(at + 4) = io;
	__asm__ volatile("dsb sy" ::: "memory");
	*(volatile uint32_t *)at = cfg;
	__asm__ volatile("dsb sy" ::: "memory");
	return true;
}
#endif

bool
mi8_audio_run_afe(const struct mi8_glink_cfg *cfg, bool (*alive)(void *), void *ctx,
    const struct mi8_audio_pin_ops *pins)
{
#ifndef MI8_GLINK_HOST_TEST
	if (!hakios_mi8_audio_startup_ready(hakios_board())) return false;
	/* ml_io_map gives permanent, not page-aligned mappings (16 KB kernel pages): they are never unmapped (ml_io_unmap
	 * panics in pmap on them, run 20261111-audio-afe-01), only kept for the next call. */
	struct mi8_audio_pin_ops ops = { native_pin_read, native_pin_write, &native };
	if (pins) return audio_run(cfg, alive, ctx, pins, false, NULL, 0, 0, NULL);
	return audio_run(cfg, alive, ctx, &ops, false, NULL, 0, 0, NULL);
#else
	return pins && audio_run(cfg, alive, ctx, pins, false, NULL, 0, 0, NULL);
#endif
}

bool
mi8_audio_run_play(const struct mi8_glink_cfg *cfg, bool (*alive)(void *), void *ctx,
    const struct mi8_audio_pin_ops *pins, const struct mi8_pcm_ops *memory_ops, uint64_t until, unsigned step, bool (*fatal)(void *))
{
#ifndef MI8_GLINK_HOST_TEST
	if (!hakios_mi8_audio_startup_ready(hakios_board())) return false;
	struct mi8_audio_pin_ops ops = { native_pin_read,native_pin_write,&native };
	bool okay=audio_run(cfg,alive,ctx,pins?pins:&ops,true,memory_ops,until,step,fatal);
#else
	bool okay=pins && memory_ops && audio_run(cfg,alive,ctx,pins,true,memory_ops,until,step,fatal);
#endif
	if ((step==15 || step==16) && play_amp) play_amp->stop();
	return okay;
}
