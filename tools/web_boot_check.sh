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
# --gpu IS THE OTHER HALF (W3c.1): the same engine + game + app_web.c with
# the WebGPU backend instead of the GL one (rhi_wgpu.c IN, rhi_gl.c OUT,
# -DAME_RHI_WGPU). It boots under the WebGPU mock (navigator.gpu + a DOM
# canvas - tools/web_rhi_wgpu_check_run.mjs's mock, reused) and proves the
# bring-up the two-phase contract exists for:
#   - rhi_start ran and the device chain completed (the mock counts the
#     adapter/device requests - a run with no request could not be ready);
#   - rhi_ready was FALSE at window creation and TRUE only later: the gate
#     asserts the bootstrap's "not ready" line PRECEDES its ready line, so
#     a backend that claimed ready early (by luck) fails this gate;
#   - the engine's first render init (rp_init -> rhi_init) ran after that:
#     the app's own post-init line follows the ready line;
#   - the app really drew and presented (the mock counts passes, draws,
#     submits and surface submits).
#
# REQUIRES tools/web_sdlop_check.sh to have run first (shared SDLop
# work dir: same AME_SDLOP_WORK layout as the other web gates).
# --gpu instead reuses tools/web_rhi_wgpu_check.sh's checkout and build
# (AME_SDLOP_GPU_WORK, the WebGPU pin) - the same SDLop the W3b gate runs.
#
# USAGE: web_boot_check.sh [--gpu] [ROOT]
set -eu

GPU=0
ROOT_ARG=""
for _arg in "$@"; do
    case "$_arg" in
        --gpu) GPU=1 ;;
        --*) printf 'web_boot_check.sh: unknown option: %s\n' "$_arg" >&2; exit 2 ;;
        *) ROOT_ARG="$_arg" ;;
    esac
done

ROOT="${ROOT_ARG:-$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)}"
if [ "$GPU" -eq 1 ]; then
    # The WebGPU pin's work dir (web_rhi_wgpu_check.sh owns the pin and the
    # checkout - this gate reuses both rather than growing a second pin that
    # could disagree silently).
    WORK="${AME_SDLOP_GPU_WORK:-/tmp/ame-sdlop-gpu-check}"
else
    WORK="${AME_SDLOP_WORK:-/tmp/ame-sdlop-web-check}"
fi
SDLOP_SRC="$WORK/sdlop"
BUILD="$WORK/build-web"
OUT="$WORK/ame_boot_check.wasm"
LOG="$WORK/ame_boot_check.log"

say() { printf '\n=== %s ===\n' "$1"; }
fail() { printf '\n::error::%s\n' "$1" >&2; exit 1; }

if [ "$GPU" -eq 1 ]; then
    [ -f "$BUILD/libsdlop.a" ] && [ -d "$SDLOP_SRC/.git" ] || \
        fail "no SDLop WebGPU build in $WORK - run tools/web_rhi_wgpu_check.sh first"
    # The sibling gate owns the pin: read it from there instead of copying
    # the SHA here, where it could drift. A checkout at another commit is
    # exactly the "two pins disagreeing silently" failure, so it is loud.
    WANT_SHA=$(sed -n 's/^SDLOP_SHA="\([0-9a-f]*\)"$/\1/p' "$ROOT/tools/web_rhi_wgpu_check.sh")
    GOT_SHA=$(git -C "$SDLOP_SRC" rev-parse HEAD 2>/dev/null || true)
    [ -n "$WANT_SHA" ] && [ "$GOT_SHA" = "$WANT_SHA" ] || \
        fail "the SDLop checkout in $WORK is $GOT_SHA, not the WebGPU pin $WANT_SHA - re-run tools/web_rhi_wgpu_check.sh"
else
    [ -f "$BUILD/libsdlop.a" ] && [ -d "$SDLOP_SRC/.git" ] || \
        fail "no SDLop web build in $WORK - run tools/web_sdlop_check.sh first"
fi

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
if [ "$GPU" -eq 1 ]; then
    say "the engine + line_draw + app_web.c link on rhi_wgpu (WebGPU variant)"
else
    say "the engine + line_draw + app_web.c link as a wasm32-wasi reactor"
fi
# ---------------------------------------------------------------------------
# The TU assembly mirrors web/build.sh's glob (its exclusions and its
# generated files); the audio TUs are the wasm pair (web + dummy) since
# SDLop has no audio by design. line_draw is the smallest real game.
#
# EXACTLY ONE rhi backend is linked (W3c.1): the GL build compiles
SHADER_TABLE="generated/shaders_gen.c"
# rhi_gl.c and excludes rhi_wgpu.c (the default, unchanged); --gpu turns
# that around. tests/web/build_*.sh are GL-only Emscripten suites and keep
# the GL set.
cd "$ROOT"
if [ "$GPU" -eq 1 ]; then
    RHI_EXCLUDE=rhi_gl.c
    RHI_DEFS="-DSDLOP_WEB=1 -DAME_RHI_WGPU=1"
    # the wgpu build links the WGSL column of the module table (same
    # symbols, baked by tools/shader_wgsl_bake.py --gen); the GL build
    # links the GLSL column. One table flavor per binary - the sRGB
    # pair is a table KEY on this side (WGSL has no runtime #define).
    SHADER_TABLE="generated/shaders_wgsl_gen.c"
