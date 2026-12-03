/* SPDX-License-Identifier: BSD-3-Clause */

#include "rdma_common.h"

#include <errno.h>
#include <getopt.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <rte_eal.h>
#include <rte_ether.h>
#include <rte_lcore.h>
#include <rte_log.h>
#include <rte_vhost.h>
#include <rte_cycles.h>

RTE_LOG_REGISTER_SUFFIX(vrdma_main_logtype, vrdma_main, INFO);
#define RTE_LOGTYPE_VRDMA_MAIN vrdma_main_logtype

static volatile bool force_quit;
static int g_backend_id;

struct vrdma_multi_lcore_cfg {
	bool enabled;
	unsigned int num_workers;
	struct vrdma_data_worker_cfg workers[VRDMA_MAX_DATA_WORKERS];
	uint32_t poll_us;
};

static struct vrdma_multi_lcore_cfg ml_cfg;

struct vrdma_main_cfg {
	const char *sock_path;
	const char *fabric_path;
	const char *fabric_backend;
	const char *paired_net_mac;
	const char *paired_net_ifname;
	enum vrdma_runtime_mode runtime_mode;
	uint32_t poll_us;
	uint16_t fabric_port_id;
	uint16_t fabric_queue_num;
	uint16_t fabric_mtu;
	bool fabric_peer_mac_valid;
	struct rte_ether_addr fabric_peer_mac;
	int backend_id;
	enum vrdma_rq_full_mode rq_full_mode;
};

static void
vrdma_signal_handler(int sig)
{
	if (sig == SIGINT || sig == SIGTERM)
		force_quit = true;
}

static void
vrdma_usage(const char *prog)
{
	RTE_LOG(INFO, VRDMA_MAIN,
		"%s [EAL options] -- -s <socket> "
		"[-f <fabric-path|tcp://host:port|tcp-listen://ip:port>] "
		"[--vrdma-mode <v15|v2|hybrid>] "
		"[--fabric-backend <tcp|dpdk|hybrid>] [--fabric-port-id <id>] "
		"[--paired-net-mac <aa:bb:cc:dd:ee:ff>] "
		"[--paired-net-ifname <tapX>] "
		"[--fabric-peer-mac <aa:bb:cc:dd:ee:ff>] "
		"[--fabric-queue-num <n>] [--fabric-mtu <mtu>] "
		"[-p <poll_us>] [-b <id>] [-m <drop|backpressure>]\n"
		"Multi-lcore env: VRDMA_MULTI_LCORE=1 "
		"[VRDMA_MULTI_LCORE_WORKERS=2] "
		"[VRDMA_DATA_LCORE=n] [VRDMA_DATA_LCORE_2=n] "
		"[VRDMA_DATA_QP_MASK=mask] [VRDMA_DATA_QP_MASK_2=mask]\n",
		prog);
}

static const char *
vrdma_rq_full_mode_name(enum vrdma_rq_full_mode mode)
{
	return mode == VRDMA_RQ_FULL_BACKPRESSURE ? "backpressure" : "drop";
}

static void
vrdma_dump_mem_table(const struct vrdma_mem_table *mem, int vid)
{
	if (!mem)
		return;

	RTE_LOG(INFO, VRDMA_MAIN, "vid %d mem regions=%d\n", vid, mem->nregions);
}

