#!/bin/sh
# Mutation test of the instrument. Unlike the baseline it intentionally runs
# failing scenarios. Must fail for the intended reason, not a missing browser.
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
sh "$ROOT/tools/web_audio_stall_probe.sh" > "$TMP/normal.log" 2>&1 || {
  cat "$TMP/normal.log"; echo 'FAIL: baseline itself failed' >&2; exit 1;
}
for fault in no-starve mute-graph zero-fill; do
  if AUDIO_STALL_INJECT_FAULT="$fault" sh "$ROOT/tools/web_audio_stall_probe.sh" > "$TMP/$fault.log" 2>&1; then
    cat "$TMP/$fault.log"; echo "FAIL: $fault mutation was not detected" >&2; exit 1
  fi
  case "$fault" in
    no-starve) expected='starvation control failed to detect silent output and short drain' ;;
    mute-graph) expected='no observed positive tone/control or recovery' ;;
    zero-fill) expected='invalid ring occupancy probe' ;;
  esac
  if ! grep -Fq "$expected" "$TMP/$fault.log"; then
    cat "$TMP/$fault.log"; echo "FAIL: $fault failed for the wrong reason" >&2; exit 1
  fi
  echo "PASS: $fault control went red for the intended reason"
done
echo 'PASS: baseline green and all instrument mutations red'
