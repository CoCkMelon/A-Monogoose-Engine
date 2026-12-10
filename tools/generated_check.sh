#!/bin/sh
# tools/generated_check.sh -- do the committed generated artifacts reproduce
# from this tree? (issue #220, generalized from tools/shader_bake_check.sh)
#
# WHY. A generated file whose input changed - or which was edited by hand -
# is invisible to every existing check: the build re-bakes and hides it, a
# fresh CI checkout re-runs the tool and hides it, and only the incremental
# build or a shipped binary ever sees the stale bytes (#118 shipped exactly
# that: a stale generated/shaders_gen.c with every PR check green). The gate
# is the (tool, inputs, outputs) table below, checked two ways:
#
#   1. BYTE-IDENTITY, always: regenerate into a temp dir and compare bytes
#      with the committed file. Any drift fails.
#   2. SAME-CHANGE-SET, when <base> <head> are given (the ci_drift_check.sh
#      shape): a change set that touches an input must carry the regenerated
#      outputs in the same range. Committing the input without the output is
#      the jam-failure mode this project keeps hitting.
#
# Each table row is:  label | inputs | outputs | how-to-check
# The how-to-check is either this repo's self-contained checker (level) or
# the dedicated bake gate (shaders). Rows that need a host library the drift
# job does not have (the font bakes need FreeType) print SKIP with the reason
# and do not fail - a gate that cannot run must not pretend to have run.
#
# USAGE
#   tools/generated_check.sh                  byte-identity only
#   tools/generated_check.sh <base> <head>    byte-identity + change-set rule
set -eu
cd "$(dirname "$0")/.."

base=${1:-}
head=${2:-}
zero=0000000000000000000000000000000000000000

fails=0

# --- byte-identity ---------------------------------------------------------
echo "generated artifact check (byte-identity)"

# row: level (tools/level_to_c.py, pure python)
if python3 tools/level_to_c.py assets/level/biscuit.json \
        --c examples/biscuit/level_gen.c \
        --h examples/biscuit/level_gen.h \
        --obj assets/level/biscuit.obj \
        --check; then
    :
else
    fails=$((fails + 1))
fi

# row: the WGSL module table (tools/shader_wgsl_gen_check.sh: the baked
# WGSL corpus tabulated for the wgpu build - SKIP-not-pass without
# glslang+naga, like every toolchain-dependent row here)
sh tools/shader_wgsl_gen_check.sh . || exit 1

# row: shaders (tools/shader_bake_check.sh: self-contained, compiles the
# baker with ${CC:-cc} and compares bytes)
if tools/shader_bake_check.sh .; then
    :
else
    fails=$((fails + 1))
fi

# row: font bakes (generated/font_atlas*.c|.h from assets/fonts/*.ttf via
# tools/bake_font*.c). The bakers are the single FreeType-touching TUs
# (find_package in tools/CMakeLists.txt); this gate runs in the drift job
# which has no FreeType, so the row is DECLARED but skipped here. The
# build-time bake still produces these; a --check shape for them lands when
# the check runs where the baker builds.
echo "  SKIP generated/font_atlas* (bake needs FreeType; runs in build jobs)"

# --- same-change-set rule --------------------------------------------------
if [ -z "$base" ] || [ -z "$head" ] || [ "$base" = "$zero" ]; then
    echo "generated artifact check: no base ref (new branch) - change-set rule skipped"
else
    changed=$(git diff --name-only "$base" "$head")
    # Coupling is for CONTENT inputs (the JSON, the shaders, the fonts):
    # editing the SOURCE must carry the regenerated outputs in the same
    # change set. TOOL edits are deliberately NOT coupled here - a tool
    # whose emit changes is already caught by byte-identity above (the
    # fresh generate with the new tool no longer matches the committed
    # bytes), and a tool edit that does NOT move outputs (like adding
    # --check) has no output diff to demand.
    couplings() {
        # $1 label, rest: inputs as grep -E patterns -> outputs as paths
        label=$1; shift
        ins=$1; outs=$2
        inhit=$(printf '%s\n' "$changed" | grep -E "$ins" || true)
        outhit=$(printf '%s\n' "$changed" | grep -E "$outs" || true)
        if [ -n "$inhit" ] && [ -z "$outhit" ]; then
            echo "GENERATED DRIFT FAIL ($label): input(s) changed with no regenerated output:"
            printf '%s\n' "$inhit" | sed 's/^/  /'
            echo "  regenerate and commit the output(s) in the same change set:"
            echo "  $3"
            fails=$((fails + 1))
        fi
    }
    couplings level '^assets/level/.*\.json$' \
        '^examples/biscuit/level_gen\.[ch]$|^assets/level/biscuit\.obj$' \
        "tools/level_to_c.py assets/level/biscuit.json --c examples/biscuit/level_gen.c --h examples/biscuit/level_gen.h --obj assets/level/biscuit.obj"
    couplings shaders '^shaders/' \
        '^generated/shaders_gen\.[ch]$' \
        "run the build (bake is a build step) and commit generated/shaders_gen.c/.h"
    couplings fonts '^assets/fonts/' \
        '^generated/font_atlas' \
        "run the build and commit generated/font_atlas*.c/.h"
fi

if [ "$fails" -ne 0 ]; then
    echo "generated artifact check: FAIL ($fails)"
    exit 1
fi
echo "generated artifact check: PASS"
