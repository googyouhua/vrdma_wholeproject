/* SPDX-License-Identifier: BSD-3-Clause */

#include "rdma_common.h"
#include "fabric/fabric.h"
#include "hybrid_router.h"

#include <errno.h>

#include <rte_log.h>

RTE_LOG_REGISTER_SUFFIX(vrdma_fabric_dispatch_logtype, vrdma_fabric_dispatch, INFO);
#define RTE_LOGTYPE_VRDMA_FABRIC_DISPATCH vrdma_fabric_dispatch_logtype

static const struct vrdma_fabric_ops *g_fabric_ops;
static enum vrdma_fabric_backend_kind g_fabric_backend_kind =
	VRDMA_FABRIC_BACKEND_TCP;
static enum vrdma_runtime_mode g_fabric_runtime_mode =
	VRDMA_RUNTIME_MODE_V15;

static bool g_hybrid_active;
static const struct vrdma_fabric_ops *g_hybrid_tcp_ops;
static const struct vrdma_fabric_ops *g_hybrid_dpdk_ops;
static struct vrdma_hybrid_cfg g_hybrid_cfg;
static struct vrdma_hybrid_stats g_hybrid_stats;
static enum vrdma_fabric_backend_kind g_hybrid_resp_route =
	VRDMA_FABRIC_BACKEND_TCP;

static const char *
vrdma_fabric_backend_name(enum vrdma_fabric_backend_kind kind)
{
	return kind == VRDMA_FABRIC_BACKEND_DPDK ? "dpdk" : "tcp";
}

static const struct vrdma_fabric_ops *
vrdma_fabric_select_ops(enum vrdma_fabric_backend_kind kind)
{
	switch (kind) {
	case VRDMA_FABRIC_BACKEND_DPDK:
		return vrdma_fabric_v2_dpdk_ops();
	case VRDMA_FABRIC_BACKEND_TCP:
	default:
		return vrdma_fabric_v1_tcp_ops();
	}
}

static const struct vrdma_fabric_ops *
vrdma_fabric_hybrid_ops(enum vrdma_fabric_backend_kind kind)
{
	if (kind == VRDMA_FABRIC_BACKEND_DPDK)
		return g_hybrid_dpdk_ops;
	return g_hybrid_tcp_ops;
}

static const struct vrdma_fabric_ops *
vrdma_fabric_ops_active(void)
{
	if (g_fabric_ops)
		return g_fabric_ops;

	g_fabric_ops = vrdma_fabric_select_ops(g_fabric_backend_kind);
	return g_fabric_ops;
}

static const struct vrdma_fabric_ops *
vrdma_fabric_ops_control(void)
{
	if (g_hybrid_active)
		return g_hybrid_tcp_ops;
	return vrdma_fabric_ops_active();
}

enum vrdma_fabric_backend_kind
vrdma_fabric_get_resp_route(void)
{
	return g_hybrid_resp_route;
}

static int
vrdma_fabric_hybrid_resolve_send(uint32_t data_len,
				 enum vrdma_fabric_backend_kind *route)
{
	int backend;

	if (!route)
		return -EINVAL;

	backend = vrdma_hybrid_resolve_backend(data_len, &g_hybrid_cfg,
					       &g_hybrid_stats);
	if (backend < 0)
		return -EINVAL;
	*route = (enum vrdma_fabric_backend_kind)backend;
	return 0;
}

int
vrdma_fabric_resolve_route(uint32_t data_len,
			   enum vrdma_fabric_backend_kind *route)
{
	if (!route)
		return -EINVAL;

	if (!g_hybrid_active) {
		*route = g_fabric_backend_kind;
		return 0;
	}

	return vrdma_fabric_hybrid_resolve_send(data_len, route);
}

