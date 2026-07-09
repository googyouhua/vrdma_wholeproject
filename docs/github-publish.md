# GitHub Publish Guide

The preferred path is SSH with a registered GitHub key.

## 1. First push

If the local repository does not yet have a remote:

```bash
cd /path/to/vrdma-github-repo
git remote add origin git@github.com:<user>/<repo>.git
git push -u origin main
```

## 2. HTTPS with a token

If you need HTTPS instead of SSH, set your username and token explicitly:

```bash
export GITHUB_USERNAME=<github-user>
export GITHUB_TOKEN=<personal-access-token>
bash scripts/publish_to_github.sh https://github.com/<user>/<repo>.git main
```

The token replaces the password prompt. GitHub account passwords are not accepted for Git operations.

## 3. Ongoing updates

```bash
git add -A
git commit -m "Update vRDMA archive"
git push
```

## 4. Before publishing

- Remove local absolute paths, private hostnames, and debug logs.
- Keep upstream license headers in mirrored source files.
- Check that the repository reads cleanly for a maintainer who has never seen the local setup.
