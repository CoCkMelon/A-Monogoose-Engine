#!/bin/sh
# web/build.sh — compile the C engine + games to WASM (Emscripten) and
# publish the static site to docs/ (GitHub Pages serves /docs).
#
# ONE C codebase (build.txt rule 1): the same engine + game sources as the
# desktop build, plus the thin web bootstrap (src/app_web.c). No CMake
# cross-compile: plain emcc invocations, one single-file JS+WASM per game.
#
# Outputs: docs/index.html docs/games/loader.js docs/games/{memory_game,
# raymarch,line_draw,biscuit}.js. The loader boots each canvas; Biscuit also
# has a small pre-run script for its browser storage lifecycle.
#
# Requires: emcc on PATH (CI: emsdk setup step in pages.yml).
#
# RHI BACKEND VARIANT (W3c.1): the engine links exactly ONE rhi backend.
#   (default)  src/rhi_gl.c   - the GL build, the bundle-bearing one
#   --gpu      src/rhi_wgpu.c - the WebGPU pivot's backend
# --gpu cannot be an Emscripten bundle: the WebGPU substrate is SDLop's
# wasm32-wasi library and its <SDL3/SDLop_webgpu.h> headers, which the
# Emscripten SDL3 port does not carry. The GPU web target's real home is
# the SDLop build, so --gpu runs THAT (tools/web_boot_check.sh --gpu):
# same engine, same game, same bootstrap, WebGPU instead of GL.
set -eu

GPU=0
for _arg in "$@"; do
    case "$_arg" in
        --gpu) GPU=1 ;;
        -h|--help)
            printf 'usage: web/build.sh [--gpu]\n'
            exit 0 ;;
        *)
            printf 'web/build.sh: unknown argument: %s\n' "$_arg" >&2
            exit 2 ;;
    esac
done

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
if [ "$GPU" -eq 1 ]; then
    # the VBO trio is a BACKEND entry point (src/rhi_wgpu.c): a shim in
    # the bootstrap hides the real one's absence from every link trace
    # and gate (review of e81b62d) - its presence here is a build error
    if grep -q 'rhi_vbo_init' "$ROOT/src/app_web.c"; then
        printf 'web/build.sh: rhi_vbo_init must live in the rhi backend, not app_web.c\n' >&2
        exit 1
    fi
    exec sh "$ROOT/tools/web_boot_check.sh" --gpu "$ROOT"
fi
OUT="$ROOT/docs/games"

# Audio device path: the web bundle's device is the SDL3 audio port - the
# Emscripten SDL3 port's WebAudio is what drains today.
# The miniaudio WebAudio variant that used to live here is GONE. Under
# Emscripten SDL3 already provides audio, so the variant swapped one
# working device for another and added no capability; and miniaudio's
# webaudio backend is Emscripten API, so it cannot serve the zig/wasi
# target at all. That target uses the host-import half instead - the
# pure-C web sink the page drains (tools/web_audio_check.sh, #266 P2/P3).
# miniaudio still ships for the SDLop platform backend, which has no audio
# of its own (CMakeLists.txt refuses sdlop + sdl3).
AUDIO_DEFS="-DAME_AUDIO_HAVE_SDL3=1"

if ! command -v emcc >/dev/null 2>&1; then
    echo "web/build.sh: emcc not found (install emsdk: https://emscripten.org/docs/getting_started/downloads.html)" >&2
    exit 1
fi

