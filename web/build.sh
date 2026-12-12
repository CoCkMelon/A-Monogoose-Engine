#!/bin/sh
# web/build.sh — compile the C engine + games to wasm32-wasi REACTORS
# (zig + SDLop) and publish the static site to docs/ (Pages serves /docs).
#
# ONE C codebase (build.txt rule 1): the same engine + game sources as the
# desktop build, plus the thin web bootstrap (src/app_web.c). The bundles
# are SDLop reactors now - S6 deleted the Emscripten path this file used
# to carry (emsdk, the single-file .js bundles, the IDBFS pre-run); the
# loader boots each reactor through web/sdlop.mjs, and web/ame_audio.mjs
# (attachAudio) feeds the wasm audio sink so the Pages builds GET SOUND.
#
# Outputs: docs/index.html docs/games/loader.js docs/games/*.wasm,
# docs/web/* (the SDLop runtime + the audio sink's host half).
#
# Requires: zig (pip install ziglang), node, and an SDLop work dir -
# AME_SDLOP_WORK (the S2 gate's tree) or AME_SDLOP_DIST (the pinned
# release asset unpacked by tools/sdlop_dist.sh).
#
# The TU assembly is tools/web_reactor_build.sh's ALONE (the gates share
# it); this file names the games. EACH GAME BUILDS TWICE: the WebGPU
# reactor (rhi_wgpu, the site's PRIMARY - the WebGPU pivot reaching the
# users) and the GL reactor (rhi_gl, the runtime FALLBACK the loader
# picks when a browser has no WebGPU adapter). Same sources; one rhi
# backend and one shader-table column per binary.
set -eu

ROOT="$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"
OUT="$ROOT/docs/games"

# The SDLop work dir: the S2 gate's tree by default (its lib + web/).
WORK="${AME_SDLOP_WORK:-/tmp/ame-sdlop-web-check}"
if [ ! -f "$WORK/build-web/libsdlop.a" ]; then
    if [ -n "${AME_SDLOP_DIST:-}" ] && [ -f "$AME_SDLOP_DIST/lib/libsdlop.a" ]; then
        WORK="$AME_SDLOP_DIST"          # the release-asset unpack (lib/ layout)
    else
        echo "web/build.sh: no SDLop build in $WORK" >&2
        echo "  run tools/web_sdlop_check.sh (or set AME_SDLOP_WORK / AME_SDLOP_DIST)" >&2
        exit 1
    fi
fi

