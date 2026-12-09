#!/bin/sh
# sdlop_dist.sh - fetch SDLop's OWN CI build of a pinned SHA instead of
# compiling it here.
#
# WHY. The web and platform gates used to spend 95 s (wasm, cold zig) / 48-52 s
# (native) per run compiling SDLop from source, for a commit SodoMita/SDLop's
# CI has already built and published. Since SDLop b8132ed (2026-12-08) every
# main run uploads one dev package per configuration - include/, lib/,
# BUILD_INFO.txt - so the compile is available for the download.
#
# WHAT IT DOES NOT DO. It does not turn a gate into "a binary booted once": the
# artifact's BUILD_INFO.txt carries the commit it was built from, and this
# script REFUSES a dist whose commit is not the pin. Provenance is checked, not
# assumed.
#
# TOKEN. Artifacts of a public repository still require an authenticated read,
# and a workflow's GITHUB_TOKEN is scoped to THAT repository - it cannot see
# SodoMita/SDLop. So CI passes a token with actions:read on SDLop in
# SDLOP_ARTIFACT_TOKEN. No token is not an error here: the caller falls back to
# building from source, which is what every gate did before this existed.
#
# Usage:
#   tools/sdlop_dist.sh <sha> <artifact-suffix> <dest-dir>
#     artifact-suffix: web-wasm32-Release | linux-x86_64-Release |
#                      web-wasm32-Release-LTO | ...
#     dest-dir:        created/replaced; receives include/, lib/, BUILD_INFO.txt
#
# Exit: 0 = dist in place and verified; 3 = no token; 4 = no artifact for that
# SHA (the pin predates SDLop's artifact publishing, or it expired - their
# retention is 30 days); 5 = provenance mismatch.
set -eu

SHA="${1:?usage: sdlop_dist.sh <sha> <artifact-suffix> <dest-dir>}"
SUFFIX="${2:?usage: sdlop_dist.sh <sha> <artifact-suffix> <dest-dir>}"
DEST="${3:?usage: sdlop_dist.sh <sha> <artifact-suffix> <dest-dir>}"

REPO="${SDLOP_REPO_SLUG:-SodoMita/SDLop}"
TOKEN="${SDLOP_ARTIFACT_TOKEN:-${GITHUB_TOKEN:-}}"

say() { printf '\n=== %s ===\n' "$1"; }
die() { printf '\n::error::sdlop_dist: %s\n' "$1" >&2; exit "${2:-1}"; }

[ -n "$TOKEN" ] || { echo "sdlop_dist: no SDLOP_ARTIFACT_TOKEN - caller should build from source"; exit 3; }

command -v python3 >/dev/null 2>&1 || die "python3 is required" 1

say "SDLop $REPO artifact for ${SHA} ($SUFFIX)"
python3 - "$REPO" "$SHA" "$SUFFIX" "$DEST" <<'PY'
import io
import json
import os
import sys
import urllib.error
import urllib.request
import zipfile

repo, sha, suffix, dest = sys.argv[1:5]
token = os.environ.get("SDLOP_ARTIFACT_TOKEN") or os.environ.get("GITHUB_TOKEN", "")
api = "https://api.github.com/repos/" + repo
H = {"Accept": "application/vnd.github+json",
     "Authorization": "Bearer " + token,
     "User-Agent": "ame-sdlop-dist",
     "X-GitHub-Api-Version": "2022-11-28"}


def get(url):
    return json.load(urllib.request.urlopen(urllib.request.Request(url, headers=H), timeout=60))


class NoRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, *a, **k):
        return None


runs = get(api + "/actions/runs?head_sha=%s&per_page=10" % sha)["workflow_runs"]
want = "SDLop-" + suffix
for run in runs:
    if run.get("conclusion") != "success":
        continue
    arts = get(api + "/actions/runs/%d/artifacts" % run["id"]).get("artifacts", [])
    hit = [a for a in arts if a["name"] == want]
    if not hit:
        continue
    art = hit[0]
    if art.get("expired"):
        print("sdlop_dist: artifact %s exists but expired" % want, file=sys.stderr)
        sys.exit(4)
    op = urllib.request.build_opener(NoRedirect)
    try:
        loc = op.open(urllib.request.Request(art["archive_download_url"], headers=H), timeout=60).headers.get("Location")
    except urllib.error.HTTPError as e:
        loc = e.headers.get("Location")
    raw = urllib.request.urlopen(urllib.request.Request(loc, headers={"User-Agent": "ame-sdlop-dist"}), timeout=180).read()
    z = zipfile.ZipFile(io.BytesIO(raw))
    names = z.namelist()
    if "BUILD_INFO.txt" not in names or "lib/libsdlop.a" not in names:
        print("sdlop_dist: %s does not look like a dev package (entries: %s)"
              % (want, ", ".join(names[:5])), file=sys.stderr)
        sys.exit(4)
    info = z.read("BUILD_INFO.txt").decode("utf8", "replace")
    built_from = ""
    for line in info.splitlines():
        if line.startswith("commit:"):
            built_from = line.split(":", 1)[1].strip()
            break
    if not built_from.startswith(sha):
        print("sdlop_dist: PROVENANCE MISMATCH: artifact says commit %s, pin is %s"
              % (built_from or "(none)", sha), file=sys.stderr)
        sys.exit(5)
    if os.path.isdir(dest):
        import shutil
        shutil.rmtree(dest)
    os.makedirs(dest, exist_ok=True)
    z.extractall(dest)
    print("sdlop_dist: %s from run %s, %d bytes, BUILD_INFO commit %s"
          % (want, run["id"], len(raw), built_from[:12]))
    sys.exit(0)

print("sdlop_dist: no %s for %s in %d runs - the pin predates SodoMita/SDLop#b8132ed"
      " (artifact publishing) or the 30-day retention expired it"
      % (want, sha[:12], len(runs)), file=sys.stderr)
sys.exit(4)
PY
rc=$?
case "$rc" in
    0) ;;
    3) exit 3 ;;
    *) exit 4 ;;
esac

[ -f "$DEST/lib/libsdlop.a" ] || die "no lib/libsdlop.a in $DEST" 4
ls -l "$DEST/lib/libsdlop.a"
