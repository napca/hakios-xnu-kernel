/* Startup timing is independent of metal_fps: no GPU timestamps or waits. */
#ifndef HAKIOS_BOOT_TIMING_H
#define HAKIOS_BOOT_TIMING_H

#include <string.h>

#define HM_BOOT_TIMING_LIMIT 128u

static inline int
hm_boot_timing_selected(const char *args, const char *process)
{
	if (args == NULL || process == NULL ||
	    (strcmp(process, "backboardd") != 0 && strcmp(process, "SpringBoard") != 0 &&
	     strcmp(process, "iconservicesagent") != 0)) return 0;
	unsigned found = 0;
	while (*args != 0) {
		while (*args == ' ' || *args == '\t' || *args == '\n' || *args == '\r') args++;
		const char *end = args;
		while (*end != 0 && *end != ' ' && *end != '\t' && *end != '\n' && *end != '\r') end++;
		const size_t n = (size_t)(end - args), key = sizeof("metal_boot_timing") - 1;
		if (n >= key && memcmp(args, "metal_boot_timing", key) == 0 && (n == key || args[key] == '=')) {
			if (n != key + 2 || args[key + 1] != '1' || ++found != 1) return 0;
		}
		args = end;
	}
	return found == 1;
}

/* Saturating admission: at most LIMIT begin/end pairs even under concurrency. */
static inline unsigned
hm_boot_timing_claim(unsigned *used)
{
	unsigned value = __atomic_load_n(used, __ATOMIC_RELAXED);
	while (value < HM_BOOT_TIMING_LIMIT) {
		if (__atomic_compare_exchange_n(used, &value, value + 1, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return value + 1;
	}
	return 0;
}

#endif
