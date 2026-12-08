#!/bin/sh
# render_gl_surface_check.sh - the MONOTONIC GL-surface gate (W3a, #241).
#
# The rhi flip works through render.c's GL call sites group by group;
# this gate makes the progress measurable and the regression impossible:
# the raw GL call count in src/render.c may only go DOWN. A flip commit
# that forgets a group, or a change that adds GL calls to the core while
# the interface exists, fails here instead of silently growing the
# surface the flip has to walk.
#
# Counting rule: call sites (`gl[A-Z]...(`) on NON-COMMENT lines - prose
# in comments and message strings may name gl* freely, code may not call
# it. The pin is ZERO: the flip is complete, the table lives in
# rhi_gl.c, and any gl* call that reappears in render.c is a regression
# of the split.
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
PIN=0
n=$(grep -nE '\bgl[A-Z][A-Za-z0-9_]*\s*\(' "$ROOT/src/render.c" | grep -vE ':[[:space:]]*\*|:[[:space:]]*/\*|:[[:space:]]*//' | wc -l | tr -d ' ')
echo "render.c GL call sites: $n (pin $PIN)"
if [ "$n" -gt "$PIN" ]; then
    echo "::error::render.c's GL call surface GREW ($n > $PIN). The rhi flip" >&2
    echo "  moves calls OUT of the core (rhi.h's vocabulary); nothing adds them" >&2
    echo "  back. If a new GPU need appeared, grow rhi.h and this count falls." >&2
    exit 1
fi
echo "OK: the split holds (render.c calls no gl*; the table lives in rhi_gl.c)"
