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
# Updated from 9e27c0f1bc0bb79f679adefec10efb16 after fixing #150 (an OOB read
# of S.btns[AME_KEY_RETURN] in src/input.c:any_transition() was phantom-pressing
# BF_ACT_ADVANCE and dismissing the opening dialogue before frame 40).
# Verified byte-for-byte in CI job 144435617227 and local clean builds.
REF_BISCUIT=4189d2cdd5e33ad3d75c090950244cc7
REF_BISCUIT_SIZE=1555215
# RE-RECORDED WITH THE VSHADOW SWAP, STACK-NAMED LIKE line_draw. memory_game
# now draws its card shadows as a 50%-alpha blended coverage quad, so the
# capture carries blended colours and lands in the same driver-rounding
# class the REF_LINE_DRAW note measures. Re-recorded again with the
# travel-scaled penumbra (sharper contact shadows). Two known stacks:
#
#   ac50a09626a836a1f7ebda702a4a2675 / 210751  ubuntu-latest, Mesa 24.x llvmpipe
#   472225f50d14e2451d0922627a65bfad / 210387  Debian 13, Mesa 25.0.7 llvmpipe
#
# MEASURED, NOT ASSUMED (pixel diff of the two captures): 5 of 921,600
# pixels differ, EVERY one by exactly 1/255 in one channel (the sharp
# shadows left almost no wide blend bands for the drivers to round
# differently; the pre-sharpness captures differed on 170 px). The CPU
# side is not the source - the sharper shadows left fewer wide blend
# bands for the driver to round. A THIRD hash on the same capture is a
# code change and fails.
#
# WHAT WAS HERE AND WHY IT IS GONE (issue #3). This block used to continue:
# "the coverage field is byte-identical under gcc -O0/-O3 and clang -O2/-O3 on
# the probe scene (md5 8993d783...)". That sentence was TRUE and UNCHECKABLE,
# which made it worse than absent: no script, test or artifact in the tree
# produced or reproduced that hash, so `git log -S'8993d783'` finds it typed
# by hand into a comment-only commit (51fe0c1) - re-measured once in a prior
# session and retyped. tools/dead_constant_check.sh now fails on exactly this
# shape: a hash that appears nowhere but inside a comment.
#
# The claim is not abandoned, it is scheduled. It becomes real when the FP
# pin gets a pixel it actually protects: raymarch_arcade's CPU shader pinned
# deterministic (AME_FIXED_FRAME_DT fixes its only temporal input) and a
# committed probe that re-runs the four compiler configurations. Until that
# command exists the sentence stays deleted, because a dead claim in a gate
# file costs more than no claim - it makes the file look maintained.
REF_GAME_CI=ac50a09626a836a1f7ebda702a4a2675
REF_GAME_CI_SIZE=210751
REF_GAME_MESA25=472225f50d14e2451d0922627a65bfad
REF_GAME_MESA25_SIZE=210387
REF_RENDER=3b3a6c3c2981b22f8b3fedb6f517067b
# THE REFERENCE SET IS LISTED HERE ON PURPOSE, as a comment, because a constant
# that appears exactly once in the tree is indistinguishable from a dead one
# (tools/dead_constant_check.sh enforces that rule). These five are the
# tool's own references; every one is compared below, and this index exists so
# a reader (and the lint) can see the whole set in one place instead of
# discovering that REF_RENDER is only mentioned once, at its use site.
#   REF_BISCUIT  4189d2cd...  biscuit_shot.ppm
#   REF_GAME_CI  ac50a096...  game_shot.png, Mesa 24.x llvmpipe
#   REF_GAME_MESA25 472225f5... game_shot.png, Mesa 25.0.7 llvmpipe
#   REF_RENDER   3b3a6c3c...  render_golden.png
#   REF_TEXT_PAD 0c10f8bf...  app_text_pad.ppm
# REF_RENDER has no run history recorded above because it has been stable since
# the gate was introduced; it is the ONLY reference whose capture path
# (test_render, no window, no flip) has no driver-rounding axis at all.
# App captures (ci.yml, 320x180). line_draw and text_pad are pinned; the
# evidence is 3 local runs AND a CI run agreeing byte-for-byte.
#   app_line_draw.ppm  REF_LINE_DRAW_CI / REF_LINE_DRAW_MESA25 (below)
#   app_text_pad.ppm   0c10f8bf70faedec6255869f311b7189
#
# The OLD line_draw reference (76cfd78a...) is deliberately NOT quoted here.
# It was a BLANK FRAME - one colour across all 57 600 pixels, because headless
# there is no mouse and line_draw only draws where the mouse has been held. It
# was pinned, compared and reported ok for months while being incapable of
# regressing. Quoting its hash would be quoting a constant that no longer names
# anything real; the story is in the REF_LINE_DRAW note below, which is where a
# reader looks for it. See tools/dead_constant_check.sh for why a lone hash in
# prose is a defect in its own right.
#
# raymarch_arcade IS NOT PINNED AND MUST NOT BE: it produced a DIFFERENT hash
# on every one of 3 consecutive local runs (361bf1eb..., c6bff9c5..., and the
# runner's 09de22cb...). Whatever drives its frame is time- or iteration-
# dependent, so a reference for it would go red on schedule and teach people to
# ignore this gate. It is captured and its hash printed; gating it needs the
# non-determinism fixed first, which is a separate job.
# REF_LINE_DRAW REPLACED. The old reference 76cfd78a... was a BLANK FRAME -
# one colour (0x14171f, the clear colour) across all 57 600 pixels - because
# line_draw draws only where the mouse has been held and headless there is no
# mouse. It was pinned, compared, and reported ok for months while being
# incapable of regressing: any renderer, correct or not, produced the identical
# picture. The app now draws a deterministic order-sensitive demo scene when
# AME_LINE_DEMO=1 (a staircase of overlapping translucent quads, distinct tints,
# ONE bucket), and THAT is what is pinned below.
#
# Evidence for the new reference, taken at the CI geometry (320x180, 8 frames,
# AME_LINE_DEMO=1): reproduced twice back to back, identical (b2ee0e36...), and
# mutation-tested - reversing arrival order in the scatters changes the capture
# (check: 20 distinct colours, 36000 non-clear pixels, so the frame is a real
# scene and not a nearly-blank one either). See the AME_LINE_DEMO comment block
# in examples/line_draw/line_app.c.
#
# THE GEOMETRY IS PART OF THE REFERENCE. The first attempt pinned the 800x600
# capture (8a44a39d...) while CI captures at 320x180, and the gate failed on the
# size - correctly. A reference is (recipe, hash), never just a hash.
# REF_LINE_DRAW RE-RECORDED IN LINEAR SPACE - AND STACK-NAMED. line_draw is
# the sRGB pipeline showcase: it boots with ame_rp_desc.srgb = true
# (docs/color.txt), because AME_LINE_DEMO draws overlapping TRANSLUCENT
# quads - exactly the case the old pipeline got wrong. The corrected picture
# is captured here as a (recipe, stack, hash) triple, because the pipeline's
# driver-side conversions (blend decode/encode on the SRGB8_ALPHA8 target,
# clear encode, texture decode) are DRIVER math and the two llvmpipe stacks
# this project draws on round them differently:
#
#   01f87e782edeb10807febf949fc72ad3  ubuntu-latest, Mesa 24.x llvmpipe
#   4b547f1863215b3940e604810750f723  Debian 13, Mesa 25.0.7 llvmpipe
#
# MEASURED, NOT ASSUMED (pixel diff of the two captures): 9360 of 57600
# pixels differ, EVERY one by exactly 1/255 in one channel (blended colours;
# no structural difference). Everything flag-OFF is byte-identical across
# both stacks (text_pad 0c10f8bf, biscuit_shot 4189d2cd, game ee291510,
# render 3b3a6c3c - captured on both), which is the pipeline's shipping
# contract and why this variance is confined to .srgb = true pixels.
#
# Evidence per hash (the gate's recipe, 320x180):
#   * 01f87e78: two independent CI runs agree, and within a run the
#     CPU-sort, AME_SORT_PIPELINE and AME_NO_COMPUTE captures are byte-
#     identical to it;
#   * 4b547f18: three consecutive local runs agree, CPU-sort == pipeline
#     sort byte-identical;
#   * mutation for BOTH stacks: flipping .srgb back off reproduces the
#     PREVIOUS reference b2ee0e36282bb4530306f9b4336b54d0 byte-for-byte -
#     the delta is the pipeline and nothing else.
# A THIRD hash is a code change; either known hash is a known stack. That
# is the strongest claim that is true here - a hardware GPU's sRGB LUTs
# round differently again, and no golden can be cross-hardware exact.
REF_LINE_DRAW_CI=01f87e782edeb10807febf949fc72ad3
REF_LINE_DRAW_MESA25=4b547f1863215b3940e604810750f723
REF_TEXT_PAD=0c10f8bf70faedec6255869f311b7189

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

