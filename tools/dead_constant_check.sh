#!/bin/sh
# tools/dead_constant_check.sh - wrapper for the recorded-constant lint.
#
# WHY THIS EXISTS (issue #3). Four pieces of evidence in this tree turned out to
# be true-as-written and guarding nothing, all with the same shape: a number
# recorded where no command ever produces or compares it. The sharpest case was
# golden_gate.sh's "byte-identical under gcc -O0/-O3 and clang -O2/-O3 (md5
# 8993d783...)" - a compiler matrix recorded as PROSE, re-typed by hand inside a
# comment-only commit, that nothing in the tree could verify or refute.
#
# The agreed rule: any recorded constant must be produced or compared by a
# command that exists. The checkable half of that rule is one grep deep - a hash
# that appears NOWHERE but inside a comment is a number somebody typed once.
# See tools/dead_constant_check.py for the rule, the deliberate exemptions
# (narrated history and dated CI-run observations, both counted and printed),
# and the negative control that keeps this gate from being decorative.
#
# USAGE: sh tools/dead_constant_check.sh [root]
# Exit:  0 clean, 1 dead constants found, 2 usage/IO.
set -eu
ROOT="${1:-$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)}"
exec python3 "$ROOT/tools/dead_constant_check.py" "$ROOT"
