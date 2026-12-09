/* SPDX-License-Identifier: ISC */
#ifndef MI8_WLFW_H
#define MI8_WLFW_H
#include <sys/board/qrtr.h>
#include "mi8_wlfw_v01.h"

enum mi8_wlfw_event {
	MI8_WLFW_SERVER_ARRIVE, MI8_WLFW_MSA_READY, MI8_WLFW_FW_READY,
	MI8_WLFW_FW_DOWN, MI8_WLFW_SERVER_EXIT, MI8_WLFW_ERROR
};
struct mi8_wlfw_cfg {
	const struct hakios_qrtr_ops *qrtr;
	uint64_t msa_phys;
	uint32_t msa_size;
	/* Linux selects different VMID sets for secure and nonsecure regions. */
	int (*msa_assign)(void *, uint64_t, uint32_t, bool secure, bool to_firmware);
	int (*file_size)(void *, const char *, uint64_t *);
	int (*file_read)(void *, const char *, uint64_t, void *, uint64_t);
	int (*board_file_name)(void *, uint32_t, uint32_t, char *, unsigned);
	void (*sleep_ms)(void *, uint32_t);
	void (*event)(void *, enum mi8_wlfw_event);
	void (*log)(void *, const char *, ...);
	void *ctx;
	uint32_t request_timeout_ms; /* Zero selects Linux's 30000 ms. */
	bool host_cap_8bit, skip_host_cap;
	bool skip_bdf;          /* MI8: Android icnss leaves the board data to the firmware */
};
struct mi8_wlfw_wlan_cfg {
	uint32_t num_ce_tgt_cfg, num_ce_svc_pipe_cfg, num_shadow_reg_cfg;
	const struct mi8_wlfw_ce_tgt_pipe_cfg_s_v01 *ce_tgt_cfg;
	const struct mi8_wlfw_ce_svc_pipe_cfg_s_v01 *ce_svc_cfg;
	const struct mi8_wlfw_shadow_reg_cfg_s_v01 *shadow_reg_cfg;
};
struct mi8_wlfw_info {
	uint32_t chip_id, chip_family, board_id, soc_id, fw_version;
	bool chip_valid, board_valid, soc_valid, version_valid, build_valid;
	char fw_build_id[QMI_WLFW_MAX_BUILD_ID_LEN_V01 + 1];
	char fw_build_timestamp[QMI_WLFW_MAX_TIMESTAMP_LEN_V01 + 1];
};
struct mi8_wlfw;
struct mi8_wlfw *mi8_wlfw_create(const struct mi8_wlfw_cfg *);
int mi8_wlfw_start(struct mi8_wlfw *);
int mi8_wlfw_process(struct mi8_wlfw *, uint32_t timeout_ms);
int mi8_wlfw_enable(struct mi8_wlfw *, const struct mi8_wlfw_wlan_cfg *, int mode);
int mi8_wlfw_disable(struct mi8_wlfw *);
const struct mi8_wlfw_info *mi8_wlfw_info(const struct mi8_wlfw *);
const struct mi8_wlfw_wlan_cfg *mi8_wlfw_wcn3990_default_cfg(void);
/* Errors retain the object and failed ownership records for an explicit retry. */
int mi8_wlfw_stop(struct mi8_wlfw *);
int mi8_wlfw_destroy(struct mi8_wlfw *);
#endif