mkdir -p "$OUT" "$ROOT/docs/web"
# THE BUNDLE SET IS THE REACTORS + loader.js: prune the old single-file
# Emscripten .js bundles the loader no longer loads (S6).
for f in "$OUT"/*.js; do
    [ "$(basename "$f")" = "loader.js" ] && continue
    rm -f "$f"
done

build_game() { # name dim title w h factory extra-flags... -- sources...
    name=$1; dim=$2; title=$3; w=$4; h=$5; factory=$6; shift 6
    echo "web: $name ($dim, ${w}x${h}, webgpu + gl fallback)"
    # shellcheck disable=SC2086
    sh "$ROOT/tools/web_reactor_build.sh" "$ROOT" "$WORK" gpu \
        "$OUT/$name.wasm" "$title" "$w" "$h" "$dim" "$@"
    # shellcheck disable=SC2086
    sh "$ROOT/tools/web_reactor_build.sh" "$ROOT" "$WORK" gl \
        "$OUT/$name-gl.wasm" "$title" "$w" "$h" "$dim" "$@"
}

cd "$ROOT"
build_game memory_game 3D "Memory — ame-next" 1280 720 AmeMemory -- \
    examples/memory_game/mem_sim.c examples/memory_game/mem_net.c \
    examples/memory_game/mem_config.c examples/memory_game/mem_app.c
build_game raymarch 2D "Raymarch Arcade — ame-next" 1280 720 AmeRm -- \
    examples/raymarch_arcade/rm_app.c
build_game line_draw 2D "Line Draw — ame-next" 800 600 AmeLine -- \
    examples/line_draw/line_app.c

# Biscuit: the deepest bundle - its own modules, the save/settings
# features, and the loader-facing exports (the browser buttons and the
# profile UI call into the wasm). Its persistence glue is the S5 stub
# until the issue #3 ruling gives the web a store; the exports and the
# buttons already work without one.
export REACTOR_EXTRA_EXPORTS="-Wl,--export=biscuit_request_save \
    -Wl,--export=biscuit_request_watch_toggle \
    -Wl,--export=biscuit_request_watch_save \
    -Wl,--export=biscuit_request_sync_retry \
    -Wl,--export=biscuit_profile_import -Wl,--export=biscuit_profile_export"
CFLAGS_GAME="-DBF_WITH_SAVE=1 -DBF_WITH_SETTINGS=1 -DBF_WEB_PERSIST=1 \
    -Iexamples/biscuit -Iexamples/biscuit/render"
# shellcheck disable=SC2086
build_game biscuit 2D "Biscuit Fuel — ame-next" 1280 720 AmeBiscuit -- \
    $CFLAGS_GAME \
    examples/biscuit/abilities.c examples/biscuit/app.c \
    examples/biscuit/bf_audio.c examples/biscuit/dialogue_manager.c \
    examples/biscuit/gameplay.c examples/biscuit/input.c examples/biscuit/level_gen.c \
    examples/biscuit/phys_geo.c examples/biscuit/physics.c examples/biscuit/triggers.c \
    examples/biscuit/ui.c examples/biscuit/save_game.c examples/biscuit/watch_settings.c examples/biscuit/settings_screen.c \
    examples/biscuit/web_persist.c examples/biscuit/entities/car.c \
    examples/biscuit/entities/human.c examples/biscuit/render/pipeline.c
unset REACTOR_EXTRA_EXPORTS

# The runtime the loader boots on: SDLop's host modules + the audio
# sink's host half. The DIST transport ships only the lib and headers
# (BUILD_INFO says so), so the runtime .mjs comes from the checkout's
# build tree if there is one, else fetched at the PIN - never "latest".
# sdlop.mjs statically imports ./webgl_glue.mjs (GENERATED from
# SDLop's webgl_api.def by its gen_webgl.py), ./gl_handles.mjs and
# ./webgpu.mjs - so the runtime needs the pin's sources plus one
# generation step, never a "latest" fetch. The built tree has the whole
# set already; otherwise fetch the pin and generate.
if ls "$WORK"/build-web/web/*.mjs >/dev/null 2>&1; then
    cp "$WORK"/build-web/web/*.mjs "$ROOT/docs/web/"
else
    PIN=$(sh "$ROOT/tools/sdlop_pin.sh")
    RAW="https://raw.githubusercontent.com/SodoMita/SDLop/$PIN"
    for f in sdlop.mjs gl_handles.mjs webgpu.mjs webgpu_enums.mjs; do
        curl -fsSL "$RAW/web/$f" -o "$ROOT/docs/web/$f" || {
            echo "web/build.sh: cannot fetch SDLop web/$f at $PIN" >&2; exit 1; }
    done
    G="$ROOT/docs/web/.glue"
    mkdir -p "$G"
    curl -fsSL "$RAW/tools/gen_webgl.py" -o "$G/gen_webgl.py" &&
        curl -fsSL "$RAW/src/video/web/webgl_api.def" -o "$G/webgl_api.def" || {
        echo "web/build.sh: cannot fetch the pin's GL generator" >&2; exit 1; }
    python3 "$G/gen_webgl.py" "$G/webgl_api.def" "$G" >/dev/null
    mv "$G/webgl_glue.mjs" "$ROOT/docs/web/webgl_glue.mjs"
    rm -rf "$G"
fi
cp "$ROOT/web/ame_audio.mjs" "$ROOT/web/wasi_shim.mjs" "$ROOT/docs/web/"
# THE SITE'S FACE: the engine's own pixel typeface (assets/fonts) - the
# page sells the games and wears their font (web/index.html @font-face).
mkdir -p "$ROOT/docs/fonts"
cp "$ROOT/assets/fonts/Unifont.otf" "$ROOT/assets/fonts/Unifont-LICENSE.txt" "$ROOT/docs/fonts/"
cp "$ROOT/web/index.html" "$ROOT/docs/index.html"
cp "$ROOT/web/loader.js" "$OUT/loader.js"

# THE OUTPUT MODES ARE 100644, always: the freshness gate compares
# modes too, and a rebuild that flips the exec bit is a red that says
# nothing about the bytes (zig writes the output executable; git's
# diff saw "old mode 100755 / new mode 100644" on every bundle).
chmod 644 "$OUT"/*.wasm "$OUT"/loader.js "$ROOT"/docs/web/*.mjs \
    "$ROOT"/docs/index.html "$ROOT"/docs/fonts/* 2>/dev/null || true

# FLAVOR ASSERTION: the primary MUST link the WebGPU backend and the
# fallback must NOT - the loader picks on that fact. (The wgpu build
# also carries the platform's GL trampoline imports - render.c's caps
# resolution pulls them - and sdlop.mjs provides the module either way;
# the BACKEND is what distinguishes the two.)
node - <<'NODE'
const { readFileSync, readdirSync } = require("node:fs");
const dir = "docs/games";
let bad = 0;
for (const f of readdirSync(dir).filter((n) => n.endsWith(".wasm"))) {
    const m = new WebAssembly.Module(readFileSync(dir + "/" + f));
    const mods = new Set(WebAssembly.Module.imports(m).map((i) => i.module));
    const gl = f.endsWith("-gl.wasm");
    const ok = gl ? !mods.has("wgpu") : mods.has("wgpu");
    if (!ok) { console.error(`build.sh: ${f} has the wrong rhi backend`); bad++; }
}
process.exit(bad ? 1 : 0);
NODE

# Static page sources (hand-maintained, no build step of their own) and
# one wasm per game.
echo "web: outputs:"
ls -la "$OUT" "$ROOT/docs/index.html" "$ROOT/docs/web"
