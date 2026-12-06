#!/bin/sh
# tools/probes/ma_uninit_window_probe.sh -- drive the #247 vendor-guard probe.
#
# The instrument (see ma_uninit_window_probe.c for the full argument):
#
#   * copy the vendored miniaudio.h into a temp directory,
#   * derive the UNGUARDED copy by putting upstream's line back,
#   * widen the check-then-act window on BOTH sides in both copies,
#   * build three variants and check each one behaves as the trace predicts.
#
# The vendored header is never modified: everything happens in a temp directory
# that is removed on exit, and the widening sits behind AME_WINDOW_TEST, which
# no shipping build defines.
#
# The probe fails loudly rather than reporting a green in two cases that
# otherwise look identical to a pass:
#   * the widening is missing from a copy (the instrument was never armed),
#   * the unguarded build does NOT fault (the window was not reached, so
#     "guarded survived" would prove nothing).
#
# Usage: tools/probes/ma_uninit_window_probe.sh        (defaults below)
#        ROUNDS_STOCK=0 tools/probes/...                skip the baseline phase
#
# Exit: 0 all three phases behaved as predicted, 1 the instrument did not fire
# (or a build failed), 2 prerequisites missing.

set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(CDPATH= cd -- "$here/../.." && pwd)
src="$here/ma_uninit_window_probe.c"
hdr="$root/external/miniaudio/miniaudio.h"
cc=${CC:-cc}

rounds_wide=${ROUNDS_WIDE:-50}
rounds_stock=${ROUNDS_STOCK:-200}

say() { printf '%s\n' "$*"; }
die() { printf 'probe: %s\n' "$*" >&2; exit 1; }

[ -f "$src" ] || die "missing $src"
[ -f "$hdr" ] || die "missing $hdr - run from a full checkout"

work=$(mktemp -d "${TMPDIR:-/tmp}/ma_window_probe.XXXXXX")
trap 'rm -rf "$work"' EXIT INT TERM

# ---------------------------------------------------------------- 1. variants
GUARD_LINE='ma_device_op_do_uninit(pDevice, pOp != NULL ? pOp->pCompletionEvent : NULL);'
PLAIN_LINE='ma_device_op_do_uninit(pDevice, pOp->pCompletionEvent);'

# unguarded: upstream's line, no guard. Exactly one replacement or we stop.
awk -v G="$GUARD_LINE" -v P="$PLAIN_LINE" '
    { i = index($0, G)
      if (i > 0) { n++; print substr($0, 1, i - 1) P substr($0, i + length(G)); next }
      print }
    END { if (n != 1) { printf("probe: expected exactly 1 guard line, found %d\n", n) > "/dev/stderr"; exit 1 } }
' "$hdr" > "$work/unguarded.h"

# guarded: the file exactly as shipped.
cp "$hdr" "$work/guarded.h"

# Widen BOTH sides of the window. A writer-side sleep alone does nothing: the
# reader is already blocked in the op queue by then and the push wakes it with
# a valid pOp. That version was built first and it survives.
widen() {
    awk '
      BEGIN { W = "ma_device_set_status(pDevice, ma_device_status_uninitialized);";
              R = "ma_blocking_mode blockingMode = MA_BLOCKING_MODE_BLOCKING;" }
      { print
        if (index($0, W) > 0) { nw++
            print "    #if defined(AME_WINDOW_TEST) && !defined(MA_NO_THREADING)"
            print "    ma_sleep(3);   /* AME WINDOW TEST writer: still sleeping when the reader looks */"
            print "    #endif" }
        if (index($0, R) > 0) { nr++
            print "        #if defined(AME_WINDOW_TEST) && !defined(MA_NO_THREADING)"
            print "        ma_sleep(1);   /* AME WINDOW TEST reader: arrive at the status read after the flip */"
            print "        #endif" } }
      END { if (nw != 1 || nr != 1) {
              printf("probe: widening anchors not unique (writer %d, reader %d)\n", nw, nr) > "/dev/stderr"
              exit 1 } }
    ' "$1" > "$2"
}

widen "$work/unguarded.h" "$work/unguarded_wide.h"
widen "$work/guarded.h"   "$work/guarded_wide.h"

# ------------------------------------------------- 2. the instrument is armed
# Every assertion below is one of the two silent no-ops this probe was built
# after: a widening that was never compiled, and a "clean" result that was a
# failed command. Never believe a result before these pass.
armed() { # file, description
    [ "$(grep -c 'AME WINDOW TEST writer' "$1")" -eq 1 ] || die "$2: writer widening missing"
    [ "$(grep -c 'AME WINDOW TEST reader' "$1")" -eq 1 ] || die "$2: reader widening missing"
    [ "$(grep -c '^ *#if defined(AME_WINDOW_TEST)' "$1")" -eq 2 ] || die "$2: widening not behind AME_WINDOW_TEST"
}
armed "$work/unguarded_wide.h" "unguarded_wide"
armed   "$work/guarded_wide.h"   "guarded_wide"

