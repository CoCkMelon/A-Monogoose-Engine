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
# #error under __wasm__ - the macro clang defines for EVERY wasm32 target
# (emscripten, wasi, and a bare wasm32-freestanding alike) and for no
# native target. This script PROVES the guard still fires, because a guard
# nobody tests is a guard that silently stops working. It checks both
# halves:
#
#   1. NEGATIVE: the miniaudio TU must FAIL to compile for every web target
#      available here (Emscripten via emcc, wasm32-wasi and bare wasm32 via
#      zig cc), and the diagnostic must name the guard - a compile that
#      failed for some unrelated reason would not prove the guard works.
#      The bare wasm32 case is the one that matters most: an earlier
#      version of the guard tested __EMSCRIPTEN__ || __wasi__ and let
#      freestanding wasm through, because clang defines __wasm__ on that
#      target and neither of the other two.
#   2. POSITIVE: the same TU must still COMPILE for the native target. A
#      guard that also fires on native would break the desktop
#      AME_WITH_AUDIO_BACKEND=miniaudio build and the SDLop platform
#      backend, which legitimately use miniaudio as their device.
#
#   3. SOURCE: the web CHAINS must not name miniaudio. This is a different
#      failure mode from (1) and (2), and the compile guard does NOT cover
#      it: a chain that asks for AME_AUDIO_BACKEND_MINIAUDIO compiles and
#      runs perfectly, and simply falls through - create() reports
#      UNSUPPORTED for a kind whose TU is absent. That was the defect in
#      src/audio.c (the __wasi__ chain named MINIAUDIO while its own
#      comment said it did not), and a silent fall-through is precisely
#      what a compiler will not complain about. So the chains are checked
#      here, on the source. The NATIVE chain must still name miniaudio -
#      that is the positive half, and it also proves the extraction is
#      looking at the right blocks rather than passing vacuously.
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
    # zig cc -target wasm32-wasi defines __wasi__ (and __wasm__).
    if python3 -m ziglang cc -target wasm32-wasi -std=gnu2x -O0 $DEFS $INC \
            -c "$TU" -o "$TMP/ma_wasi.o" >"$TMP/wasi.log" 2>&1; then
        fail "the miniaudio TU compiled for wasm32-wasi - it must refuse to (the web guard is not firing)"
    fi
    if ! grep -q "is not a web backend" "$TMP/wasi.log"; then
        echo "--- zig log ---" >&2; sed 's/^/  /' "$TMP/wasi.log" >&2
        fail "the wasm32-wasi compile of $TU failed, but not with the web guard's diagnostic"
    fi
    echo "  ok: the miniaudio TU refuses to compile for wasm32-wasi (__wasi__)"

    # The bare wasm32 target: clang defines __wasm__ here and NEITHER
    # __EMSCRIPTEN__ nor __wasi__, so a guard written against those two
    # names alone lets this target through. It is the case that catches a
    # guard that has been narrowed to a toolchain list instead of the
    # umbrella macro.
    if python3 -m ziglang cc -target wasm32-freestanding -std=gnu2x -O0 $DEFS $INC \
            -c "$TU" -o "$TMP/ma_bare.o" >"$TMP/bare.log" 2>&1; then
        fail "the miniaudio TU compiled for bare wasm32 - it must refuse to (the web guard is not firing)"
    fi
    if ! grep -q "is not a web backend" "$TMP/bare.log"; then
        echo "--- zig log ---" >&2; sed 's/^/  /' "$TMP/bare.log" >&2
        fail "the bare wasm32 compile of $TU failed, but not with the web guard's diagnostic"
    fi
    echo "  ok: the miniaudio TU refuses to compile for bare wasm32 (__wasm__ only)"

    checked=$((checked + 2))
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

# --- 3. SOURCE: each chain is EXACTLY its documented shape ---------------
#
# The chain arrays live in one #if/#elif/#else block in src/audio.c. This
# reads the block and compares each branch's kind SEQUENCE against the
# documented table (docs/audio.txt, and the comments at the block). It is
# a source check, not a compile check, because a wrong chain COMPILES and
# RUNS - it just falls through, silently, to the next entry.
#
# Exact shape, not "contains/omits miniaudio": the earlier check asserted
# only that the web chains named no miniaudio kind and the native one did.
# A chain that DROPPED the web sink from the wasm target, reordered
# entries, or put the web sink before the dummy on a target whose host
# never drains it (the silent-swallow hazard of #271) would have passed.
# The native row is the positive half that keeps the extraction honest -
# if it ever fails to extract, the other rows were meaningless.
chain_block=$(sed -n '/^#if defined(__wasi__)$/,/^#endif$/p' src/audio.c)
[ -n "$chain_block" ] || \
    fail "could not find the chain block in src/audio.c - this check would pass vacuously"

extract_chain() { # branch-open-pattern -> the kind sequence on one line
    printf '%s\n' "$chain_block" | awk -v pat="$1" '
        $0 == pat { inbranch = 1; next }
        inbranch && /^#(elif|else|endif)/ { inbranch = 0 }
        inbranch && /chain\[[0-9]+\] = \{/ { inarr = 1 }
        inarr { print }
        inarr && /\}/ { exit }
    ' | grep -o 'AME_AUDIO_BACKEND_[A-Z0-9_]*' | paste -sd' ' -
}

check_chain() { # name expected branch-open-pattern
    got=$(extract_chain "$3")
    if [ -z "$got" ]; then
        fail "could not extract the $1 chain - this check would pass vacuously"
    fi
    if [ "$got" != "$2" ]; then
        echo "--- the $1 chain ---" >&2; printf '  got:      %s\n' "$got" >&2
        printf '  expected: %s\n' "$2" >&2
        fail "the $1 chain is not its documented shape (docs/audio.txt)"
    fi
    echo "  ok: the $1 chain is exactly [$2]"
}

check_chain wasm \
    "AME_AUDIO_BACKEND_WEB AME_AUDIO_BACKEND_DUMMY" \
    '#if defined(__wasi__)'
check_chain emscripten \
    "AME_AUDIO_BACKEND_SDL3 AME_AUDIO_BACKEND_DUMMY" \
    '#elif defined(__EMSCRIPTEN__)'
check_chain native \
    "AME_AUDIO_BACKEND_SDL3 AME_AUDIO_BACKEND_MINIAUDIO AME_AUDIO_BACKEND_DUMMY" \
    '#else'

# The loop that WALKS the chains must derive its bound from the array.
# The shapes above pin the contents; they do not pin the walk - a
# hardcoded count desyncs the moment a chain's length changes (it did:
# a 3-entry bound over two 2-entry chains is an out-of-bounds read that
# neither clang nor this checker complained about). One grep, and the
# desync class stops at commit time.
grep -q 'sizeof chain / sizeof chain\[0\]) && !S.be' src/audio.c || \
    fail "the chain walk no longer derives its bound from the array - it can desync from the pinned shapes"
echo "  ok: the chain walk derives its bound from the array (sizeof form)"

echo "web_audio_guard_check: PASS ($checked web target(s) checked, 3 chain shapes pinned)"