static int
vrdma_fabric_hybrid_init(const struct vrdma_fabric_cfg *cfg)
{
	struct vrdma_fabric_cfg tcp_cfg = *cfg;
	struct vrdma_fabric_cfg dpdk_cfg = *cfg;
	int ret;

	if (vrdma_hybrid_cfg_from_env(&g_hybrid_cfg) != 0) {
		RTE_LOG(ERR, VRDMA_FABRIC_DISPATCH,
			"invalid hybrid routing env (check SMALL_MAX < LARGE_MIN)\n");
		return -EINVAL;
	}

	memset(&g_hybrid_stats, 0, sizeof(g_hybrid_stats));
	g_hybrid_tcp_ops = vrdma_fabric_v1_tcp_ops();
	g_hybrid_dpdk_ops = vrdma_fabric_v2_dpdk_ops();
	if (!g_hybrid_tcp_ops || !g_hybrid_dpdk_ops)
		return -ENODEV;

	tcp_cfg.mode = VRDMA_RUNTIME_MODE_V15;
	tcp_cfg.backend_kind = VRDMA_FABRIC_BACKEND_TCP;
	dpdk_cfg.mode = VRDMA_RUNTIME_MODE_V2;
	dpdk_cfg.backend_kind = VRDMA_FABRIC_BACKEND_DPDK;

	ret = g_hybrid_tcp_ops->init ? g_hybrid_tcp_ops->init(&tcp_cfg) : -1;
	if (ret != 0) {
		RTE_LOG(ERR, VRDMA_FABRIC_DISPATCH,
			"hybrid TCP sub-init failed: %d\n", ret);
		return ret;
	}

	ret = g_hybrid_dpdk_ops->init ? g_hybrid_dpdk_ops->init(&dpdk_cfg) : -1;
	if (ret != 0) {
		RTE_LOG(ERR, VRDMA_FABRIC_DISPATCH,
			"hybrid DPDK sub-init failed: %d\n", ret);
		if (g_hybrid_tcp_ops->fini)
			g_hybrid_tcp_ops->fini();
		return ret;
	}

	g_hybrid_active = true;
	g_hybrid_resp_route = VRDMA_FABRIC_BACKEND_TCP;
	RTE_LOG(INFO, VRDMA_FABRIC_DISPATCH,
		"hybrid fabric ready: small_max=%u large_min=%u middle=%s\n",
		g_hybrid_cfg.small_max, g_hybrid_cfg.large_min,
		vrdma_hybrid_middle_policy_name(g_hybrid_cfg.middle_policy));
	return 0;
}

static void
vrdma_fabric_hybrid_fini(void)
{
	if (g_hybrid_dpdk_ops && g_hybrid_dpdk_ops->fini)
		g_hybrid_dpdk_ops->fini();
	if (g_hybrid_tcp_ops && g_hybrid_tcp_ops->fini)
		g_hybrid_tcp_ops->fini();
	g_hybrid_active = false;
	g_hybrid_tcp_ops = NULL;
	g_hybrid_dpdk_ops = NULL;
}

int
vrdma_fabric_init(const struct vrdma_fabric_cfg *cfg)
{
	const struct vrdma_fabric_ops *ops;
	enum vrdma_runtime_mode mode = cfg ? cfg->mode : VRDMA_RUNTIME_MODE_V15;

	g_fabric_backend_kind = cfg ? cfg->backend_kind : VRDMA_FABRIC_BACKEND_TCP;

	if (mode == VRDMA_RUNTIME_MODE_HYBRID) {
		g_fabric_runtime_mode = mode;
		vrdma_runtime_set_mode(mode);
		g_fabric_ops = NULL;
		return vrdma_fabric_hybrid_init(cfg);
	}

	if ((mode == VRDMA_RUNTIME_MODE_V2) !=
	    (g_fabric_backend_kind == VRDMA_FABRIC_BACKEND_DPDK)) {
		RTE_LOG(ERR, VRDMA_FABRIC_DISPATCH,
			"mode/backend mismatch: mode=%s backend=%s (V2 requires dpdk, V1.5 requires tcp)\n",
			vrdma_runtime_mode_name(mode),
			vrdma_fabric_backend_name(g_fabric_backend_kind));
		return -EINVAL;
	}

	g_fabric_runtime_mode = mode;
	vrdma_runtime_set_mode(mode);
	g_fabric_ops = vrdma_fabric_select_ops(g_fabric_backend_kind);
	ops = vrdma_fabric_ops_active();
	if (!ops || !ops->init)
		return -1;

	RTE_LOG(INFO, VRDMA_FABRIC_DISPATCH,
		"fabric backend selected: %s mode=%s\n",
		vrdma_fabric_backend_name(g_fabric_backend_kind),
		vrdma_runtime_mode_name(g_fabric_runtime_mode));
	return ops->init(cfg);
}

