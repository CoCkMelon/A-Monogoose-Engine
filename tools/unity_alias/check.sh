#!/bin/sh
# check.sh — prove include/ame/unity.h is a pure rename, not a wrapper.
#
# Three properties, each of which fails loudly if someone later "improves" the
# aliases into functions, wrappers, or a second set of symbols:
#   1. both spellings of a hook resolve to the same symbol
#   2. the Unity names vanish at preprocessing (no extra symbols, no ABI)
#   3. aliased types are the engine's own types
#
# usage: sh tools/unity_alias/check.sh [repo-root]
set -eu
ROOT="${1:-.}"
cd "$ROOT"
CC="${CC:-cc}"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

"$CC" -std=c2x -DAME_2D -Iinclude -c tools/unity_alias/test_alias.c -o "$TMP/alias.o"

# 1 + 2: the engine's names are what the linker sees; the Unity names are gone.
syms=$(nm -g "$TMP/alias.o" | awk '$2=="T"{print $3}')
for want in app_init app_loop app_fixed app_render; do
    printf '%s\n' "$syms" | grep -qx "$want" || {
        echo "FAIL: expected engine symbol '$want' missing from the object" >&2
        echo "      the alias is not a pure rename" >&2
        exit 1
    }
done
for bad in Awake Setup FixedUpdate OnRender; do
    if printf '%s\n' "$syms" | grep -qx "$bad"; then
        echo "FAIL: '$bad' leaked into the symbol table - it is not an alias" >&2
        exit 1
    fi
done

# 3: the test program asserts same-pointer and same-type at runtime.
if [ -x "$TMP/alias.o" ]; then :; fi
"$CC" -std=c2x -DAME_2D -Iinclude tools/unity_alias/test_alias.c -o "$TMP/alias"
"$TMP/alias" || {
    echo "FAIL: runtime check failed (alias types or pointers disagree)" >&2
    exit 1
}

echo "OK: aliases are a pure rename (engine symbols kept, Unity names erased)"
echo "    engine symbols: $(printf '%s' "$syms" | tr '\n' ' ')"
