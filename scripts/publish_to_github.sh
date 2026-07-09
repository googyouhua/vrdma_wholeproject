#!/usr/bin/env bash
set -euo pipefail

repo_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
remote_url="${1:?usage: publish_to_github.sh <remote-url> [branch]}"
branch="${2:-main}"
github_username="${GITHUB_USERNAME:-${GH_USERNAME:-}}"
github_token="${GITHUB_TOKEN:-${GH_TOKEN:-}}"

cd "$repo_root"

if git remote get-url origin >/dev/null 2>&1; then
    git remote set-url origin "$remote_url"
else
    git remote add origin "$remote_url"
fi

if [[ "$remote_url" == https://github.com/* && -n "$github_token" ]]; then
    if [[ -z "$github_username" ]]; then
        github_username="$(git config user.name || true)"
    fi

    if [[ -z "$github_username" ]]; then
        echo "set GITHUB_USERNAME (or GH_USERNAME) when using HTTPS + token" >&2
        exit 1
    fi

    askpass="$(mktemp)"
    trap 'rm -f "$askpass"' EXIT
    cat >"$askpass" <<'EOF'
#!/usr/bin/env bash
case "$1" in
    *Username*)
        printf '%s\n' "${GITHUB_USERNAME}"
        ;;
    *Password*)
        printf '%s\n' "${GITHUB_TOKEN}"
        ;;
    *)
        printf '\n'
        ;;
esac
EOF
    chmod 700 "$askpass"

    GIT_ASKPASS="$askpass" \
    GIT_TERMINAL_PROMPT=0 \
    GITHUB_USERNAME="$github_username" \
    GITHUB_TOKEN="$github_token" \
    git push -u origin "$branch"
else
    git push -u origin "$branch"
fi
