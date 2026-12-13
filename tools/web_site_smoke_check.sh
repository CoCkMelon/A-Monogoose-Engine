#!/bin/sh
# web_site_smoke_check.sh - the SITE's loader boots a game in a real
# browser (tools/web_site_smoke_run.mjs). The one path no other gate
# covers: the boot gates run under node/the mock, the parity gate runs
# its own probe - the users touch web/loader.js, and an untested loader
# is how a site ships a broken Play button. Picks the flavor the same
# way the loader does; --expect pins which one the environment should
# take (a runner with a WebGPU adapter must run the WebGPU reactor).
set -eu
ROOT="${1:-$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)}"
EXPECT="${SMOKE_EXPECT:-}"
[ -f "$ROOT/docs/index.html" ] || { echo "smoke: no docs/ - run web/build.sh" >&2; exit 2; }
if [ -n "$EXPECT" ]; then
    node "$ROOT/tools/web_site_smoke_run.mjs" "$ROOT/docs" line_draw --expect "$EXPECT"
else
    node "$ROOT/tools/web_site_smoke_run.mjs" "$ROOT/docs" line_draw
fi