void
vrdma_fabric_fini(void)
{
	if (g_hybrid_active) {
		vrdma_fabric_hybrid_fini();
		g_fabric_ops = NULL;
		g_fabric_runtime_mode = VRDMA_RUNTIME_MODE_V15;
		return;
	}

	const struct vrdma_fabric_ops *ops = vrdma_fabric_ops_active();

	if (ops && ops->fini)
		ops->fini();
	g_fabric_ops = NULL;
	g_fabric_runtime_mode = VRDMA_RUNTIME_MODE_V15;
}

int
vrdma_fabric_publish_mem(int backend_id, const struct vrdma_mem_table *mem)
{
	const struct vrdma_fabric_ops *ops = vrdma_fabric_ops_control();

	return ops && ops->publish_mem ? ops->publish_mem(backend_id, mem) : -1;
}

int
vrdma_fabric_register_backend(int backend_id, const uint8_t *gid, int gid_len)
{
	const struct vrdma_fabric_ops *ops = vrdma_fabric_ops_control();
	int ret;
	int dpdk_ret;

	ret = ops && ops->register_backend ?
		ops->register_backend(backend_id, gid, gid_len) : -1;

	if (g_hybrid_active && g_hybrid_dpdk_ops &&
	    g_hybrid_dpdk_ops->register_backend) {
		dpdk_ret = g_hybrid_dpdk_ops->register_backend(backend_id, gid,
							       gid_len);
		if (dpdk_ret != 0) {
			RTE_LOG(WARNING, VRDMA_FABRIC_DISPATCH,
				"hybrid DPDK backend register failed: backend=%d ret=%d (TCP control ret=%d)\n",
				backend_id, dpdk_ret, ret);
		}
	}

	return ret;
}

void
vrdma_fabric_register_qp(struct vrdma_dev *dev, uint32_t qpn)
{
	const struct vrdma_fabric_ops *ops = vrdma_fabric_ops_control();

	if (ops && ops->register_qp)
		ops->register_qp(dev, qpn);
}

void
vrdma_fabric_unregister_qp(uint32_t qpn)
{
	const struct vrdma_fabric_ops *ops = vrdma_fabric_ops_control();

	if (ops && ops->unregister_qp)
		ops->unregister_qp(qpn);
}

int
vrdma_fabric_poll(void)
{
	int work = 0;

	if (g_hybrid_active) {
		g_hybrid_resp_route = VRDMA_FABRIC_BACKEND_TCP;
		if (g_hybrid_tcp_ops && g_hybrid_tcp_ops->poll)
			work += g_hybrid_tcp_ops->poll();

		g_hybrid_resp_route = VRDMA_FABRIC_BACKEND_DPDK;
		if (g_hybrid_dpdk_ops && g_hybrid_dpdk_ops->poll)
			work += g_hybrid_dpdk_ops->poll();

		g_hybrid_resp_route = VRDMA_FABRIC_BACKEND_TCP;
		return work;
	}

	const struct vrdma_fabric_ops *ops = vrdma_fabric_ops_active();

	return ops && ops->poll ? ops->poll() : 0;
}

int
vrdma_fabric_send_wr_routed(int dst_backend,
			    const struct vrdma_fabric_wr_msg *wr,
			    const void *data, uint32_t data_len,
			    uint64_t req_id,
			    enum vrdma_fabric_backend_kind route)
{
	const struct vrdma_fabric_ops *ops;

