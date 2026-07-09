# vRDMA Public Release Summary

## Short Blurb

This repository is a public-facing archive of a virtio RDMA stack spanning the Linux kernel guest driver, QEMU device model, rdma-core provider, and DPDK host backend. It is structured for maintainers and future public submission work: entry-point docs are in English, detailed DPDK runbooks remain in Chinese, and local paths or private helper flows are not part of the public-facing material.

## What This Repository Contains

- Linux kernel `virtio-rdma` driver slices and patch series.
- QEMU `vhost-user-rdma` device-model slices and patch series.
- rdma-core `virtio` provider slices and patch series.
- DPDK host-side backend code, including the stable `vhost-rdma-v15` baseline and the experimental `vhost-rdma-hybrid` branch.
- Build, test, performance, and publication notes that can be shared publicly.

## Current Status

- Kernel: 10 patches, split and ready for clean-tree application.
- QEMU: 6 patches, available as both mailbox and individual patch files.
- rdma-core: 4 patches, clean-tree validated.
- DPDK: public baseline documented around `vhost-rdma-v15`, with `hybrid` kept separate as an experimental track.

## What Is Intentionally Excluded

- Private internal notes.
- Private publish helpers.
- Binary duplicate documentation.
- Local absolute paths and host-specific examples in public-facing docs.
- the old kernel self-test module from the main public narrative.

## Recommended Reading Order

- `README.md`
- `docs/public-info-architecture.md`
- `docs/source-map.md`
- `docs/architecture.md`
- `docs/build.md`
- `docs/test-plan.md`
- `docs/performance.md`
- `docs/publish-checklist.md`

## Maintainer-Facing Note

If you are reviewing this repository for submission quality, the most useful pieces are:

- the patch series under `components/kernel`, `components/qemu`, and `components/rdma-core`
- the public DPDK baseline documentation under `components/dpdk/app/vhost-rdma-v15`
- the test and performance notes that show current gaps and regression boundaries

The repository is intentionally organized so that the main public-facing summary stays short, while the deeper implementation notes remain available in the component directories.

## Copy-Paste Description

`vRDMA Public Archive` collects the public-facing slices of a virtio RDMA stack across Linux kernel, QEMU, rdma-core, and DPDK. The repository is organized for maintainers and future submission work, with clean patch-series organization, build/test guidance, a stable DPDK v15 baseline, and a separate experimental hybrid branch.
