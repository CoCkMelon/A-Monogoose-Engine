#!/bin/sh
# emscripten_gone_check.sh - S6's gate (AME-PLAN-NEXT.txt): the
# Emscripten surface is GONE from the codebase. The branch is named
# feature/web-no-emscripten; this is the sentence that makes the name
# true rather than aspirational - the 2026-12-12 post-merge audit found
# four live includes on a branch that claimed to have removed it.
#
# The search is src include examples (the shipped code): tests/ keeps
# its legacy Emscripten suites until their own conversion lands, and
# they are named as such where they live.
set -eu
ROOT="${1:-$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)}"
cd "$ROOT"

hits=$(grep -rn emscripten src include examples 2>/dev/null || true)
if [ -n "$hits" ]; then
    echo "EMSCRIPTEN-GONE FAIL: the web-no-emscripten tree still names it:"
    printf '%s\n' "$hits"
    echo "  S6: the surface leaves with the emcc bundles (web/build.sh"
    echo "  builds SDLop reactors now); see AME-PLAN-NEXT.txt STEP 6."
    exit 1
fi
echo "EMSCRIPTEN-GONE: PASS (src include examples are clean)"
