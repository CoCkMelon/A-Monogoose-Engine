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
    -Wl,--export=malloc \
    -Wl,--export=free \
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

# P3: the DEMO module (the page's wasm) as a wasi REACTOR - no main, the
# host calls ame_web_demo_init(). Same slice, plus the demo TU. Built
# straight into web/ so the page's fetch("./audio_preview.wasm") finds it
# (serve web/ with python3 -m http.server); it is a build artifact, not
# source - regenerating it here is the recipe.
DEMO_OUT=${2:-$ROOT/web/audio_preview.wasm}
zig cc -target wasm32-wasi -mexec-model=reactor -std=gnu2x -O2 \
    -ffp-contract=off -DAME_2D=1 -I"$ROOT/include" \
    -Wl,--export=ame_web_demo_init \
    -Wl,--export=ame_web_demo_pump \
    -Wl,--export=ame_web_audio_drain \
    -Wl,--export=ame_web_audio_channels \
    -Wl,--export=malloc \
    -Wl,--export=free \
    "$ROOT/tools/web_audio_demo_main.c" \
    "$ROOT/src/audio.c" \
    "$ROOT/src/audio_backend.c" \
    "$ROOT/src/audio_backend_web.c" \
    "$ROOT/src/audio_backend_dummy.c" \
    "$ROOT/src/error.c" \
    "$ROOT/src/fs.c" \
    -lm -o "$DEMO_OUT"
echo "built: $DEMO_OUT"
node "$ROOT/tools/web_audio_demo_check.mjs" "$DEMO_OUT"
