#!/bin/sh
# web_boot_check.sh - S4 of the Emscripten removal (#241): the web
# bootstrap (src/app_web.c, ported to SDLop's SDL_MAIN_USE_CALLBACKS
# bridge) COMPILES, LINKS as a wasm32-wasi reactor with the whole engine
# and a real game, and BOOTS under SDLop's node runtime.
#
# WHAT A PASS PROVES, and what it deliberately does not. Under node there
# is no DOM: sdlop.mjs falls back to the dummy video driver, so the app
# boots through SDL_Init, the callback bridge (main glue -> SDL_AppInit)
# and the engine init, then refuses at the honest boundary - creating an
# OpenGL window on a driver that has no GL - and exits with its own named
# error. The assertion is the SHAPE of that run:
#
#   - no trap: a start-up "RuntimeError: unreachable" is how this gate
#     caught the missing <SDL3/SDL_main.h> include (the generated main()
#     was an undefined weak symbol and __main_void() called it);
#   - exit 1 through the app's own error path (SDL_APP_FAILURE ->
#     sdlop_host_exit(1)), not a runtime abort;
#   - the error names window creation - i.e. the run reached the no-DOM
#     boundary and nothing deeper broke first.
#
# The PLAYING half (frames, GL, capture parity) needs a real WebGL 2
# context: SDLop's web GL table is being widened to WebGL2 upstream
# (#241's thread), and the capture check rides the browser harness when
# that lands. This gate is the always-on boot proof.
#
# REQUIRES tools/web_sdlop_check.sh to have run first (shared SDLop
# work dir: same AME_SDLOP_WORK layout as the other web gates).
set -eu

ROOT="${1:-$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)}"
WORK="${AME_SDLOP_WORK:-/tmp/ame-sdlop-web-check}"
SDLOP_SRC="$WORK/sdlop"
BUILD="$WORK/build-web"
OUT="$WORK/ame_boot_check.wasm"
LOG="$WORK/ame_boot_check.log"

say() { printf '\n=== %s ===\n' "$1"; }
fail() { printf '\n::error::%s\n' "$1" >&2; exit 1; }

[ -f "$BUILD/libsdlop.a" ] && [ -d "$SDLOP_SRC/.git" ] || \
    fail "no SDLop web build in $WORK - run tools/web_sdlop_check.sh first"

# zig via the pip module, same shim rule as the other web gates
if ! command -v zig >/dev/null 2>&1; then
    if python3 -c "import ziglang" 2>/dev/null; then
        mkdir -p "$WORK/bin"
        printf '#!/bin/sh\nexec python3 -m ziglang "$@"\n' > "$WORK/bin/zig"
        chmod +x "$WORK/bin/zig"
        PATH="$WORK/bin:$PATH"; export PATH
    else
        fail "no zig (pip install ziglang)"
    fi
fi

# ---------------------------------------------------------------------------
say "the engine + line_draw + app_web.c link as a wasm32-wasi reactor"
# ---------------------------------------------------------------------------
# The TU assembly mirrors web/build.sh's glob (its exclusions and its
# generated files); the audio TUs are the wasm pair (web + dummy) since
# SDLop has no audio by design. line_draw is the smallest real game.
cd "$ROOT"
ENGINE=""
for _f in src/*.c; do
    _b=${_f#src/}
    case "$_b" in
        app_sdl.c|app_web.c|app_sdlpull.c|app_runtime.c|input_asyncinput.c|\
        dialogue.c|audio_backend_sdl3.c|audio_backend_miniaudio.c|\
        rhi_wgpu.c) continue;;
    esac
    ENGINE="$ENGINE $_f"
done
ENGINE="$ENGINE src/internal/toml_private.c"
ENGINE="$ENGINE generated/font_atlas.c generated/font_atlas_dsdf.c \
    generated/font_atlas_hires.c generated/shaders_gen.c"

# shellcheck disable=SC2086
zig cc -target wasm32-wasi -mexec-model=reactor -std=gnu2x -O2 \
    -ffp-contract=off -Wall -Wextra -Werror \
    -DAME_2D=1 -DAME_INPUT_SDL=1 \
    '-DAME_WEB_TITLE="Line Draw - ame-next"' -DAME_WEB_W=800 -DAME_WEB_H=600 \
    -Iinclude -Igenerated -Iexternal/stb -Iexternal/khronos \
    -I"$SDLOP_SRC/include" \
    -Wl,--export=ame_set_running -Wl,--export=ame_audio_resume \
    -Wl,--export=ame_web_audio_drain -Wl,--export=ame_web_audio_channels \
    -Wl,--export=malloc -Wl,--export=free \
    -Wl,-z,stack-size=1048576 -Wl,--strip-debug \
    $ENGINE src/app_web.c examples/line_draw/line_app.c \
    "$BUILD/libsdlop.a" -lm -o "$OUT"
echo "built: $OUT"

# ---------------------------------------------------------------------------
say "boot under SDLop's node runtime (dummy driver: the no-DOM boundary)"
# ---------------------------------------------------------------------------
set +e
( cd "$BUILD" && node "$SDLOP_SRC/tests/web/run_node_test.mjs" "$OUT" ) \
    > "$LOG" 2>&1
rc=$?
set -e
cat "$LOG"

if grep -q "RuntimeError\|undefined_weak\|unreachable" "$LOG"; then
    fail "the module TRAPPED at start-up - a symbol is unresolved or a
path runs before it can (see the stack above)"
fi
[ "$rc" -eq 1 ] || \
    fail "expected the app's clean no-DOM refusal (exit 1, SDL_APP_FAILURE), got exit $rc"
grep -q "window creation failed" "$LOG" || \
    fail "the run did not reach the no-DOM boundary (no window-creation error)"

printf '\nweb boot check: OK (engine + game + app_web link and boot; clean no-DOM boundary)\n'