static int
vrdma_parse_args(int argc, char **argv, struct vrdma_main_cfg *cfg)
{
	static const struct option long_opts[] = {
		{"socket", required_argument, NULL, 's'},
		{"fabric", required_argument, NULL, 'f'},
		{"vrdma-mode", required_argument, NULL, 1007},
		{"fabric-backend", required_argument, NULL, 1000},
		{"fabric-port-id", required_argument, NULL, 1001},
		{"fabric-queue-num", required_argument, NULL, 1002},
		{"fabric-mtu", required_argument, NULL, 1003},
		{"fabric-peer-mac", required_argument, NULL, 1004},
		{"paired-net-mac", required_argument, NULL, 1005},
		{"paired-net-ifname", required_argument, NULL, 1006},
		{"poll-us", required_argument, NULL, 'p'},
		{"backend-id", required_argument, NULL, 'b'},
		{"rq-full-mode", required_argument, NULL, 'm'},
		{NULL, 0, NULL, 0}
	};
	int opt;

	cfg->sock_path = "/tmp/vhost-user-rdma";
	cfg->fabric_path = NULL;
	cfg->fabric_backend = "tcp";
	cfg->paired_net_mac = NULL;
	cfg->paired_net_ifname = NULL;
	cfg->runtime_mode = VRDMA_RUNTIME_MODE_V15;
	cfg->poll_us = 0;
	cfg->fabric_port_id = 0;
	cfg->fabric_queue_num = 1;
	cfg->fabric_mtu = 1500;
	cfg->fabric_peer_mac_valid = false;
	memset(&cfg->fabric_peer_mac, 0, sizeof(cfg->fabric_peer_mac));
	cfg->backend_id = getpid();
	cfg->rq_full_mode = VRDMA_RQ_FULL_DROP;

	while ((opt = getopt_long(argc, argv, "s:f:p:b:m:", long_opts, NULL)) != -1) {
		switch (opt) {
		case 's':
			cfg->sock_path = optarg;
			break;
		case 'f':
			cfg->fabric_path = optarg;
			break;
		case 'p':
			cfg->poll_us = (uint32_t)atoi(optarg);
			break;
		case 'b':
			cfg->backend_id = atoi(optarg);
			break;
		case 'm':
			if (strcmp(optarg, "drop") == 0)
				cfg->rq_full_mode = VRDMA_RQ_FULL_DROP;
			else if (strcmp(optarg, "backpressure") == 0)
				cfg->rq_full_mode = VRDMA_RQ_FULL_BACKPRESSURE;
			else {
				vrdma_usage(argv[0]);
				return -1;
			}
			break;
		case 1007:
			if (vrdma_runtime_parse_mode(optarg,
						     &cfg->runtime_mode) != 0) {
				RTE_LOG(ERR, VRDMA_MAIN,
					"invalid --vrdma-mode: %s\n", optarg);
				vrdma_usage(argv[0]);
				return -1;
			}
			break;
		case 1000:
			cfg->fabric_backend = optarg;
			break;
		case 1001:
			cfg->fabric_port_id = (uint16_t)atoi(optarg);
			break;
		case 1002:
			cfg->fabric_queue_num = (uint16_t)atoi(optarg);
			break;
		case 1003:
			cfg->fabric_mtu = (uint16_t)atoi(optarg);
			break;
		case 1004:
			if (rte_ether_unformat_addr(optarg, &cfg->fabric_peer_mac) != 0) {
				RTE_LOG(ERR, VRDMA_MAIN,
					"invalid --fabric-peer-mac: %s\n", optarg);
				return -1;
			}
			cfg->fabric_peer_mac_valid = true;
			break;
		case 1005:
			cfg->paired_net_mac = optarg;
			break;
		case 1006:
			cfg->paired_net_ifname = optarg;
			break;
		default:
			vrdma_usage(argv[0]);
			return -1;
		}
	}

	if (strcmp(cfg->fabric_backend, "tcp") != 0 &&
	    strcmp(cfg->fabric_backend, "dpdk") != 0 &&
	    strcmp(cfg->fabric_backend, "hybrid") != 0) {
		RTE_LOG(ERR, VRDMA_MAIN,
			"invalid --fabric-backend: %s\n", cfg->fabric_backend);
		vrdma_usage(argv[0]);
		return -1;
	}

	if (cfg->runtime_mode == VRDMA_RUNTIME_MODE_HYBRID) {
		if (strcmp(cfg->fabric_backend, "dpdk") == 0) {
			RTE_LOG(ERR, VRDMA_MAIN,
				"hybrid mode cannot use --fabric-backend dpdk alone\n");
			return -1;
		}
		cfg->fabric_backend = "hybrid";
		if (!cfg->fabric_path || cfg->fabric_path[0] == '\0') {
			RTE_LOG(ERR, VRDMA_MAIN,
				"hybrid mode requires -f/--fabric TCP path\n");
			return -1;
		}
		return 0;
	}

	if (cfg->runtime_mode == VRDMA_RUNTIME_MODE_V2 &&
	    strcmp(cfg->fabric_backend, "dpdk") != 0) {
		RTE_LOG(ERR, VRDMA_MAIN,
			"V2 mode requires --fabric-backend dpdk; got %s\n",
			cfg->fabric_backend);
		return -1;
	}

	if (cfg->runtime_mode != VRDMA_RUNTIME_MODE_V2 &&
	    strcmp(cfg->fabric_backend, "dpdk") == 0) {
		RTE_LOG(ERR, VRDMA_MAIN,
			"DPDK fabric is V2-only; add --vrdma-mode v2 or use --fabric-backend tcp\n");
		return -1;
	}

	return 0;
}

