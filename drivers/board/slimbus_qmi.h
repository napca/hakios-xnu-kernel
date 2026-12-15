/* ADSP SLIMbus QMI wire protocol, shared with the host tests.
 * Fajita's mic_slimbus_power and Linux qcom-ngd-ctrl.c describe the same
 * service. No board pins, amplifier setup, DMA or Linux implementation here. */
#ifndef HAKIOS_SLIMBUS_QMI_H
#define HAKIOS_SLIMBUS_QMI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define HAKIOS_SLIM_SERVICE 0x301u
#define HAKIOS_SLIM_SELECT  0x20u
#define HAKIOS_SLIM_POWER   0x21u

static inline uint16_t
hakios_slim_u16(const uint8_t *p)
{
	return (uint16_t)(p[0] | (uint16_t)p[1] << 8);
}

/* SELECT: instance, ADSP MASTER (2). POWER: ACTIVE (2) / INACTIVE (1),
 * with the protocol's optional SYNCHRONOUS (1) response explicitly requested. */
static inline size_t
hakios_slim_request(uint8_t packet[21], uint16_t txn, uint16_t message, uint32_t instance, bool on)
{
	if (txn == 0 || (message != HAKIOS_SLIM_SELECT && message != HAKIOS_SLIM_POWER)) return 0;
	packet[0] = 0;
	packet[1] = (uint8_t)txn; packet[2] = (uint8_t)(txn >> 8);
	packet[3] = (uint8_t)message; packet[4] = (uint8_t)(message >> 8);
	packet[5] = 14; packet[6] = 0;
	packet[7] = 1; packet[8] = 4; packet[9] = 0;
	uint32_t value = message == HAKIOS_SLIM_SELECT ? instance : on ? 2 : 1;
	for (unsigned i = 0; i < 4; i++) packet[10 + i] = (uint8_t)(value >> (8 * i));
	packet[14] = 0x10; packet[15] = 4; packet[16] = 0;
	packet[17] = message == HAKIOS_SLIM_SELECT ? 2 : 1;
	packet[18] = packet[19] = packet[20] = 0;
	return 21;
}

/* A malformed, unrelated or incomplete response never becomes success. Parse
 * the WHOLE TLV envelope before publishing; unknown well-formed TLVs are legal. */
static inline bool
hakios_slim_response(const uint8_t *packet, size_t length, uint16_t txn, uint16_t message,
    uint16_t *result, uint16_t *error)
{
	if (packet == NULL || length < 7 || packet[0] != 2 || txn == 0 ||
	    hakios_slim_u16(packet + 1) != txn || hakios_slim_u16(packet + 3) != message ||
	    hakios_slim_u16(packet + 5) != length - 7) return false;
	bool found = false;
	uint16_t r = 0, e = 0;
	for (size_t at = 7; at < length;) {
		if (length - at < 3) return false;
		size_t size = hakios_slim_u16(packet + at + 1);
		uint8_t type = packet[at];
		at += 3;
		if (size > length - at) return false;
		if (type == 2) {
			if (found || size != 4) return false;
			r = hakios_slim_u16(packet + at);
			e = hakios_slim_u16(packet + at + 2);
			found = true;
		}
		at += size;
	}
	if (!found) return false;
	*result = r; *error = e;
	return true;
}

#endif
