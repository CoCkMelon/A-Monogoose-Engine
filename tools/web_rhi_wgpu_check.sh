#!/bin/sh
# web_rhi_wgpu_check.sh - W3b.1's gate (#241): the rhi_wgpu backend's
# resource layer, driven through rhi.h's vocabulary under the node
# mock. The probe (tools/web_rhi_wgpu_check_main.c) IS the bootstrap's
# future bring-up shape (kick rhi_start, poll rhi_ready across frames,
# then run), so the gate also proves the pattern app_web.c will use.
#
# SDLop pin: MAIN (the WebGPU bridge, PR #28 merged there). The GL-path
# gates pin #30's WebGL2 head - two needs, two pins, converging when
# #30 merges.
set -eu

ROOT="${1:-$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)}"
WORK="${AME_SDLOP_GPU_WORK:-/tmp/ame-sdlop-gpu-check}"
SDLOP_SRC="$WORK/sdlop"
BUILD="$WORK/build-web"
OUT="$WORK/ame_rhi_wgpu_check.wasm"

SDLOP_REPO="https://github.com/SodoMita/SDLop.git"
SDLOP_SHA="e3cc938f23345af0faf282b10ebd3746b8a791fe"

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

say "SDLop main at the WebGPU merge ($SDLOP_SHA)"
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

say "SDLop's wasm target (its own toolchain file)"
rm -rf "$BUILD"
cmake -S "$SDLOP_SRC" -B "$BUILD" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE=cmake/wasm32-wasi.cmake \
    -DCMAKE_BUILD_TYPE=Release
cmake --build "$BUILD" -j
[ -f "$BUILD/libsdlop.a" ] || fail "no libsdlop.a"
[ -f "$BUILD/web/sdlop.mjs" ] || fail "no web/sdlop.mjs in the build dir"

say "the rhi_wgpu probe (W3b.1)"
zig cc -target wasm32-wasi -mexec-model=reactor -std=gnu2x -O2 \
    -ffp-contract=off -Wall -Wextra -Werror -DAME_2D=1 \
    -DSDLOP_WEB=1 \
    -I"$ROOT/include" -I"$ROOT/src" -I"$SDLOP_SRC/include" \
    -Wl,--export=__main_void -Wl,-z,stack-size=1048576 -Wl,--strip-debug \
    "$ROOT/tools/web_rhi_wgpu_check_main.c" \
    "$ROOT/src/rhi_wgpu.c" \
    "$ROOT/src/error.c" \
    "$ROOT/src/fs.c" \
    "$BUILD/libsdlop.a" -lm -o "$OUT"
echo "built: $OUT"

( cd "$BUILD" && node "$ROOT/tools/web_rhi_wgpu_check_run.mjs" "$OUT" )

printf '\nweb rhi wgpu check: OK (the backend resource layer works end to end)\n'
