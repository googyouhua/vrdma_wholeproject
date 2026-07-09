# Test Plan

## 分层测试

| Layer | Command | Purpose | Expected |
|---|---|---|---|
| Kernel build | `make -j"$(nproc)" M=drivers/infiniband/hw/virtio modules` | Verify guest driver builds | Build succeeds |
| Kernel smoke | `ibv_rc_pingpong -d vrdma0 -g 0 -n 1 -s 4096` | Basic verbs path | Completes one iteration |
| QEMU patch apply | `git am *.patch` on clean `qemu-8.2.0` | Validate series order | All patches apply |
| rdma-core patch apply | `git am *.patch` on clean `rdma-core` | Validate series order | All patches apply |
| DPDK v15 smoke | `ibv_rc_pingpong -d vrdma0 -g 0 -n 1 -s 4096` | Basic host/guest pingpong | Completes and returns bandwidth |
| DPDK bidirectional | `ibv_rc_pingpong -d vrdma0 -g 0 -n 1000 -s 4096 <peer>` | Check direction asymmetry | Collect stable 2-way numbers |
| Large-packet perf | `ib_write_bw` / `ib_send_bw` | Compare large payload behavior | Measure throughput and latency |
| Hybrid smoke | `make clean all test smoke` in `app/vhost-rdma-hybrid` | Verify router and stub dispatch | 64 B / 4 KB / 64 KB / 256 KB behavior visible |

## 建议保存的测试材料

- `stdout` / `stderr` 原始日志。
- 关键环境变量快照。
- `git rev-parse HEAD`。
- 每次测试的网卡、MTU、lcore、socket 路径。
- 4 KB、64 KB、256 KB 的带宽数值。

## 对外发布前的检查

- 清理内网 IP、主机名、临时路径和后台调试输出。
- 确保 README 里只留下公开可用的源码链接和测试命令。
- 如果某个目录是产品分支，要明确标出“不建议 upstream”。