static enum rte_vhost_msg_result
vrdma_extern_post_msg(int vid, void *msg)
{
	struct vrdma_vhu_msg_context *ctx = msg;
	struct vrdma_dev *dev;
	uint32_t i;
	uint32_t nregions;

	if (!ctx)
		return RTE_VHOST_MSG_RESULT_NOT_HANDLED;

	/*
	 * Frontend is tearing the device down.  Mark it before DPDK unmaps the
	 * vrings so the main loop stops touching them.  GET_VRING_BASE is sent
	 * per queue on a graceful stop; an abrupt QEMU death skips it, so
	 * destroy_device also sets these flags.
	 */
	if (ctx->msg.request.frontend == VRDMA_VHOST_USER_GET_VRING_BASE) {
		dev = vrdma_dev_get(vid);
		if (dev) {
			dev->shutting_down = true;
			dev->running = false;
			for (i = 0; i < VRDMA_MAX_VQS; i++)
				dev->vqs[i].enabled = false;
			RTE_LOG(INFO, VRDMA_MAIN,
				"vid %d frontend shutdown msg=%u, vqs disabled\n",
				vid, ctx->msg.request.frontend);
		}
		return RTE_VHOST_MSG_RESULT_NOT_HANDLED;
	}

	if (ctx->msg.request.frontend != VRDMA_VHOST_USER_SET_MEM_TABLE)
		return RTE_VHOST_MSG_RESULT_NOT_HANDLED;

	dev = vrdma_dev_get(vid);
	if (!dev)
		return RTE_VHOST_MSG_RESULT_OK;

	/* Close previous fds and refresh memory regions from the message. */
	for (i = 0; i < (uint32_t)dev->local_mem.nregions; i++) {
		if (dev->local_mem.fds[i] >= 0) {
			close(dev->local_mem.fds[i]);
			dev->local_mem.fds[i] = -1;
		}
	}

	nregions = ctx->msg.payload.memory.nregions;
	if (nregions > RTE_VHOST_MEMORY_MAX_NREGIONS)
		nregions = RTE_VHOST_MEMORY_MAX_NREGIONS;

	dev->local_mem.nregions = (int)nregions;
	for (i = 0; i < nregions; i++) {
		dev->local_mem.regions[i].gpa = ctx->msg.payload.memory.regions[i].guest_phys_addr;
		dev->local_mem.regions[i].size = ctx->msg.payload.memory.regions[i].memory_size;
		dev->local_mem.regions[i].hva = NULL;
		if (i < (uint32_t)ctx->fd_num && ctx->fds[i] >= 0)
			dev->local_mem.fds[i] = dup(ctx->fds[i]);
		else
			dev->local_mem.fds[i] = -1;
	}

	vrdma_dev_update_mem(dev);
	vrdma_dump_mem_table(&dev->local_mem, dev->vid);
	vrdma_fabric_publish_mem(g_backend_id, &dev->local_mem);
	return RTE_VHOST_MSG_RESULT_OK;
}

static const struct rte_vhost_user_extern_ops vrdma_extern_ops = {
	.pre_msg_handle = NULL,
	.post_msg_handle = vrdma_extern_post_msg,
};

