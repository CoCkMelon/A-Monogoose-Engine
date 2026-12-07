#!/bin/sh
# tools/web_audio_guard_check.sh - prove that miniaudio CANNOT reach the web.
#
# WHY THIS EXISTS. "miniaudio is not a web backend" used to be a CONVENTION:
# three shell EXCLUDE lists (web/build.sh, tests/web/build_drop_scale_test.sh,
# tests/web/build_biscuit_full.sh) each named src/audio_backend_miniaudio.c.
# That is easy to lose - drop the name from one list and the TU compiles
# cleanly for wasm32-wasi (it did: it was verified to build for that target
# before the guard existed), so a browser bundle would have shipped a device
# the web cannot open, with nothing complaining.
#
# The rule is now structural: src/audio_backend_miniaudio.c carries an
# #error under __EMSCRIPTEN__ / __wasi__. This script PROVES the guard
# still fires, because a guard nobody tests is a guard that silently stops
# working. It checks both halves:
#
#   1. NEGATIVE: the miniaudio TU must FAIL to compile for every web target
#      available here (Emscripten via emcc, wasm32-wasi via zig cc), and
#      the diagnostic must name the guard - a compile that failed for some
#      unrelated reason would not prove the guard works.
#   2. POSITIVE: the same TU must still COMPILE for the native target. A
#      guard that also fires on native would break the desktop
#      AME_WITH_AUDIO_BACKEND=miniaudio build and the SDLop platform
#      backend, which legitimately use miniaudio as their device.
#
# At least one web toolchain must be present: with none, this script FAILS
# rather than passing vacuously - a check that cannot run must not report
# success.
#
# Usage: sh tools/web_audio_guard_check.sh
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"

TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

fail() { echo "web_audio_guard_check: $*" >&2; exit 1; }

# The TU, its include paths, and a dimension (ame/ame.h refuses a build
# with neither AME_2D nor AME_3D).
TU=src/audio_backend_miniaudio.c
INC="-Iinclude -Iexternal/miniaudio -Isrc"
DEFS="-DAME_2D=1"

# --- 1. NEGATIVE: the guard must fire for each web target present -------

checked=0

if command -v emcc >/dev/null 2>&1; then
    # emcc defines __EMSCRIPTEN__.
    if emcc -std=gnu23 -O0 $DEFS $INC -c "$TU" -o "$TMP/ma_emscripten.o" \
            >"$TMP/emscripten.log" 2>&1; then
        fail "the miniaudio TU compiled for Emscripten - it must refuse to (the web guard is not firing)"
    fi
    if ! grep -q "is not a web backend" "$TMP/emscripten.log"; then
        echo "--- emcc log ---" >&2; sed 's/^/  /' "$TMP/emscripten.log" >&2
        fail "the Emscripten compile of $TU failed, but not with the web guard's diagnostic"
    fi
    echo "  ok: the miniaudio TU refuses to compile for Emscripten (__EMSCRIPTEN__)"
    checked=$((checked + 1))
fi

if python3 -m ziglang version >/dev/null 2>&1; then
    # zig cc -target wasm32-wasi defines __wasi__.
    if python3 -m ziglang cc -target wasm32-wasi -std=gnu2x -O0 $DEFS $INC \
            -c "$TU" -o "$TMP/ma_wasi.o" >"$TMP/wasi.log" 2>&1; then
        fail "the miniaudio TU compiled for wasm32-wasi - it must refuse to (the web guard is not firing)"
    fi
    if ! grep -q "is not a web backend" "$TMP/wasi.log"; then
        echo "--- zig log ---" >&2; sed 's/^/  /' "$TMP/wasi.log" >&2
        fail "the wasm32-wasi compile of $TU failed, but not with the web guard's diagnostic"
    fi
    echo "  ok: the miniaudio TU refuses to compile for wasm32-wasi (__wasi__)"
    checked=$((checked + 1))
fi

if [ "$checked" -eq 0 ]; then
    fail "no web toolchain found (need emcc on PATH, or the pip-installed ziglang module) - cannot check the web guard"
fi

# --- 2. POSITIVE: native must still compile ---------------------------

if ! command -v cc >/dev/null 2>&1 && ! command -v gcc >/dev/null 2>&1; then
    fail "no host C compiler found - cannot check that the guard leaves native alone"
fi
HOST_CC=$(command -v cc 2>/dev/null || command -v gcc)
if ! "$HOST_CC" -std=gnu2x -O0 $DEFS $INC -c "$TU" -o "$TMP/ma_native.o" \
        >"$TMP/native.log" 2>&1; then
    echo "--- native log ---" >&2; sed 's/^/  /' "$TMP/native.log" >&2
    fail "the miniaudio TU no longer compiles for NATIVE - the web guard is over-broad"
fi
echo "  ok: the miniaudio TU still compiles for native (the guard is not over-broad)"

echo "web_audio_guard_check: PASS ($checked web target(s) checked)"
