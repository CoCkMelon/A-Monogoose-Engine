#!/bin/sh
# tools/replay_parity_check.sh - the SAME memory_game replay, run on NATIVE and
# on wasm32-wasi, compared on STATE (field-wise) with METADATA compared
# separately, plus two controls.
#
# WHY (issue #6). "Replays are untouched" on the web is a sentence in
# src/app_web.c. What makes it a fact is running one replay on both targets and
# comparing what the simulation ended up with. That is all this gate does.
#
# WHAT IS COMPARED, AND WHY IT IS TWO COMPARISONS
#   meta   seed, steps, turns, picks, dt bits, input-sequence hash, over-flag
#   state  field-wise state hash (tools/replay_state_dump.c's schema), final
#          AND at every turn boundary
# A single hash over both cannot tell "the sim diverged" from "different run":
# N vs N+1 would "differ" for a trivial reason, and a different seed would be
# indistinguishable from a state divergence. The two are printed and judged
# separately, so a red names which one moved.
#
# THE CONTROLS (a gate that has not been shown to fail is a comment)
#   1. sensitivity  one pick changed to a different legal card -> STATE must change
#   2. metadata     a truncated run (cap hit) -> META must change and be reported
#                   as META, even though the state may also differ
# Control 1 is the one that matters most: without it, a dumper that printed a
# constant would pass this gate on both targets forever.
#
# SCOPE, STATED SO IT CANNOT BE UPGRADED
#   - one fixture (examples/memory_game), 4x4 grid, seed 1234, dt = 0.001f, run
#     to completion (a cap of 200000 steps exists only to bound a hung run, and
#     a completed game is REQUIRED — `over=1` on both targets)
#   - two toolchains: the host C compiler and `python3 -m ziglang cc -target wasm32-wasi`
#   - THE STATE SCHEMA IS HAND-MAINTAINED. A field added to mem_game without
#     being added to tools/replay_state_dump.c narrows what "state" means and
#     nothing will fail. Coverage is review-enforced, not automatic.
#   - a green result is evidence about THIS fixture on THESE builds. It is not
#     evidence that every browser replay is equal: the browser is not in this
#     loop, and the sim's step policy at the frame boundary is not exercised.
#
# MEASURED SENSITIVITY (recorded rather than assumed, because "the hash would
# catch it" is a claim like any other). With this fixture and this schema:
#   +1 ULP (1.1920929e-7 relative) in `g->t += dt`  -> state differs, and the
#       FIRST turn checkpoint already differs (checkpoint 1 of 54).
#   +1e-4 in the animation step (`MEM_FLIP_SPEED * dt`) -> state IDENTICAL.
# The second is not a weakness of the hash, it is a property of the fixture and
# worth knowing: `anim_done()` clamps `card[].angle` to exactly 180.0/0.0 when a
# flip completes, and the checkpoints are taken at turn boundaries, so the state
# is invariant to the animation RATE by construction. This gate therefore says
# nothing about "the flip looks the same", and it should not be quoted as if it
# did.
#
# REQUIRES: cc, node, and a zig that can target wasm32-wasi (`zig` on PATH or
# the pip `ziglang` module). Missing any of them is a FAIL here, not a skip —
# check_all.sh declares ZIG/NODE for this gate, so the normal path never
# reaches that message; it exists so a direct invocation cannot look green.
#
# USAGE: sh tools/replay_parity_check.sh [repo-root]
set -eu

ROOT="${1:-$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)}"
ROOT="$(CDPATH= cd -- "$ROOT" && pwd)"
cd "$ROOT"

CC="${CC:-cc}"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

SEED="${REPLAY_SEED:-1234}"
CAP="${REPLAY_CAP:-200000}"
MUTATED_CAP="${REPLAY_MUTATED_CAP:-5000}"

say()  { printf '%s\n' "$*"; }
fail() { printf 'FAIL: %s\n' "$*" >&2; exit 1; }

# --- toolchain, resolved and printed (a red must be attributable) ------------
command -v node >/dev/null 2>&1 || fail "node is required (the wasm module runs under node: tools/wasi_run.mjs)"
if command -v zig >/dev/null 2>&1; then
    WASMCC="zig"; ZIGVER="$(zig version 2>/dev/null || printf '?')"
elif python3 -m ziglang version >/dev/null 2>&1; then
    WASMCC="python3 -m ziglang"; ZIGVER="$(python3 -m ziglang version 2>/dev/null || printf '?')"
else
    fail "no wasm toolchain: need 'zig' on PATH or the pip 'ziglang' module (python3 -m ziglang version)"
fi
say "replay parity: cc=$($CC --version 2>/dev/null | head -1)"
say "replay parity: node=$(node --version) wasm=$ZIGVER"
say "replay parity: fixture=memory_game 4x4 seed=$SEED dt=0.001f cap=$CAP"

INCS="-Iinclude -Iexamples/memory_game"
SRC="examples/memory_game/mem_sim.c tools/replay_state_dump.c"

build_native() {   # $1 out, rest: -D...
    out="$1"; shift
    # shellcheck disable=SC2086
    $CC -std=c2x -O2 -Wall -Wextra -Werror -DAME_2D $INCS "$@" $SRC -o "$out" \
        || fail "native build failed: $out $*"
}
build_wasm() {     # $1 out, rest: -D...
    out="$1"; shift
    # shellcheck disable=SC2086
    $WASMCC cc -target wasm32-wasi -std=gnu2x -O2 -Wall -Wextra -Werror -DAME_2D $INCS "$@" $SRC -o "$out" \
        || fail "wasm build failed: $out $*"
}

