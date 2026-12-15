/* Diagnostic sampling limits only; never changes material or accessibility state. */
#ifndef HAKIOS_REDUCE_TRANSPARENCY_PROBE_H
#define HAKIOS_REDUCE_TRANSPARENCY_PROBE_H
#include <stdbool.h>

struct rt_probe_budget {
	unsigned epoch, calls, summaries;
	bool valid, saved, live;
};

/* Initial window plus at most three actual saved-preference transitions. Polling
 * alone must not replenish the budget, including after the final window. */
static inline bool
rt_probe_transition(struct rt_probe_budget *b, bool valid, bool saved, bool live)
{
	if (!valid) return false;
	if (b->valid && b->saved == saved) {
		b->live = live; /* cache convergence is not another sampling window */
		return false;
	}
	if (b->epoch >= 4) return false;
	b->valid = true;
	b->saved = saved;
	b->live = live;
	b->epoch++;
	b->calls = b->summaries = 0;
	return true;
}

static inline bool
rt_probe_sample(struct rt_probe_budget *b)
{
	if (!b->valid || b->calls >= 32 || b->summaries >= 3) return false;
	b->calls++;
	return true;
}
#endif
