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
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
OUT="$ROOT/docs/games"

# Audio device path (#241 decision 2 / #134 phases 3-4): AME_WEB_AUDIO=miniaudio
# swaps the SDL3 audio port for miniaudio's WebAudio backend - the shape the
# zig/wasi migration needs (SDLop's web backend ships no audio at all, #7).
# The miniaudio TU is NOT desktop-only: its webaudio backend runs on
# Emscripten's AudioWorklet, and miniaudio auto-disables threading there
# (no pthreads needed). Default = sdl3, byte-identical to today's bundles;
# the miniaudio variant writes OUT to a scratch dir so the #224
# reproduce-the-committed-bundles gate is never confused by it.
AME_WEB_AUDIO="${AME_WEB_AUDIO:-sdl3}"
if [ "$AME_WEB_AUDIO" = "miniaudio" ]; then
    AUDIO_DEFS="-DAME_AUDIO_HAVE_MINIAUDIO=1"
    # the miniaudio TU comes from the src/*.c glob - listing it here too
    # double-compiled it (duplicate symbol: ame_audio_backend_miniaudio_create)
    AUDIO_SRC="external/miniaudio/miniaudio.c"
    AUDIO_INC="-Iexternal/miniaudio"
    OUT="${AME_WEB_OUT:-$ROOT/web/build-miniaudio}"
else
    AUDIO_DEFS="-DAME_AUDIO_HAVE_SDL3=1"
    AUDIO_SRC=""
    AUDIO_INC=""
fi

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
#   dialogue.c         needs libfyaml, unavailable under emcc - the same rule
#                      as a desktop build without the dev package
# Generated font atlases are committed, so no host bake step is needed.
# The AUDIO TUs are picked by the variant, not listed here: the sdl3
# variant compiles src/audio_backend_sdl3.c (from the glob) so
# audio_attach_sdl() keeps attaching the SDL3 device through the #134
# dispatcher (without AME_AUDIO_HAVE_SDL3 the dispatcher returns
# AME_ERR_UNSUPPORTED and web audio would die silently). The miniaudio
# variant drops the sdl3 TU and compiles src/audio_backend_miniaudio.c
# instead; that TU is NOT desktop-only - its webaudio backend runs on
# Emscripten's AudioWorklet.
# app_runtime.c / app_sdlpull.c: the shared runtime and the pull glue
# belong to the desktop bootstraps - app_web.c carries its own loop
# accessors and main, so sweeping them in duplicates symbols
WEB_EXCLUDE="app_sdl.c app_web.c app_sdlpull.c app_runtime.c input_asyncinput.c dialogue.c"
if [ "$AME_WEB_AUDIO" = "miniaudio" ]; then
    # the sdl3 audio TU out (it is the whole SDL audio surface); the
    # miniaudio TU joins via AUDIO_SRC below
    WEB_EXCLUDE="$WEB_EXCLUDE audio_backend_sdl3.c"
else
    WEB_EXCLUDE="$WEB_EXCLUDE audio_backend_miniaudio.c"
fi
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
ENGINE="$ENGINE $AUDIO_SRC"

# SELECTION ASSERTION (#266): node --check cannot see which backend the
# bundle attaches, so the build asserts its own wiring - the variant's
# audio TU must be in the compiled set and the other one must not. (The
# runtime chain picks from what is compiled; see audio.c.)
# The compiled set holds src/-prefixed paths, so the patterns match them
# AS SUCH: a bare filename matches nothing and the assertion would be
# vacuous (it would also fail to catch a real leak).
if [ "$AME_WEB_AUDIO" = "miniaudio" ]; then
    case " $ENGINE " in
        *" src/audio_backend_miniaudio.c "*) : ;;
        *) echo "build.sh: miniaudio variant missing its TU" >&2; exit 1 ;;
    esac
    case " $ENGINE " in
        *" src/audio_backend_sdl3.c "*)
            echo "build.sh: miniaudio variant must not compile the sdl3 TU" >&2
            exit 1 ;;
    esac
else
    case " $ENGINE " in
        *" src/audio_backend_sdl3.c "*) : ;;
        *) echo "build.sh: sdl3 variant missing its TU" >&2; exit 1 ;;
    esac
    case " $ENGINE " in
        *" src/audio_backend_miniaudio.c "*)
            echo "build.sh: sdl3 variant must not compile the miniaudio TU" >&2
            exit 1 ;;
    esac
fi

# Engine's OWN code stays warnings-as-errors; FP contraction stays off
# (per-binary determinism, same as desktop).
# gnu23, not c23: EM_ASM (canvas selector lookup in app_web.c) needs it;
# the SOURCES stay strictly-conforming C23, same files as desktop.
CFLAGS="-std=gnu23 -O3 -ffp-contract=off -Wall -Wextra -Werror $AUDIO_DEFS"
INCLUDES="-Iinclude -Igenerated -Iexternal/stb $AUDIO_INC"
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