static int
vrdma_vring_state_changed(int vid, uint16_t queue_id, int enable)
{
	struct vrdma_dev *dev = vrdma_dev_get(vid);
	struct vring_desc *old_desc;
	struct vring_avail *old_avail;
	struct vring_used *old_used;
	uint16_t old_last_avail = 0;
	uint16_t old_last_used = 0;
	bool remapped;

	if (!dev || queue_id >= VRDMA_MAX_VQS)
		return -1;

	/*
	 * Do not touch vring memory once the frontend has started tearing the
	 * device down.  DPDK may free the backing pages immediately after the
	 * GET_VRING_BASE message.
	 */
	if (!dev->running || dev->shutting_down) {
		if (queue_id == VRDMA_CTRL_VQ_ID) {
			RTE_LOG(INFO, VRDMA_MAIN,
				"vid %d ctrl vq state changed while stopping: enable=%d\n",
				vid, enable);
		}
		return 0;
	}

	if (enable) {
		old_desc = dev->vqs[queue_id].vring.desc;
		old_avail = dev->vqs[queue_id].vring.avail;
		old_used = dev->vqs[queue_id].vring.used;
		old_last_avail = dev->vqs[queue_id].last_avail;
		old_last_used = dev->vqs[queue_id].last_used;
		if (vrdma_dev_update_vring(dev, queue_id) != 0)
			return -1;
		remapped = old_desc != dev->vqs[queue_id].vring.desc ||
			   old_avail != dev->vqs[queue_id].vring.avail ||
			   old_used != dev->vqs[queue_id].vring.used;
		vrdma_vq_sync_cursors_on_remap(dev, queue_id,
					       &dev->vqs[queue_id], remapped,
					       old_last_avail, old_last_used);
		dev->vqs[queue_id].enabled = true;
		rte_vhost_enable_guest_notification(vid, queue_id, 0);
	} else {
		dev->vqs[queue_id].enabled = false;
		dev->orphan_gc_pending = true;
	}

	if (queue_id == VRDMA_CTRL_VQ_ID) {
		RTE_LOG(INFO, VRDMA_MAIN,
			"vid %d ctrl vq state changed: enable=%d avail=%u used=%u desc=%p\n",
			vid, enable,
			dev->vqs[queue_id].last_avail,
			dev->vqs[queue_id].last_used,
			(void *)dev->vqs[queue_id].vring.desc);
	}

	return 0;
}

static int
vrdma_features_changed(int vid, uint64_t features)
{
	RTE_LOG(INFO, VRDMA_MAIN, "vid %d features changed 0x%lx\n", vid, features);
	return 0;
}

static int
vrdma_new_device(int vid)
{
	char ifname[64];
	struct vrdma_dev *dev;

	if (rte_vhost_get_ifname(vid, ifname, sizeof(ifname)) != 0)
		snprintf(ifname, sizeof(ifname), "vrdma-%d", vid);

	if (vrdma_dev_add(vid, ifname) != 0)
		return -1;
	dev = vrdma_dev_get(vid);
	if (!dev)
		return -1;

	vrdma_dev_update_mem(dev);
	vrdma_log_config(dev);
	dev->running = true;
	dev->shutting_down = false;
	RTE_LOG(INFO, VRDMA_MAIN, "new device vid=%d ifname=%s\n", vid, ifname);

	rte_vhost_extern_callback_register(vid, &vrdma_extern_ops, NULL);
	return 0;
}

static void
vrdma_destroy_device(int vid)
{
	struct vrdma_dev *dev = vrdma_dev_get(vid);
	if (dev) {
		dev->running = false;
		dev->shutting_down = true;
	}
	vrdma_dev_remove(vid);
}

static const struct rte_vhost_device_ops vrdma_vhost_ops = {
	.new_device = vrdma_new_device,
	.destroy_device = vrdma_destroy_device,
	.vring_state_changed = vrdma_vring_state_changed,
	.features_changed = vrdma_features_changed,
};

