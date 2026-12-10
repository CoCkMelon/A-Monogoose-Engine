#!/bin/sh
# sdlop_dist.sh - fetch SDLop's own build of the pin instead of compiling it.
#
# WHY. The web and platform gates used to spend 17 s (wasm, warm zig) to 95 s
# (cold) and 48-52 s (native) per run compiling SDLop from source, for a commit
# SodoMita/SDLop's CI has already built and published.
#
# TWO TRANSPORTS, PREFERRED IN THIS ORDER:
#
#   1. RELEASE ASSET (v0.2.0 and later). Permanent, and downloadable WITHOUT
#      ANY CREDENTIAL: no token, no scope, no expiry. Since v0.2.0 upstream
#      publishes 17 configurations per release, all from one green run, so
#      their archives are ABI-compatible with each other.
#   2. ACTIONS ARTIFACT. Needs a token with actions:read on SDLop (a workflow's
#      own GITHUB_TOKEN cannot see another repository) and dies after their
#      30-day retention. Kept because a pin can name a commit that is younger
#      than the last release.
#
# WHAT IT DOES NOT DO. It does not turn a gate into "a binary booted once".
# Provenance is checked, twice, and both checks are refusals rather than notes:
# the release's TAG must still resolve to the pinned commit (a moved tag is how
# a "pinned" build silently changes under you), and BUILD_INFO.txt inside the
# archive must name that commit.
#
# Usage:
#   tools/sdlop_dist.sh <artifact-suffix> <dest-dir>
#     artifact-suffix: web-wasm32-Release | linux-x86_64-Release |
#                      web-wasm32-Release-LTO | ...
#     dest-dir:        created/replaced; receives include/, lib/, BUILD_INFO.txt
#   The pin itself comes from tools/sdlop_pin.sh - never from this command line,
#   so there is one number to move.
#
# Exit: 0 = dist in place and verified; 3 = nothing fetchable without a token;
#       4 = the release/run has no such asset (missing or expired) - the caller
#           builds from source; 5 = provenance mismatch (tag moved, or the
#           archive was built from another commit) - the caller must NOT treat
#           that as a quiet fallback.
set -eu

here="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
SUFFIX="${1:?usage: sdlop_dist.sh <artifact-suffix> <dest-dir>}"
DEST="${2:?usage: sdlop_dist.sh <artifact-suffix> <dest-dir>}"

SHA="$(sh "$here/sdlop_pin.sh")"
TAG="$(sh "$here/sdlop_pin.sh" --tag)"

REPO="${SDLOP_REPO_SLUG:-SodoMita/SDLop}"
TOKEN="${SDLOP_ARTIFACT_TOKEN:-${GITHUB_TOKEN:-}}"

say() { printf '\n=== %s ===\n' "$1"; }
die() { printf '\n::error::sdlop_dist: %s\n' "$1" >&2; exit "${2:-1}"; }

command -v python3 >/dev/null 2>&1 || die "python3 is required" 1

say "SDLop $REPO ${TAG:-<no release>} / ${SHA} ($SUFFIX)"
SDLOP_DIST_SHA="$SHA" SDLOP_DIST_TAG="$TAG" SDLOP_DIST_SUFFIX="$SUFFIX" \
SDLOP_DIST_DEST="$DEST" SDLOP_DIST_REPO="$REPO" SDLOP_DIST_TOKEN="$TOKEN" \
python3 - <<'PY'
import io
import json
import os
import shutil
import sys
import urllib.error
import urllib.request
import zipfile

sha = os.environ["SDLOP_DIST_SHA"]
tag = os.environ["SDLOP_DIST_TAG"]
suffix = os.environ["SDLOP_DIST_SUFFIX"]
dest = os.environ["SDLOP_DIST_DEST"]
repo = os.environ["SDLOP_DIST_REPO"]
token = os.environ["SDLOP_DIST_TOKEN"]

api = "https://api.github.com/repos/" + repo
want = "SDLop-" + suffix
UA = "ame-sdlop-dist"


def api_get(url):
    h = {"Accept": "application/vnd.github+json", "User-Agent": UA,
         "X-GitHub-Api-Version": "2022-11-28"}
    if token:
        h["Authorization"] = "Bearer " + token
    return json.load(urllib.request.urlopen(urllib.request.Request(url, headers=h), timeout=60))


def fetch(url, need_token):
    """Download bytes; `need_token` is the only case where Authorization is sent."""
    h = {"User-Agent": UA}
    if need_token and token:
        h["Authorization"] = "Bearer " + token
    return urllib.request.urlopen(urllib.request.Request(url, headers=h), timeout=180).read()


