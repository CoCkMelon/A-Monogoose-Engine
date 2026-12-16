#!/bin/sh
# check.sh — prove include/ame/unity.h is a pure rename, not a wrapper.
#
# SCOPE (issue #6 ruling 7736083447: a BOUNDED fixture, not a gate on the
# world). PROVES, for the fixture TU:
#   1. both spellings of a hook resolve to the same symbol
#   2. the Unity names vanish at preprocessing (no extra symbols, no ABI)
#   3. aliased types are the engine's own types
# The two NEGATIVE CONTROLS at the bottom show the detection bites: a planted
# wrapper goes red, and a missing include fails VISIBLY - never a green skip.
# DOES NOT PROVE: repo-wide structure (nm -g is blind to static, so a
# same-named static function in another TU is invisible here), and symbol
# facts about one object say nothing about arbitrary code's semantics.
#
# Runs per toolchain: honours $CC (default cc); the controls use the same
# compiler as the positive fixture.
#
# usage: sh tools/unity_alias/check.sh [repo-root]
set -eu
ROOT="${1:-.}"
cd "$ROOT"
CC="${CC:-cc}"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

fail() {
    echo "FAIL: $1" >&2
    exit 1
}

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

# --- negative controls ------------------------------------------------------
# Gate taxonomy (issue #3): a check with no failing case is a hope. Each
# control plants the exact regression this fixture claims to catch and
# asserts the detector reports it. A control that does NOT fire fails the
# script: an undetectable regression is a broken fixture, not a pass.

# control A: a planted WRAPPER must go red. This TU undefines the alias and
# defines a real function under the Unity name - the "second set of symbols"
# the header forbids. The same symbol scan that passes the fixture must FLAG
# this object.
cat > "$TMP/planted_wrapper.c" <<'EOF'
#include <ame/ame_all.h>
#include <ame/unity.h>
#undef Awake
int Awake(void) { return app_init(); }   /* planted wrapper: a REAL symbol */
EOF
"$CC" -std=c2x -DAME_2D -Iinclude -c "$TMP/planted_wrapper.c" -o "$TMP/wrapper.o"
wsyms=$(nm -g "$TMP/wrapper.o" | awk '$2=="T"{print $3}')
printf '%s\n' "$wsyms" | grep -qx "Awake" || fail \
    "control A: planted wrapper NOT detected - the symbol scan cannot bite"
echo "OK control A: planted wrapper detected (Awake flagged in the symbol table)"

# control B: a missing include must fail VISIBLY, never skip to green. If
# this compile ever silently succeeded - or the script continued past the
# error without showing it - the fixture could skip past its own breakage
# and still report green (the flaw check2.sh was withdrawn for, 7736083447).
cat > "$TMP/missing_include.c" <<'EOF'
#include <ame/definitely_not_a_header_xyz.h>
int main(void) { return 0; }
EOF
if "$CC" -std=c2x -Iinclude -c "$TMP/missing_include.c" -o "$TMP/missing.o" \
        2>"$TMP/missing.err"; then
    fail "control B: a missing include compiled - the failure path is broken"
fi
# visibility IS the property under test: show the error, then require it to
# name the missing file (what a reader needs to attribute the red).
sed 's/^/    | /' "$TMP/missing.err" >&2
grep -q "definitely_not_a_header_xyz.h" "$TMP/missing.err" || fail \
    "control B: compile failed but the error does not name the missing file"
echo "OK control B: missing include fails visibly (error names the file)"
