# vRDMA Architecture

## End-to-end flow

```text
ibv_* / perftest
    -> rdma-core provider
    -> Linux vRDMA kernel driver
    -> QEMU vhost-user-rdma device
    -> DPDK vhost-rdma backend
    -> physical NIC / fabric
```

## Component roles

- `kernel` handles the guest-side RDMA verbs driver, queue setup, ABI, and mmap plumbing.
- `qemu` provides the virtio device model, PCI wrapper, config space, and vhost-user handoff.
- `rdma-core` provides the userspace verbs provider and ABI glue.
- `dpdk` hosts the backend datapath, fabric handling, and local performance tools.

## Current track split

### Stable baseline

`components/dpdk/app/vhost-rdma-v15` is the current long-lived baseline.

Characteristics:

- single backend selection
- simpler control flow
- easier to review and bisect

### Experimental track

`components/dpdk/app/vhost-rdma-hybrid` is the higher-throughput experimental branch.

Characteristics:

- size-based routing
- TCP + DPDK dual backends
- broader configuration surface
- better kept separate from the public baseline narrative

## Public-ready documentation policy

- English for entry points and submission-facing guides.
- Chinese is acceptable for detailed implementation notes when that is the clearest way to preserve the original engineering context.
- No local absolute paths, hostnames, or private helper scripts in public docs.
