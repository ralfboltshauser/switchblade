#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")/.."
app=/Applications/Switchblade.app
bin=$app/Contents/MacOS/switchblade
bundle=.build/Switchblade.app
[[ $(plutil -extract SwitchbladeSourceTree raw "$bundle/Contents/Info.plist") == "$1" ]]
[[ $(git rev-parse HEAD^{tree}) == "$1" ]]
stage=$(mktemp -d /Applications/.switchblade-update.XXXXXX)
echo "Staging in $stage"
ditto "$bundle" "$stage/new.app"
codesign --verify --deep --strict "$stage/new.app"
backup="$HOME/Library/Application Support/Switchblade Backups"
mkdir -p "$backup"
ditto -c -k --keepParent "$app" "$backup/Switchblade-$(date +%Y%m%d-%H%M%S).zip"
stop_app() {
  if pgrep -f "^$bin( |$)" >/dev/null; then
    "$bin" ctl quit || return 1
    for i in {1..50}; do
      pgrep -f "^$bin( |$)" >/dev/null || return 0
      sleep .2
    done
    return 1
  fi
}
rollback() {
  trap - EXIT
  echo "Install failed. Restoring previous app from $stage" >&2
  if [[ -d $app ]]; then
    stop_app || exit 1
    mv "$app" "$stage/failed.app"
  fi
  mv "$stage/previous" "$app"
  open "$app"
  exit 1
}
stop_app
mv "$app" "$stage/previous"
trap rollback EXIT
mv "$stage/new.app" "$app"
open "$app"
for i in {1..60}; do
  if "$bin" ctl status 2>/dev/null | grep -q '"running":true'; then break; fi
  sleep .25
done
sleep 1
pid=$(pgrep -f "^$bin( |$)")
kill -0 "$pid"
cmp "$bundle/Contents/MacOS/switchblade" "$bin"
codesign --verify --deep --strict "$app"
"$bin" ctl status | grep '"channel":"local"'
trap - EXIT
echo "Verified PID $pid, tree $1"
rm -rf "$stage/previous"
rmdir "$stage"
