#!/bin/sh
# fp_pin_check.sh — the FP pin, made executable (issue #3 menu item 3).
#
# WHY THIS EXISTS. tools/golden_gate.sh's header records the falsifier
# (7676763170): five builds up to -ffast-math -O3 -march=native produced
# byte-identical captures, so the golden set CANNOT see FP-class changes and
# the pin is not what stands between a flag and a pixel. What the pin does
# protect is the PARITY claims (tests/test_math_cglm.c memcmp twins: SSE2
# vs scalar math.h paths, and the cglm oracle) - and those held "by absence
# of a flag, not by assertion" (7676583593): one future -march=x86-64-v3 in
# a global flag away from a silent bit-identity break. This gate has two
# parts: the assertion, and the matrix that keeps the finding honest.
#
# PART A — the guard bites. tests/test_math_cglm.c #errors on fast-math and
# (x86) FMA. Controls below compile it under those flags and REQUIRE the
# named error - a control that does not fire fails the script - and compile
# it under the pinned flags and require the guards silent. The fast-math
# control is the "mutation it is certain about" (7676612913): it is the
# positive control, and it is certain on every toolchain.
#
# PART B — the flag matrix. Four compiler configurations, ONE stack, and a
# within-run identity comparison of captures: no reference set, no --bless.
# (7676612913: an added axis must not ride golden_gate.sh's dual-stack
# single-hash inference; comparing configs inside one run keeps the stack
# out of the comparison entirely.) The pinned class (contract off/fast,
# -O3 -march=native) must agree capture-for-capture; -ffast-math is the
# POSITIVE CONTROL and must move game_shot.png (measured 2026-12-17: it
# does - the falsifier's battery was render_golden+biscuit only and missed
# memory_game's trig shadow penumbra). Both directions are asserted: a move
# inside the pinned class is the red that matters, and a positive control
# that stops firing is also red - a blind matrix is not proof of health.
#
# SCOPE. test_render's render_golden.png is the FP-cleanest capture (no
# window, no flip, no driver-rounding axis at all). game_shot.png and
# app_line_draw.ppm add the app paths (their stack axis is real but constant
# within a run). biscuit/walker are excluded for runtime, not principle.
# Building ONLY these targets keeps the fast-math config away from the
# parity TU, which must REFUSE to compile there (that is Part A's job).
#
# usage: sh tools/fp_pin_check.sh [repo-root]
set -eu
ROOT="${1:-.}"
cd "$ROOT"
CC="${CC:-cc}"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

fails=0
say() { printf '%s\n' "$*"; }
fail() { say "FAIL: $1"; fails=$((fails + 1)); }

say "FP PIN GATE"
say "  stack: $($CC --version 2>/dev/null | head -1)"
say "  root : $(pwd)"

# --- PART A: the parity-TU guards bite --------------------------------------
say ""
say "Part A: parity-TU guard controls"

# control 1 (always, every toolchain): -ffast-math must be refused.
if $CC -fsyntax-only -DAME_2D -ffast-math -Iinclude -Itests tests/test_math_cglm.c \
        2>"$TMP/fastmath.err"; then
    fail "control 1: -ffast-math compiled a parity TU - the guard is gone"
else
    if grep -q "fast-math inside a parity scope" "$TMP/fastmath.err"; then
        say "  ok   -ffast-math refused (guard: 'fast-math inside a parity scope')"
    else
        sed 's/^/    | /' "$TMP/fastmath.err" >&2
        fail "control 1: compile failed but NOT for the guard reason"
    fi
fi

# control 2 (x86 with FMA available): -march=native must be refused.
if $CC -mfma -dM -E -x c /dev/null 2>/dev/null | grep -qE 'define __FMA__ 1'; then
    if $CC -fsyntax-only -DAME_2D -march=native -Iinclude -Itests tests/test_math_cglm.c \
            2>"$TMP/fma.err"; then
        fail "control 2: -march=native compiled a parity TU - the FMA guard is gone"
    elif grep -q "FMA inside a parity scope" "$TMP/fma.err"; then
        say "  ok   -march=native refused (guard: 'FMA inside a parity scope')"
    else
        sed 's/^/    | /' "$TMP/fma.err" >&2
        fail "control 2: compile failed but NOT for the guard reason"
    fi
else
    say "  skip control 2 (no FMA on this toolchain/target; control 1 stands)"
fi

# control 3: under the PINNED flags the guards must be SILENT (a guard that
# fires on the pinned build is a false red, which teaches people to skip).
# The pin is the CMake pin: -ffp-contract=off AND -mno-fma where the
# toolchain has it. Measured on CI (Ubuntu gcc 15.2): __FMA__ is defined at
# the DEFAULT baseline there, so "the pinned build" must disarm FMA, not
# merely avoid enabling it (7676583593's "one -march away" was optimistic).
PIN_FLAGS="-ffp-contract=off"
if $CC -mno-fma -dM -E -x c /dev/null >/dev/null 2>&1; then
    PIN_FLAGS="-ffp-contract=off -mno-fma"
fi
$CC -fsyntax-only -DAME_2D $PIN_FLAGS -Iinclude -Itests tests/test_math_cglm.c \
    2>"$TMP/pinned.err" || true
if grep -q "inside a parity scope" "$TMP/pinned.err"; then
    sed 's/^/    | /' "$TMP/pinned.err" >&2
    fail "control 3: the guard fired on the PINNED build (false red)"
else
    say "  ok   pinned build silent ($PIN_FLAGS: guards do not false-fire)"
fi

