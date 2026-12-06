#!/bin/sh
# tools/web_audio_check.sh — P2 of the web-audio plan (#266):
# the audio slice compiled for wasm32-wasi WITHOUT Emscripten, run under
# node's WASI, with the host contract's exports verified.
#
# Toolchain: zig 0.17.1 via `pip install --user --break-system-packages
# ziglang` (the #241 recipe). The target is the migration's target:
# plain wasm32-wasi - the audio path must not depend on Emscripten.
#
#   sh tools/web_audio_check.sh [out.wasm]
set -e
ROOT=$(cd "$(dirname "$0")/.." && pwd)
zig() { python3 -m ziglang "$@"; } # pip-installed ziglang module
OUT=${1:-/tmp/web_audio_check.wasm}

# The slice: the mixer + the dispatcher + the web and dummy sinks. No
# sdl3 TU (it is the SDL port), no miniaudio TU (its webaudio backend is
# Emscripten API - the whole point of the web sink).
zig cc -target wasm32-wasi -std=gnu2x -O2 -ffp-contract=off \
    -DAME_2D=1 -I"$ROOT/include" \
    -Wl,--export=ame_web_audio_drain \
    -Wl,--export=ame_web_audio_channels \
    "$ROOT/tools/web_audio_check_main.c" \
    "$ROOT/src/audio.c" \
    "$ROOT/src/audio_backend.c" \
    "$ROOT/src/audio_backend_web.c" \
    "$ROOT/src/audio_backend_dummy.c" \
    "$ROOT/src/error.c" \
    "$ROOT/src/fs.c" \
    -lm -o "$OUT"

echo "built: $OUT"
node "$ROOT/tools/web_audio_check_run.mjs" "$OUT"
