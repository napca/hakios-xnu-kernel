/* Diagnostic identity only; GPU admission and register selection remain in the core. */
#ifndef ARCTURUS_CHIP_NAME_H
#define ARCTURUS_CHIP_NAME_H
#include <stdint.h>

static inline const char *
hm_chip_name(uint64_t chip)
{
	if (chip == 0x06030001ull) return "Adreno 630";
	if (chip == 0x06030500ull) return "Adreno 642L";
	return "Adreno";
}
#endif
