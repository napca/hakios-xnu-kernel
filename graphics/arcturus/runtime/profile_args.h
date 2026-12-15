/* Profiling is opt-in: matching a substring (notably metal_fps=0) must not
 * insert per-pass GPU waits into an otherwise unprofiled frame. Plain C so the
 * exact parser used by the Objective-C plug-in is also covered on the host. */
#ifndef HAKIOS_PROFILE_ARGS_H
#define HAKIOS_PROFILE_ARGS_H

#include <string.h>

/* An optional exact process selector keeps other clients' timestamp packets
 * and profiling waits out of a compositor-only experiment. No selector keeps
 * the historical all-client behavior. Malformed/empty selectors fail closed. */
static inline int
hm_profile_process_selected(const char *args, const char *process)
{
	while (*args != 0) {
		while (*args == ' ' || *args == '\t' || *args == '\n' || *args == '\r') args++;
		const char *end = args;
		while (*end != 0 && *end != ' ' && *end != '\t' && *end != '\n' && *end != '\r') end++;
		const size_t key = sizeof("metal_profile_proc=") - 1;
		const size_t n = (size_t)(end - args);
		if (n == key - 1 && memcmp(args, "metal_profile_proc", key - 1) == 0) return 0;
		if (n >= key && memcmp(args, "metal_profile_proc=", key) == 0) {
			return process != NULL && process[0] != 0 && n - key == strlen(process) &&
			    memcmp(args + key, process, n - key) == 0;
		}
		args = end;
	}
	return 1;
}

static inline int
hm_profile_args_on(const char *args)
{
	while (*args != 0) {
		while (*args == ' ' || *args == '\t' || *args == '\n' || *args == '\r') args++;
		const char *end = args;
		while (*end != 0 && *end != ' ' && *end != '\t' && *end != '\n' && *end != '\r') end++;
		const size_t n = (size_t)(end - args);
		if (n == 9 && memcmp(args, "metal_fps", 9) == 0) return 1;
		if (n > 10 && memcmp(args, "metal_fps=", 10) == 0) {
			static const char *const modes[] = { "1", "draws", "passes", "timeline", "timeline,draws", "mainpass" };
			for (unsigned i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
				if (n - 10 == strlen(modes[i]) && memcmp(args + 10, modes[i], n - 10) == 0) return 1;
			}
			return 0;
		}
		args = end;
	}
	return 0;
}

#endif
