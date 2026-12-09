/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 yanei */
#ifndef MI8_AUDIO_SINK_H
#define MI8_AUDIO_SINK_H
void mi8_audio_sink_init(void);
bool mi8_audio_ring_requested(void);
/* Bounded atomic snapshot; no locks, allocation, console or device access. */
unsigned mi8_audio_sink_summary(char *out, unsigned capacity);
#endif
