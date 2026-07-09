# Performance Notes

这部分用于记录 vRDMA 与硬件 RDMA 之间的差距，以及每次优化后的回归结果。

## 当前内部基线

| Scenario | vRDMA | Hardware reference | Gap |
|---|---:|---:|---:|
| 4 KB WRITE | ~19 Gb/s | ~92 Gb/s | Large |
| 64 KB WRITE | ~24-28 Gb/s | ~92 Gb/s | Large |
| 64 B latency | ~49 us | ~1 us | Very large |

## 当前判断

- `v15` 的意义是“稳定、可定位、可维护”。
- `hybrid` 的意义是“给更高吞吐留试验场”。
- 如果目标是缩小和硬件 RDMA 的差距，后续优化应围绕：
  - 数据面 copy / MR / CQ 路径
  - READ / WRITE 热路径
  - 双向差异
  - 大包和小包分治

## 推荐记录格式

每次性能结论建议写成下面这样：

- 测试日期
- 组件版本
- topology（222/223 / 单机 / 双机）
- payload size
- 单向 / 双向
- 带宽 / 延迟
- 关键日志片段
- 结论：稳定 / 回退 / 可继续优化

