/* Pure diagnostic selection; does not change rendering or profiling work. */
#ifndef HAKIOS_PROFILE_LOG_H
#define HAKIOS_PROFILE_LOG_H
#include <stdbool.h>
#include <string.h>
static inline bool
hm_profile_log_selected(const char *process, const char *message)
{
	/* Focus is not an error-suppression switch. Keep startup, refusals and
	 * failures in every client, and never spend the timing budget on them. */
	if (strncmp(message, "canary:", 7) == 0) return true;
	if (strncmp(message, "fps:", 4) != 0 && strncmp(message, "timeline:", 9) != 0 &&
	    strncmp(message, "passes:", 7) != 0) return true;
	if (process == NULL || strcmp(process, "backboardd") != 0) return false;
	/* Keep summary, encode/queue timings, slowest passes, timeline and canaries.
	 * Texture inventories and full pass lists crowd out first-change evidence. */
	return strncmp(message, "timeline: made ", 15) == 0 ||
	    (strncmp(message, "fps: ", 5) == 0 && strstr(message, "frames/s over") != NULL) ||
	    strncmp(message, "fps: ... gaps between commits", 29) == 0 ||
	    strncmp(message, "fps: ... work per buffer:", 24) == 0 ||
	    strncmp(message, "fps: ... slow pass ", 19) == 0 ||
	    strncmp(message, "fps: ... passes timed by the GPU:", 32) == 0;
}

static inline bool
hm_profile_log_timing(const char *message)
{
	return strncmp(message, "fps:", 4) == 0 || strncmp(message, "timeline:", 9) == 0 ||
	    strncmp(message, "passes:", 7) == 0;
}
#endif
