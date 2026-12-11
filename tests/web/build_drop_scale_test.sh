#!/bin/sh
# tests/web/build_drop_scale_test.sh - build the web-path drop-coordinate
# test (#208 section 4) for Node.
#
# WHY A SEPARATE SCRIPT. The web bootstrap (src/app_web.c) is
# Emscripten-only, so its suite cannot be a ctest target: it is built with
# emcc and run under Node, like the other web probes (tests/web/README.txt).
# The desktop suite (tests/test_drop_scale.c) covers the same rule on the
# desktop path.
#
# The engine file list is derived from src/*.c the way web/build.sh derives
# it, with the same exclusions: the desktop bootstrap (this test includes
# the web one), the asyncinput backend, the dialogue YAML LOADER
# (dialogue_yaml.c - libfyaml has no wasm build here; the zero-dep
# dialogue WALKER dialogue.c stays), and the miniaudio audio backend
# (desktop-only). KEEP IN STEP with web/build.sh - a stale list fails
# loudly at the link, not quietly.
#
# Usage: tests/web/build_drop_scale_test.sh [OUTDIR]
# Prints the path of the built .js.
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
OUT=${1:-"${TMPDIR:-/tmp}/ame-drop-scale-web"}
mkdir -p "$OUT"
cd "$ROOT"

command -v emcc >/dev/null 2>&1 || {
    echo "build_drop_scale_test: emcc not found on PATH" >&2
    exit 2
}

# Desktop-only TUs stay OUT: app_web.c (included by the test TU itself)
# carries its own loop and runtime surface (ame_sim_time etc.), so
# app_runtime.c / app_sdlpull.c here would duplicate every one of those
# symbols at link time - the same split web/build.sh's WEB_EXCLUDE makes.
EXCLUDE="app_sdl.c app_web.c app_sdlpull.c app_runtime.c input_asyncinput.c dialogue.c dialogue_yaml.c audio_backend_miniaudio.c rhi_wgpu.c"
ENGINE=""
for _f in src/*.c; do
    _b=${_f#src/}
    _skip=0
    for _e in $EXCLUDE; do
        if [ "$_b" = "$_e" ]; then _skip=1; fi
    done
    if [ "$_skip" -eq 1 ]; then continue; fi
    ENGINE="$ENGINE $_f"
done
ENGINE="$ENGINE src/internal/toml_private.c"
ENGINE="$ENGINE generated/font_atlas.c generated/font_atlas_dsdf.c"
ENGINE="$ENGINE generated/font_atlas_hires.c generated/shaders_gen.c"

# shellcheck disable=SC2086
emcc -std=gnu23 -O1 -ffp-contract=off -Wall -Wextra -Werror \
    -DAME_AUDIO_HAVE_SDL3=1 -DAME_3D=1 -DAME_INPUT_SDL=1 \
    -Iinclude -Igenerated -Iexternal/stb \
    -sUSE_SDL=3 -Wno-experimental -sMIN_WEBGL_VERSION=2 -sMAX_WEBGL_VERSION=2 \
    -sSINGLE_FILE=1 -sALLOW_MEMORY_GROWTH=1 -sENVIRONMENT=node \
    -sEXPORTED_FUNCTIONS=_main \
    $ENGINE tests/web/test_drop_scale_web.c tests/drop_event_hook.c \
    -o "$OUT/drop-scale-web.js"

echo "$OUT/drop-scale-web.js"
