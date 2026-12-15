/* Software ownership shared with the resident loader. Hardware halt remains a
 * separate prerequisite. Loader writes only before XNU starts; never mid-run. */
#ifndef HAKIOS_USB_OWNER_H
#define HAKIOS_USB_OWNER_H
#include <stdint.h>
#include <stdbool.h>

#define HAKIOS_USB_OWNER_VERSION 1
#define HAKIOS_USB_NO_CLIENT 1ULL
#define HAKIOS_USB_PRIMARY_PA 0x0a600000ULL
#define HAKIOS_USB_UNOFFERED 0
#define HAKIOS_USB_AVAILABLE 1
#define HAKIOS_USB_CLAIMED 2
#define HAKIOS_USB_RELEASED 3

struct hakios_usb_owner {
	uint32_t version, size;
	uint64_t flags, controller_pa;
	uint32_t state, reserved;
};

static inline bool
hakios_usb_owner_claim(struct hakios_usb_owner *owner)
{
	uint32_t expected = HAKIOS_USB_AVAILABLE;
	if (owner->version != HAKIOS_USB_OWNER_VERSION || owner->size != sizeof(*owner) ||
	    owner->flags != HAKIOS_USB_NO_CLIENT || owner->controller_pa != HAKIOS_USB_PRIMARY_PA || owner->reserved != 0) {
		return false;
	}
	return __atomic_compare_exchange_n(&owner->state, &expected, HAKIOS_USB_CLAIMED, false,
	           __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

static inline bool
hakios_usb_owner_release(struct hakios_usb_owner *owner, bool halted)
{
	uint32_t expected = HAKIOS_USB_CLAIMED;
	return halted && __atomic_compare_exchange_n(&owner->state, &expected, HAKIOS_USB_RELEASED, false,
	           __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}
#endif
