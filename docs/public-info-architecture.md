# Public Information Architecture

This repository uses a two-layer documentation model.

## English entry points

These are the files most readers should open first:

- `README.md`
- `docs/public-release-summary.md`
- `docs/architecture.md`
- `docs/source-map.md`
- `docs/build.md`
- `docs/test-plan.md`
- `docs/performance.md`
- `docs/publish-checklist.md`
- `docs/github-publish.md`
- `components/*/README.md`

## Chinese implementation notes

The following DPDK notes stay in Chinese because they are detailed implementation runbooks and design notes:

- `components/dpdk/app/vhost-rdma-v15/docs/VRDMA_SINGLE_PORT_ARCHITECTURE.zh-CN.md`
- `components/dpdk/app/vhost-rdma-v15/docs/VRDMA_SINGLE_PORT_BRINGUP_RUNBOOK.zh-CN.md`
- `components/dpdk/app/vhost-rdma-v15/docs/VRDMA_V15_ARCHITECTURE_PLAN.zh-CN.md`
- `components/dpdk/app/vhost-rdma-v15/docs/VRDMA_UPSTREAM_READINESS_ASSESSMENT.zh-CN.md`

These notes should use relative links and environment variables only. No local absolute paths, hostnames, or private helper-script language should remain.

## Removed from the public path

- private notes
- private publish helpers
- duplicate binary documentation

## Public-ready rule of thumb

- EN for entry points and submission-facing guides.
- CN for deep implementation notes when a translation would not add value.
- Delete duplicates, binary copies, and any document that only existed to support a private local flow.
