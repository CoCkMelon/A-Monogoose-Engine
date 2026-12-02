#!/bin/sh
# tools/golden_gate.sh -- compare the headless render captures to a reference.
#
# WHY THIS EXISTS (issue #6, docs/render.txt). ci.yml uploaded game_shot.png,
# render_golden.png and biscuit_shot.ppm as ARTIFACTS and never compared them to
# anything. A whole class of defect therefore shipped invisibly: the S3 commit
# dropped `.clear` at 9 of 17 sites, reached MERGE, and changed pixels on 6 of 9
# goldens - a whole background colour, 97.6%-98.4% of every frame. Nothing went
# red. An artifact nobody diffs is a screenshot, not a test.
#
# WHY IT IS SAFE TO GATE NOW. The old comment in ci.yml said comparing was
# blocked: a reference set existed but "was captured on a different machine than
# this runner, so its mesa/llvmpipe is not this one's", and the plan was to
# "read the md5 this line prints across several runs, then commit a reference
# captured HERE if it is stable".
#
# That measurement is done. biscuit_shot.ppm across EIGHT independent linux
# runner invocations, spanning 2026-12-01T11:15Z to 22:37Z and two merged PRs
# (#91, #92), printed the SAME md5 every time:
#
#     run 46634612010 (87bba619) 9e27c0f1bc0bb79f679adefec10efb16
#     run 46638230671 (9c9298a3) 9e27c0f1bc0bb79f679adefec10efb16
#     run 46638320764 (f17bfa2a) 9e27c0f1bc0bb79f679adefec10efb16
#     run 46646389821 (334f2a46) 9e27c0f1bc0bb79f679adefec10efb16
#     run 46649975162 (75ba840a) 9e27c0f1bc0bb79f679adefec10efb16
#     run 46653509456 (4d559e93) 9e27c0f1bc0bb79f679adefec10efb16
#     run 46657352020 (154abf17) 9e27c0f1bc0bb79f679adefec10efb16
#     run 46761728939 (4b18cd93) 9e27c0f1bc0bb79f679adefec10efb16
#
# So the environment is stable under the pinned recipe (AME_FIXED_FRAME_DT +
# AME_SEED + AME_SHOT_NOFLIP), which is the precondition the old comment asked
# for. A differing hash is therefore a CODE change, not runner noise.
#
# The reference below was NOT taken from a different machine. It was reproduced
# byte-for-byte in a clean local build using the same pinned recipe, and that
# build agreed with all eight runner captures.
#
# THE OTHER TWO CAPTURES (game_shot.png, render_golden.png). These were left
# unpinned by the first version of this gate, because CI never printed a hash
# for either and there was therefore no evidence to pin. ci.yml now prints both
# on every linux run, and the evidence is in:
#
#     run 46866052563 attempt 1 (41423b8e)  ee291510... / 3b3a6c3c...
#     run 46866052563 attempt 2 (41423b8e)  ee291510... / 3b3a6c3c...
#     run 46895522692         (8ab9e29a)    ee291510... / 3b3a6c3c...
#
# Three independent invocations, two commits, identical to the byte - and both
# reproduce in a clean local build. That is the same bar biscuit_shot cleared.
# They are pinned below.
#
# USAGE
#   tools/golden_gate.sh <build-dir>          compare
#   GOLDEN_RECORD=1 tools/golden_gate.sh <dir>   print what is there (no verdict)
#
# Exit: 0 pass or record mode, 1 mismatch, 2 the capture is missing entirely.
set -u

BUILD=${1:-build}
REF_BISCUIT=9e27c0f1bc0bb79f679adefec10efb16
REF_BISCUIT_SIZE=1555215
REF_GAME=ee291510d3294bccd2f426233cf2a58d
REF_GAME_SIZE=158842
REF_RENDER=3b3a6c3c2981b22f8b3fedb6f517067b

fails=0

have() { [ -f "$1" ]; }

md5_of() { md5sum < "$1" | cut -d' ' -f1; }

say() { printf '%s\n' "$*"; }

say "GOLDEN GATE ($BUILD)"

