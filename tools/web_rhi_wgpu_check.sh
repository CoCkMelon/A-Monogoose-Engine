#!/bin/sh
# web_rhi_wgpu_check.sh - W3b.1's gate (#241): the rhi_wgpu backend's
# resource layer, driven through rhi.h's vocabulary under the node
# mock. The probe (tools/web_rhi_wgpu_check_main.c) IS the bootstrap's
# future bring-up shape (kick rhi_start, poll rhi_ready across frames,
# then run), so the gate also proves the pattern app_web.c will use.
#
# SDLop pin: MAIN (the WebGPU bridge, PR #28 merged there) - TWO PINS,
# two needs, and each says why (the re-audit on #274 caught the old
# split disagreeing silently). This pin carries PR #31's WebGPU depth
# attachment marshal fixes (6516bdf, 8be351c) that this backend's
# target assembly leans on. NOT main HEAD (a239529): the MSVC
# portability commits after 0091ec7 break the zig wasm build
# (SDL_thread.c:122). The GL-path gates pin #30's head instead -
# main's WebGL tier misses six of rp_gl_funcs.h's names.
set -eu

ROOT="$(CDPATH= cd -- "${1:-$(dirname -- "$0")/..}" && pwd)"
WORK="${AME_SDLOP_GPU_WORK:-/tmp/ame-sdlop-gpu-check}"
SDLOP_SRC="$WORK/sdlop"
BUILD="$WORK/build-web"
OUT="$WORK/ame_rhi_wgpu_check.wasm"

SDLOP_REPO="https://github.com/SodoMita/SDLop.git"
# The pin is NOT typed here: tools/sdlop_pin.sh is the only copy (see its
# header for why five copies drifted). SDLOP_SHA=... still overrides, for
# pointing a gate at a candidate pin by hand.
SDLOP_SHA="${SDLOP_SHA:-$(sh "$ROOT/tools/sdlop_pin.sh")}"

say() { printf '\n=== %s ===\n' "$1"; }
fail() { printf '\n::error::%s\n' "$1" >&2; exit 1; }

command -v node >/dev/null 2>&1 || fail "node is required"
command -v cmake >/dev/null 2>&1 || fail "cmake is required"
command -v ninja >/dev/null 2>&1 || fail "ninja is required"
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

say "SDLop at the WebGPU merge, same pin as W1 ($SDLOP_SHA)"
if [ ! -d "$SDLOP_SRC/.git" ]; then
    rm -rf "$SDLOP_SRC"
    mkdir -p "$SDLOP_SRC"
    git init -q "$SDLOP_SRC"
    git -C "$SDLOP_SRC" remote add origin "$SDLOP_REPO"
    git -C "$SDLOP_SRC" fetch -q --depth 1 origin "$SDLOP_SHA"
    git -C "$SDLOP_SRC" checkout -q FETCH_HEAD
fi
got="$(git -C "$SDLOP_SRC" rev-parse HEAD)"
if [ "$got" != "$SDLOP_SHA" ]; then
    # A moved pin must RE-PIN the cached checkout, not fail on it: the
    # work dir outlives pin changes (the sibling gates reuse it).
    git -C "$SDLOP_SRC" fetch -q --depth 1 origin "$SDLOP_SHA"
    git -C "$SDLOP_SRC" checkout -q --detach FETCH_HEAD
    got="$(git -C "$SDLOP_SRC" rev-parse HEAD)"
fi
[ "$got" = "$SDLOP_SHA" ] || fail "SDLop checkout is $got, expected $SDLOP_SHA"

say "SDLop's wasm target (its own toolchain file)"
# This build dir is SHARED with W1 (tools/web_gpu_check.sh) inside one CI job,
# so it is keyed by the pin: same SHA and a library present means reuse, any
# other state means rebuild. Wiping it unconditionally - what this script used
# to do - compiled SDLop a second time in the same job for nothing. The stamp
# is the condition, the library's presence is the sanity check.
if [ "$(cat "$BUILD/.sdlop_sha" 2>/dev/null)" = "$SDLOP_SHA" ] && [ -f "$BUILD/libsdlop.a" ]; then
    say "reusing the wasm build of $SDLOP_SHA in this work dir (W1 built it)"
else
    rm -rf "$BUILD"
    cmake -S "$SDLOP_SRC" -B "$BUILD" -G Ninja \
        -DCMAKE_TOOLCHAIN_FILE=cmake/wasm32-wasi.cmake \
        -DCMAKE_BUILD_TYPE=Release
    cmake --build "$BUILD" -j
    printf '%s\n' "$SDLOP_SHA" > "$BUILD/.sdlop_sha"
fi
[ -f "$BUILD/libsdlop.a" ] || fail "no libsdlop.a"
[ -f "$BUILD/web/sdlop.mjs" ] || fail "no web/sdlop.mjs in the build dir"

say "the rhi_wgpu probe (W3b.1)"
# render.c AND ITS TABLE ARE IN THE LINK (flagged in four consecutive
# audits; finally closed here): the gate's link trace is what catches a
# backend missing a core-called entry point - the class that hid the VBO
# trio behind an app-level shim. A probe that links only rhi_wgpu.c
# validates the backend against ITSELF; the core is the real consumer,
# and every core-side blocker in this lane was found by hand-tracing
# because this file never compiled the core it validates. The probe
# still drives rhi.h directly - render.c rides along for the link.
zig cc -target wasm32-wasi -mexec-model=reactor -std=gnu2x -O2 \
    -ffp-contract=off -Wall -Wextra -Werror -DAME_2D=1 \
    -DSDLOP_WEB=1 \
    -I"$ROOT/include" -I"$ROOT/src" -I"$ROOT/generated" \
    -I"$ROOT/external/khronos" -I"$SDLOP_SRC/include" \
    -Wl,--export=__main_void -Wl,-z,stack-size=1048576 -Wl,--strip-debug \
    "$ROOT/tools/web_rhi_wgpu_check_main.c" \
    "$ROOT/src/rhi_wgpu.c" \
    "$ROOT/src/error.c" \
    "$ROOT/src/fs.c" \
    "$ROOT/src/render.c" \
    "$ROOT/generated/shaders_wgsl_gen.c" \
    "$BUILD/libsdlop.a" -lm -o "$OUT"
echo "built: $OUT"

( cd "$BUILD" && node "$ROOT/tools/web_rhi_wgpu_check_run.mjs" "$OUT" )

# the //ame-reflect round trip: the bake's map and the backend's parser
# must agree, or the bind-group layout is built on a lie
sh "$ROOT/tools/wgsl_reflect_check.sh"

printf '\nweb rhi wgpu check: OK (the backend: resources, raster, compute, surface)\n'
