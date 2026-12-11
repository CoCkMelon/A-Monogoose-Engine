#!/bin/sh
# tools/shader_wgsl_gen_check.sh - the WGSL module table's drift row.
#
# generated/shaders_wgsl_gen.c/.h is generated ARTIFACT (committed): the
# baked WGSL corpus as the engine's module table, the wgpu build's
# counterpart to generated/shaders_gen.c. This check re-bakes and
# re-tabulates into a temp dir and byte-compares with the committed
# files - the same discipline as tools/shader_bake_check.sh, so a stale
# table with every other check green is impossible.
#
# The bake needs glslangValidator AND naga (the pinned toolchain CI's
# web-shaders job installs). Where they are absent the row prints SKIP
# with the reason - NEVER a silent pass (a skip that looks green is how
# a generated artifact goes stale unnoticed).
set -eu
ROOT="${1:-$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)}"
cd "$ROOT"

for t in glslangValidator naga; do
    if ! command -v "$t" >/dev/null 2>&1; then
        echo "  SKIP generated/shaders_wgsl_gen* (bake needs $t; runs in the web-shaders job)"
        exit 0
    fi
done

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

python3 tools/shader_wgsl_bake.py shaders "$tmp/wgsl" --gen "$tmp/shaders_wgsl_gen" \
    >"$tmp/bake.log" 2>&1 || {
    echo "SHADER WGSL TABLE FAIL: the bake failed:"
    tail -5 "$tmp/bake.log"
    exit 1
}

ok=1
for f in shaders_wgsl_gen.c shaders_wgsl_gen.h; do
    if ! cmp -s "$tmp/$f" "generated/$f"; then
        echo "SHADER WGSL TABLE FAIL: generated/$f is NOT the tabulation of the baked WGSL"
        diff "generated/$f" "$tmp/$f" | head -20 || true
        ok=0
    fi
done
[ "$ok" = 1 ] || {
    echo "  A module changed, the flavor keys changed, or the table was edited by hand."
    echo "  Fix: python3 tools/shader_wgsl_bake.py shaders <scratch> --gen generated/shaders_wgsl_gen"
    exit 1
}
echo "  ok   generated/shaders_wgsl_gen.c/.h match a fresh bake + tabulation"
echo "WGSL TABLE: PASS"
