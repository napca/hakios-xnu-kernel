/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 yanei */
/* APR core handshake and explicit AFE MI2S control. The muted check uses explicit worker-owned amplifier callbacks. */
#ifndef MI8_AUDIO_H
#define MI8_AUDIO_H
#include "mi8_glink.h"

struct mi8_pcm_amp;
void mi8_audio_set_ring(bool);
struct mi8_pcm_clip_ops;
struct mi8_pcm_session_ops;
void mi8_audio_set_session(const struct mi8_pcm_session_ops *);
void mi8_audio_set_clip(const struct mi8_pcm_clip_ops *);
void mi8_audio_set_amp(const struct mi8_pcm_amp *);

#define MI8_APR_MAX_SERVICES 256u
struct mi8_audio_service {
	uint32_t id, version, branch;
};
struct mi8_apr_reply {
	uint32_t request, response, token, state, num_services, dsp_status;
	bool done;
	int error;
	struct mi8_audio_service services[MI8_APR_MAX_SERVICES];
};
int mi8_apr_encode_request(uint8_t packet[20], uint32_t token, uint32_t opcode);
void mi8_apr_begin(struct mi8_apr_reply *, uint32_t request, uint32_t token);
/* Invalid/unrelated replies leave the pending request untouched. */
int mi8_apr_receive(struct mi8_apr_reply *, const void *, size_t);
/* Bounded generic APPS->ADSP transactions; response payload is never truncated. */
struct mi8_apr_pending {
	uint8_t service;
	uint16_t local_port, remote_port;
	uint32_t token, command, response, dsp_status;
	size_t minimum, maximum, payload_length;
	bool done;
	int error;
	uint8_t payload[512];
};
int mi8_apr_encode_service(uint8_t, uint16_t, uint16_t, uint32_t, uint32_t,
    const void *, size_t, uint8_t *, size_t, size_t *);
int mi8_apr_expect(struct mi8_apr_pending *, uint8_t, uint16_t, uint16_t,
    uint32_t, uint32_t, uint32_t, size_t, size_t);
int mi8_apr_receive_service(struct mi8_apr_pending *, const void *, size_t);
int mi8_apr_service_version(const struct mi8_apr_reply *, uint32_t, uint32_t);
enum { MI8_AFE_CONFIG = 1, MI8_AFE_CLOCK_ON, MI8_AFE_START, MI8_AFE_STOP, MI8_AFE_CLOCK_OFF };
int mi8_afe_encode(unsigned, uint32_t, uint8_t *, size_t, size_t *);
/* read accepts only the four MI2S pins and three read-only amp observations;
 * write accepts 58..61 only. NULL selects native TLMM access in kernel builds. */
struct mi8_audio_pin_ops {
	bool (*read)(void *, unsigned, uint32_t *, uint32_t *);
	bool (*write)(void *, unsigned, uint32_t, uint32_t);
	void *ctx;
};
struct mi8_pcm_ops;
bool mi8_audio_play_proven(void);
bool mi8_audio_play_completed(void);
const char *mi8_audio_play_cleanup(void);
uint64_t mi8_audio_play_teardown_end(void);
/* Finish must run after the caller attempts PAS shutdown. Callbacks and their
 * contexts stay valid until finish returns; callback tables are copied. The
 * caller serializes run/finish and the SMMU lifetime with other claimants. */
bool mi8_audio_play_needs_finish(void);
bool mi8_audio_finish_play(bool pas_shutdown);
void mi8_audio_set_tas_power_claim(bool claim);
bool mi8_audio_run_play(const struct mi8_glink_cfg *, bool (*)(void *), void *, const struct mi8_audio_pin_ops *, const struct mi8_pcm_ops *, uint64_t, unsigned step, bool (*fatal)(void *));
bool mi8_audio_run_afe(const struct mi8_glink_cfg *, bool (*)(void *), void *, const struct mi8_audio_pin_ops *);
/* Synchronous and bounded; caller owns DSP boot/shutdown. cfg callbacks must
 * remain valid until return. alive is polled for fatal/lifecycle cancellation. */
bool mi8_audio_run(const struct mi8_glink_cfg *, bool (*alive)(void *), void *);
#endif
