/* Shared APPS active-state XO ownership. No direct xo.lvl writers may bypass
 * this interface. Sleep/wake TCS programming is deliberately not implemented.
 * quiescing=true is only for the single-core, interrupts-off return path;
 * release then uses cached mappings and never acquires a sleeping lock. */
#ifndef HAKIOS_RPMH_CLOCK_H
#define HAKIOS_RPMH_CLOCK_H

#include <stdbool.h>
#include <stdint.h>

enum hakios_xo_client {
	HAKIOS_XO_ADSP,
	HAKIOS_XO_WIFI,
	HAKIOS_XO_MPSS,
	HAKIOS_XO_CLIENTS
};

bool hakios_xo_vote(enum hakios_xo_client client, bool enable, bool quiescing);

#endif
