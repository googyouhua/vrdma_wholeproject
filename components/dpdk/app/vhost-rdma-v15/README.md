# dpdk-vhost-rdma-v15

This directory is the stable v1.5 backend slice copied from the original DPDK vRDMA app.

## Goals

- Multi-connection, multi-queue, multi-CPU scaling
- Lower copy and syscall overhead
- Read-path specific optimization

## Build target

```bash
ninja -C build app/dpdk-vhost-rdma-v15
```

## Runtime boundary

When `--vrdma-mode` is omitted, the backend stays on `v15` to preserve the stable TCP-fabric fallback line.

The DPDK raw fabric must be enabled explicitly:

```bash
--vrdma-mode v2 --fabric-backend dpdk
```

If only `--fabric-backend dpdk` is passed, the backend should refuse to start so that the v2 experiment does not leak into the v1.5 path.

The companion rdma-core provider follows the same rule.

## Notes

- Detailed implementation notes live under `docs/`.
- The Chinese notes are kept as engineering runbooks and should not be linked with host-specific absolute paths.
