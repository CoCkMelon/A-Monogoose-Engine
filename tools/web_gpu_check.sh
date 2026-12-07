#!/bin/sh
# web_gpu_check.sh - W1 of the WebGPU pivot (#241): OUR toolchain links
# SDLop's WebGPU bridge and renders through it in the app_web.c
# bootstrap shape.
#
# Substrate: SodoMita/SDLop PR #28 ("Add browser WebGPU support"). The
# pin is the PR HEAD SHA and says so on purpose: the PR is open on
# arena/6a762277-sdlop and this gate tracks it deliberately; the pin
# moves to the merge commit when #28 lands on SDLop main. (The GL-path
# gates keep pinning 79e1377d - different stack, different pin.)
#
# What a pass proves: the wasm32-wasi link resolves the WebGPU bridge,
# the SDL_MAIN_USE_CALLBACKS bootstrap walks instance -> adapter ->
# device -> surface -> pipeline -> draw -> submit -> present through
# SDLop's web/sdlop.mjs + web/webgpu.mjs runtime (the exact host stack
# the bundles will ride), and the async callback chain resolves under a
# node host. The renderer itself is W2/W3's work; this is the wiring.
#
# REQUIRES: git, cmake, ninja, node, and a zig (pip ziglang, shimmed).
set -eu

ROOT="${1:-$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)}"
WORK="${AME_SDLOP_GPU_WORK:-/tmp/ame-sdlop-gpu-check}"
SDLOP_SRC="$WORK/sdlop"
BUILD="$WORK/build-web"
OUT="$WORK/ame_gpu_check.wasm"

# PR #28 head, 2026-12-07. Update WITH the plan note on #241 when the
# PR moves; replace with the merge SHA when it lands.
SDLOP_REPO="https://github.com/SodoMita/SDLop.git"
SDLOP_SHA="847a613dea515d8df0bdd2970b36dc0eac306e05"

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

# ---------------------------------------------------------------------------
say "SDLop at the PR #28 head ($SDLOP_SHA)"
# ---------------------------------------------------------------------------
if [ ! -d "$SDLOP_SRC/.git" ]; then
    rm -rf "$SDLOP_SRC"
    mkdir -p "$SDLOP_SRC"
    git init -q "$SDLOP_SRC"
    git -C "$SDLOP_SRC" remote add origin "$SDLOP_REPO"
    git -C "$SDLOP_SRC" fetch -q --depth 1 origin "$SDLOP_SHA"
    git -C "$SDLOP_SRC" checkout -q FETCH_HEAD
fi
got="$(git -C "$SDLOP_SRC" rev-parse HEAD)"
[ "$got" = "$SDLOP_SHA" ] || fail "SDLop checkout is $got, expected $SDLOP_SHA"

# ---------------------------------------------------------------------------
say "SDLop's wasm target (its own toolchain file)"
# ---------------------------------------------------------------------------
rm -rf "$BUILD"
cmake -S "$SDLOP_SRC" -B "$BUILD" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE=cmake/wasm32-wasi.cmake \
    -DCMAKE_BUILD_TYPE=Release
cmake --build "$BUILD" -j
[ -f "$BUILD/libsdlop.a" ] || fail "no libsdlop.a"
[ -f "$BUILD/web/sdlop.mjs" ] || fail "no web/sdlop.mjs in the build dir"

# ---------------------------------------------------------------------------
say "the probe links (our recipe) and renders under the node mock"
# ---------------------------------------------------------------------------
zig cc -target wasm32-wasi -mexec-model=reactor -std=gnu2x -O2 \
    -ffp-contract=off -Wall -Wextra -Werror -DAME_2D=1 \
    -DSDLOP_WEB=1 \
    -I"$SDLOP_SRC/include" \
    -Wl,--export=ame_gpu_ready -Wl,--export=ame_gpu_failed \
    -Wl,--export=ame_gpu_frames \
    -Wl,-z,stack-size=1048576 -Wl,--strip-debug \
    "$ROOT/tools/web_gpu_check_main.c" \
    "$BUILD/libsdlop.a" -lm -o "$OUT"
echo "built: $OUT"

( cd "$BUILD" && node "$ROOT/tools/web_gpu_check_run.mjs" "$OUT" )

printf '\nweb gpu check: OK (our link walks SDLop PR #28 WebGPU end to end)\n'