static int
vrdma_parse_worker_lcore(const char *env, unsigned int worker_idx,
			 unsigned int *used_lcores, unsigned int used_count)
{
	unsigned int lcore_id;
	char *end = NULL;
	unsigned int i;

	if (!env || env[0] == '\0')
		return -ENOENT;

	lcore_id = (unsigned int)strtoul(env, &end, 0);
	if (end == env || (end && *end != '\0') ||
	    !rte_lcore_is_enabled(lcore_id) ||
	    lcore_id == rte_get_main_lcore()) {
		RTE_LOG(ERR, VRDMA_MAIN,
			"invalid worker %u lcore env=%s\n", worker_idx, env);
		return -EINVAL;
	}
	for (i = 0; i < used_count; i++) {
		if (used_lcores[i] == lcore_id) {
			RTE_LOG(ERR, VRDMA_MAIN,
				"duplicate data lcore %u for worker %u\n",
				lcore_id, worker_idx);
			return -EINVAL;
		}
	}
	used_lcores[used_count] = lcore_id;
	ml_cfg.workers[worker_idx].lcore = lcore_id;
	return 0;
}

static int
vrdma_pick_worker_lcore(unsigned int worker_idx,
			unsigned int *used_lcores, unsigned int *used_count)
{
	unsigned int lcore_id;

	RTE_LCORE_FOREACH_WORKER(lcore_id) {
		unsigned int i;
		bool taken = false;

		for (i = 0; i < *used_count; i++) {
			if (used_lcores[i] == lcore_id) {
				taken = true;
				break;
			}
		}
		if (taken)
			continue;
		used_lcores[*used_count] = lcore_id;
		(*used_count)++;
		ml_cfg.workers[worker_idx].lcore = lcore_id;
		return 0;
	}

	RTE_LOG(ERR, VRDMA_MAIN,
		"no free worker lcore for data worker %u\n", worker_idx);
	return -EINVAL;
}

static int
vrdma_parse_multi_lcore_cfg(uint32_t poll_us)
{
	const char *env;
	unsigned int used_lcores[VRDMA_MAX_DATA_WORKERS];
	unsigned int used_count = 0;
	unsigned int num_workers = 1;
	unsigned int w;
	char *end = NULL;
	unsigned long mask_val;

	ml_cfg.enabled = false;
	ml_cfg.num_workers = 0;
	ml_cfg.poll_us = poll_us;
	memset(ml_cfg.workers, 0, sizeof(ml_cfg.workers));
	for (w = 0; w < VRDMA_MAX_DATA_WORKERS; w++)
		ml_cfg.workers[w].qp_mask = UINT32_MAX;

	env = getenv("VRDMA_MULTI_LCORE");
	if (!env || env[0] == '\0' || (env[0] == '0' && env[1] == '\0'))
		return 0;
	if (strcmp(env, "1") != 0) {
		RTE_LOG(WARNING, VRDMA_MAIN,
			"VRDMA_MULTI_LCORE=%s ignored (use 1)\n", env);
		return 0;
	}

	env = getenv("VRDMA_MULTI_LCORE_WORKERS");
	if (env && env[0] != '\0') {
		num_workers = (unsigned int)strtoul(env, &end, 0);
		if (end == env || (end && *end != '\0') ||
		    num_workers == 0 || num_workers > VRDMA_MAX_DATA_WORKERS) {
			RTE_LOG(ERR, VRDMA_MAIN,
				"invalid VRDMA_MULTI_LCORE_WORKERS=%s\n", env);
			return -1;
		}
	}

	for (w = 0; w < num_workers; w++) {
		const char *lcore_env = NULL;
		int ret;

		if (w == 0)
			lcore_env = getenv("VRDMA_DATA_LCORE");
		else if (w == 1)
			lcore_env = getenv("VRDMA_DATA_LCORE_2");

		if (lcore_env && lcore_env[0] != '\0') {
			ret = vrdma_parse_worker_lcore(lcore_env, w,
						       used_lcores, used_count);
			if (ret < 0)
				return -1;
			used_count++;
		} else {
			if (vrdma_pick_worker_lcore(w, used_lcores,
						    &used_count) != 0)
				return -1;
		}
	}

	env = getenv("VRDMA_DATA_QP_MASK");
	if (env && env[0] != '\0') {
		mask_val = strtoul(env, &end, 0);
		if (end == env || (end && *end != '\0')) {
			RTE_LOG(ERR, VRDMA_MAIN,
				"invalid VRDMA_DATA_QP_MASK=%s\n", env);
			return -1;
		}
		ml_cfg.workers[0].qp_mask = (uint32_t)mask_val;
	}

	if (num_workers >= 2) {
		env = getenv("VRDMA_DATA_QP_MASK_2");
		if (env && env[0] != '\0') {
			mask_val = strtoul(env, &end, 0);
			if (end == env || (end && *end != '\0')) {
				RTE_LOG(ERR, VRDMA_MAIN,
					"invalid VRDMA_DATA_QP_MASK_2=%s\n", env);
				return -1;
			}
			ml_cfg.workers[1].qp_mask = (uint32_t)mask_val;
		} else if (ml_cfg.workers[0].qp_mask == UINT32_MAX) {
			ml_cfg.workers[0].qp_mask = 0x55555555U;
			ml_cfg.workers[1].qp_mask = 0xAAAAAAAAU;
		} else {
			ml_cfg.workers[1].qp_mask =
				~ml_cfg.workers[0].qp_mask;
		}
	}

	ml_cfg.enabled = true;
	ml_cfg.num_workers = num_workers;
	vrdma_multi_lcore_configure(num_workers, ml_cfg.workers);

	for (w = 0; w < num_workers; w++) {
		RTE_LOG(INFO, VRDMA_MAIN,
			"multi-lcore worker %u: lcore=%u qp_mask=0x%x\n",
			w, ml_cfg.workers[w].lcore, ml_cfg.workers[w].qp_mask);
	}
	RTE_LOG(INFO, VRDMA_MAIN,
		"multi-lcore enabled: main lcore=%u workers=%u\n",
		rte_get_main_lcore(), num_workers);
	return 0;
}

