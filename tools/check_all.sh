#!/bin/sh
# tools/check_all.sh - ONE local entry point for every gate in the tree.
#
# WHY THIS EXISTS (issue #3). There are 21 tools/*_check.sh and 77 add_test
# registrations, and until now no single command ran them. The cost of that gap
# was measured, not argued: a DEAD ASSERTION lived in CI for months (tools/smoke
# .sh's flavor pin, which parsed to `null`), and four more pieces of evidence
# turned out to be true-as-written and guarding nothing. A local aggregator that
# runs every gate with its pin armed fails at COMMIT time, not three pushes
# later - and it is the only artefact in this tree that makes a dead check
# impossible to keep, because a gate that nobody runs is indistinguishable from
# a gate that passes.
#
# WHAT IT IS NOT: tools/smoke.sh. That is a packaged-artifact test (unpacks the
# release tarball, audits dynamic deps, replays determinism) and it is the
# OPPOSITE phase - it runs after packaging, on the shipped bytes. This runs
# against the source tree, before commit. Both are needed; neither substitutes.
#
# WHY GATES ARE GROUPED, NOT ALPHABETICAL. Cost is wildly uneven: the pure
# source-analysis gates are seconds, an SDLop wasm build is minutes, and the
# Chromium ones need a browser. Running them in cost order means `--fast` gives
# a usable pre-commit loop and a full run gives the same list nothing missing.
# The groups are also the dependency order the gates themselves document
# ("REQUIRES tools/web_sdlop_check.sh to have run first"), so a full run is
# legitimately sequential, not lazily sequential.
#
# THE PREREQUISITE QUESTION (worth reading once). Several web gates need
# git/cmake/ninja/node/zig and a Chromium, and web_capture_parity_check.sh
# needs naga. Rather than SKIP those silently - a silent skip is how a gate
# stops existing - this script distinguishes three outcomes per gate:
#
#     PASS    exit 0
#     FAIL    non-zero
#     ABSENT  a declared prerequisite binary is not on PATH
#
# ABSENT is reported and does NOT fail the run, but it is PRINTED LOUDLY IN THE
# SUMMARY WITH THE EXACT THING THAT IS MISSING, and --strict turns every ABSENT
# into a failure (use it when you believe you have the full toolchain). The
# rule from issue #3 applies to the aggregator itself: a gate that silently did
# not run is worth less than a gate that is not there, because it looks green.
#
# USAGE
#   sh tools/check_all.sh                 # everything, cost order
#   sh tools/check_all.sh --fast          # source analysis only (seconds)
#   sh tools/check_all.sh --list          # what would run, and its group
#   sh tools/check_all.sh --strict        # ABSENT (missing prereq) is a failure
#   sh tools/check_all.sh --only <name>   # one gate, by its short name
#   sh tools/check_all.sh -h
#
# EXIT: 0 all selected gates passed or were excused; 1 any FAIL (or ABSENT under
# --strict); 2 usage error.
set -u

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$ROOT" || exit 2

FAST=0
LIST=0
STRICT=0
ONLY=""

while [ $# -gt 0 ]; do
    case "$1" in
        --fast)   FAST=1 ;;
        --list)   LIST=1 ;;
        --strict) STRICT=1 ;;
        --only)
            [ $# -ge 2 ] || { printf 'check_all: --only needs a gate name\n' >&2; exit 2; }
            ONLY=$2; shift ;;
        -h|--help)
            sed -n '2,50p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
        *)
            printf 'check_all: unknown argument: %s\n' "$1" >&2; exit 2 ;;
    esac
    shift
done