# Engine sources: DERIVED from src/*.c, not listed by hand. The hand-written
# list drifted once and cost a link failure - src/time.c was missing, so the
# bundles failed with "undefined symbol: ame_loop_defaults" plus the four
# ame_time_* entry points (all of which live in src/time.c). Six modules were
# absent in total: time.c, fs.c, mesh.c, obj.c, prefab.c, debug_watch.c.
# A derived list cannot drift the same way again: a new module joins the web
# build by default, and if it cannot compile for wasm this script fails loudly
# here instead of the bundle silently shipping without it.
# Exclusions, each with its reason:
#   app_sdl.c          the desktop bootstrap; the web bundle uses app_web.c
#   app_web.c          passed explicitly per game below, not via ENGINE
#   input_asyncinput.c native-only backend (/dev/input + a thread); the web
#                      bootstrap is single-threaded - static hosts send no
#                      COOP/COEP, so there are no pthreads
#   dialogue_yaml.c    needs libfyaml, unavailable under emcc - the same rule
#                      (dialogue.c is the zero-dep walker and STAYS in)
#                      as a desktop build without the dev package
# Generated font atlases are committed, so no host bake step is needed.
# The audio TU: src/audio_backend_sdl3.c stays compiled (from the glob)
# so audio_attach_sdl() attaches the SDL3 device through the #134
# dispatcher - without AME_AUDIO_HAVE_SDL3 the dispatcher returns
# AME_ERR_UNSUPPORTED and web audio would die silently. The miniaudio TU
# is excluded: it is the SDLop platform backend's device (SDLop has no
# audio of its own), not the web bundle's.
# app_runtime.c / app_sdlpull.c: the shared runtime and the pull glue
# belong to the desktop bootstraps - app_web.c carries its own loop
# accessors and main, so sweeping them in duplicates symbols
WEB_EXCLUDE="app_sdl.c app_web.c app_sdlpull.c app_runtime.c input_asyncinput.c dialogue.c dialogue_yaml.c audio_backend_miniaudio.c rhi_wgpu.c"
ENGINE=""
for _f in src/*.c; do
    _b=${_f#src/}
    _skip=0
    for _e in $WEB_EXCLUDE; do
        if [ "$_b" = "$_e" ]; then _skip=1; fi
    done
    if [ "$_skip" -eq 1 ]; then continue; fi
    ENGINE="$ENGINE $_f"
done
# settings.c uses the namespaced vendored parser in src/internal/.
ENGINE="$ENGINE src/internal/toml_private.c"
ENGINE="$ENGINE generated/font_atlas.c generated/font_atlas_dsdf.c
    generated/font_atlas_hires.c generated/shaders_gen.c"

# SELECTION ASSERTION (#266): node --check cannot see which backend the
# bundle attaches, so the build asserts its own wiring - the sdl3 audio
# TU must be in the compiled set and the miniaudio one must not. (The
# runtime chain picks from what is compiled; see audio.c.)
# The compiled set holds src/-prefixed paths, so the patterns match them
# AS SUCH: a bare filename matches nothing and the assertion would be
# vacuous (it would also fail to catch a real leak).
case " $ENGINE " in
    *" src/audio_backend_sdl3.c "*) : ;;
    *) echo "build.sh: the bundle is missing the sdl3 audio TU" >&2; exit 1 ;;
esac
case " $ENGINE " in
    *" src/audio_backend_miniaudio.c "*)
        echo "build.sh: the bundle must not compile the miniaudio TU" >&2
        exit 1 ;;
esac

# Engine's OWN code stays warnings-as-errors; FP contraction stays off
# (per-binary determinism, same as desktop).
# gnu23, not c23: GNU spellings are used across the sources; the SOURCES
# stay strictly-conforming C23, same files as desktop.
CFLAGS="-std=gnu23 -O3 -ffp-contract=off -Wall -Wextra -Werror $AUDIO_DEFS"
INCLUDES="-Iinclude -Igenerated -Iexternal/stb"
# -sUSE_SDL=3: the Emscripten SDL3 port (window/events/audio/WebGL2).
# SINGLE_FILE: one .js per game (wasm inlined) so the static host needs
# no extra MIME/routes; MODULARIZE: factory boots on OUR canvas.
# No pthreads (static hosts send no COOP/COEP): the web bootstrap is
# single-threaded (rAF + fixed-substep accumulator in src/app_web.c).
EMFLAGS="-sUSE_SDL=3 -Wno-experimental -sMIN_WEBGL_VERSION=2 -sMAX_WEBGL_VERSION=2 \
    -sMODULARIZE=1 -sSINGLE_FILE=1 -sALLOW_MEMORY_GROWTH=1 -sENVIRONMENT=web \
    -sEXPORTED_FUNCTIONS=_main,_ame_set_running,_ame_audio_resume,_ame_web_audio_drain,_ame_web_audio_channels,_malloc"

mkdir -p "$OUT"

build_game() { # name dim title w h factory -- sources...
    name=$1; dim=$2; title=$3; w=$4; h=$5; factory=$6; shift 6
    echo "web: $name ($dim, ${w}x${h})"
    # shellcheck disable=SC2086
    emcc $CFLAGS $INCLUDES \
        -DAME_"$dim"=1 -DAME_INPUT_SDL=1 \
        "-DAME_WEB_TITLE=\"$title\"" -DAME_WEB_W="$w" -DAME_WEB_H="$h" \
        $EMFLAGS "-sEXPORT_NAME=$factory" \
        "$@" -o "$OUT/$name.js"
}

cd "$ROOT"
# shellcheck disable=SC2086
build_game memory_game 3D "Memory — ame-next" 1280 720 AmeMemory \
    $ENGINE \
    examples/memory_game/mem_sim.c examples/memory_game/mem_net.c \
    examples/memory_game/mem_config.c examples/memory_game/mem_app.c \
    src/app_web.c
# shellcheck disable=SC2086
build_game raymarch 2D "Raymarch Arcade — ame-next" 1280 720 AmeRm \
    $ENGINE examples/raymarch_arcade/rm_app.c src/app_web.c
build_game line_draw 2D "Line Draw — ame-next" 800 600 AmeLine \
    $ENGINE examples/line_draw/line_app.c src/app_web.c

# Biscuit uses a dedicated IDBFS mount + cross-tab lock. Only this bundle
# enables persistence; the other games retain their existing lifecycle.
build_game biscuit 2D "Biscuit Fuel — ame-next" 1280 720 AmeBiscuit \
    -DBF_WITH_SAVE=1 -DBF_WITH_SETTINGS=1 -DBF_WEB_PERSIST=1 \
    -Iexamples/biscuit -Iexamples/biscuit/render \
    --pre-js web/biscuit_pre.js -lidbfs.js \
    $ENGINE examples/biscuit/abilities.c examples/biscuit/app.c \
    examples/biscuit/bf_audio.c examples/biscuit/dialogue_manager.c \
    examples/biscuit/gameplay.c examples/biscuit/input.c examples/biscuit/level_gen.c \
    examples/biscuit/phys_geo.c examples/biscuit/physics.c examples/biscuit/triggers.c \
    examples/biscuit/ui.c examples/biscuit/save_game.c examples/biscuit/watch_settings.c examples/biscuit/settings_screen.c \
    examples/biscuit/web_persist.c examples/biscuit/entities/car.c \
    examples/biscuit/entities/human.c examples/biscuit/render/pipeline.c src/app_web.c

# Static page sources (hand-maintained, no build step of their own).
cp "$ROOT/web/index.html" "$ROOT/docs/index.html"
cp "$ROOT/web/loader.js" "$OUT/loader.js"

# Sanity: every bundle parses as JS and embeds exactly one wasm module.
for f in "$OUT"/*.js; do
    node --check "$f" || exit 1
done
echo "web: outputs:"
ls -la "$OUT" "$ROOT/docs/index.html"
