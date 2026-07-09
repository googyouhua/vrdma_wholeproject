# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026

sources = files(
    'rdma_main.c',
    'rdma_common.c',
    'rdma_dev.c',
    'rdma_ctrl.c',
    'rdma_data.c',
    'rdma_vdpa.c',
    'rdma_fabric.c',
    'fabric/fabric_v1_tcp.c',
    'fabric/fabric_v2_dpdk.c',
    '../vhost-rdma-hybrid/hybrid_router.c',
)

includes += include_directories('../vhost-rdma-hybrid')

deps += [
    'vhost',
    'kvargs',
    'hash',
    'ring',
    'mempool',
]

ext_deps += dependency('threads')

# Use vhost internal vDPA registration helpers.
cflags += '-DALLOW_INTERNAL_API'
