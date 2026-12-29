#!/bin/bash
# Run inside the T3 update thread. See .agents/skills/switchblade-update/SKILL.md.
set -euo pipefail
cd "$(dirname "$0")/.."
ROOT=$PWD
fail() { echo "$*" >&2; exit 1; }
[[ $(git branch --show-current) == personal ]] || fail "Use the personal branch."
[[ $(git remote get-url --push origin) == https://github.com/ralfboltshauser/switchblade.git ]] || fail "Unexpected fork"
[[ $(git remote get-url upstream) == https://github.com/anomalyco/switchblade.git ]] || fail "Unexpected upstream"
lock=$(git rev-parse --git-path switchblade-update.lock)
mkdir "$lock" || fail "Another update holds $lock"
trap 'rmdir "$lock"' EXIT
state=$(git rev-parse --git-path switchblade-update.target)
case ${1:-update} in
  update)
    [[ ! -f $state && ! -f $(git rev-parse --git-path MERGE_HEAD) ]] || fail "Pending merge. Inspect before resuming."
    [[ -z $(git status --porcelain) ]] || fail "Uncommitted changes. Preserve them."
    git fetch origin personal
    git merge --ff-only origin/personal
    git fetch upstream dev
    target=$(git rev-parse upstream/dev)
    if ! git merge-base --is-ancestor "$target" HEAD; then
      echo "$target" > "$state"
      if ! git -c rerere.enabled=false merge --no-ff --no-commit "$target"; then
        git diff --name-only --diff-filter=U
        echo "STOP. Ask Ralf in this thread before resolving conflicts." >&2
        exit 2
      fi
    fi ;;
  --continue)
    target=$(cat "$state")
    [[ $(git rev-parse MERGE_HEAD) == "$target" ]] || fail "Merge target changed" ;;
  *) fail "Expected update or --continue" ;;
esac
[[ -z $(git ls-files -u) ]] || fail "Unresolved conflicts"
git diff --exit-code
git diff --cached --check
tree=$(git write-tree)
. scripts/toolchain.sh
if [[ ! -x $BLOOD ]] || ! ensure_std_store; then
  ./scripts/install-toolchain.sh macos-arm64
fi
export SWITCHBLADE_BUILD_CHANNEL=local
./scripts/build.sh --unsigned
bundle=.build/Switchblade.app
plutil -replace SwitchbladeSourceTree -string "$tree" "$bundle/Contents/Info.plist"
codesign --force --sign - --entitlements assets/Switchblade.entitlements "$bundle"
codesign --verify --deep --strict "$bundle"
git diff --exit-code
[[ $(git write-tree) == "$tree" ]] || fail "Index changed during build"
if [[ -f $state ]]; then
  git commit -m "Merge anomalyco/switchblade dev at $target into personal"
  rm "$state"
fi
head=$(git rev-parse HEAD)
[[ $(git rev-parse HEAD^{tree}) == "$tree" ]] || fail "Built tree changed"
git merge-base --is-ancestor "$target" "$head"
git push origin "$head:refs/heads/personal"
[[ $(git ls-remote origin refs/heads/personal | cut -f1) == "$head" ]] || fail "Remote verification failed"
echo "Published $head with upstream $target"
./scripts/install-personal.sh "$tree"
