/* SPDX-License-Identifier: ISC */
/* Derived from Linux ath10k/qmi.c and snoc.c.
 * Copyright (c) 2018 The Linux Foundation. All rights reserved.
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */
#include "mi8_wlfw.h"
#ifdef KERNEL
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <sys/errno.h>
static LCK_GRP_DECLARE(wlfw_group, "mi8-wlfw");
#define LOCK_TYPE lck_mtx_t
#define LOCK_INIT(p) lck_mtx_init(p, &wlfw_group, LCK_ATTR_NULL)
#define LOCK_FINI(p) lck_mtx_destroy(p, &wlfw_group)
#define LOCK(p) lck_mtx_lock(p)
#define UNLOCK(p) lck_mtx_unlock(p)
#else
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <pthread.h>
#define LOCK_TYPE pthread_mutex_t
#define LOCK_INIT(p) pthread_mutex_init(p, NULL)
#define LOCK_FINI(p) pthread_mutex_destroy(p)
#define LOCK(p) pthread_mutex_lock(p)
#define UNLOCK(p) pthread_mutex_unlock(p)
#ifndef MI8_ALLOC
#define MI8_ALLOC(n) calloc(1, n)
#define MI8_FREE(p, n) free(p)
#endif
#endif
#if !defined(MI8_ALLOC) || !defined(MI8_FREE)
#error "Provide MI8_ALLOC(n) and MI8_FREE(p,n) via an integration header"
#endif
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))
#define LOG(w, ...) do { if ((w)->cfg.log) (w)->cfg.log((w)->cfg.ctx, "mi8wl: " __VA_ARGS__); } while (0)
#define QUEUE_SIZE 32
struct queued { enum mi8_wlfw_event ev; uint32_t node, port, generation; };
struct mi8_wlfw {
	struct qmi_handle qmi;
	struct mi8_wlfw_cfg cfg;
	LOCK_TYPE lock;
	struct queued queue[QUEUE_SIZE];
	unsigned head, count;
	bool overflow, started, present, initialized, downloaded, ready, failed;
	uint32_t node, port, generation, worker_generation, timeout;
	struct mi8_wlfw_info info;
	struct mi8_wlfw_memory_region_info_s_v01 regions[QMI_WLFW_MAX_MEM_REG_V01];
	bool assigned[QMI_WLFW_MAX_MEM_REG_V01];
	unsigned nr_regions;
	struct hakios_qrtr_port *raw_port;
	hakios_qrtr_receive_t receive;
	hakios_qrtr_server_t server;
	void *qmi_context;
	uint16_t pending_id, pending_msg;
	bool pending;
	unsigned rejected, error_logs, indication_logs[2], request_logs[64];
};
/* hakios_qmi_set_transport is global; start calls must be serialized globally. */
static struct mi8_wlfw *opening;
static bool log_n(unsigned n) { return n <= 8 || !(n & (n - 1)); }
static int norm(int r) { return r > 0 ? -r : r; }
static void emit(struct mi8_wlfw *w, enum mi8_wlfw_event ev)
{
	if (w->cfg.event) w->cfg.event(w->cfg.ctx, ev);
}
static int error(struct mi8_wlfw *w, const char *where, int r)
{
	if (log_n(++w->error_logs)) LOG(w, "ERROR %s rc=%d\n", where, r);
	w->failed = true;
	emit(w, MI8_WLFW_ERROR);
	return r;
}
static void enqueue_locked(struct mi8_wlfw *w, enum mi8_wlfw_event ev)
{
	struct queued *q;
	if (w->count == QUEUE_SIZE) { w->overflow = true; return; }
	q = &w->queue[(w->head + w->count++) % QUEUE_SIZE];
	q->ev = ev; q->node = w->node; q->port = w->port;
	q->generation = w->generation;
}
static int new_server(struct qmi_handle *h, struct qmi_service *s)
{
	struct mi8_wlfw *w = (void *)h;
	if (s->service != 69 || s->version != 1 || s->instance != 0) return -EINVAL;
	LOCK(&w->lock);
	if (w->present) { UNLOCK(&w->lock); return -EBUSY; }
	w->present = true; w->node = s->node; w->port = s->port;
	w->generation++;
	enqueue_locked(w, MI8_WLFW_SERVER_ARRIVE);
	UNLOCK(&w->lock);
	return 0;
}
static void del_server(struct qmi_handle *h, struct qmi_service *s)
{
	struct mi8_wlfw *w = (void *)h;
	LOCK(&w->lock);
	if (w->present && w->node == s->node && w->port == s->port) {
		w->present = false;
		enqueue_locked(w, MI8_WLFW_SERVER_EXIT);
	}
	UNLOCK(&w->lock);
}
static void indication(struct qmi_handle *h, struct sockaddr_qrtr *sq,
    enum mi8_wlfw_event ev)
{
	struct mi8_wlfw *w = (void *)h;
	LOCK(&w->lock);
	if (w->present && w->node == sq->sq_node && w->port == sq->sq_port)
		enqueue_locked(w, ev);
	UNLOCK(&w->lock);
}
static void fw_ind(struct qmi_handle *h, struct sockaddr_qrtr *sq,
    struct qmi_txn *t, const void *d)
{
	(void)t; (void)d; indication(h, sq, MI8_WLFW_FW_READY);
}
static void msa_ind(struct qmi_handle *h, struct sockaddr_qrtr *sq,
    struct qmi_txn *t, const void *d)
{
	(void)t; (void)d; indication(h, sq, MI8_WLFW_MSA_READY);
}
static const struct qmi_ops qops = { .new_server = new_server, .del_server = del_server };
static const struct qmi_msg_handler handlers[] = {
	{ QMI_INDICATION, QMI_WLFW_FW_READY_IND_V01, mi8_wlfw_fw_ready_ind_msg_v01_ei,
	  sizeof(struct mi8_wlfw_fw_ready_ind_msg_v01), fw_ind },
	{ QMI_INDICATION, QMI_WLFW_MSA_READY_IND_V01, mi8_wlfw_msa_ready_ind_msg_v01_ei,
	  sizeof(struct mi8_wlfw_msa_ready_ind_msg_v01), msa_ind },
	{ 0, 0, NULL, 0, NULL }
};
static unsigned le16(const uint8_t *p) { return p[0] | (unsigned)p[1] << 8; }
/* The shared helper does not check reply peer/message or mandatory TLVs. */
static bool frame_ok(const uint8_t *p, size_t n)
{
	bool seen[256] = { false };
	size_t off = 7;
	if (n < 7 || le16(p + 5) != n - 7) return false;
	while (off < n) {
		unsigned len, type;
		if (n - off < 3) return false;
		type = p[off]; len = le16(p + off + 1); off += 3;
		if (len > n - off || seen[type]) return false;
		seen[type] = true;
		if (p[0] == QMI_RESPONSE && type == 2 && len != 4) return false;
		off += len;
	}
	return p[0] != QMI_RESPONSE || seen[2];
}
static void bridge_receive(void *ctx, uint32_t node, uint32_t port, const void *data, size_t n)
{
	struct mi8_wlfw *w = ctx;
	const uint8_t *p = data;
	bool take;
	unsigned rejected, ind_count = 0, ind_msg = 0;
	LOCK(&w->lock);
	take = w->present && node == w->node && port == w->port && n <= 8192 && frame_ok(p, n);
	if (take && p[0] == QMI_RESPONSE)
		take = w->pending && le16(p + 1) == w->pending_id && le16(p + 3) == w->pending_msg;
	else if (take)
		take = p[0] == QMI_INDICATION && n == 7 &&
		    (le16(p + 3) == QMI_WLFW_FW_READY_IND_V01 || le16(p + 3) == QMI_WLFW_MSA_READY_IND_V01);
	if (take && p[0] == QMI_INDICATION) {
		ind_msg = le16(p + 3);
		ind_count = ++w->indication_logs[ind_msg == QMI_WLFW_FW_READY_IND_V01];
	}
	rejected = take ? 0 : ++w->rejected;
	UNLOCK(&w->lock);
	/* MI8: other indications (pin_connect_result, rejuvenate ...) are only shown, so that we see what the firmware says */
	if (!take && n >= 7 && p[0] == QMI_INDICATION && node == w->node && port == w->port) {
		char hex[3 * 24 + 1];
		unsigned k, m = n < 24 ? (unsigned)n : 24;
		for (k = 0; k < m; k++) snprintf(hex + 3 * k, 4, "%02x ", p[k]);
		LOG(w, "other indication id=0x%x n=%lu: %s\n", le16(p + 3), (unsigned long)n, hex);
		return;
	}
	if (!take) {
		if (log_n(rejected))
			LOG(w, "ERROR rx rejected n=%lu peer=%u:%u count=%u\n", (unsigned long)n, node, port, rejected);
		return;
	}
	if (ind_count && log_n(ind_count))
		LOG(w, "%s indication rx id=0x%x count=%u\n", ind_msg == QMI_WLFW_FW_READY_IND_V01 ? "fw_ready" : "msa_ready", ind_msg, ind_count);
	w->receive(w->qmi_context, node, port, data, n);
}
static void bridge_server(void *ctx, bool up, uint32_t service, uint32_t version,
    uint32_t instance, uint32_t node, uint32_t port)
{
	struct mi8_wlfw *w = ctx;
	if (service == 69 && version == 1 && instance == 0)
		w->server(w->qmi_context, up, service, version, instance, node, port);
}
static struct hakios_qrtr_port *bridge_open(hakios_qrtr_receive_t r,
    hakios_qrtr_server_t s, void *ctx)
{
	struct mi8_wlfw *w = opening;
	if (!w) return NULL;
	w->receive = r; w->server = s; w->qmi_context = ctx;
	w->raw_port = w->cfg.qrtr->open(bridge_receive, bridge_server, w);
	return w->raw_port ? (void *)w : NULL;
}
static int bridge_send(struct hakios_qrtr_port *p, uint32_t node, uint32_t port,
    const void *data, size_t n)
{
	struct mi8_wlfw *w = (void *)p;
	return w->cfg.qrtr->send(w->raw_port, node, port, data, n);
}
static int bridge_lookup(struct hakios_qrtr_port *p, uint32_t s, uint32_t v, uint32_t i)
{
	struct mi8_wlfw *w = (void *)p;
	return w->cfg.qrtr->lookup(w->raw_port, s, v, i);
}
static void bridge_close(struct hakios_qrtr_port *p)
{
	struct mi8_wlfw *w = (void *)p;
	w->cfg.qrtr->close(w->raw_port); w->raw_port = NULL;
}
static const struct hakios_qrtr_ops bridge = { bridge_open, bridge_send, bridge_lookup, bridge_close };
static bool current(struct mi8_wlfw *w)
{
	bool ok;
	LOCK(&w->lock);
	ok = w->present && w->generation == w->worker_generation && !w->overflow;
	UNLOCK(&w->lock);
	return ok;
}
static int request(struct mi8_wlfw *w, const char *name, uint16_t id, size_t max,
    const struct qmi_elem_info *req_ei, const void *req,
    const struct qmi_elem_info *resp_ei, void *resp, bool allow_unsupported)
{
	struct qmi_txn txn;
	struct sockaddr_qrtr sq = { .sq_family = AF_QIPCRTR };
	struct qmi_response_type_v01 *result = resp;
	bool print = log_n(++w->request_logs[id & 63]);
	int r;
	if (!current(w)) return -ENOTCONN;
	result->result = 0xffff; result->error = 0xffff;
	r = qmi_txn_init(&w->qmi, &txn, resp_ei, resp);
	if (r < 0) return r;
	LOCK(&w->lock);
	sq.sq_node = w->node; sq.sq_port = w->port;
	w->pending = true; w->pending_id = txn.id; w->pending_msg = id;
	UNLOCK(&w->lock);
	if (print) LOG(w, "%s tx id=0x%x txn=%u\n", name, id, txn.id);
	r = qmi_send_request(&w->qmi, &sq, &txn, id, max, req_ei, req);
	if (r < 0) qmi_txn_cancel(&txn);
	else r = hakios_qmi_txn_wait_ms(&txn, w->timeout);
	LOCK(&w->lock); w->pending = false; UNLOCK(&w->lock);
	if (print || r < 0 || result->result) LOG(w, "%s rx rc=%d result=%u error=%u\n", name, r, result->result, result->error);
	if (!current(w)) return -ENOTCONN;
	if (r < 0) return r;
	if (result->result != QMI_RESULT_SUCCESS_V01 &&
	    !(allow_unsupported && result->result == QMI_RESULT_FAILURE_V01 && result->error == QMI_ERR_NOT_SUPPORTED_V01))
		return -EIO;
	if (print) LOG(w, "%s ok\n", name);
	return 0;
}
#define REQ(w, lower, upper, req, resp, allow) request(w, #lower, QMI_WLFW_##upper##_REQ_V01, \
	WLFW_##upper##_REQ_MSG_V01_MAX_MSG_LEN, mi8_wlfw_##lower##_req_msg_v01_ei, req, \
	mi8_wlfw_##lower##_resp_msg_v01_ei, resp, allow)
