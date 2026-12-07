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
# Counting rule: call sites only (`gl[A-Z]...(`), comments excluded by
# construction - a prose mention has no paren. The pin is the count at
# the G4/G5 checkpoint; lower the pin as groups land; the gate's end
# state is 0 and the pin removed (the table lives in rhi_gl.c).
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
PIN=124
n=$(grep -oE '\bgl[A-Z][A-Za-z0-9_]*\s*\(' "$ROOT/src/render.c" | wc -l | tr -d ' ')
echo "render.c GL call sites: $n (pin $PIN)"
if [ "$n" -gt "$PIN" ]; then
    echo "::error::render.c's GL call surface GREW ($n > $PIN). The rhi flip" >&2
    echo "  moves calls OUT of the core (rhi.h's vocabulary); nothing adds them" >&2
    echo "  back. If a new GPU need appeared, grow rhi.h and this count falls." >&2
    exit 1
fi
echo "OK: monotonic (target 0 when the flip completes)"