grep -q "$PLAIN_LINE" "$work/unguarded_wide.h" \
    || die "unguarded_wide: guard not removed (the unguarded build would not be unguarded)"
if grep -q 'pOp != NULL ? pOp->pCompletionEvent' "$work/unguarded_wide.h"; then
    die "unguarded_wide: guard still present - the control build is not a control"
fi
grep -q "$GUARD_LINE" "$work/guarded_wide.h" \
    || die "guarded_wide: vendor guard missing - is the tree past the #247 patch?"

# ------------------------------------------------------------------- 3. build
asan=""
if printf 'int main(void){return 0;}\n' > "$work/t.c" \
   && $cc -fsanitize=address "$work/t.c" -o "$work/t" 2>/dev/null; then
    asan="-fsanitize=address"
    say "sanitizer: -fsanitize=address"
else
    say "sanitizer: none (a plain SIGSEGV is still a fault)"
fi

# The harness is compiled with a two-line TU that names the header under test,
# so no shell quoting ever has to survive a -D.
build() { # header output extra-cflags...
    h=$1; out=$2; shift 2
    printf '#define PROBE_MINIAUDIO_H "%s"\n#include "%s"\n' "$h" "$src" > "$work/tu_$(basename "$out").c"
    # shellcheck disable=SC2086
    $cc -O1 -g $asan "$@" "$work/tu_$(basename "$out").c" -o "$out" -lpthread -ldl -lm \
        || die "build failed: $(basename "$out")"
}

say "building three variants (about a minute) ..."
build "$work/unguarded_wide.h" "$work/unguarded_wide" -DAME_WINDOW_TEST
build   "$work/guarded_wide.h"   "$work/guarded_wide" -DAME_WINDOW_TEST
build "$work/unguarded.h"        "$work/unguarded_stock"

# -------------------------------------------------------------------- 4. run
# run <bin> <rounds> <label> -> sets $status, $out, $err
run() {
    status=0
    ASAN_OPTIONS=detect_leaks=0 "$1" "$2" > "$work/$3.out" 2> "$work/$3.err" || status=$?
    out="$work/$3.out"; err="$work/$3.err"
}

say ""
say "phase 1/3  unguarded + widened window: must FAULT"
run "$work/unguarded_wide" "$rounds_wide" uw
if [ "$status" -eq 0 ]; then
    say "  ... it SURVIVED $rounds_wide rounds"
    say ""
    say "  INSTRUMENT DID NOT FIRE. The window was not reached, so nothing below"
    say "  is evidence either way. Do not report the guarded run as a pass."
    say "  Most likely causes, in the order seen while building this probe:"
    say "    - AME_WINDOW_TEST was not defined for this build (widening compiled out)"
    say "    - only the writer side was widened (the reader is blocked by then)"
    say "    - the header was built with MA_NO_THREADING (no device thread: no window)"
    exit 1
fi
sig=$(grep -o 'SEGV on unknown address 0x[0-9a-f]*' "$err" | head -1 || true)
[ -n "$sig" ] || sig=$(grep -o 'AddressSanitizer: [A-Z-]*' "$err" | head -1 || true)
[ -n "$sig" ] || sig="exit $status (no sanitizer signature)"
where=$(grep -o 'in ma_audio_thread[^ ]*' "$err" | head -1 || true)
say "  faulted: $sig ${where:+$where}"

if [ -n "$asan" ]; then
    case "$sig" in
        *0x000000000020*) say "  address 32 == offsetof(ma_device_op, pCompletionEvent): the predicted access" ;;
        *) say "  WARNING: faulted at an address other than 32 - the trace's access is not what fired" ;;
    esac
fi

say ""
say "phase 2/3  guarded + same widened window: must SURVIVE"
run "$work/guarded_wide" "$rounds_wide" gw
[ "$status" -eq 0 ] || die "guarded build failed too (exit $status) - see $err"
grep -q "SURVIVED $rounds_wide rounds" "$out" || die "guarded build did not finish its rounds"
say "  survived $rounds_wide rounds"

say ""
say "phase 3/3  unguarded, stock header (baseline: how often the natural window is hit)"
if [ "$rounds_stock" -gt 0 ]; then
    run "$work/unguarded_stock" "$rounds_stock" us
    if [ "$status" -eq 0 ]; then
        say "  survived $rounds_stock rounds - on this machine the natural window is not hit."
        say "  That is the honest reason the CI failure is 'not reproducible on a dev box'."
    else
        say "  FAULTED at round $(grep -c '^r' "$err" || echo '?') on a stock header, un-widened."
        say "  Rare and valuable: keep the artefacts, this is a natural reproduction."
    fi
else
    say "  skipped (ROUNDS_STOCK=0)"
fi

say ""
say "RESULT  unguarded+widened faults, guarded+widened does not: the guard is LOAD-BEARING."
say "        This does not measure the natural rate, and does not prove this was the CI crash."