static int unassign(struct mi8_wlfw *w)
{
	int first = 0;
	for (unsigned i = w->nr_regions; i > 0; i--) {
		struct mi8_wlfw_memory_region_info_s_v01 *m = &w->regions[i - 1];
		int r;
		if (!w->assigned[i - 1]) continue;
		r = norm(w->cfg.msa_assign(w->cfg.ctx, m->region_addr, m->size, m->secure_flag != 0, false));
		LOG(w, "msa unassign addr=0x%llx size=%u secure=%u rc=%d\n", (unsigned long long)m->region_addr, m->size, m->secure_flag, r);
		if (!r) w->assigned[i - 1] = false;
		else if (!first) first = r;
	}
	return first;
}
static int cap(struct mi8_wlfw *w)
{
	struct mi8_wlfw_cap_req_msg_v01 req = { 0 };
	struct mi8_wlfw_cap_resp_msg_v01 resp = { 0 };
	int r = REQ(w, cap, CAP, &req, &resp, false);
	if (r) return r;
	memset(&w->info, 0, sizeof(w->info));
	w->info.chip_valid = resp.chip_info_valid; w->info.board_valid = resp.board_info_valid;
	w->info.soc_valid = resp.soc_info_valid; w->info.version_valid = resp.fw_version_info_valid;
	w->info.build_valid = resp.fw_build_id_valid;
	w->info.chip_id = resp.chip_info_valid ? resp.chip_info.chip_id : 0xff;
	w->info.chip_family = resp.chip_info.chip_family;
	w->info.board_id = resp.board_info_valid ? resp.board_info.board_id : 0xff;
	w->info.soc_id = resp.soc_info.soc_id; w->info.fw_version = resp.fw_version_info.fw_version;
	memcpy(w->info.fw_build_id, resp.fw_build_id, sizeof(w->info.fw_build_id));
	memcpy(w->info.fw_build_timestamp, resp.fw_version_info.fw_build_timestamp, sizeof(w->info.fw_build_timestamp));
	LOG(w, "cap chip_id=0x%x chip_family=0x%x board_id=0x%x soc_id=0x%x fw_version=0x%x build=%s timestamp=%s\n",
	    w->info.chip_id, w->info.chip_family, w->info.board_id, w->info.soc_id,
	    w->info.fw_version, w->info.fw_build_id, w->info.fw_build_timestamp);
	return 0;
}
static int arrive(struct mi8_wlfw *w)
{
	struct mi8_wlfw_ind_register_req_msg_v01 reg = { 0 };
	struct mi8_wlfw_ind_register_resp_msg_v01 reg_resp = { 0 };
	struct mi8_wlfw_host_cap_req_msg_v01 host = { 0 };
	struct mi8_wlfw_host_cap_resp_msg_v01 host_resp = { 0 };
	struct mi8_wlfw_msa_info_req_msg_v01 msa = { 0 };
	struct mi8_wlfw_msa_info_resp_msg_v01 msa_resp = { 0 };
	struct mi8_wlfw_msa_ready_req_msg_v01 ready = { 0 };
	struct mi8_wlfw_msa_ready_resp_msg_v01 ready_resp = { 0 };
	int r;
	reg.client_id_valid = reg.fw_ready_enable_valid = reg.msa_ready_enable_valid = 1;
	reg.client_id = 0x4b4e454c; reg.fw_ready_enable = reg.msa_ready_enable = 1;
	/* MI8: as Android's icnss wlfw_ind_register_send_sync_msg (FW_REJUVENATE_ENABLE is in its default quirks) */
	reg.pin_connect_result_enable_valid = reg.pin_connect_result_enable = 1;
	reg.rejuvenate_enable_valid = 1; reg.rejuvenate_enable = 1;
	r = REQ(w, ind_register, IND_REGISTER, &reg, &reg_resp, false);
	if (r) return r;
	if (reg_resp.fw_status_valid && (reg_resp.fw_status & QMI_WLFW_FW_READY_V01)) {
		/* Re-registering must not reassign memory already used by the firmware. */
		r = cap(w);
		if (r) return r;
		w->initialized = w->downloaded = w->ready = true;
		LOG(w, "fw ready (registration status)\n"); emit(w, MI8_WLFW_FW_READY);
		return 0;
	}
	if (!w->cfg.skip_host_cap) {
		host.daemon_support_valid = 1;
		r = request(w, "host_cap", QMI_WLFW_HOST_CAP_REQ_V01, WLFW_HOST_CAP_REQ_MSG_V01_MAX_MSG_LEN,
		    w->cfg.host_cap_8bit ? mi8_wlfw_host_cap_8bit_req_msg_v01_ei : mi8_wlfw_host_cap_req_msg_v01_ei,
		    &host, mi8_wlfw_host_cap_resp_msg_v01_ei, &host_resp, true);
		if (r) return r;
	}
	msa.msa_addr = w->cfg.msa_phys; msa.size = w->cfg.msa_size;
	/* MI8 (EXP-0203): the modem answers INCOMPATIBLE_STATE (90) while its WLAN firmware is still coming up; ask again (upstream does the same for CAP). */
	for (unsigned tries = 0; ; tries++) {
		r = REQ(w, msa_info, MSA_INFO, &msa, &msa_resp, false);
		if (!r || r != -EIO || msa_resp.resp.error != 90 || tries >= 40) break;
		w->cfg.sleep_ms(w->cfg.ctx, 500);
	}
	if (r) return r;
	if (!msa_resp.mem_region_info_len || msa_resp.mem_region_info_len > QMI_WLFW_MAX_MEM_REG_V01) return -EINVAL;
	for (unsigned i = 0; i < msa_resp.mem_region_info_len; i++) {
		struct mi8_wlfw_memory_region_info_s_v01 *m = &msa_resp.mem_region_info[i];
		if (!m->size || m->secure_flag > 1 || m->region_addr < msa.msa_addr ||
		    m->region_addr - msa.msa_addr > msa.size || m->size > msa.size - (m->region_addr - msa.msa_addr)) return -ERANGE;
		for (unsigned j = 0; j < i; j++) {
			struct mi8_wlfw_memory_region_info_s_v01 *p = &msa_resp.mem_region_info[j];
			if (m->region_addr < p->region_addr + p->size && p->region_addr < m->region_addr + m->size) return -EINVAL;
		}
		LOG(w, "msa_info region=%u addr=0x%llx size=%u secure=%u\n", i, (unsigned long long)m->region_addr, m->size, m->secure_flag);
	}
	w->nr_regions = msa_resp.mem_region_info_len;
	memcpy(w->regions, msa_resp.mem_region_info, sizeof(w->regions));
	/* Linux's SDM845 MPSS security-violation workaround. */
	w->cfg.sleep_ms(w->cfg.ctx, 20);
	for (unsigned i = 0; i < w->nr_regions; i++) {
		struct mi8_wlfw_memory_region_info_s_v01 *m = &w->regions[i];
		if (!current(w)) return -ENOTCONN;
		r = norm(w->cfg.msa_assign(w->cfg.ctx, m->region_addr, m->size, m->secure_flag != 0, true));
		LOG(w, "msa assign addr=0x%llx size=%u secure=%u rc=%d\n", (unsigned long long)m->region_addr, m->size, m->secure_flag, r);
		if (r) return r;
		w->assigned[i] = true;
	}
	r = REQ(w, msa_ready, MSA_READY, &ready, &ready_resp, false);
	if (r) return r;
	r = cap(w);
	if (!r) w->initialized = true;
	return r;
}
static int download(struct mi8_wlfw *w)
{
	struct mi8_wlfw_bdf_download_req_msg_v01 *req;
	struct mi8_wlfw_bdf_download_resp_msg_v01 resp;
	struct mi8_wlfw_cal_report_req_msg_v01 cal = { 0 };
	struct mi8_wlfw_cal_report_resp_msg_v01 cal_resp = { 0 };
	char name[256] = { 0 };
	uint64_t size = 0, off = 0;
	int r = norm(w->cfg.board_file_name(w->cfg.ctx, w->info.board_id, w->info.chip_id, name, sizeof(name)));
	if (r) return r;
	if (!name[0] || !memchr(name, 0, sizeof(name))) return -EINVAL;
	r = norm(w->cfg.file_size(w->cfg.ctx, name, &size));
	if (r) return r;
	if (!size || size > UINT32_MAX) return -EFBIG;
	req = MI8_ALLOC(sizeof(*req));
	if (!req) return -ENOMEM;
	memset(req, 0, sizeof(*req));
	req->valid = req->file_id_valid = req->total_size_valid = req->seg_id_valid = req->data_valid = req->end_valid = 1;
	req->total_size = (uint32_t)size;
	while (off < size) {
		req->data_len = (uint32_t)((size - off > 6144) ? 6144 : size - off);
		req->end = off + req->data_len == size;
		r = norm(w->cfg.file_read(w->cfg.ctx, name, off, req->data, req->data_len));
		if (r) break;
		if (log_n(req->seg_id + 1)) LOG(w, "bdf_download seg=%u offset=%llu len=%u end=%u total=%u\n", req->seg_id, (unsigned long long)off, req->data_len, req->end, req->total_size);
		memset(&resp, 0, sizeof(resp));
		r = REQ(w, bdf_download, BDF_DOWNLOAD, req, &resp, false);
		if (r) break;
		off += req->data_len; req->seg_id++;
	}
	MI8_FREE(req, sizeof(*req));
	if (r) return r;
	LOG(w, "bdf downloaded bytes=%llu\n", (unsigned long long)size);
	/* Linux reports an empty cache when no calibration files are available. */
	r = REQ(w, cal_report, CAL_REPORT, &cal, &cal_resp, false);
	if (!r) w->downloaded = true;
	return r;
}
struct mi8_wlfw *mi8_wlfw_create(const struct mi8_wlfw_cfg *cfg)
{
	struct mi8_wlfw *w;
	if (!cfg || !cfg->qrtr || !cfg->qrtr->open || !cfg->qrtr->close || !cfg->qrtr->lookup || !cfg->qrtr->send ||
	    !cfg->msa_size || cfg->msa_phys > UINT64_MAX - cfg->msa_size || !cfg->msa_assign ||
	    !cfg->file_size || !cfg->file_read || !cfg->board_file_name || !cfg->sleep_ms) return NULL;
	w = MI8_ALLOC(sizeof(*w));
	if (!w) return NULL;
	memset(w, 0, sizeof(*w)); w->cfg = *cfg;
	w->timeout = cfg->request_timeout_ms ? cfg->request_timeout_ms : 30000;
	LOCK_INIT(&w->lock);
	return w;
}
int mi8_wlfw_start(struct mi8_wlfw *w)
{
	int r;
	if (!w) return -EINVAL;
	if (w->started) return error(w, "already started", -EALREADY);
	for (unsigned i = 0; i < w->nr_regions; i++)
		if (w->assigned[i]) return error(w, "MSA still assigned", -EBUSY);
	w->head = w->count = 0; w->overflow = w->failed = false;
	opening = w; hakios_qmi_set_transport(&bridge);
	r = qmi_handle_init(&w->qmi, 8192, &qops, handlers);
	hakios_qmi_set_transport(w->cfg.qrtr); opening = NULL;
	if (r) return error(w, "handle init", r);
	w->started = true;
	r = qmi_add_lookup(&w->qmi, 69, 1, 0);
	if (r) { qmi_handle_release(&w->qmi); w->started = w->present = false; return error(w, "lookup", r); }
	return 0;
}
int mi8_wlfw_process(struct mi8_wlfw *w, uint32_t timeout_ms)
{
	unsigned budget = QUEUE_SIZE;
	int r = 0;
	if (!w || !w->started) return -EINVAL;
	w->timeout = timeout_ms ? timeout_ms : (w->cfg.request_timeout_ms ? w->cfg.request_timeout_ms : 30000);
	while (budget--) {
		struct queued q;
		bool overflow;
		LOCK(&w->lock);
		overflow = w->overflow;
		if (overflow || !w->count) { UNLOCK(&w->lock); if (overflow) return error(w, "event overflow; stop required", -ENOBUFS); break; }
		q = w->queue[w->head]; w->head = (w->head + 1) % QUEUE_SIZE; w->count--;
		UNLOCK(&w->lock);
		if (q.ev == MI8_WLFW_SERVER_EXIT) {
			w->ready = w->downloaded = w->initialized = false;
			memset(&w->info, 0, sizeof(w->info));
			emit(w, MI8_WLFW_FW_DOWN); LOG(w, "server exit peer=%u:%u\n", q.node, q.port);
			r = unassign(w); emit(w, MI8_WLFW_SERVER_EXIT);
			if (r) return error(w, "MSA restore", r);
			continue;
		}
		w->worker_generation = q.generation;
		if (!current(w)) continue;
		if (q.ev == MI8_WLFW_SERVER_ARRIVE) {
			r = unassign(w);
			if (r) return error(w, "old MSA restore", r);
			w->failed = w->ready = w->downloaded = w->initialized = false;
			LOG(w, "server arrive peer=%u:%u generation=%u\n", q.node, q.port, q.generation);
			emit(w, q.ev); r = arrive(w);
		} else if (!w->failed && q.ev == MI8_WLFW_MSA_READY && w->initialized && !w->downloaded) {
			LOG(w, "msa_ready indication\n"); emit(w, q.ev);
			/* MI8: Android's icnss sends neither BDF_DOWNLOAD nor CAL_REPORT; the firmware takes its own board data (EXP-0203) */
			if (w->cfg.skip_bdf) {
				struct mi8_wlfw_dynamic_feature_mask_req_msg_v01 fm = { 0 };
				struct mi8_wlfw_dynamic_feature_mask_resp_msg_v01 fr = { 0 };
				w->downloaded = true; LOG(w, "bdf skipped (the firmware loads its own board data)\n");
				/* Android icnss_driver_event_server_arrive: after power-on, DYNAMIC_FEATURE_MASK = ICNSS_DEFAULT_FEATURE_MASK (1); a refusal is not fatal there */
				fm.mask_valid = 1; fm.mask = 1;
				if (!REQ(w, dynamic_feature_mask, DYNAMIC_FEATURE_MASK, &fm, &fr, true))
					LOG(w, "feature mask prev=%u:0x%llx curr=%u:0x%llx\n", fr.prev_mask_valid, (unsigned long long)fr.prev_mask, fr.curr_mask_valid, (unsigned long long)fr.curr_mask);
			}
			else r = download(w);
		} else if (!w->failed && q.ev == MI8_WLFW_FW_READY && !w->ready) {
			if (!w->downloaded) r = -EPROTO;
			else { w->ready = true; LOG(w, "fw ready\n"); emit(w, q.ev); }
		}
		if (r) {
			int cleanup = unassign(w);
			if (cleanup) LOG(w, "ERROR MSA restore rc=%d retained for retry\n", cleanup);
			return error(w, "initialize", r);
		}
	}
	return r;
}
static int mode_send(struct mi8_wlfw *w, int mode)
{
	struct mi8_wlfw_wlan_mode_req_msg_v01 req = { 0 };
	struct mi8_wlfw_wlan_mode_resp_msg_v01 resp = { 0 };
	req.mode = mode; req.hw_debug_valid = 1;
	LOG(w, "wlan_mode mode=%d hw_debug=0\n", mode);
	return REQ(w, wlan_mode, WLAN_MODE, &req, &resp, false);
}
int mi8_wlfw_enable(struct mi8_wlfw *w, const struct mi8_wlfw_wlan_cfg *c, int mode)
{
	struct mi8_wlfw_wlan_cfg_req_msg_v01 *req;
	struct mi8_wlfw_wlan_cfg_resp_msg_v01 resp = { 0 };
	int r;
	if (!w) return -EINVAL;
	if (!w->started || !w->ready || w->failed || !current(w)) return error(w, "enable not ready", -ENOTCONN);
	if (!c || mode < 0 || mode > 7 || mode == QMI_WLFW_OFF_V01 || c->num_ce_tgt_cfg > 12 ||
	    c->num_ce_svc_pipe_cfg > 24 || c->num_shadow_reg_cfg > 24 ||
	    (c->num_ce_tgt_cfg && !c->ce_tgt_cfg) || (c->num_ce_svc_pipe_cfg && !c->ce_svc_cfg) ||
	    (c->num_shadow_reg_cfg && !c->shadow_reg_cfg)) return error(w, "enable config", -EINVAL);
	req = MI8_ALLOC(sizeof(*req));
	if (!req) return error(w, "enable allocate", -ENOMEM);
	memset(req, 0, sizeof(*req));
	req->tgt_cfg_valid = req->svc_cfg_valid = req->shadow_reg_valid = 1;
	req->tgt_cfg_len = c->num_ce_tgt_cfg; req->svc_cfg_len = c->num_ce_svc_pipe_cfg; req->shadow_reg_len = c->num_shadow_reg_cfg;
	if (req->tgt_cfg_len) memcpy(req->tgt_cfg, c->ce_tgt_cfg, req->tgt_cfg_len * sizeof(req->tgt_cfg[0]));
	if (req->svc_cfg_len) memcpy(req->svc_cfg, c->ce_svc_cfg, req->svc_cfg_len * sizeof(req->svc_cfg[0]));
	if (req->shadow_reg_len) memcpy(req->shadow_reg, c->shadow_reg_cfg, req->shadow_reg_len * sizeof(req->shadow_reg[0]));
	LOG(w, "wlan_cfg ce=%u svc=%u shadow=%u\n", req->tgt_cfg_len, req->svc_cfg_len, req->shadow_reg_len);
	r = REQ(w, wlan_cfg, WLAN_CFG, req, &resp, false);
	MI8_FREE(req, sizeof(*req));
	if (!r) r = mode_send(w, mode);
	return r ? error(w, "enable", r) : 0;
}
int mi8_wlfw_disable(struct mi8_wlfw *w)
{
	int r;
	if (!w) return -EINVAL;
	if (!w->started || !current(w)) return error(w, "disable disconnected", -ENOTCONN);
	r = mode_send(w, QMI_WLFW_OFF_V01);
	return r ? error(w, "disable", r) : 0;
}
const struct mi8_wlfw_info *mi8_wlfw_info(const struct mi8_wlfw *w) { return w ? &w->info : NULL; }
int mi8_wlfw_stop(struct mi8_wlfw *w)
{
	int r;
	if (!w) return -EINVAL;
	if (w->started) qmi_handle_release(&w->qmi);
	w->started = w->present = w->ready = w->initialized = w->downloaded = false;
	w->head = w->count = 0; w->overflow = false;
	memset(&w->info, 0, sizeof(w->info));
	r = unassign(w);
	return r ? error(w, "stop MSA restore", r) : 0;
}
int mi8_wlfw_destroy(struct mi8_wlfw *w)
{
	int r;
	if (!w) return 0;
	r = mi8_wlfw_stop(w);
	if (r) return r;
	LOCK_FINI(&w->lock); MI8_FREE(w, sizeof(*w));
	return 0;
}
static const struct mi8_wlfw_ce_tgt_pipe_cfg_s_v01 default_ce[] = {
	{0,2,32,2048,0}, {1,1,32,2048,0}, {2,1,64,2048,0}, {3,2,32,2048,0},
	{4,2,256,256,8}, {5,2,1024,64,8}, {6,3,32,16384,0}, {7,4,0,0,8},
	{8,1,32,2048,0}, {9,1,32,2048,0}, {10,1,32,2048,0}, {11,1,32,2048,0}
};
static const struct mi8_wlfw_ce_svc_pipe_cfg_s_v01 default_svc[] = {
	{0x104,2,3}, {0x104,1,2}, {0x102,2,3}, {0x102,1,2},
	{0x101,2,3}, {0x101,1,2}, {0x103,2,3}, {0x103,1,2},
	{0x100,2,3}, {0x100,1,2}, {1,2,0}, {1,1,2},
	{0xfe00,2,0}, {0xfe00,1,2}, {0x300,2,4}, {0x300,1,1},
	{0xfe00,2,5}, {0x301,1,9}, {0x302,1,10}, {0x600,1,11}, {0,0,0}
};
static const struct mi8_wlfw_shadow_reg_cfg_s_v01 default_shadow[] = {
	{0,0x3c}, {3,0x3c}, {4,0x3c}, {5,0x3c}, {7,0x3c}, {1,0x40},
	{2,0x40}, {7,0x40}, {8,0x40}, {9,0x40}, {10,0x40}, {11,0x40}
};
static const struct mi8_wlfw_wlan_cfg defaults = {
	COUNT(default_ce), COUNT(default_svc), COUNT(default_shadow), default_ce, default_svc, default_shadow
};
const struct mi8_wlfw_wlan_cfg *mi8_wlfw_wcn3990_default_cfg(void) { return &defaults; }
