/* Pure diagnostic selection; does not change rendering or profiling work. */
#ifndef HAKIOS_PROFILE_LOG_H
#define HAKIOS_PROFILE_LOG_H
#include <stdbool.h>
#include <string.h>
static inline bool
hm_profile_log_selected(const char *process, const char *message)
{
	if (strcmp(process, "backboardd") != 0) return false;
	/* Keep summary, encode/queue timings, slowest passes, timeline and canaries.
	 * Texture inventories and full pass lists crowd out first-change evidence. */
	return strncmp(message, "canary:", 7) == 0 ||
	    strncmp(message, "timeline: made ", 15) == 0 ||
	    (strncmp(message, "fps: ", 5) == 0 && strstr(message, "frames/s over") != NULL) ||
	    strncmp(message, "fps: ... gaps between commits", 29) == 0 ||
	    strncmp(message, "fps: ... passes timed by the GPU:", 32) == 0;
}
#endif