# --- extractors: the value from ONE named line, never "first match wins" -----
# (The first draft of this script used `head -1` over any line containing
# `state=`, which silently returned the FIRST CHECKPOINT and compared it as the
# final state. It agreed on both targets, so it looked green.)
meta_val() { sed -n "s/^replay meta: .*$2=\([^ ]*\).*/\1/p" "$1" | head -1; }
final_state() { sed -n 's/^replay state: .*state=\(0x[0-9a-f]*\).*/\1/p' "$1" | head -1; }
all_checkpoints() { sed -n 's/^replay checkpoint: .*state=\(0x[0-9a-f]*\)$/\1/p' "$1" | tr '\n' ' '; }

# --- 1. the two builds of the SAME run --------------------------------------
build_native "$WORK/native" -DREPLAY_SEED="$SEED" -DREPLAY_CAP="$CAP" -DREPLAY_LABEL='"plain"'
build_wasm   "$WORK/wasm"   -DREPLAY_SEED="$SEED" -DREPLAY_CAP="$CAP" -DREPLAY_LABEL='"plain"'
"$WORK/native" > "$WORK/native.txt" 2>&1 || fail "the native run exited non-zero (see the transcript below)"
node tools/wasi_run.mjs "$WORK/wasm" > "$WORK/wasm.txt" 2>&1 || fail "the wasm run exited non-zero (see the transcript below)"

# A completed game is required: a run that hit the cap compares two truncated
# runs, which is a weaker thing than the claim this gate exists to make.
[ "$(meta_val "$WORK/native.txt" over)" = "1" ] || fail "the native replay did not finish within the cap ($CAP steps) - the fixture must run to completion"
[ "$(meta_val "$WORK/wasm.txt"   over)" = "1" ] || fail "the wasm replay did not finish within the cap ($CAP steps)"

ok=1
say "replay parity:"
say "  meta (what run this was):"
for f in seed steps turns picks dt_bits inputs over; do
    n=$(meta_val "$WORK/native.txt" "$f"); w=$(meta_val "$WORK/wasm.txt" "$f")
    say "    $(printf '%-8s' "$f") native=$n wasm=$w"
    [ "$n" = "$w" ] || ok=0
done
say "  state (where the run ended up):"
n=$(final_state "$WORK/native.txt"); w=$(final_state "$WORK/wasm.txt")
say "    final    native=$n wasm=$w"
[ "$n" = "$w" ] || ok=0
cn=$(all_checkpoints "$WORK/native.txt"); cw=$(all_checkpoints "$WORK/wasm.txt")
n_cn=$(printf '%s' "$cn" | wc -w | tr -d ' ')
say "    turns    $n_cn checkpoint(s) compared"
if [ "$cn" != "$cw" ]; then
    ok=0
    say "    first difference:"
    printf '%s\n%s\n' "$cn" "$cw" | awk 'NR==1{for(i=1;i<=NF;i++)a[i]=$i} NR==2{for(i=1;i<=NF;i++) if($i!=a[i]){printf "      checkpoint %d: native=%s wasm=%s\n", i, a[i], $i; exit}}'
fi
if [ "$ok" -ne 1 ]; then
    say "--- native transcript ---"; cat "$WORK/native.txt"
    say "--- wasm transcript ---";   cat "$WORK/wasm.txt"
    fail "native and wasm disagree on the replay of memory_game (the first differing checkpoint names the turn)"
fi

# --- 2. control 1: sensitivity to one consumed input -----------------------
build_native "$WORK/mutated" -DREPLAY_SEED="$SEED" -DREPLAY_CAP="$MUTATED_CAP" \
             -DREPLAY_MUTATE_INPUT=1 -DREPLAY_LABEL='"mutated"'
"$WORK/mutated" > "$WORK/mutated.txt" 2>&1 || fail "the mutated run exited non-zero"
base=$(final_state "$WORK/native.txt"); mut=$(final_state "$WORK/mutated.txt")
say "  control (sensitivity): one pick changed -> state $base -> $mut"
[ "$base" != "$mut" ] || fail "changing one consumed input did NOT change the state: this dumper cannot detect a divergence, so the parity comparison above proves nothing"

# --- 3. control 2: metadata compared separately from state -----------------
build_native "$WORK/truncated" -DREPLAY_SEED="$SEED" -DREPLAY_CAP=1000 -DREPLAY_LABEL='"truncated"'
"$WORK/truncated" > "$WORK/truncated.txt" 2>&1 || fail "the truncated run exited non-zero"
m_full=$(meta_val "$WORK/native.txt" steps); m_tr=$(meta_val "$WORK/truncated.txt" steps)
o_full=$(meta_val "$WORK/native.txt" over);  o_tr=$(meta_val "$WORK/truncated.txt" over)
say "  control (metadata): steps $m_full/$o_full vs $m_tr/$o_tr (steps,over) - must differ, and be reported as META"
[ "$m_full" != "$m_tr" ] || fail "the step count is not reaching the meta line: N and N+1 would be indistinguishable runs"
[ "$o_full" != "$o_tr" ] || fail "the completion flag is not reaching the meta line: a truncated run would look like a finished one"

say "replay parity check: OK (native == wasm32-wasi on meta, final state and all $n_cn turn checkpoints; both controls bite)"