	if (g_hybrid_active) {
		ops = vrdma_fabric_hybrid_ops(route);
		return ops && ops->send_wr ?
			ops->send_wr(dst_backend, wr, data, data_len, req_id) : -1;
	}

	ops = vrdma_fabric_ops_active();
	return ops && ops->send_wr ?
		ops->send_wr(dst_backend, wr, data, data_len, req_id) : -1;
}

int
vrdma_fabric_send_resp_routed(int dst_backend, uint64_t req_id,
			      uint32_t status, const void *data,
			      uint32_t data_len,
			      enum vrdma_fabric_backend_kind route)
{
	enum vrdma_fabric_backend_kind saved = g_hybrid_resp_route;
	const struct vrdma_fabric_ops *ops;
	int ret;

	if (!g_hybrid_active)
		return vrdma_fabric_send_resp(dst_backend, req_id, status,
					      data, data_len);

	g_hybrid_resp_route = route;
	ops = vrdma_fabric_hybrid_ops(route);
	ret = ops && ops->send_resp ?
		ops->send_resp(dst_backend, req_id, status, data, data_len) : -1;
	g_hybrid_resp_route = saved;
	return ret;
}

int
vrdma_fabric_send_wr(int dst_backend, const struct vrdma_fabric_wr_msg *wr,
		     const void *data, uint32_t data_len, uint64_t req_id)
{
	enum vrdma_fabric_backend_kind route;
	const struct vrdma_fabric_ops *ops;

	if (g_hybrid_active) {
		if (vrdma_fabric_hybrid_resolve_send(data_len, &route) != 0)
			return -EINVAL;
		ops = vrdma_fabric_hybrid_ops(route);
		return ops && ops->send_wr ?
			ops->send_wr(dst_backend, wr, data, data_len, req_id) : -1;
	}

	ops = vrdma_fabric_ops_active();
	return ops && ops->send_wr ?
		ops->send_wr(dst_backend, wr, data, data_len, req_id) : -1;
}

int
vrdma_fabric_send_wr_direct_routed(int dst_backend,
				   const struct vrdma_fabric_wr_msg *wr,
				   const struct iovec *payload_iov,
				   int payload_iovcnt, uint32_t data_len,
				   uint64_t req_id,
				   enum vrdma_fabric_backend_kind route)
{
	const struct vrdma_fabric_ops *ops;

	if (g_hybrid_active) {
		ops = vrdma_fabric_hybrid_ops(route);
		return ops && ops->send_wr_direct ?
			ops->send_wr_direct(dst_backend, wr, payload_iov,
					    payload_iovcnt, data_len, req_id) : -1;
	}

	ops = vrdma_fabric_ops_active();
	return ops && ops->send_wr_direct ?
		ops->send_wr_direct(dst_backend, wr, payload_iov, payload_iovcnt,
				    data_len, req_id) : -1;
}

int
vrdma_fabric_send_wr_direct(int dst_backend,
			    const struct vrdma_fabric_wr_msg *wr,
			    const struct iovec *payload_iov,
			    int payload_iovcnt, uint32_t data_len,
			    uint64_t req_id)
{
	enum vrdma_fabric_backend_kind route;
	const struct vrdma_fabric_ops *ops;

	if (g_hybrid_active) {
		if (vrdma_fabric_hybrid_resolve_send(data_len, &route) != 0)
			return -EINVAL;
		ops = vrdma_fabric_hybrid_ops(route);
		return ops && ops->send_wr_direct ?
			ops->send_wr_direct(dst_backend, wr, payload_iov,
					    payload_iovcnt, data_len, req_id) : -1;
	}

	ops = vrdma_fabric_ops_active();
	return ops && ops->send_wr_direct ?
		ops->send_wr_direct(dst_backend, wr, payload_iov, payload_iovcnt,
				    data_len, req_id) : -1;
}