# ---------------------------------------------------------------------------
# The gate table. EXACTLY four tab-separated fields, no more, no less:
#   group  short-name  script  prereqs
#
# There is deliberately NO args column: an argument is a property of the GATE,
# not of the run, and it is derived from the script name in gate_args() below.
# An args column that is empty on 22 of 22 rows is a column that will one day
# be filled in on one row and silently shift every field after it - which is
# exactly what happened to the first draft of this table.
#
# group   1 = source analysis (seconds, no toolchain beyond python3/sh)
#         2 = native build/test surface
#         3 = web/wasm (needs zig+node; a real build each time)
#         4 = browser (needs Chromium; the slowest, most flake-prone)
#
# (A group 5 for opt-in gates CI does not run was here for web_bundle_check.sh,
# which needed emsdk 7.0.1. Trunk deleted that gate in 2cf91a8 - it rebuilt
# with emcc, removed in S6, and iterated docs/games/*.js, replaced by *.wasm -
# so the group is gone rather than left as an empty promise of a category.)
# prereqs space-separated capability tokens (PY, CMAKE, NINJA, NODE, ZIG,
#         WASMCC, CHROME); empty means none beyond POSIX sh. Tokens are checked
#         by have_prereq() and each names its own install in the failure text.
#
# ORDER WITHIN A GROUP IS SIGNIFICANT where a gate documents a prerequisite
# (web_sdlop_check -> web_gl_check / web_boot_check; web_rhi_wgpu_check ->
# web_capture_parity_check / web_boot_check --gpu). Keep the table in that
# order; the runner trusts it rather than re-deriving the DAG.
# ---------------------------------------------------------------------------
GATES='
1	dead_constant	dead_constant_check.sh	PY
1	ci_drift	ci_drift_check.sh	PY
1	emscripten_gone	emscripten_gone_check.sh	PY
1	generated	generated_check.sh	PY
1	shader_bake	shader_bake_check.sh	PY
1	shader_wgsl_gen	shader_wgsl_gen_check.sh	PY
1	wgsl_reflect	wgsl_reflect_check.sh	PY
1	gl_targets	gl_targets_check.sh	PY
1	gl_abi	gl_abi_check.sh	PY
1	audio_guard	web_audio_guard_check.sh	PY WASMCC
2	render_gl_surface	render_gl_surface_check.sh	CMAKE NINJA
2	fp_pin	fp_pin_check.sh	CMAKE NINJA
2	sdlop_platform	sdlop_platform_check.sh	CMAKE NINJA PY WAYLAND
3	web_audio	web_audio_check.sh	NODE ZIG
# The replay-parity gate is the one non-web gate that needs a wasm target:
# it runs the SAME fixture natively and under wasm32-wasi and compares state.
3	replay_parity	replay_parity_check.sh	CC NODE ZIG
3	web_audio_pump	web_audio_pump_check.sh	NODE ZIG PY
3	web_sdlop	web_sdlop_check.sh	CMAKE NINJA NODE ZIG
3	web_gpu	web_gpu_check.sh	CMAKE NINJA NODE ZIG
3	web_gl	web_gl_check.sh	CMAKE NINJA NODE ZIG
3	web_rhi_wgpu	web_rhi_wgpu_check.sh	CMAKE NINJA NODE ZIG PY
3	web_site_smoke	web_site_smoke_check.sh	NODE
4	web_boot	web_boot_check.sh	CMAKE NINJA NODE CHROME
4	web_capture_parity	web_capture_parity_check.sh	CMAKE NINJA NODE CHROME PY
1	unity_alias	unity_alias/check.sh	CC
1	api_census	api_census_check.sh	PY
'

# --- prerequisite resolution ------------------------------------------------
# One function per token so the "what is missing" message is exact and the
# message names the install, not just the absence.
have_prereq() {
    case "$1" in
        PY)     command -v python3 >/dev/null 2>&1 ;;
        CMAKE)  command -v cmake   >/dev/null 2>&1 ;;
        NINJA)  command -v ninja   >/dev/null 2>&1 ;;
        NODE)   command -v node    >/dev/null 2>&1 ;;
        # Same three escapes the web gates document: a zig on PATH, the pip
        # ziglang module (invoked as `python3 -m ziglang`), or a WASI SDK /
        # SDLop-provided compiler the gates accept instead.
        ZIG)    command -v zig >/dev/null 2>&1 \
                || python3 -m ziglang version >/dev/null 2>&1 ;;
        # emcc/ziglang are the only two toolchains web_audio_guard_check.sh
        # will accept; a bare WASI SDK is NOT enough for it (measured: the gate
        # fails with "no web toolchain found" even with WASI_SDK_PATH set), so
        # declaring it here would be the exact mismatch this table must avoid.
        WASMCC) command -v emcc >/dev/null 2>&1 \
                || python3 -m ziglang version >/dev/null 2>&1 ;;
        # SDLop's windowing drivers need their headers at BUILD time (unlike
        # stock SDL3), which is why CI has a dedicated apt step for them.
        WAYLAND) pkg-config --exists wayland-client >/dev/null 2>&1 ;;
        CHROME) [ -n "${CHROME_PATH:-}" ] && [ -x "${CHROME_PATH:-/nonexistent}" ] ;;
        CC)     command -v "${CC:-cc}" >/dev/null 2>&1 ;;
        *)      return 0 ;;
    esac
}

