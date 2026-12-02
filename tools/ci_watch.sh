#!/bin/sh
# ci_watch.sh <commit-ish>  --  report a commit's CI result HONESTLY.
#
# WHY THIS EXISTS
#
# On 2026-12-02 three merged PRs (#95, #103, #104) and #105 were all reported
# as "14/14 green" in STATE.md. None of them were green. Each was
# 13 success + 1 CANCELLED, so each RUN's conclusion was `failure`.
#
# The mistake was mechanical: the polling loop counted
#
#     sum(1 for r in check_runs if r["status"] == "completed")
#
# A cancelled job is COMPLETED. It is not SUCCESSFUL. Checking `status` can
# therefore never notice a cancellation, and 14 completed checks looked
# exactly like 14 passing ones. The whole point of a CI watcher is to answer
# "did this commit pass", and that question is spelled `conclusion`.
#
# This prints every check by name, groups cancelled separately from failed
# (they need different responses: a cancellation is very often infrastructure,
# a failure is very often you), and exits non-zero if ANY check is not
# `success` or `skipped`.
#
# Usage:
#   sh tools/ci_watch.sh 668246e
#   sh tools/ci_watch.sh HEAD
#
# Reading a public repo needs no credentials. For a private repo set
# GITHUB_TOKEN; without it the API returns 404 for the whole repository, which
# is why the 404 case below is reported as "check your token" and not as
# "no checks found" - those are very different problems.

set -eu

# --- selftest: the verdict rule, checked without a network -----------------
# The bug this tool exists to prevent was a one-line mistake in a verdict
# rule, so the rule gets a test of its own that runs anywhere. No fixtures
# are fetched; both cases are built in the shell.
if [ "${1:-}" = "--selftest" ]; then
    python3 - <<'PY'
import sys

CASES = [
    ("all success",      ["success"] * 5,                 True),
    ("one cancelled",    ["success"] * 4 + ["cancelled"], False),
    ("one failure",      ["success"] * 4 + ["failure"],   False),
    ("one skipped",      ["success"] * 4 + ["skipped"],   True),
    ("pending job",      ["success"] * 4 + ["queued"],    False),
]

fails = 0
for name, concls, want_green in CASES:
    runs = [{"status": "completed", "conclusion": c} for c in concls]
    if name == "pending job":
        runs[-1] = {"status": "in_progress", "conclusion": None}
    # The OLD rule, kept verbatim so the defect is documented by the test.
    old = all(r["status"] == "completed" for r in runs)
    # The NEW rule.
    new = all(r["status"] == "completed" and
              (r["conclusion"] or "") in ("success", "skipped") for r in runs)
    ok = (new == want_green)
    fails += 0 if ok else 1
    print(f"  {'ok  ' if ok else 'FAIL'} {name:<14} "
          f"new={'green' if new else 'NOT green'} "
          f"old={'green' if old else 'NOT green'}"
          f"{(chr(32) + '(old rule is WRONG here)') if old != new else ''}")
print()
print(f"CI_WATCH SELFTEST: {'PASS' if fails == 0 else 'FAIL'}")
sys.exit(1 if fails else 0)
PY
    exit $?
fi

repo=${CI_WATCH_REPO:-CoCkMelon/A-Monogoose-Engine}
ref=${1:-HEAD}

# Resolve a local ref to a full sha when we are inside the repo; the API
# accepts a short sha but full is what check-runs are keyed on.
sha=$(git rev-parse "$ref" 2>/dev/null || printf '%s' "$ref")

if [ -n "${GITHUB_TOKEN:-}" ]; then
    auth="Authorization: Bearer $GITHUB_TOKEN"
else
    auth=""
fi

json=$(mktemp)
if [ -n "$auth" ]; then
    curl -sf -H "$auth" -H "Accept: application/vnd.github+json" \
        "https://api.github.com/repos/$repo/commits/$sha/check-runs?per_page=100" >"$json" || {
        echo "ci_watch: request failed. 404 on a repo you know exists means the" >&2
        echo "ci_watch: repository is private and GITHUB_TOKEN is unset or bad." >&2
        rm -f "$json"; exit 2; }
else
    curl -sf -H "Accept: application/vnd.github+json" \
        "https://api.github.com/repos/$repo/commits/$sha/check-runs?per_page=100" >"$json" || {
        echo "ci_watch: request failed (private repo? set GITHUB_TOKEN)" >&2
        rm -f "$json"; exit 2; }
fi

python3 - "$json" "$sha" <<'PY'
import json, sys
from collections import defaultdict

path, sha = sys.argv[1], sys.argv[2]
d = json.load(open(path))
runs = d.get("check_runs", [])

if not runs:
    print(f"ci_watch: {sha[:8]}: NO CHECK RUNS. This is not a pass.")
    sys.exit(1)

buckets = defaultdict(list)
for r in runs:
    # Not started yet is its own answer.
    if r["status"] != "completed":
        buckets["pending"].append((r["name"], r["status"]))
    else:
        buckets[r["conclusion"] or "unknown"].append((r["name"], r["conclusion"]))

print(f"ci_watch: {sha[:8]}  ({len(runs)} checks)")
for r in sorted(runs, key=lambda x: x["name"]):
    concl = r["conclusion"] if r["status"] == "completed" else r["status"]
    # "pending" is its own state: printing BAD for a job that simply has not
    # finished contradicts the summary line right below it, and a report that
    # contradicts itself is one more thing to distrust.
    if r["status"] != "completed":
        mark = "wait"
    else:
        mark = {"success": "ok  ", "skipped": "skip"}.get(concl, "BAD ")
    line = f"  {mark} {r['name']}  [{concl}]"
    if concl == "cancelled":
        # Name the likely cause instead of leaving a bare word. A cancelled
        # job that never executed a step is a runner-scheduling problem; one
        # that ran steps is usually a workflow-level cancel or a timeout.
        line += "  <- infra, not code: check whether it executed any steps"
    print(line)

bad = [k for k in buckets if k not in ("success", "skipped", "pending")]
print()
print(f"  success {len(buckets['success'])} | skipped {len(buckets['skipped'])}"
      f" | pending {len(buckets['pending'])} | NOT GREEN {sum(len(buckets[k]) for k in bad)}")

if bad:
    print()
    for k in bad:
        for name, _ in buckets[k]:
            print(f"  {k.upper()}: {name}")
    print()
    print(f"CI: NOT GREEN ({sum(len(buckets[k]) for k in bad)} of {len(runs)})")
    sys.exit(1)

if buckets["pending"]:
    print(f"\nCI: STILL RUNNING ({len(buckets['pending'])} pending)")
    sys.exit(1)

print(f"\nCI: GREEN ({len(runs)}/{len(runs)})")
PY
rc=$?
rm -f "$json"
exit $rc