int
vrdma_fabric_can_send_wr(uint32_t opcode, uint32_t data_len, bool needs_resp)
{
	enum vrdma_fabric_backend_kind route;
	const struct vrdma_fabric_ops *ops;

	if (g_hybrid_active) {
		if (vrdma_fabric_hybrid_resolve_send(data_len, &route) != 0)
			return -EINVAL;
		ops = vrdma_fabric_hybrid_ops(route);
		return ops && ops->can_send_wr ?
			ops->can_send_wr(opcode, data_len, needs_resp) : 0;
	}

	ops = vrdma_fabric_ops_active();
	return ops && ops->can_send_wr ?
		ops->can_send_wr(opcode, data_len, needs_resp) : 0;
}

int
vrdma_fabric_flush_tx(void)
{
	int ret = 0;

	if (g_hybrid_active) {
		if (g_hybrid_tcp_ops && g_hybrid_tcp_ops->flush_tx)
			ret |= g_hybrid_tcp_ops->flush_tx();
		if (g_hybrid_dpdk_ops && g_hybrid_dpdk_ops->flush_tx)
			ret |= g_hybrid_dpdk_ops->flush_tx();
		return ret;
	}

	const struct vrdma_fabric_ops *ops = vrdma_fabric_ops_active();

	return ops && ops->flush_tx ? ops->flush_tx() : 0;
}

static const struct vrdma_fabric_ops *
vrdma_fabric_ops_for_resp(void)
{
	if (g_hybrid_active)
		return vrdma_fabric_hybrid_ops(g_hybrid_resp_route);
	return vrdma_fabric_ops_active();
}

int
vrdma_fabric_send_resp(int dst_backend, uint64_t req_id, uint32_t status,
		       const void *data, uint32_t data_len)
{
	const struct vrdma_fabric_ops *ops = vrdma_fabric_ops_for_resp();

	return ops && ops->send_resp ?
		ops->send_resp(dst_backend, req_id, status, data, data_len) : -1;
}

int
vrdma_fabric_send_write_ack(int dst_backend, uint64_t req_id)
{
	const struct vrdma_fabric_ops *ops = vrdma_fabric_ops_for_resp();

	if (ops && ops->send_write_ack)
		return ops->send_write_ack(dst_backend, req_id);
	return vrdma_fabric_send_resp(dst_backend, req_id, 0, NULL, 0);
}

int
vrdma_fabric_send_resp_direct(int dst_backend, uint64_t req_id,
			      uint32_t status,
			      const struct iovec *payload_iov,
			      int payload_iovcnt, uint32_t data_len)
{
	const struct vrdma_fabric_ops *ops = vrdma_fabric_ops_for_resp();

	return ops && ops->send_resp_direct ?
		ops->send_resp_direct(dst_backend, req_id, status, payload_iov,
				      payload_iovcnt, data_len) : -1;
}

int
vrdma_fabric_request_sync(const char *reason, uint32_t qpn,
			  uint32_t remote_qpn, const uint8_t *gid)
{
	const struct vrdma_fabric_ops *ops = vrdma_fabric_ops_control();

	return ops && ops->request_sync ?
		ops->request_sync(reason, qpn, remote_qpn, gid) : -1;
}

struct vrdma_fabric_peer *
vrdma_fabric_lookup_qp(uint32_t qpn)
{
	const struct vrdma_fabric_ops *ops = vrdma_fabric_ops_control();

	return ops && ops->lookup_qp ? ops->lookup_qp(qpn) : NULL;
}

const struct vrdma_fabric_peer *
vrdma_fabric_lookup_remote_qp(uint32_t qpn)
{
	const struct vrdma_fabric_ops *ops = vrdma_fabric_ops_control();

	return ops && ops->lookup_remote_qp ? ops->lookup_remote_qp(qpn) : NULL;
}

int
vrdma_fabric_lookup_remote_backend_hint(uint32_t qpn)
{
	const struct vrdma_fabric_ops *ops = vrdma_fabric_ops_control();

	return ops && ops->lookup_remote_backend_hint ?
		ops->lookup_remote_backend_hint(qpn) : -1;
}

