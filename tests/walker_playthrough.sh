#!/bin/sh
# S19 (verify S17+S18): a scripted play-through of the walker fixture level
# with screenshots at fixed frames. Re-runnable evidence, not a golden gate:
#
#   sh tests/walker_playthrough.sh [BIN] [OUTDIR]
#     BIN   default: build/examples/walker/walker
#     OUTDIR default: /tmp/walker-playthrough   (two run dirs are written)
#
# The script drives the actor with AME_WALKER_INPUT (walker_app.c): spawn ->
# walk into the occluder wall (through the Vis_only pane), turn, walk back
# across the T_pad trigger (asserted), jump once, climb the two curb tiers
# (step-up 0.5 then 0.5) and stand on the top. Screenshots are captured at
# fixed frames 1, 120, 165, 300, 440, 520, 559 via AME_SHOT_PPM/FRAMES
# (one shot per run, the engine's capture contract).
#
# Asserted per run:
#   - AME_FIXED_FRAME_DT logs what it REPLACED (the declared loop policy and
#     the threading model): a capture run must never differ from a normal run
#     with nothing in the log.
#   - the level bake line, the QA script line, and the scripted pad enter.
#   - every shot: 960x540 P6 with the multi-line header, exact byte size.
# Asserted across runs:
#   - the whole shot set is byte-identical (same binary, same inputs, same
#     fixed dt -> same bytes; that is the determinism proof).
set -e

BIN="${1:-build/examples/walker/walker}"
OUT="${2:-/tmp/walker-playthrough}"
FRAMES="1 120 165 300 440 520 559"
SHOT_BYTES=1555215   # 15-byte header + 960*540*3

[ -x "$BIN" ] || { echo "walker_playthrough: no executable at $BIN" >&2; exit 2; }

# The scripted walk. Steps are 60 Hz fixed frames (AME_FIXED_FRAME_DT below).
# Events land one step after their marker (the input atomics latch in
# in_begin_step); the phase boundaries account for it.
#   0-149   walk -Z into wall A (Vis_only pane is draw-only), stop at it
#   150-159 turn 180 deg (MX = -pi/0.0032 over 10 steps)
#   160-329 walk +Z across the T_pad trigger (enter ~step 287), jump at 200
#   330-339 turn to face +X
#   340-443 walk +X alongside the pad
#   444-453 turn to face -Z
#   454-518 walk -Z into curb 1 (step-up 0.5 <= step_height 0.55)
#   519-528 turn to face +X
#   529-559 walk +X up curb 2 (0.5 -> 1.0), stand on top
SCRIPT="0:UP:1;150:UP:0"
i=150; while [ $i -le 159 ]; do SCRIPT="$SCRIPT;$i:MX:-98.1748"; i=$((i+1)); done
SCRIPT="$SCRIPT;160:UP:1;200:JUMP:1;201:JUMP:0;330:UP:0"
i=330; while [ $i -le 339 ]; do SCRIPT="$SCRIPT;$i:MX:49.0874"; i=$((i+1)); done
SCRIPT="$SCRIPT;340:UP:1;444:UP:0"
i=444; while [ $i -le 453 ]; do SCRIPT="$SCRIPT;$i:MX:49.0874"; i=$((i+1)); done
SCRIPT="$SCRIPT;454:UP:1;519:UP:0"
i=519; while [ $i -le 528 ]; do SCRIPT="$SCRIPT;$i:MX:-49.0874"; i=$((i+1)); done
SCRIPT="$SCRIPT;529:UP:1;560:UP:0"

# headless, exactly the CI shot recipe (ci.yml, biscuit shot step)
SDL_VIDEODRIVER=offscreen SDL_AUDIO_DRIVER=dummy LIBGL_ALWAYS_SOFTWARE=1 \
AME_WINDOW_W=960 AME_WINDOW_H=540 AME_FIXED_FRAME_DT=0.0166667 AME_SEED=1 \
AME_WALKER_INPUT="$SCRIPT"
export SDL_VIDEODRIVER SDL_AUDIO_DRIVER LIBGL_ALWAYS_SOFTWARE \
       AME_WINDOW_W AME_WINDOW_H AME_FIXED_FRAME_DT AME_SEED AME_WALKER_INPUT

run_once() {
    d="$1"
    rm -rf "$d"
    mkdir -p "$d"
    for f in $FRAMES; do
        AME_SHOT_PPM="$d/shot_$f.ppm" AME_SHOT_FRAMES="$f" AME_SHOT_NOFLIP=1 \
            timeout -s KILL 60 "$BIN" > "$d/run_$f.log" 2>&1
    done
}

check_run() {
    d="$1"
    # AME_FIXED_FRAME_DT must print what it replaced (S19's parenthetical)
    grep -q "REPLACES the declared" "$d"/run_559.log \
        || { echo "FAIL: no REPLACES line in $d/run_559.log" >&2; exit 1; }
    grep -q "NO logic thread" "$d"/run_559.log \
        || { echo "FAIL: REPLACES line lost the threading model" >&2; exit 1; }
    grep -q "walker: baked " "$d"/run_559.log \
        || { echo "FAIL: no level bake line" >&2; exit 1; }
    grep -q "walker: QA input script loaded" "$d"/run_559.log \
        || { echo "FAIL: QA input script not loaded" >&2; exit 1; }
    grep -q "walker: pad enter 1" "$d"/run_300.log \
        || { echo "FAIL: scripted pad enter missing before frame 300" >&2; exit 1; }
    grep -q "engine shot -> " "$d"/run_559.log \
        || { echo "FAIL: no shot log" >&2; exit 1; }
    for f in $FRAMES; do
        p="$d/shot_$f.ppm"
        [ -f "$p" ] || { echo "FAIL: missing $p" >&2; exit 1; }
        [ "$(stat -c%s "$p")" = "$SHOT_BYTES" ] \
            || { echo "FAIL: $p is $(stat -c%s "$p") bytes, want $SHOT_BYTES" >&2; exit 1; }
        # the multi-line PPM header (P6\n960 540\n255\n, 15 bytes) - compared
        # byte-wise: $(...) strips trailing newlines and would always differ
        printf 'P6\n960 540\n255\n' > "$d/.hdr"
        head -c 15 "$p" | cmp -s - "$d/.hdr" \
            || { echo "FAIL: $p header is not the multi-line P6 form" >&2; exit 1; }
    done
}

echo "walker_playthrough: run 1"
run_once "$OUT/run1"
check_run "$OUT/run1"
echo "walker_playthrough: run 2 (determinism)"
run_once "$OUT/run2"
check_run "$OUT/run2"

for f in $FRAMES; do
    cmp -s "$OUT/run1/shot_$f.ppm" "$OUT/run2/shot_$f.ppm" \
        || { echo "FAIL: shot_$f.ppm differs between runs" >&2; exit 1; }
done

echo "walker_playthrough: PASS (7 shots x 2 runs byte-identical, ${SHOT_BYTES} bytes each)"
for f in $FRAMES; do
    echo "  frame $f  md5 $(md5sum < "$OUT/run1/shot_$f.ppm" | cut -d' ' -f1)"
done
grep "REPLACES the declared" "$OUT/run1/run_559.log" | head -1
grep "walker: pad enter" "$OUT/run1/run_559.log" | head -1