else
    RHI_EXCLUDE=rhi_wgpu.c
    RHI_DEFS=""
fi
ENGINE=""
for _f in src/*.c; do
    _b=${_f#src/}
    case "$_b" in
        app_sdl.c|app_web.c|app_sdlpull.c|app_runtime.c|input_asyncinput.c|\
        dialogue.c|dialogue_yaml.c|audio_backend_sdl3.c|\
        audio_backend_miniaudio.c|\
        "$RHI_EXCLUDE") continue;;
    esac
    ENGINE="$ENGINE $_f"
done
ENGINE="$ENGINE src/internal/toml_private.c"
ENGINE="$ENGINE generated/font_atlas.c generated/font_atlas_dsdf.c \
    generated/font_atlas_hires.c $SHADER_TABLE"

# shellcheck disable=SC2086
zig cc -target wasm32-wasi -mexec-model=reactor -std=gnu2x -O2 \
    -ffp-contract=off -Wall -Wextra -Werror \
    -DAME_2D=1 -DAME_INPUT_SDL=1 $RHI_DEFS \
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

set +e
if [ "$GPU" -eq 1 ]; then
    # -----------------------------------------------------------------
    say "boot under the WebGPU mock (navigator.gpu + a DOM canvas)"
    # -----------------------------------------------------------------
    # The mock runner is the W3b probe's (tools/web_rhi_wgpu_check_run.mjs),
    # in its --boot mode: same browser API surface, no probe assertions -
    # it boots the app, stops it after enough frames to render, and reports
    # the mock's activity. Its exit code is the mock-activity verdict; the
    # bring-up ORDER is asserted from the log below.
    ( cd "$BUILD" && node "$ROOT/tools/web_rhi_wgpu_check_run.mjs" --boot "$OUT" ) \
        > "$LOG" 2>&1
    rc=$?
else
    # -----------------------------------------------------------------
    say "boot under SDLop's node runtime (dummy driver: the no-DOM boundary)"
    # -----------------------------------------------------------------
    ( cd "$BUILD" && node "$SDLOP_SRC/tests/web/run_node_test.mjs" "$OUT" ) \
        > "$LOG" 2>&1
    rc=$?
fi
set -e
cat "$LOG"

if grep -q "RuntimeError\|undefined_weak\|unreachable" "$LOG"; then
    fail "the module TRAPPED at start-up - a symbol is unresolved or a
path runs before it can (see the stack above)"
fi

if [ "$GPU" -eq 1 ]; then
    [ "$rc" -eq 0 ] || \
        fail "the GPU boot did not finish cleanly (exit $rc) - the mock found no bring-up or no rendered frame"
    grep -q "rhi_start: device not ready at window creation" "$LOG" || \
        fail "rhi_start's not-ready line is missing: the engine init did not wait for the device (or rhi_start never ran)"
    grep -q "rhi_ready after" "$LOG" || \
        fail "no rhi_ready line: the device never became ready through the loop"
    grep -q "line_draw: sort=" "$LOG" || \
        fail "the app's post-rp_init line is missing: the first render init did not succeed"
    # ORDER, the wiring itself: not-ready at window creation, THEN ready in
    # the loop, THEN the render init. A backend that was ready by luck (or
    # an init that ran before the wait) breaks this chain.
    _line() { grep -n -- "$1" "$LOG" | head -n 1 | cut -d: -f1; }
    _wait=$(_line "rhi_start: device not ready")
    _ready=$(_line "rhi_ready after")
    _init=$(_line "line_draw: sort=")
    [ -n "$_wait" ] && [ -n "$_ready" ] && [ -n "$_init" ] && \
        [ "$_wait" -lt "$_ready" ] && [ "$_ready" -lt "$_init" ] || \
        fail "bring-up order is wrong in the log (not-ready:$_wait ready:$_ready init:$_init) - the render init must wait for rhi_ready"
    printf '\nweb boot check (--gpu): OK (rhi_start -> rhi_ready in the loop -> rp_init; the app rendered and presented)\n'
    exit 0
fi

[ "$rc" -eq 1 ] || \
    fail "expected the app's clean no-DOM refusal (exit 1, SDL_APP_FAILURE), got exit $rc"
grep -q "window creation failed" "$LOG" || \
    fail "the run did not reach the no-DOM boundary (no window-creation error)"

printf '\nweb boot check: OK (engine + game + app_web link and boot; clean no-DOM boundary)\n'