missing_prereqs() {
    _miss=""
    for _p in $1; do
        have_prereq "$_p" || _miss="$_miss $_p"
    done
    printf '%s' "${_miss# }"
}

# The toolchain actually in use, printed once at the top. This exists because of
# a real false red: web_audio_check.sh failed on WASI imports that CI does not
# see, and the cause was the ZIG VERSION (CI installs an unpinned `ziglang`,
# which resolved to 0.17.1 while the box had 0.13). Nothing in the failure text
# said "zig", so the gate looked broken when the box was. Every red from a gate
# here should be attributable without guesswork, so the versions go on screen.
print_toolchain() {
    printf 'check_all: toolchain\n'
    printf '    python3   %s\n' "$(python3 --version 2>&1 | sed 's/^Python //')"
    _z=$(command -v zig 2>/dev/null && zig version 2>/dev/null) \
        || _z=$(python3 -m ziglang version 2>/dev/null) || _z='(none)'
    printf '    zig       %s\n' "${_z:-(none)}"
    printf '    node      %s\n' "$(node --version 2>/dev/null || echo '(none)')"
    printf '    cmake     %s\n' "$(cmake --version 2>/dev/null | head -1 | sed 's/cmake version //' || echo '(none)')"
    printf '    ninja     %s\n' "$(ninja --version 2>/dev/null || echo '(none)')"
    printf '    chrome    %s\n' "${CHROME_PATH:-(unset - the browser gates will not run)}"
}

print_prereq_help() {
    case "$1" in
        PY)     printf 'python3' ;;
        CMAKE)  printf 'cmake' ;;
        NINJA)  printf 'ninja' ;;
        NODE)   printf 'node (and npm)' ;;
        ZIG)    printf 'zig (pip install ziglang, or export WASI_SDK_PATH)' ;;
        WASMCC) printf 'a wasm C toolchain (pip install ziglang, or emcc on PATH)' ;;
        WAYLAND) printf 'SDLop build deps (apt install libwayland-dev wayland-protocols libxkbcommon-dev libgbm-dev libdrm-dev libegl1-mesa-dev)' ;;
        CHROME) printf 'Chromium (%s)' 'export CHROME_PATH=/path/to/chrome' ;;
        *)      printf '%s' "$1" ;;
    esac
}

# --- argument per gate -------------------------------------------------------
# Gates are NOT uniform, and the first draft of this script assumed they were:
# passing the root to ci_drift_check.sh made it do `base=$1; head=$2` under
# `set -eu` and die with "1: parameter not set" - a red that says nothing about
# the tree. Three shapes exist:
#
#   ROOT        most gates: `[ROOT]`, defaulting to the repo root. ABSOLUTE on
#               purpose - web_capture_parity_check.sh does `cd`s of its own and
#               a relative "." resolves somewhere else (measured trap).
#   RANGE       ci_drift_check.sh / generated_check.sh take `<base> <head>`.
#               The all-zero base is the script's OWN documented "new branch,
#               pass" path, so a missing trunk falls back to it rather than
#               inventing a range.
#   NOARG       web_audio_check.sh: `wasm-ld: cannot open output file .` when
#               given an argument (measured), so it takes none.
gate_args() {
    case "$1" in
        web_audio_check.sh)
            printf '' ;;
        ci_drift_check.sh|generated_check.sh)
            printf '%s %s' "$RANGE_BASE" "$RANGE_HEAD" ;;
        *)
            printf '%s' "$ROOT" ;;
    esac
}

# The range for RANGE gates: what CI would pass on a pull request against trunk.
# ame-next-trunk is the source of truth (issue #3's own framing), so
# trunk..HEAD is the local equivalent of a PR range.
RANGE_BASE=0000000000000000000000000000000000000000
RANGE_HEAD=$(git -C "$ROOT" rev-parse HEAD 2>/dev/null || printf 'HEAD')
if git -C "$ROOT" rev-parse --verify --quiet ame-next-trunk >/dev/null 2>&1; then
    RANGE_BASE=ame-next-trunk
elif git -C "$ROOT" rev-parse --verify --quiet origin/ame-next-trunk >/dev/null 2>&1; then
    RANGE_BASE=origin/ame-next-trunk
fi

# --- main loop ---------------------------------------------------------------
n_pass=0; n_fail=0; n_absent=0; n_skip=0
failed_names=""
absent_names=""