static int
vrdma_data_worker_loop(void *arg)
{
	unsigned int worker_id = (unsigned int)(uintptr_t)arg;
	uint32_t qp_mask_slice;
	int i;

	if (worker_id >= ml_cfg.num_workers)
		return 0;

	qp_mask_slice = ml_cfg.workers[worker_id].qp_mask;

	RTE_LOG(INFO, VRDMA_MAIN,
		"data worker %u started on lcore %u qp_mask=0x%x\n",
		worker_id, rte_lcore_id(), qp_mask_slice);

	while (!force_quit) {
		bool did_work = false;

		ml_cfg.workers[worker_id].loop_iters++;

		for (i = 0; i < (int)vrdma_dev_active_count(); i++) {
			struct vrdma_dev *dev = vrdma_dev_active_get(i);
			int processed;

			if (!dev || !dev->running)
				continue;
			vrdma_data_state_lock();
			processed = vrdma_data_process_lcore(dev, qp_mask_slice);
			vrdma_data_state_unlock();
			if (processed > 0) {
				did_work = true;
				vrdma_multi_lcore_worker_add_work(worker_id,
								  processed);
			}
		}

		vrdma_data_state_lock();
		vrdma_data_check_req_timeout();
		vrdma_data_state_unlock();

		if (!did_work) {
			if (ml_cfg.poll_us)
				rte_delay_us_sleep(ml_cfg.poll_us);
			else
				rte_pause();
		}
	}

	RTE_LOG(INFO, VRDMA_MAIN,
		"data worker %u stopped: lcore=%u iters=%llu work_units=%llu\n",
		worker_id, rte_lcore_id(),
		(unsigned long long)ml_cfg.workers[worker_id].loop_iters,
		(unsigned long long)ml_cfg.workers[worker_id].work_units);
	return 0;
}

