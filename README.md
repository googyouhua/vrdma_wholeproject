# vRDMA Public Archive

This repository collects the public-facing slices of a virtio RDMA stack:

- Linux kernel guest driver
- QEMU device model
- rdma-core provider
- DPDK host backend

The goal is to keep the material readable for maintainers and future public submission work without exposing local paths, private helper scripts, or machine-specific defaults.

GitHub repository:
[xiongweimin1/virtio_rdma_wholeproject](https://github.com/xiongweimin1/virtio_rdma_wholeproject)

## Start Here

- [Public information architecture](docs/public-info-architecture.md)
- [Public release summary](docs/public-release-summary.md)
- [Architecture overview](docs/architecture.md)
- [Deep tutorial (Chinese): from verbs to the virtualized data path](docs/virtio-rdma-tutorial.zh-CN.md) ([PDF](docs/virtio-rdma-tutorial.zh-CN.pdf))
- [Source map](docs/source-map.md)
- [Build guide](docs/build.md)
- [Test plan](docs/test-plan.md)
- [Regression harness (one-command, evidence-checked)](tests/regression/README.md)
- [Regression runbook](tests/regression/REGRESSION_RUNBOOK.md)
- [Mooncake validation on virtio-rdma](docs/mooncake-vrdma-validation.md)
- [Performance notes](docs/performance.md)
- [Licensing](docs/licensing.md)
- [Publish checklist](docs/publish-checklist.md)
- [GitHub publish guide](docs/github-publish.md)
- [Component manifest](manifests/components.yaml)
- [Test matrix](manifests/test-matrix.yaml)

## Components

- [Kernel](components/kernel/README.md)
- [QEMU](components/qemu/README.md)
- [rdma-core](components/rdma-core/README.md)
- [DPDK](components/dpdk/README.md)

## Language Policy

- Entry-point docs are written in English.
- Detailed implementation notes under `components/dpdk/app/vhost-rdma-v15/docs/*.zh-CN.md` remain in Chinese.
- Private notes, private publish helpers, and binary duplicate docs are removed from the public path.

## Boundary

- Keep upstream license headers in mirrored source files.
- Use relative paths or shell variables in docs and scripts.
- Treat `vhost-rdma-v15` as the stable baseline and `vhost-rdma-hybrid` as experimental.