int
vrdma_fabric_get_backend_id(void)
{
	const struct vrdma_fabric_ops *ops = vrdma_fabric_ops_control();

	return ops && ops->get_backend_id ? ops->get_backend_id() : -1;
}

int
vrdma_fabric_register_gid(int backend_id, const uint8_t *gid, int gid_len)
{
	const struct vrdma_fabric_ops *ops = vrdma_fabric_ops_control();

	return ops && ops->register_gid ?
		ops->register_gid(backend_id, gid, gid_len) : -1;
}

int
vrdma_fabric_unregister_gid(int backend_id, const uint8_t *gid, int gid_len)
{
	const struct vrdma_fabric_ops *ops = vrdma_fabric_ops_control();

	return ops && ops->unregister_gid ?
		ops->unregister_gid(backend_id, gid, gid_len) : -1;
}

int
vrdma_fabric_route_gid(const uint8_t *gid, int gid_len)
{
	const struct vrdma_fabric_ops *ops = vrdma_fabric_ops_control();

	return ops && ops->route_gid ? ops->route_gid(gid, gid_len) : -1;
}

int
vrdma_fabric_backend_gid_count(int backend_id)
{
	const struct vrdma_fabric_ops *ops = vrdma_fabric_ops_control();

	return ops && ops->backend_gid_count ?
		ops->backend_gid_count(backend_id) : 0;
}

enum vrdma_fabric_transport
vrdma_fabric_get_transport(void)
{
	const struct vrdma_fabric_ops *ops = vrdma_fabric_ops_control();

	return ops && ops->get_transport ?
		ops->get_transport() : VRDMA_FABRIC_TRANSPORT_NONE;
}

uint32_t
vrdma_fabric_get_path_mtu(void)
{
	const struct vrdma_fabric_ops *ops = vrdma_fabric_ops_control();

	return ops && ops->get_path_mtu ? ops->get_path_mtu() : 5;
}

bool
vrdma_fabric_remote_mem_fast_path_capable(void)
{
	const struct vrdma_fabric_ops *ops;

	if (g_hybrid_active && g_hybrid_dpdk_ops)
		ops = g_hybrid_dpdk_ops;
	else
		ops = vrdma_fabric_ops_active();

	return ops && ops->remote_mem_fast_path_capable ?
		ops->remote_mem_fast_path_capable() : false;
}

int
vrdma_fabric_register_mr(int backend_id, const struct vrdma_mr *mr)
{
	const struct vrdma_fabric_ops *ops = vrdma_fabric_ops_control();

	return ops && ops->register_mr ?
		ops->register_mr(backend_id, mr) : -1;
}

int
vrdma_fabric_unregister_mr(int backend_id, uint32_t rkey)
{
	const struct vrdma_fabric_ops *ops = vrdma_fabric_ops_control();

	return ops && ops->unregister_mr ?
		ops->unregister_mr(backend_id, rkey) : -1;
}

void
vrdma_fabric_set_paired_net_mac(const uint8_t *mac, bool valid)
{
	const struct vrdma_fabric_ops *ops = vrdma_fabric_ops_control();

	if (ops && ops->set_paired_net_mac)
		ops->set_paired_net_mac(mac, valid);
	if (g_hybrid_active && g_hybrid_dpdk_ops &&
	    g_hybrid_dpdk_ops->set_paired_net_mac)
		g_hybrid_dpdk_ops->set_paired_net_mac(mac, valid);
}

const struct vrdma_mem_table *
vrdma_fabric_get_remote_mem(int backend_id)
{
	const struct vrdma_fabric_ops *ops = vrdma_fabric_ops_control();

	return ops && ops->get_remote_mem ?
		ops->get_remote_mem(backend_id) : NULL;
}

const struct vrdma_remote_mr *
vrdma_fabric_get_remote_mr(int backend_id, uint32_t rkey)
{
	const struct vrdma_fabric_ops *ops = vrdma_fabric_ops_control();

	return ops && ops->get_remote_mr ?
		ops->get_remote_mr(backend_id, rkey) : NULL;
}