def take(raw, origin):
    """Verify, then extract. Returns the commit BUILD_INFO names."""
    z = zipfile.ZipFile(io.BytesIO(raw))
    names = z.namelist()
    if "BUILD_INFO.txt" not in names or "lib/libsdlop.a" not in names:
        print("sdlop_dist: %s is not a dev package (entries: %s)"
              % (origin, ", ".join(names[:5])), file=sys.stderr)
        sys.exit(4)
    built_from = ""
    for line in z.read("BUILD_INFO.txt").decode("utf8", "replace").splitlines():
        if line.startswith("commit:"):
            built_from = line.split(":", 1)[1].strip()
            break
    if not built_from.startswith(sha):
        print("sdlop_dist: PROVENANCE MISMATCH: %s was built from %s, pin is %s"
              % (origin, built_from or "(no commit line)", sha), file=sys.stderr)
        sys.exit(5)
    if os.path.isdir(dest):
        shutil.rmtree(dest)
    os.makedirs(dest, exist_ok=True)
    z.extractall(dest)
    print("sdlop_dist: %s from %s, %d bytes, BUILD_INFO commit %s"
          % (want, origin, len(raw), built_from[:12]))
    return built_from


# ---- 1. release asset: permanent, no credential -------------------------
if tag:
    try:
        ref = api_get(api + "/git/ref/tags/" + tag)["object"]
        commit = ref["sha"]
        if ref["type"] == "tag":  # annotated tag: peel to the commit
            commit = api_get(api + "/git/tags/" + ref["sha"])["object"]["sha"]
        if not commit.startswith(sha):
            print("sdlop_dist: TAG MOVED: %s now points at %s, pin is %s"
                  % (tag, commit, sha), file=sys.stderr)
            sys.exit(5)
        url = "https://github.com/%s/releases/download/%s/%s.zip" % (repo, tag, want)
        take(fetch(url, need_token=False), "release %s" % tag)
        sys.exit(0)
    except urllib.error.HTTPError as e:
        if e.code == 404:
            print("sdlop_dist: release %s has no %s.zip" % (tag, want), file=sys.stderr)
        else:
            print("sdlop_dist: release %s: HTTP %d" % (tag, e.code), file=sys.stderr)
    except Exception as e:  # network, JSON, zip - all mean "try the next transport"
        print("sdlop_dist: release %s unusable: %s" % (tag, e), file=sys.stderr)

# ---- 2. Actions artifact: needs a token, dies after 30 days -------------
if not token:
    print("sdlop_dist: no SDLOP_ARTIFACT_TOKEN - caller should build from source",
          file=sys.stderr)
    sys.exit(3)

try:
    runs = api_get(api + "/actions/runs?head_sha=%s&per_page=10" % sha)["workflow_runs"]
except Exception as e:
    print("sdlop_dist: cannot list runs for %s: %s" % (sha[:12], e), file=sys.stderr)
    sys.exit(4)

for run in runs:
    if run.get("conclusion") != "success":
        continue
    arts = api_get(api + "/actions/runs/%d/artifacts" % run["id"]).get("artifacts", [])
    hit = [a for a in arts if a["name"] == want]
    if not hit:
        continue
    art = hit[0]
    if art.get("expired"):
        print("sdlop_dist: artifact %s exists but expired" % want, file=sys.stderr)
        sys.exit(4)

    class NoRedirect(urllib.request.HTTPRedirectHandler):
        def redirect_request(self, *a, **k):
            return None

    op = urllib.request.build_opener(NoRedirect)
    h = {"Authorization": "Bearer " + token, "User-Agent": UA,
         "Accept": "application/vnd.github+json"}
    try:
        loc = op.open(urllib.request.Request(art["archive_download_url"], headers=h),
                      timeout=60).headers.get("Location")
    except urllib.error.HTTPError as e:
        loc = e.headers.get("Location")
    take(fetch(loc, need_token=False), "run %s" % run["id"])
    sys.exit(0)

print("sdlop_dist: no %s for %s in %d successful runs - the pin predates"
      " SodoMita/SDLop#b8132ed (artifact publishing) or the 30-day retention"
      " expired it" % (want, sha[:12], len(runs)), file=sys.stderr)
sys.exit(4)
PY

[ -f "$DEST/lib/libsdlop.a" ] || die "no lib/libsdlop.a in $DEST" 4
ls -l "$DEST/lib/libsdlop.a"