int main(int argc, char **argv)
{
	struct vrdma_main_cfg cfg;
	struct vrdma_fabric_cfg fabric_cfg = {0};
	struct vrdma_app app = {0};
	uint64_t features;
	uint64_t protocol_features;
	int ret;
	int i;

	ret = rte_eal_init(argc, argv);
	if (ret < 0)
		rte_exit(EXIT_FAILURE, "EAL init failed\n");
	argc -= ret;
	argv += ret;

	if (vrdma_parse_args(argc, argv, &cfg) != 0)
		rte_exit(EXIT_FAILURE, "Invalid arguments\n");

	signal(SIGINT, vrdma_signal_handler);
	signal(SIGTERM, vrdma_signal_handler);

	app.sock_path = cfg.sock_path;
	vrdma_fill_default_config(&app.cfg);
	if (cfg.paired_net_mac) {
		struct rte_ether_addr paired_mac;

		if (rte_ether_unformat_addr(cfg.paired_net_mac, &paired_mac) != 0) {
			rte_exit(EXIT_FAILURE, "invalid --paired-net-mac: %s\n",
				 cfg.paired_net_mac);
		}
		memcpy(&app.cfg.reserved[0], paired_mac.addr_bytes,
		       RTE_ETHER_ADDR_LEN);
		app.cfg.reserved[6] = 1;
		RTE_LOG(INFO, VRDMA_MAIN,
			"paired virtio-net mac configured: %s\n",
			cfg.paired_net_mac);
	}
	vrdma_vdpa_set_default_config(&app.cfg);
	g_backend_id = cfg.backend_id;
	vrdma_runtime_set_mode(cfg.runtime_mode);
	vrdma_data_set_rq_full_mode(cfg.rq_full_mode);

	fabric_cfg.backend_kind =
		strcmp(cfg.fabric_backend, "dpdk") == 0 ?
		VRDMA_FABRIC_BACKEND_DPDK :
		strcmp(cfg.fabric_backend, "hybrid") == 0 ?
		VRDMA_FABRIC_BACKEND_TCP : VRDMA_FABRIC_BACKEND_TCP;
	fabric_cfg.mode = cfg.runtime_mode;
	fabric_cfg.path = cfg.fabric_path;
	fabric_cfg.paired_net_ifname = cfg.paired_net_ifname;
	fabric_cfg.port_id = cfg.fabric_port_id;
	fabric_cfg.queue_num = cfg.fabric_queue_num;
	fabric_cfg.mtu = cfg.fabric_mtu;
	fabric_cfg.peer_mac_valid = cfg.fabric_peer_mac_valid;
	if (cfg.fabric_peer_mac_valid)
		memcpy(fabric_cfg.peer_mac, cfg.fabric_peer_mac.addr_bytes,
		       sizeof(fabric_cfg.peer_mac));
	fabric_cfg.paired_net_mac_valid = cfg.paired_net_mac != NULL;
	if (cfg.paired_net_mac) {
		struct rte_ether_addr paired_mac;

		rte_ether_unformat_addr(cfg.paired_net_mac, &paired_mac);
		memcpy(fabric_cfg.paired_net_mac, paired_mac.addr_bytes,
		       sizeof(fabric_cfg.paired_net_mac));
	}
	fabric_cfg.backend_id = cfg.backend_id;

	if (vrdma_vdpa_register(&app) != 0)
		rte_exit(EXIT_FAILURE, "vDPA register failed\n");

	unlink(app.sock_path);
	ret = rte_vhost_driver_register(app.sock_path, 0);
	if (ret != 0)
		rte_exit(EXIT_FAILURE, "vhost driver register failed: %s\n", strerror(errno));

	features = vrdma_get_host_features();
	protocol_features = vrdma_get_protocol_features();

	ret = rte_vhost_driver_set_features(app.sock_path, features);
	if (ret != 0)
		rte_exit(EXIT_FAILURE, "set vhost features failed: %s\n", strerror(errno));

	ret = rte_vhost_driver_set_protocol_features(app.sock_path, protocol_features);
	if (ret != 0)
		rte_exit(EXIT_FAILURE, "set vhost protocol features failed: %s\n", strerror(errno));

	ret = rte_vhost_driver_callback_register(app.sock_path, &vrdma_vhost_ops);
	if (ret != 0)
		rte_exit(EXIT_FAILURE, "register vhost callbacks failed: %s\n", strerror(errno));

	ret = rte_vhost_driver_attach_vdpa_device(app.sock_path, app.vdpa_dev);
	if (ret != 0 || rte_vhost_driver_get_vdpa_device(app.sock_path) == NULL)
		rte_exit(EXIT_FAILURE, "attach vDPA device failed for %s\n", app.sock_path);

	if (rte_vhost_driver_start(app.sock_path) != 0)
		rte_exit(EXIT_FAILURE, "vhost driver start failed\n");

	ret = vrdma_fabric_init(&fabric_cfg);
	if (ret != 0)
		rte_exit(EXIT_FAILURE, "fabric init failed for backend=%s path=%s\n",
			 cfg.fabric_backend,
			 cfg.fabric_path ? cfg.fabric_path : "(disabled)");
	vrdma_fabric_register_backend(g_backend_id, NULL, 0);

	if (vrdma_parse_multi_lcore_cfg(cfg.poll_us) != 0)
		rte_exit(EXIT_FAILURE, "multi-lcore configuration failed\n");

	RTE_LOG(INFO, VRDMA_MAIN,
		"vhost-user rdma started on %s (backend-id=%d, mode=%s, rq-full-mode=%s, fabric=%s, fabric-backend=%s, transport=%d, multi-lcore=%s)\n",
		app.sock_path, g_backend_id, vrdma_runtime_mode_name(cfg.runtime_mode),
		vrdma_rq_full_mode_name(cfg.rq_full_mode),
		cfg.fabric_path ? cfg.fabric_path : "(disabled)", cfg.fabric_backend,
		(int)vrdma_fabric_get_transport(),
		ml_cfg.enabled ? "on" : "off");

	if (ml_cfg.enabled) {
		unsigned int w;

		for (w = 0; w < ml_cfg.num_workers; w++) {
			ret = rte_eal_remote_launch(vrdma_data_worker_loop,
						    (void *)(uintptr_t)w,
						    ml_cfg.workers[w].lcore);
			if (ret != 0)
				rte_exit(EXIT_FAILURE,
					 "failed to launch data worker %u on lcore %u: %d\n",
					 w, ml_cfg.workers[w].lcore, ret);
		}
	}

	while (!force_quit) {
		bool did_work = false;

		if (ml_cfg.enabled) {
			vrdma_data_state_lock();
			if (vrdma_fabric_poll() > 0)
				did_work = true;
			vrdma_data_state_unlock();
		} else {
			if (vrdma_fabric_poll() > 0)
				did_work = true;
		}

		for (i = 0; i < (int)vrdma_dev_active_count(); i++) {
			struct vrdma_dev *dev = vrdma_dev_active_get(i);
			int ctrl_ret;

			if (!dev || !dev->running)
				continue;
			if (ml_cfg.enabled)
				vrdma_data_state_lock();
			ctrl_ret = vrdma_ctrl_process(dev);
			if (ml_cfg.enabled)
				vrdma_data_state_unlock();
			if (ctrl_ret > 0)
				did_work = true;
			if (!ml_cfg.enabled &&
			    vrdma_data_process(dev) > 0)
				did_work = true;
		}

		if (did_work) {
			if (ml_cfg.enabled) {
				vrdma_data_state_lock();
				if (vrdma_fabric_poll() > 0)
					did_work = true;
				vrdma_data_state_unlock();
			} else if (vrdma_fabric_poll() > 0) {
				did_work = true;
			}
		}

		if (!ml_cfg.enabled)
			vrdma_data_check_req_timeout();

		if (!did_work) {
			if (cfg.poll_us)
				rte_delay_us_sleep(cfg.poll_us);
			else
				rte_pause();
		}
	}

	if (ml_cfg.enabled) {
		unsigned int w;

		for (w = 0; w < ml_cfg.num_workers; w++)
			rte_eal_wait_lcore(ml_cfg.workers[w].lcore);
	}

	vrdma_fabric_fini();
	rte_vhost_driver_detach_vdpa_device(app.sock_path);
	rte_vhost_driver_unregister(app.sock_path);
	vrdma_vdpa_unregister(&app);

	return 0;
}
