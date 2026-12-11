#!/bin/sh
# gl_targets_check.sh - compile src/render.c for BOTH GL binding modes.
#
# WHY THIS EXISTS. The compute work below shipped three CI failures in a row,
# each one the same class: src/render.c compiles under two mutually exclusive
# configurations, and only one of them was ever built locally.
#
#   desktop        functions resolved through the loader table (AME_GL_FUNCS)
#   AME_GL_DIRECT  functions LINK directly; no loader, no PFNGL*PROC typedefs
#                  (web/WebGL2, Android, Apple)
#
# Round 1: GL_SHADER_STORAGE_BUFFER / GL_COMPUTE_SHADER / GL_ALL_BARRIER_BITS
#          are not defined by <GLES3/gl3.h>. Desktop: fine. Emscripten: error.
# Round 2: the compute function pointers were declared inside
#          #ifndef AME_GL_DIRECT. Desktop: fine. Emscripten/Android: error.
# Round 3: with the pointers hoisted, they became unused on the direct path -
#          -Wunused-variable under -Werror. Desktop: fine.
#
# All three were found by CI, minutes apart, and all three are reproducible
# with one command that takes under a second. That command is this file.
#
# Running it BEFORE the push is the entire point. It needs no SDL3, no EGL, no
# display and no linker - it is a syntax check of one translation unit in two
# configurations.
set -eu

ROOT="${1:-$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)}"
cd "$ROOT"

# clang PREFERRED, and not arbitrarily: measured, gcc and clang disagree about
# -Wunused-variable on a file-static function pointer that is assigned but
# never read (gcc: silent, clang: error). CI compiles this file with clang-19
# on every target, so a gate that used gcc would miss exactly the class of
# failure it was written for. Falls back to cc when clang is absent, and says
# so, because a weaker check that pretends to be the real one is worse than
# none.
if [ -n "${CC:-}" ]; then
    :
elif command -v clang >/dev/null 2>&1; then
    CC=clang
elif command -v clang-19 >/dev/null 2>&1; then
    CC=clang-19
else
    CC=cc
    echo "gl_targets: WARNING: no clang, falling back to $CC - the unused-" >&2
    echo "gl_targets: variable class is NOT reliably caught by gcc" >&2
fi
command -v "$CC" >/dev/null 2>&1 || { echo "gl_targets: no compiler ($CC)"; exit 1; }

# The GLES3 header the direct targets build against. Faked into the include
# path when the host has none, so this runs on a plain desktop checkout.
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
# No host GLES3 header required: the direct-bind configuration is compiled
# against src/gl_target_check_stub.h (see AME_GL_TARGET_CHECK in render.c). A
# check that needs a header it does not test is a check that refuses to run on
# most CI jobs - measured, the drift job has no GLES headers and exited 2.

fails=0
check() {
    label=$1
    shift
    # -Iexternal/khronos so the DESKTOP configuration can find GL/glcorearb.h:
    # the repo vendors that header under external/khronos (MIT, unedited, and
    # the reason the engine builds without a GL SDK), but src/render.c includes
    # it as <GL/glcorearb.h> on the generic path. A machine with no GL headers
    # installed therefore fails here for a reason that has nothing to do with
    # the change - measured on CI, where the drift job has no GL at all.
    if "$CC" -fsyntax-only -std=c2x -DAME_2D=1 -Iinclude -Igenerated \
             -Iexternal/khronos \
             -Wall -Wextra -Werror \
             -Wunused-function -Wunused-variable -Wunused-but-set-variable \
             -Wunused-parameter -Wunused-const-variable \
             "$@" src/render.c src/rhi_gl.c 2>"$TMP/err"; then
        echo "  ok   src/render.c + src/rhi_gl.c  [$label]"
    else
        echo "  FAIL src/render.c  [$label]"
        sed -n '1,12p' "$TMP/err" | sed 's/^/       /'
        fails=$((fails + 1))
    fi
}

# Only the BINDING MODE is varied. Running the full matrix of platform macros
# would need each platform's headers; these two configurations are the split
# that all three rounds of failures lived in.
check "desktop: loader table"
# __ANDROID__ AND AME_GL_DIRECT together: the header include is chosen by the
# platform macro (see the top of src/render.c), while AME_GL_DIRECT chooses the
# binding mode. Defining only one of them skips the GLES3 header entirely and
# every GL call becomes an implicit declaration - which is what this script
# reported on itself before it was fixed.
check "direct-bind: web / android / apple" -DAME_GL_DIRECT=1 -D__ANDROID__=1 \
      -DAME_GL_TARGET_CHECK=1
# WEB's own flag set, because a desktop or android syntax check does NOT cover
# it: the web bundle is compiled with -DAME_3D=1 and -DAME_INPUT_SDL=1, and the
# 3D component is what makes some helpers reachable/unreachable differently.
# Measured: a missing RP_MAYBE_UNUSED on the direct-bind branch was an
# unused-function ERROR on the emscripten job while this script stayed green,
# because every configuration here happened to be 2D. Cheap to run, and it is
# the difference between a gate and a spot check.
# (the script's outer -DAME_2D=1 must be overridden explicitly: ame.h refuses
# "2D and 3D both", and a plain -DAME_3D=1 leaves both defined.)
check "direct-bind: web flags (3D + SDL input)" -DAME_GL_DIRECT=1 \
      -D__EMSCRIPTEN__=1 -DAME_GL_TARGET_CHECK=1 -UAME_2D -DAME_3D=1 \
      -DAME_INPUT_SDL=1

if [ "$fails" -ne 0 ]; then
    echo "GL TARGET CHECK: FAIL ($fails configuration(s))"
    exit 1
fi
echo "GL TARGET CHECK: PASS"