# --- PART B: the flag matrix, within-run identity ---------------------------
say ""
say "Part B: flag matrix (4 configs, one stack, within-run identity)"

flags_for() {
    case "$1" in
        contract-off)  printf '%s' "-ffp-contract=off" ;;
        contract-fast) printf '%s' "-ffp-contract=fast" ;;
        native-o3)     printf '%s' "-O3 -march=native" ;;
        fast-math)     printf '%s' "-ffast-math" ;;
    esac
}
TARGETS="test_render memory_game line_draw"

# capture recipes are the golden recipe EXACTLY (ci.yml / golden_gate.sh
# header: A reference is (recipe, hash) - changing one breaks the other).
capture() { # build-dir capture-dir
    B="$1"; C="$2"
    mkdir -p "$C"
    ( cd "$C"
      "$B/tests/test_render" > test_render.log 2>&1 || { tail -3 test_render.log; exit 1; }
      test -s render_golden.png
      SDL_VIDEODRIVER=offscreen SDL_AUDIO_DRIVER=dummy \
        AME_FIXED_FRAME_DT=0.0166667 AME_SEED=1 \
        AME_SCREENSHOT=game_shot.png \
          timeout 60 "$B/examples/memory_game/memory_game" > game.log 2>&1 \
          || { tail -3 game.log; exit 1; }
      test -s game_shot.png
      SDL_VIDEODRIVER=offscreen SDL_AUDIO_DRIVER=dummy \
        AME_FIXED_FRAME_DT=0.0166667 AME_SEED=1 \
        AME_WINDOW_W=320 AME_WINDOW_H=180 AME_SHOT_FRAMES=8 AME_SHOT_NOFLIP=1 \
        AME_LINE_DEMO=1 AME_SHOT_PPM=app_line_draw.ppm \
          timeout -s KILL 60 "$B/examples/line_draw/line_draw" > line.log 2>&1 \
          || { tail -3 line.log; exit 1; }
      test -s app_line_draw.ppm )
}

for name in contract-off contract-fast native-o3 fast-math; do
    flags=$(flags_for "$name")
    say "  build $name ($flags)"
    cmake -S . -B "$TMP/b-$name" -G Ninja -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_C_FLAGS="$flags" > "$TMP/cfg-$name.log" 2>&1 \
        || { tail -5 "$TMP/cfg-$name.log"; fail "$name: configure failed"; continue; }
    ninja -C "$TMP/b-$name" $TARGETS > "$TMP/build-$name.log" 2>&1 \
        || { tail -5 "$TMP/build-$name.log"; fail "$name: build failed"; continue; }
    capture "$TMP/b-$name" "$TMP/cap-$name" \
        || { fail "$name: capture failed"; continue; }
done

sum_of() { md5sum < "$1" 2>/dev/null | cut -d' ' -f1; }

# The pinned class: whatever the build system may do, these three configs
# must agree capture-for-capture. A move here is the red that matters - it
# says a FLAG can change shipping pixels under the pin's own class.
for f in render_golden.png game_shot.png app_line_draw.ppm; do
    ref=""; refcfg=""
    for name in contract-off contract-fast native-o3; do
        sum=$(sum_of "$TMP/cap-$name/$f")
        [ -n "$sum" ] || { fail "$f: $name produced no capture"; continue; }
        if [ -z "$ref" ]; then
            ref="$sum"; refcfg="$name"; say "  $f  $refcfg  $sum"
        elif [ "$sum" != "$ref" ]; then
            fail "$f moved inside the pinned class: $name=$sum vs $refcfg=$ref"
        fi
    done
done

# The POSITIVE CONTROL (7676612913: the mutation the matrix must be certain
# about). Measured 2026-12-17 on this tree: -ffast-math moves game_shot.png
# (memory_game's shadow penumbra is trig/smoothstep presentation math, #311),
# while render_golden.png and app_line_draw.ppm do not move under ANY config.
# The falsifier (7676763170) tested only render_golden + biscuit - its
# "negative control failed to bite" finding is REFUTED for game_shot: the
# golden set does carry an FP-sensitive pixel, and the pin's flag discipline
# is load-bearing for REF_GAME_*. If this control stops firing, the finding
# changed AGAIN - the red is the news; re-derive, do not silence it.
sum_stable=$(sum_of "$TMP/cap-contract-off/game_shot.png")
sum_fm=$(sum_of "$TMP/cap-fast-math/game_shot.png")
if [ -z "$sum_fm" ] || [ -z "$sum_stable" ]; then
    fail "positive control: missing capture (stable=$sum_stable fast-math=$sum_fm)"
elif [ "$sum_fm" = "$sum_stable" ]; then
    fail "positive control did not fire: -ffast-math did not move game_shot.png - the matrix is blind again; re-derive the finding"
else
    say "  ok   positive control fired: game_shot.png moved under -ffast-math ($sum_stable -> $sum_fm)"
fi

say ""
if [ "$fails" -eq 0 ]; then
    say "PASS: guards bite (Part A); the pinned class is flag-identical and"
    say "the positive control fired (Part B)."
    say "Finding on record (updated 2026-12-17): the golden set is NOT blind -"
    say "game_shot.png carries an FP-sensitive pixel (memory_game's shadow"
    say "math) and -ffast-math moves it, so the pin's flag discipline is"
    say "load-bearing for REF_GAME_*. render_golden.png and app_line_draw.ppm"
    say "stay flag-insensitive (falsifier 7676763170 holds for those)."
    exit 0
fi
say "FAIL: $fails finding(s) - see above."
exit 1
