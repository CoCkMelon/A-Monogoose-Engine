#!/bin/sh
# web_sdlop_check.sh - S2 of the Emscripten removal (#241): SDLop's WEB
# target builds from its OWN toolchain file, and its wasm32-wasi modules
# boot - in node AND in a real browser.
#
# WHY THIS EXISTS. The migration's whole bet is that SDLop's web backend
# replaces the Emscripten SDL3 port (web/sdlop.mjs is the runtime,
# sdlop_web_host.h the contract). That claim was checked by hand once, on
# one machine (#241's plan comment). A claim nothing exercises is a claim
# that rots, so this gate re-runs it: SDLop at its PINNED SHA builds via
# cmake/wasm32-wasi.cmake (zig by default - the same pip ziglang the
# audio slice check uses), its ctest passes under node (no DOM: the dummy
# driver), and its browser tests pass under headless Chromium (real DOM +
# WebGL: the canvas opens, the modules answer - "a blocked module never
# answers" is the assertion, in their runner).
#
# The examples are the point for us: window/surface_plasma/snake link as
# reactors against the same library our engine will, and the browser
# round-trips them through web/sdlop.mjs - which is the runtime shape our
# bundles will ride.
#
# REQUIREMENTS: git, cmake, ninja, node, npm, and Chromium (CHROME_PATH,
# or chromium on PATH). The browser half is NOT optional here - opening a
# canvas is exactly what S2 claims.
set -eu

ROOT="${1:-$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)}"

SDLOP_REPO="https://github.com/SodoMita/SDLop.git"
# pinned by COMMIT SHA, not a branch (a live upstream; see
# tools/sdlop_platform_check.sh for why). THE GL-PATH PIN IS #30's
# HEAD (38de63a): #30 CLOSED UNMERGED, and SDLop main's own WebGL tier
# resolves only 65/71 of rp_gl_funcs.h (glDeleteVertexArrays,
# glDrawBuffers, glBlitFramebuffer and three more are missing -
# measured at 0091ec7 with tools/web_gl_check.sh). This SHA is ref'd
# as PR #30's head and the gate below re-verifies 71/71 at it. The
# WebGPU-path gates pin SDLop main instead (two needs, two pins - the
# re-audit on #274 caught the pins disagreeing; they now say WHY).
# Converge on main when its WebGL tier closes the six-name gap.
# This is the NEWEST GREEN commit on #30's branch (bisected 2026-12-08):
# 79e60ec (glGen* names reserved until first bind) breaks SDLop's own
# test_web_gl_browser under HeadlessChrome 156 (name-identity checks at
# tests/test_web_gl.c:2047,2049), and its child 38de63a with it -
# reported upstream. Move the pin past that when upstream fixes it.
# The pin is NOT typed here: tools/sdlop_pin.sh is the only copy (see its
# header for why five copies drifted). SDLOP_SHA=... still overrides, for
# pointing a gate at a candidate pin by hand.
SDLOP_SHA="${SDLOP_SHA:-$(sh "$ROOT/tools/sdlop_pin.sh")}"

# Deterministic default (NOT TMPDIR-based): tools/web_gl_check.sh reuses
# this work dir, and the two must agree across invocations - some sandboxes
# hand each command a fresh TMPDIR. AME_SDLOP_WORK overrides.
WORK="${AME_SDLOP_WORK:-/tmp/ame-sdlop-web-check}"
SDLOP_SRC="$WORK/sdlop"
BUILD="$WORK/build-web"

say() { printf '\n=== %s ===\n' "$1"; }
fail() { printf '\n::error::%s\n' "$1" >&2; exit 1; }

command -v node >/dev/null 2>&1 || fail "node is required"
command -v cmake >/dev/null 2>&1 || fail "cmake is required"
command -v ninja >/dev/null 2>&1 || fail "ninja is required"
# zig on PATH is the toolchain file's default. The pip package installs
# `python-zig`, not `zig`, and the toolchain file does find_program(zig) -
# so synthesize the shim when the module is importable. A wasi-sdk path
# works too (WASI_SDK_PATH/SDLOP_WASM_CC pass through).
if ! command -v zig >/dev/null 2>&1 && [ -z "${WASI_SDK_PATH:-}" ] && [ -z "${SDLOP_WASM_CC:-}" ]; then
    if python3 -c "import ziglang" 2>/dev/null; then
        mkdir -p "$WORK/bin"
        printf '#!/bin/sh\nexec python3 -m ziglang "$@"\n' > "$WORK/bin/zig"
        chmod +x "$WORK/bin/zig"
        PATH="$WORK/bin:$PATH"; export PATH
    else
        fail "no zig (pip install ziglang), no WASI_SDK_PATH, no SDLOP_WASM_CC"
    fi
fi

