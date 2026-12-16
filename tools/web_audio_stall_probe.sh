#!/bin/sh
# Browser experiment for the real web sink + attachAudio scheduler and a
# controlled demo/rAF feeder. Requires ziglang, node, puppeteer-core, Chromium.
# Output is a measurement, not a product latency or underrun guarantee.
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
OUT=${1:-}
echo "zig=$(python3 -m ziglang version)"
python3 -m ziglang cc -target wasm32-wasi -mexec-model=reactor -std=gnu2x -O2 -ffp-contract=off \
  -DAME_2D=1 -I"$ROOT/include" \
  -Wl,--export=ame_web_demo_init -Wl,--export=ame_web_demo_pump \
  -Wl,--export=ame_web_audio_drain -Wl,--export=ame_web_audio_channels \
  -Wl,--export=stall_probe_capacity_frames -Wl,--export=stall_probe_fill_frames \
  -Wl,--export=malloc -Wl,--export=free \
  "$ROOT/tools/web_audio_demo_main.c" "$ROOT/tools/web_audio_stall_probe.c" \
  "$ROOT/src/audio.c" "$ROOT/src/audio_backend.c" "$ROOT/src/audio_backend_dummy.c" \
  "$ROOT/src/error.c" "$ROOT/src/fs.c" -lm -o "$TMP/probe.wasm"
if [ -n "$OUT" ]; then
  node "$ROOT/tools/web_audio_stall_run.mjs" "$ROOT" "$TMP/probe.wasm" "$OUT"
else
  node "$ROOT/tools/web_audio_stall_run.mjs" "$ROOT" "$TMP/probe.wasm"
fi
