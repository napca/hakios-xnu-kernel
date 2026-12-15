/*
 * LinuxKPI functions that ath10k reaches and lx did not have (TASK-006 NOTES, out/lx-gaps.txt), filled in one at a
 * time as the phone shows them to matter.
 *
 * lkpi_get_linuxkpi_ieee80211_regdomain: FreeBSD's linux_80211.c has it as a zeroed allocation of the domain and its
 * rules; the stub's NULL made regulatory_hint() fail and ath10k_mac_register() give up with -ENOMEM (EXP-0210).
 */
#include <linux/kernel.h>
#include <linux/slab.h>
#include <net/cfg80211.h>

struct linuxkpi_ieee80211_regdomain *
lkpi_get_linuxkpi_ieee80211_regdomain(size_t n)
{
	return kzalloc(sizeof(struct linuxkpi_ieee80211_regdomain) + n * sizeof(struct ieee80211_reg_rule), GFP_KERNEL);
}
