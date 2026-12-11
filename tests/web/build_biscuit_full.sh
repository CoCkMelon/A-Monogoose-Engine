#!/bin/sh
# Build the actual Biscuit web app into a disposable, caller-specified folder.
# Use --instrument only for tests; those hooks can modify the virtual files.
set -eu
if [ "$#" -lt 1 ] || [ "$#" -gt 2 ]; then
    echo "usage: $0 OUTPUT_DIR [--instrument]" >&2
    exit 2
fi
case "${2:-}" in ''|--instrument) ;; *) echo "unknown option" >&2; exit 2;; esac
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
mkdir -p "$1/games"
OUT=$(CDPATH= cd -- "$1" && pwd)
cd "$ROOT"
ENGINE=''
for f in src/*.c; do
    # app_runtime.c / app_sdlpull.c are the desktop bootstraps' runtime and
    # pull glue - src/app_web.c (passed explicitly below) carries its own
    # loop and runtime surface (ame_sim_time etc.), so pulling either in
    # duplicates those symbols at link time (web/build.sh's WEB_EXCLUDE
    # documents the same split).
    case "${f#src/}" in app_sdl.c|app_web.c|app_sdlpull.c|app_runtime.c|input_asyncinput.c|dialogue.c|dialogue_yaml.c|audio_backend_miniaudio.c|rhi_wgpu.c) ;;
        *) ENGINE="$ENGINE $f";; esac
done
ENGINE="$ENGINE src/internal/toml_private.c generated/font_atlas.c generated/font_atlas_dsdf.c generated/font_atlas_hires.c generated/shaders_gen.c"
INJECT=''
if [ "${2:-}" = --instrument ]; then INJECT='--pre-js tests/web/biscuit_full_inject.js'; fi
# ENGINE/INJECT are deliberate shell word lists, as in web/build.sh.
# shellcheck disable=SC2086
emcc -std=gnu23 -O3 -ffp-contract=off -Wall -Wextra -Werror \
    -Iinclude -Igenerated -Iexternal/stb -Iexamples/biscuit -Iexamples/biscuit/render \
    -DAME_2D=1 -DAME_INPUT_SDL=1 -DAME_AUDIO_HAVE_SDL3=1 \
    -DBF_WITH_SAVE=1 -DBF_WITH_SETTINGS=1 -DBF_WEB_PERSIST=1 \
    -DAME_WEB_W=1280 -DAME_WEB_H=720 -sUSE_SDL=3 -Wno-experimental \
    -sMIN_WEBGL_VERSION=2 -sMAX_WEBGL_VERSION=2 -sMODULARIZE=1 -sSINGLE_FILE=1 \
    -sALLOW_MEMORY_GROWTH=1 -sENVIRONMENT=web \
    -sEXPORTED_FUNCTIONS=_main,_ame_set_running,_ame_audio_resume -sEXPORT_NAME=AmeBiscuit \
    --pre-js web/biscuit_pre.js $INJECT -lidbfs.js $ENGINE \
    examples/biscuit/abilities.c examples/biscuit/app.c examples/biscuit/bf_audio.c \
    examples/biscuit/dialogue_manager.c examples/biscuit/gameplay.c examples/biscuit/input.c \
    examples/biscuit/level_gen.c examples/biscuit/phys_geo.c examples/biscuit/physics.c \
    examples/biscuit/triggers.c examples/biscuit/ui.c examples/biscuit/save_game.c \
    examples/biscuit/watch_settings.c examples/biscuit/settings_screen.c examples/biscuit/web_persist.c \
    examples/biscuit/entities/car.c examples/biscuit/entities/human.c \
    examples/biscuit/render/pipeline.c src/app_web.c -o "$OUT/games/biscuit.js"
node --check "$OUT/games/biscuit.js"
cp web/index.html "$OUT/index.html"
cp web/loader.js "$OUT/games/loader.js"
