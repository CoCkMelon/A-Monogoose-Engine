#!/bin/sh
# tools/shader_bake_check.sh -- is generated/shaders_gen.c the bake of the
# shaders currently in shaders/?
#
# WHY THIS EXISTS. PR #118 added shaders/geom_expand.comp, added it to
# AME_SHADER_FILES, and committed the kernel, the C side and the test - but the
# regenerated generated/shaders_gen.c was never in the commit. Every check went
# green anyway:
#
#   - the local build re-baked, so tests/test_compute_geometry passed;
#   - CI starts from a fresh checkout, the bake output is absent, so bake_shaders
#     is rebuilt and the custom command runs, and it passed there too;
#   - the goldens are pixel hashes of the QUAD path, which does not use the
#     baked table for geometry, so nothing moved.
#
# The failure only appeared on trunk AFTER the merge, on the incremental build:
# "geom_expand.comp is not baked". The committed table is an input to every build
# that does not happen to re-run the custom command, so a stale one is a real
# defect that no existing gate could see. A clean clone that uses the committed
# table - or any developer's second build - hits it.
#
# WHAT IT DOES. Runs the real baker over the real shader list into a temporary
# directory and compares the BYTES. Not the timestamps, not the sizes: the table
# is a C array of string literals, so byte equality is exactly the property that
# matters. Comparing content also means a harmless reordering of the file list
# fails here - which is correct, because the order is part of the table.
#
# WHY IT DOES NOT NEED A BUILD SYSTEM. bake_shaders.c is one file with no
# dependencies beyond libc, so it compiles with ${CC:-cc} in about a second. That
# keeps this in the drift job, which has no GL, no SDL3 and no package installs.
#
# The shader list is READ OUT OF tools/CMakeLists.txt rather than duplicated
# here. A duplicated list would drift from the real one and then this gate would
# compare the bake of the wrong set and still say PASS.
set -eu
root=${1:-.}
cd "$root"

[ -f tools/CMakeLists.txt ] || { echo "shader_bake_check: no tools/CMakeLists.txt under $root"; exit 2; }
[ -f generated/shaders_gen.c ] || {
    echo "SHADER BAKE FAIL: generated/shaders_gen.c is missing."
    echo "  Run the build (the bake is a build step) and commit the result."
    exit 1
}

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT INT TERM

${CC:-cc} -std=c2x -O0 -o "$tmp/bake_shaders" tools/bake_shaders.c 2>"$tmp/cc.log" || {
    echo "SHADER BAKE FAIL: tools/bake_shaders.c did not compile"
    sed 's/^/  /' "$tmp/cc.log"
    exit 2
}

# The list lives between `set(AME_SHADER_FILES` and the closing paren, which
# SHARES a line with the last filename (`... common/dsdf.glsl)`), so the paren
# is stripped rather than used to end the block - the first version dropped
# that line and silently compared a bake of 11 modules against a table of 14.
sed -n '/^set(AME_SHADER_FILES/,/)/p' tools/CMakeLists.txt \
    | sed '1d' | sed 's/)[[:space:]]*$//' > "$tmp/files"
[ -s "$tmp/files" ] || {
    echo "SHADER BAKE FAIL: could not read AME_SHADER_FILES out of tools/CMakeLists.txt"
    echo "  If the variable was renamed, update this gate with it."
    exit 2
}

nfiles=0
set --
while read -r line; do
    for sh in $line; do
        [ -n "$sh" ] || continue
        name=${sh##*/}
        [ -f "shaders/$sh" ] || {
            echo "SHADER BAKE FAIL: shaders/$sh is listed in AME_SHADER_FILES but does not exist"
            exit 1
        }
        set -- "$@" "$name=$root/shaders/$sh"
        nfiles=$((nfiles + 1))
    done
done < "$tmp/files"

echo "shader bake check: $nfiles modules, rebaking into a temp dir"
"$tmp/bake_shaders" "$tmp/shaders_gen" "$@"

if cmp -s "$tmp/shaders_gen.c" generated/shaders_gen.c; then
    echo "  ok   generated/shaders_gen.c matches a fresh bake of shaders/"
else
    echo
    echo "SHADER BAKE FAIL: generated/shaders_gen.c is NOT the bake of shaders/"
    echo "  A shader changed, was added to AME_SHADER_FILES, or was removed, and"
    echo "  the committed table was not regenerated. A fresh CI checkout re-runs"
    echo "  the bake and hides this; an incremental build does not, and then the"
    echo "  engine loads a stale module (the #118 failure: \"geom_expand.comp is"
    echo "  not baked\" on trunk while every PR check was green)."
    echo "  Fix: run the build, then commit generated/shaders_gen.c and .h."
    echo "  differing lines:"
    diff "$tmp/shaders_gen.c" generated/shaders_gen.c | head -20 | sed 's/^/    /'
    exit 1
fi
echo "SHADER BAKE: PASS"
