#!/usr/bin/env bash
set -euo pipefail

repo_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
remote_url="${1:-https://github.com/xiongweimin1/virtio_rdma_wholeproject.git}"
branch="${2:-main}"

cd "$repo_root"

if git remote get-url origin >/dev/null 2>&1; then
    git remote set-url origin "$remote_url"
else
    git remote add origin "$remote_url"
fi

git push -u origin "$branch"

