/* Opt-in preference/cache bridge. No renderer or stored preference changes. */
#ifndef HAKIOS_REDUCE_TRANSPARENCY_POLICY_H
#define HAKIOS_REDUCE_TRANSPARENCY_POLICY_H
#include <stdbool.h>

enum rt_action { RT_LEAVE, RT_APPLY, RT_RELEASE };

static inline enum rt_action
rt_decide(bool valid, bool desired, bool native, bool owns_override, bool foreign_override,
    bool previous_desired)
{
	if (foreign_override) {
		return RT_LEAVE;
	}
	if (!valid) {
		return owns_override ? RT_RELEASE : RT_LEAVE;
	}
	if (owns_override) {
		return desired != previous_desired ? RT_APPLY : RT_LEAVE;
	}
	return desired != native ? RT_APPLY : RT_LEAVE;
}
#endif