# ---------------------------------------------------------------------------
say "SDLop at the pinned SHA ($SDLOP_SHA)"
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
if [ "$got" != "$SDLOP_SHA" ]; then
    # A moved pin must RE-PIN the cached checkout, not fail on it: the
    # work dir outlives pin changes (the sibling gates reuse it).
    git -C "$SDLOP_SRC" fetch -q --depth 1 origin "$SDLOP_SHA"
    git -C "$SDLOP_SRC" checkout -q --detach FETCH_HEAD
    got="$(git -C "$SDLOP_SRC" rev-parse HEAD)"
fi
[ "$got" = "$SDLOP_SHA" ] || fail "SDLop checkout is $got, expected $SDLOP_SHA"

# ---------------------------------------------------------------------------
if [ -n "${AME_SDLOP_DIST:-}" ]; then
    say "SDLop's own CI build of the pinned SHA (no compile in this job)"
else
    say "the web target from SDLop's own toolchain file (cmake/wasm32-wasi.cmake)"
fi
# ---------------------------------------------------------------------------
rm -rf "$BUILD"
if [ -n "${AME_SDLOP_DIST:-}" ]; then
    # ---------------------------------------------------------------
    # PREBUILT: SDLop's CI has already built this exact commit.
    # Until b8132ed every main run publishes one dev package per
    # configuration, so the compile below is a download instead
    # (tools/sdlop_dist.sh fetched it and verified BUILD_INFO's
    # commit against the pin before this script ran).
    #
    # What this path keeps: the source checkout at the pin (headers,
    # the node runner, the runtime), the generated WebGL glue (the
    # same generator the CMake build runs), and the library's
    # provenance. What it drops: upstream's OWN ctest and browser
    # suites - they are the from-source job's job, because "the
    # pinned SHA builds and its tests pass" cannot be demonstrated by
    # compiling nothing.
    # ---------------------------------------------------------------
    mkdir -p "$BUILD/web" "$BUILD/generated"
    cp "$AME_SDLOP_DIST/lib/libsdlop.a" "$BUILD/libsdlop.a"
    cp "$SDLOP_SRC"/web/*.mjs "$BUILD/web/"
    python3 "$SDLOP_SRC/tools/gen_webgl.py" \
        "$SDLOP_SRC/src/video/web/webgl_api.def" "$BUILD/generated" >/dev/null
    cp "$BUILD/generated/webgl_glue.mjs" "$BUILD/web/webgl_glue.mjs"
    built="$(sed -n 's/^commit: *//p' "$AME_SDLOP_DIST/BUILD_INFO.txt" | head -1)"
    echo "library: SDLop's own CI build of $built (no compile here)"
else
    cmake -S "$SDLOP_SRC" -B "$BUILD" -G Ninja \
        -DCMAKE_TOOLCHAIN_FILE=cmake/wasm32-wasi.cmake \
        -DCMAKE_BUILD_TYPE=Release
    cmake --build "$BUILD" -j

# The three examples are the shape our bundles take: a wasm32-wasi REACTOR
# linked against libsdlop, booted by web/sdlop.mjs. One missing module here
# is the migration's link line breaking.
for ex in window surface_plasma snake; do
    [ -s "$BUILD/$ex.wasm" ] || fail "no $ex.wasm - the example link failed"
done
echo "library + tests + examples (window, surface_plasma, snake) linked"

# ---------------------------------------------------------------------------
say "ctest under node (no DOM: the dummy driver)"
# ---------------------------------------------------------------------------
(cd "$BUILD" && ctest -E _browser)

# ---------------------------------------------------------------------------
say "ctest under headless Chromium (real DOM + WebGL: the canvas opens)"
# ---------------------------------------------------------------------------
CHROME="${CHROME_PATH:-}"
[ -n "$CHROME" ] || CHROME="$(command -v chromium chromium-browser google-chrome 2>/dev/null | head -1 || true)"
[ -n "$CHROME" ] && [ -x "$CHROME" ] || fail "no Chromium (set CHROME_PATH) - opening a canvas is what S2 claims"
export CHROME_PATH="$CHROME"
# their runner drives puppeteer-core; the lockfile-free install is theirs
 ( cd "$SDLOP_SRC/tests/web" && npm install --silent )
(cd "$BUILD" && ctest -R _browser)
fi  # AME_SDLOP_DIST: the from-source build and its suites live in this branch

if [ -n "${AME_SDLOP_DIST:-}" ]; then
    printf '\nweb sdlop check: OK (SDLop %s: library from its own CI, runtime from the pin; upstream ctest + browser suites belong to the from-source job)\n' \
        "$(printf %.8s "$SDLOP_SHA")"
else
    printf '\nweb sdlop check: OK (SDLop %s builds and boots on wasm32-wasi, node + browser)\n' \
        "$(printf %.8s "$SDLOP_SHA")"
fi
