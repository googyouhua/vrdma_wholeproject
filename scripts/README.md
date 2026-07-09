# Scripts

这个目录后续放仓库自动化脚本。

建议优先补下面几类：

- `sync-source-map.sh`：从各组件树更新 source map
- `export-test-log.sh`：收集 smoke / perf 日志到 `artifacts/`
- `check-clean-tree.sh`：验证 patch series 能否在干净树上 `git am`
- `sanitize-public.sh`：发布前清理内网 IP、路径和调试日志
- `sync_mirrored_sources.sh`：把四件套源码切片同步到当前工作台仓库
- `publish_private_components.sh`：把四件套源码推到四个私有 GitHub 仓库（备用）

目前先保留目录，后面按需要补脚本实现。