# --- game_shot.png: two stack-named hashes (see REF_GAME_CI comment) -----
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
    elif [ "$sum" = "$REF_GAME_CI" ] && [ "$size" = "$REF_GAME_CI_SIZE" ]; then
        say "  ok   game_shot.png  $sum (size $size) [CI/Mesa 24.x]"
    elif [ "$sum" = "$REF_GAME_MESA25" ] && [ "$size" = "$REF_GAME_MESA25_SIZE" ]; then
        say "  ok   game_shot.png  $sum (size $size) [Mesa 25.0.7]"
    else
        say "  FAIL game_shot.png md5 is $sum (size $size)"
        say "       known stacks: $REF_GAME_CI / $REF_GAME_CI_SIZE = CI/Mesa 24.x,"
        say "                     $REF_GAME_MESA25 / $REF_GAME_MESA25_SIZE = Mesa 25.0.7"
        say "       (see the header: blended shadow colours round differently on"
        say "       the two llvmpipe stacks, measured 170 px at 1/255; the field"
        say "       itself is compiler-stable. A third hash is a code change.)"
        say "       Find the change; do not re-record to make this pass."
        fails=$((fails + 1))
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

# --- app captures: two pinned, one deliberately not -----------------------
# app_line_draw accepts EITHER known stack hash (see the REF_LINE_DRAW_CI
# comment: the sRGB pipeline's driver-side conversions round differently on
# Mesa 24.x vs 25.x; a third hash is a code change and fails).
for pair in "app_line_draw.ppm:$REF_LINE_DRAW_CI/$REF_LINE_DRAW_MESA25" "app_text_pad.ppm:$REF_TEXT_PAD"; do
    f=${pair%%:*}
    ref=${pair#*:}
    P="$BUILD/$f"
    if ! have "$P"; then
        say "  FAIL $f is MISSING from $BUILD"
        say "       CI runs this app headlessly; no file means it did not reach"
        say "       its capture frame."
        fails=$((fails + 1))
    else
        sum=$(md5_of "$P")
        if [ "${GOLDEN_RECORD:-0}" = "1" ]; then
            say "  record $f  md5=$sum"
        elif [ "$sum" != "${ref%%/*}" ] && [ "$sum" != "${ref##*/}" ]; then
            say "  FAIL $f md5 is $sum"
            say "       reference            $ref"
            if [ "$ref" != "${ref%%/*}" ] || [ "$ref" != "${ref##*/}" ]; then
                say "       (two known stack hashes: ${ref%%/*} = CI/Mesa 24.x,"
                say "        ${ref##*/} = Mesa 25.0.7; anything else is a change)"
            fi
            fails=$((fails + 1))
        else
            say "  ok   $f  $sum"
        fi
    fi
done
# raymarch_arcade: captured and printed, never judged. Stated as a fact about
# the code, not an oversight - see the REF_ comment at the top.
if have "$BUILD/app_raymarch_arcade.ppm"; then
    say "  --   app_raymarch_arcade.ppm  md5=$(md5_of "$BUILD/app_raymarch_arcade.ppm")  (UNPINNABLE: non-deterministic, see header)"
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