# --- biscuit_shot.ppm: pinned, with 8 runs of evidence -----------------------
B="$BUILD/biscuit_shot.ppm"
if ! have "$B"; then
    say "  FAIL biscuit_shot.ppm is MISSING from $BUILD"
    say "       The capture step wrote nothing, so there is nothing to compare."
    say "       A missing capture is a failure, never a skip: the whole point of"
    say "       this gate is that an absent or unchecked image cannot pass."
    fails=$((fails + 1))
else
    size=$(wc -c < "$B" | tr -d ' ')
    sum=$(md5_of "$B")
    if [ "${GOLDEN_RECORD:-0}" = "1" ]; then
        say "  record biscuit_shot.ppm  size=$size  md5=$sum"
    elif [ "$size" != "$REF_BISCUIT_SIZE" ]; then
        say "  FAIL biscuit_shot.ppm size is $size, reference is $REF_BISCUIT_SIZE"
        say "       A size change means the FRAME SIZE or pixel format moved,"
        say "       which invalidates the hash comparison below it."
        fails=$((fails + 1))
    elif [ "$sum" != "$REF_BISCUIT" ]; then
        say "  FAIL biscuit_shot.ppm md5 is $sum"
        say "       reference                $REF_BISCUIT"
        say "       The runner is stable under this recipe (8/8 runs, see the"
        say "       header), so a different hash means the PIXELS changed. Find"
        say "       the change; do not re-record the reference to make this pass."
        say "       Re-recording turns the gate into a rubber stamp, which is the"
        say "       state issue #6 exists to get out of."
        fails=$((fails + 1))
    else
        say "  ok   biscuit_shot.ppm  $sum (size $size)"
    fi
fi

# --- game_shot.png: pinned, 3 runs -----------------------------------------
G="$BUILD/game_shot.png"
if ! have "$G"; then
    say "  FAIL game_shot.png is MISSING from $BUILD"
    say "       The smoke step runs the game headlessly and writes this; if no"
    say "       file is here the game did not reach its screenshot frame."
    fails=$((fails + 1))
else
    size=$(wc -c < "$G" | tr -d ' ')
    sum=$(md5_of "$G")
    if [ "${GOLDEN_RECORD:-0}" = "1" ]; then
        say "  record game_shot.png  size=$size  md5=$sum"
    elif [ "$size" != "$REF_GAME_SIZE" ]; then
        say "  FAIL game_shot.png size is $size, reference is $REF_GAME_SIZE"
        fails=$((fails + 1))
    elif [ "$sum" != "$REF_GAME" ]; then
        say "  FAIL game_shot.png md5 is $sum"
        say "       reference            $REF_GAME"
        say "       Three runner invocations and a clean local build agreed on"
        say "       the reference (see header), so the PIXELS changed. Find the"
        say "       change; do not re-record to make this pass."
        fails=$((fails + 1))
    else
        say "  ok   game_shot.png  $sum (size $size)"
    fi
fi

# --- render_golden.png: pinned, 3 runs -------------------------------------
R="$BUILD/render_golden.png"
if ! have "$R"; then
    say "  FAIL render_golden.png is MISSING from $BUILD"
    say "       Written by 'ctest render' (WORKING_DIRECTORY is the build dir)."
    fails=$((fails + 1))
else
    sum=$(md5_of "$R")
    if [ "${GOLDEN_RECORD:-0}" = "1" ]; then
        say "  record render_golden.png  size=$(wc -c < "$R" | tr -d ' ')  md5=$sum"
    elif [ "$sum" != "$REF_RENDER" ]; then
        say "  FAIL render_golden.png md5 is $sum"
        say "       reference              $REF_RENDER"
        say "       Same rule as above: the reference is measured, not assumed."
        fails=$((fails + 1))
    else
        say "  ok   render_golden.png  $sum (size $(wc -c < "$R" | tr -d ' '))"
    fi
fi

say ""
if [ "$fails" -ne 0 ]; then
    say "GOLDEN GATE: FAIL ($fails)"
    exit 1
fi
if [ "${GOLDEN_RECORD:-0}" = "1" ]; then
    say "GOLDEN GATE: RECORDED (no verdict)"
    exit 0
fi
say "GOLDEN GATE: PASS"
exit 0
