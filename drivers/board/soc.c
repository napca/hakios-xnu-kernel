/*
 * What the drivers of one Qualcomm SoC share while each starts its own part beside the others: the
 * mailbox to the always-on processor (one message at a time), the allocation of items in the shared
 * memory (whose hardware lock both the Wi-Fi and the audio DSP take under the same number, so it does not
 * keep the two apart), RPMh's sequencer (TCS 0 of the RSC), and a free match register and context of the
 * SMMU, found and taken. hakios_wifi.c, hakios_adsp.c, hakios_sound.c and hakios_camera.c use them.
 */
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <machine/machine_routines.h>

#include "board.h"
#include "kernel.h"
#include "cmd_db.h"
#include "mmio.h"
#include "rpmh.h"
#include "rpmh_clock.h"

static LCK_GRP_DECLARE(hakios_soc_lock_group, "hakios-soc");

LCK_MTX_DECLARE(hakios_aop_mailbox_lock, &hakios_soc_lock_group);
LCK_MTX_DECLARE(hakios_smem_alloc_lock, &hakios_soc_lock_group);
LCK_MTX_DECLARE(hakios_rsc_lock, &hakios_soc_lock_group);
LCK_MTX_DECLARE(hakios_smmu_lock, &hakios_soc_lock_group);

/* Linux clk-rpmh.c: bi_tcxo uses ARC enable offset zero and on value 3,
 * NOT an index in a regulator's voltage table. All local users aggregate here
 * under the same mutex as every other APPS TCS0 transaction. Firmware/remote
 * masters aggregate separately in RPMh; this tracks only this kernel's users.
 * The resident loader's prior APPS vote cannot be read back: enabling this on
 * hardware also requires qualifying the loader's return-clock contract. */
static vm_offset_t xo_rsc;
static uint32_t xo_address, xo_users;
static bool xo_uncertain;

bool
hakios_xo_vote(enum hakios_xo_client client, bool enable, bool quiescing)
{
	const struct hakios_board *b;
	const struct cmd_db_header *db;
	const struct cmd_db_entry *entry;
	uint32_t next, value;
	bool done = false;

	if ((unsigned)client >= HAKIOS_XO_CLIENTS || (quiescing && enable)) {
		return false;
	}
	if (!quiescing) lck_mtx_lock(&hakios_rsc_lock);
	next = enable ? xo_users | (1u << client) : xo_users & ~(1u << client);
	if (!xo_uncertain && (next == xo_users || (next != 0 && xo_users != 0))) {
		xo_users = next;
		done = true;
		goto out;
	}
	if (xo_rsc == 0 || xo_address == 0) {
		if (quiescing || !enable || (b = hakios_board()) == NULL ||
		    b->soc == NULL || strcmp(b->soc, "sdm845") != 0 ||
		    b->rpmh.cmd_db == 0 || b->rpmh.cmd_db_size < sizeof(*db) ||
		    b->rpmh.rsc == 0 || b->rpmh.tcs_offset > 0x10000 - 0x2a0) goto out;
		db = (const struct cmd_db_header *)ml_io_map_wcomb(b->rpmh.cmd_db, b->rpmh.cmd_db_size);
		if (db == NULL) goto out;
		entry = hakios_cmd_db_find(db, b->rpmh.cmd_db_size, "xo.lvl", CMD_DB_ARC, NULL);
		uint32_t address = entry != NULL ? entry->address : 0;
		ml_io_unmap((vm_offset_t)db, b->rpmh.cmd_db_size);
		if (address == 0 || (address & 3) != 0) goto out;
		xo_rsc = ml_io_map(b->rpmh.rsc, 0x10000);
		if (xo_rsc == 0) goto out;
		xo_address = address;
	}
	value = next ? 3 : 0;
	/* SDM845 RSC v2. This API intentionally does not claim other SoCs. */
	b = hakios_board();
	const char *problem = hakios_rpmh_send_with_wait(xo_rsc + b->rpmh.tcs_offset,
	    RPMH_LAYOUT_V2, &xo_address, &value, 1, quiescing);
	done = problem == NULL;
	/* An unanswered request may still have reached RPMh. Keep an attempted
 * acquire owned so cleanup retries OFF; a failed release retains ownership.
 * Never suppress a retry just because the software aggregate is unchanged. */
	if (done || enable) xo_users = next;
	xo_uncertain = !done;
out:
	if (!quiescing) lck_mtx_unlock(&hakios_rsc_lock);
	return done;
}
