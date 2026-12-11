#!/bin/sh
# web_gl_check.sh - S3 of the Emscripten removal (#241): the renderer's
# REQUIRED GL entry points all resolve on the wasm32-wasi/SDLop target.
#
# WHY THIS EXISTS. On the web nothing links GL: the entry points come
# from SDL_GL_GetProcAddress, which SDLop serves from the WebGL
# trampolines its tools/gen_webgl.py generates from webgl_api.def. A name
# the generator does not know resolves to NULL - and in the renderer that
# is "missing glX", three layers below a black canvas. This gate makes it
# one line of output instead:
#
#   1. render.c COMPILES for wasm32-wasi on the loader path (its
#      AME_GL_DIRECT branch stays Emscripten/Android/Apple - the wasi
#      sysroot has no GL headers and no GL library; see the #elif
#      __wasi__ in render.c's header split);
#   2. every name in src/internal/rp_gl_funcs.h - the renderer's own
#      list, included not copied - resolves non-NULL through
#      SDLOP_WebGLGetProcAddress, the generated trampoline table the
#      web bootstrap injects into rp_set_gl_loader() (SDL's own
#      SDL_GL_GetProcAddress is context-gated and cannot be the probe:
#      under the node runner there is no GL context at all).
#
# The module runs under node through SDLop's OWN test runner and web/
# sdlop.mjs runtime - the exact host stack the bundles will ride. Under
# node there is no DOM (the dummy video driver), which is fine: proc
# resolution is a table lookup on this backend, not a context operation.
#
# REQUIRES tools/web_sdlop_check.sh to have run first: this reuses its
# SDLop sources + wasm build (same AME_SDLOP_WORK layout) instead of
# building the library again. CI runs the two gates in sequence.
set -eu

ROOT="${1:-$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)}"

# Deterministic default (NOT TMPDIR-based): the two web gates must share
# one work dir across invocations, and some sandboxes hand each command a
# fresh TMPDIR. AME_SDLOP_WORK overrides.
WORK="${AME_SDLOP_WORK:-/tmp/ame-sdlop-web-check}"
SDLOP_SRC="$WORK/sdlop"
BUILD="$WORK/build-web"
OUT="$WORK/ame_gl_check.wasm"

say() { printf '\n=== %s ===\n' "$1"; }
fail() { printf '\n::error::%s\n' "$1" >&2; exit 1; }

[ -f "$BUILD/libsdlop.a" ] && [ -d "$SDLOP_SRC/.git" ] || \
    fail "no SDLop web build in $WORK - run tools/web_sdlop_check.sh first"
[ -f "$BUILD/web/sdlop.mjs" ] || \
    fail "no $BUILD/web/sdlop.mjs - the runtime the node runner loads"

# zig via the pip module, same shim rule as tools/web_sdlop_check.sh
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
say "render.c for wasm32-wasi (loader path) + the required procs resolve"
# ---------------------------------------------------------------------------
# -mexec-model=reactor + -Wl,--export=__main_void: the shape SDLop's own
# test_ring uses; run_node_test.mjs calls the plain C entry directly.
# --strip-debug: the shipping link option in SDLop's web build (zig
# dwarfs the module with debug info otherwise).
zig cc -target wasm32-wasi -mexec-model=reactor -std=gnu2x -O2 \
    -ffp-contract=off -DAME_3D=1 \
    -I"$ROOT/include" -I"$ROOT/generated" -I"$ROOT/src" \
    -I"$ROOT/external/khronos" \
    -I"$SDLOP_SRC/include" \
    -Wl,--export=__main_void -Wl,-z,stack-size=1048576 -Wl,--strip-debug \
    "$ROOT/tools/web_gl_check_main.c" \
    "$ROOT/src/render.c" \
    "$ROOT/src/rhi_gl.c" \
    "$ROOT/src/error.c" \
    "$ROOT/src/fs.c" \
    "$ROOT/generated/shaders_gen.c" \
    "$BUILD/libsdlop.a" \
    -lm -o "$OUT"
echo "built: $OUT"

# run through SDLop's runner (it resolves web/sdlop.mjs against the CWD,
# exactly like SDLop's own ctest does)
( cd "$BUILD" && node "$SDLOP_SRC/tests/web/run_node_test.mjs" "$OUT" )

printf '\nweb gl check: OK (renderer GL table covered by SDLop trampolines)\n'