printf 'check_all: root %s\n' "$ROOT"
[ "$LIST" -eq 0 ] && print_toolchain
[ "$FAST" -eq 1 ] && printf 'check_all: --fast (group 1 only: source analysis)\n'
[ "$STRICT" -eq 1 ] && printf 'check_all: --strict (a missing prerequisite fails)\n'
printf '\n'

# Iterate the table. IFS is set to tab so the multi-field rows split correctly
# while the ARGS column may be empty; leading/trailing blank lines are skipped.
# NOTE the read contract, because it cost a debugging session: a row with FEWER
# fields than read names leaves the extra variables UNSET, not empty, and under
# `set -u` that kills the loop SILENTLY mid-pipe - the run looks like it ended
# early for no reason. The first draft of this script did exactly that:
# audio_guard got a prerequisite list it never received, so it ran unprepared
# and went red for a reason that had nothing to do with the tree. Two defences,
# both kept: every row carries the same four fields, and every read variable
# defaults with ${x:-} so a malformed row degrades to "no prerequisites"
# instead of aborting. _extra exists only to catch a fifth field.
printf '%s\n' "$GATES" | while IFS='	' read -r grp name script prereqs _extra; do
    grp=${grp:-}; name=${name:-}; script=${script:-}; prereqs=${prereqs:-}
    [ -z "$name" ] && continue
    if [ -n "$ONLY" ] && [ "$ONLY" != "$name" ]; then
        continue
    fi
    if [ "$FAST" -eq 1 ] && [ "$grp" != "1" ]; then
        continue
    fi

    if [ "$LIST" -eq 1 ]; then
        printf '  g%s  %-20s %s\n' "$grp" "$name" "$script"
        continue
    fi

    miss=$(missing_prereqs "${prereqs:-}")
    if [ -n "$miss" ]; then
        printf '  ABSENT  %-20s missing:%s\n' "$name" "$miss"
        for m in $miss; do
            printf '            -> %s\n' "$(print_prereq_help "$m")"
        done
        printf '%s\n' "$name" >> "$ROOT/.check_all_absent"
        continue
    fi

    printf '\n=== %s (%s) ===\n' "$name" "$script"
    t0=$(date +%s)
    # shellcheck disable=SC2086  # args/prereqs are word-split on purpose
    if sh "tools/$script" $(gate_args "$script") ; then
        printf -- '--- PASS %s (%ss)\n' "$name" "$(( $(date +%s) - t0 ))"
        printf '%s\n' "$name" >> "$ROOT/.check_all_pass"
    else
        printf -- '--- FAIL %s (%ss)\n' "$name" "$(( $(date +%s) - t0 ))" >&2
        printf '%s\n' "$name" >> "$ROOT/.check_all_fail"
    fi
done

# The while loop above runs in a subshell (a piped read), so results are
# exchanged through the three list files rather than shell variables. The
# lists are removed on read: a stale list from a previous run must never be
# mistaken for this run's result.
if [ "$LIST" -eq 1 ]; then
    exit 0
fi

p=0; f=0; a=0
[ -f "$ROOT/.check_all_pass" ]   && p=$(wc -l < "$ROOT/.check_all_pass")
[ -f "$ROOT/.check_all_fail" ]   && f=$(wc -l < "$ROOT/.check_all_fail")
[ -f "$ROOT/.check_all_absent" ] && a=$(wc -l < "$ROOT/.check_all_absent")

printf '\n================ check_all summary ================\n'
printf '  pass %s   fail %s   absent %s\n' "$p" "$f" "$a"
if [ "$f" -gt 0 ]; then
    printf '  FAILED:\n'
    sed 's/^/    - /' "$ROOT/.check_all_fail"
fi
if [ "$a" -gt 0 ]; then
    printf '  DID NOT RUN (prerequisite missing - these are NOT green):\n'
    sed 's/^/    - /' "$ROOT/.check_all_absent"
fi

rm -f "$ROOT/.check_all_pass" "$ROOT/.check_all_fail" "$ROOT/.check_all_absent"

if [ "$f" -gt 0 ]; then
    exit 1
fi
if [ "$a" -gt 0 ] && [ "$STRICT" -eq 1 ]; then
    printf '  --strict: %s gate(s) did not run\n' "$a"
    exit 1
fi
if [ "$a" -gt 0 ]; then
    printf '\n  NOTE: %s gate(s) did not run. That is not the same as passing.\n' "$a"
    printf '  Re-run with --strict to make it a failure.\n'
fi
printf '  OK\n'
exit 0
