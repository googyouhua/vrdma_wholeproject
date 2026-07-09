# GitHub Publish Guide

你的目标仓库是：

`https://github.com/xiongweimin1/virtio_rdma_wholeproject`

## 1. 第一次上传

如果本地这个仓库还没有远端，先把 `origin` 指向 GitHub：

```bash
cd /path/to/vrdma-github-repo
git remote add origin https://github.com/xiongweimin1/virtio_rdma_wholeproject.git
git push -u origin main
```

如果你想用非交互方式推送，先准备 GitHub Personal Access Token，然后在 shell 里设置：

```bash
export GITHUB_USERNAME=xiongweimin1
export GITHUB_TOKEN=ghp_xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx
bash scripts/publish_to_github.sh
```

注意两点：

- GitHub 不再支持账号密码直接做 Git 操作，所以这里的 `Password` 必须是 PAT，不是登录密码。
- `Username` 要填你的 GitHub 用户名，不要填邮箱地址。

如果你更习惯 SSH，也可以用：

```bash
git remote set-url origin git@github.com:xiongweimin1/virtio_rdma_wholeproject.git
git push -u origin main
```

## 2. 如果 GitHub 仓库里已经有初始 README

先拉下来再推：

```bash
cd /path/to/vrdma-github-repo
git remote add origin https://github.com/xiongweimin1/virtio_rdma_wholeproject.git
git pull --rebase origin main
git push -u origin main
```

## 3. 后续更新

每次改完后：

```bash
git add -A
git commit -m "Update vRDMA archive"
git push
```

## 4. 需要注意的点

- 如果 GitHub 仓库是私有的，确保你本机已经通过 `gh auth login`、SSH key 或 HTTPS token 完成认证。
- 如果你希望仓库公开，先确认文档里的本地绝对路径、内网 IP 和临时调试信息是否已经清理。
- 代码镜像不要丢 license header；文档可以保留你自己的作者信息。
