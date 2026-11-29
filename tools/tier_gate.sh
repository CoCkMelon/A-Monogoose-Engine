#!/bin/sh
# tools/tier_gate.sh -- deterministic source gate for the struct-literal rule.
#
# WHY THIS EXISTS. The same defect shipped three times, and each time the field
# list was written down somewhere:
#   S3  .depth_test/.blend dropped at the first literal commit (CI caught it)
#   S3  .clear dropped at 9 of 17 sites, reached MERGE, changed pixels on 6 of 9
#       goldens -- a whole background colour, 97.6%-98.4% of every frame
#   S4  S.desc shrunk to S.live: the struct comment enumerated four fields
#       ("depth_test (5x), clear (4x), gles (3x), blend (3x)") and rp_init
#       assigned ONE of them. depth_test/blend/clear read as zero from static
#       state, so every app cleared to transparent black with no depth buffer.
# A comment enumerating a field list copies nothing. This gate needs no build, no
# rasteriser, no reference image and no runner: it is source analysis, so it runs
# in the same job as the docs gates and cannot flake.
#
# THE RULE. Rule 9 (docs/agent-sequence.txt) says configuration is "struct values
# with every field named". AS WRITTEN THAT IS UNSATISFIABLE: .gles is named at 0
# of 18 sites because its zero (false, desktop GL 330 core) IS the intended
# default everywhere. So the rule splits by what a ZERO MEANS:
#   tier 1  a zero is wrong, or a zero is refused at startup -> name it at 100%
#           of sites. .clear/.depth_test/.blend are the silent ones: their zero
#           is a valid-but-wrong frame. .width/.height/.max_quads are loud (a
#           zero is a startup error) but still required for the record.
#   tier 0  a zero IS the default -> omission is allowed, but must carry a reason
#           in a comment above the literal. An exemption nobody wrote down is
#           indistinguishable from an omission nobody noticed.
#
# Exits non-zero on failure so CI can actually gate on it. A gate that only
# prints is a report.
#
# Usage: tools/tier_gate.sh [tree-root]      (default: the repo root)

set -eu
ROOT="${1:-$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)}"
cd "$ROOT"

python3 - <<'PY'
import re, glob, sys, collections

# ---- the only judgement encoded in this file -----------------------------
TIER = {
    'width': 1, 'height': 1, 'max_quads': 1,   # zero -> startup error (loud)
    'depth_test': 1, 'blend': 1, 'clear': 1,   # zero -> silently wrong frame
    'gles': 0,                                 # zero IS the default (GL 330 core)
    'cam': 0,                                  # camera-less boot is supported
}
# a tier-0 omission must be explained; these are the words that count as an
# explanation, matched in a comment within REASON_LINES above the literal
REASON = {
    'cam': ('cam', 'camera'),
    'gles': ('gles', 'opengl es', 'gl es'),
}
REASON_LINES = 8

# re.S + non-greedy to '};' on purpose. A field-presence grep of the shape
#   \{[^}]*\.clear
# UNDER-COUNTS, because `.clear = { 0.08f, ... }` and `.pos = { ... }` nest
# braces and [^}]* stops at the first one. This was measured, not guessed.
LIT = re.compile(r'ame_rp_desc\b[^;{]*=\s*\{(.*?)\};', re.S)
FIELD = re.compile(r'\.([a-z_][a-z0-9_]*)\s*=')

def read(path):
    return open(path, encoding='utf-8', errors='replace').read()

def strip_comments(text):
    """Comments out BEFORE any identifier matching.
    Measured the cost of skipping this: rp_init's own defect comment says
    "dropping `S.desc = *desc`", and a whole-copy regex matched that prose and
    reported S.desc as still whole-copied on a tree where S.desc does not exist.
    A tool that greps identifiers sees comments as code; this is the third time
    that has bitten a count in this repo, so it is a function, not a caveat."""
    text = re.sub(r'/\*.*?\*/', ' ', text, flags=re.S)
    return re.sub(r'//[^\n]*', ' ', text)

def literal_sites():
    out = []
    for path in sorted(glob.glob('**/*.c', recursive=True)):
        if '/build' in path or path.startswith('build') or '/external/' in path:
            continue
        try:
            text = read(path)
        except OSError:
            continue
        lines = text.split('\n')
        for m in LIT.finditer(text):
            start_line = text.count('\n', 0, m.start())
            above = '\n'.join(lines[max(0, start_line - REASON_LINES):start_line + 1])
            comments = '\n'.join(l for l in above.split('\n')
                                 if '/*' in l or '*' in l or '//' in l)
            out.append({'path': path, 'line': start_line + 1,
                        'fields': set(FIELD.findall(m.group(1))),
                        'reason': comments.lower()})
    return out

def live_set_write_sites():
    """Every field declared in rp_state.live must be ASSIGNED in rp_init.
    This is the half that caught S4: the struct comment listed four fields and
    one statement (`S.live.gles = ...`) assigned one. Reads are not evidence;
    a field read 5 times and written 0 times reads zero forever, because S is
    static and rp_shutdown memsets it."""
    src = read('src/render.c')
    # Anchor on `} live;` and walk BACKWARD by brace depth to its own `struct {`.
    # The naive forward regex  struct\s*\{([^}]*)\}\s*live\s*;  is WRONG here and
    # was measured wrong: rp_state is itself a struct containing nested structs,
    # so [^}]* (which cannot cross a `}`) starts at the OUTER `struct {` and
    # swallows every rp_state member up to the inner struct's closing brace. It
    # also loses `bool gles, depth_test, blend;` outright, because that chunk
    # begins inside a preceding comment and a comment-swallowing split drops it.
    # Both bugs made this gate FAIL on a clean trunk -- which is why the positive
    # control runs first and why a gate is not done until it passes on clean
    # source AND fails on broken source.
    anchor = re.search(r'\}\s*live\s*;', src)
    if not anchor:
        # Not an error: pre-S4 trees stored the whole descriptor instead. The
        # caller distinguishes that shape from a genuine parse failure.
        return None, None, None
    close = anchor.start()
    depth, k = 0, close
    while k >= 0:
        if src[k] == '}':
            depth += 1
        elif src[k] == '{':
            depth -= 1
            if depth == 0:
                break
        k -= 1
    if k < 0:
        return None, None, 'could not find the `struct {` matching `} live;`'
    inner = src[k + 1:close]
    inner = re.sub(r'/\*.*?\*/', ' ', inner, flags=re.S)   # comments out FIRST
    inner = re.sub(r'//[^\n]*', ' ', inner)
    declared = []
    for decl in inner.split(';'):
        decl = decl.strip()
        if not decl:
            continue
        parts = decl.split()
        if len(parts) < 2:
            continue
        # parts[0] is the type; skip any storage/qualifier words that are not
        # identifiers being declared (e.g. `unsigned int x` -> drop 'int')
        for name in parts[1:]:
            name = re.sub(r'\[.*?\]', '', name).strip().rstrip(',')
            if not re.fullmatch(r'[a-z_][a-z0-9_]*', name or ''):
                continue
            if name in ('int', 'unsigned', 'signed', 'short', 'long', 'const',
                        'struct', 'enum', 'float', 'double', 'char', 'bool'):
                continue
            if name not in declared:
                declared.append(name)
    # rp_init body, by brace depth from its opening brace
    i = src.find('rp_init(const ame_rp_desc *desc)')
    if i < 0:
        return declared, None, 'rp_init not found in src/render.c'
    j = src.find('{', i)
    depth, k = 0, j
    while k < len(src):
        if src[k] == '{':
            depth += 1
        elif src[k] == '}':
            depth -= 1
            if depth == 0:
                break
        k += 1
    body = strip_comments(src[j:k + 1])
    assigned = set(re.findall(r'S\.live\.([a-z_][a-z0-9_]*)\s*(?:\[[^\]]*\])?\s*=', body))
    # `for (int i = 0; i < 4; i++) S.live.clear[i] = ...` and memcpy both count
    if re.search(r'memcpy\(\s*S\.live\.([a-z_][a-z0-9_]*)', body):
        assigned |= set(re.findall(r'memcpy\(\s*S\.live\.([a-z_][a-z0-9_]*)', body))
    return declared, assigned, None

fails = []

print('== tier gate A: ame_rp_desc literals, field naming by tier =========')
ss = literal_sites()
if not ss:
    print('  FAIL: 0 ame_rp_desc literals found - the recipe broke, the tree is not clean')
    fails.append('no literals')
else:
    n = len(ss)
    counts = collections.Counter()
    missing = collections.defaultdict(list)
    for s in ss:
        for f in s['fields']:
            counts[f] += 1
        for f in TIER:
            if f not in s['fields']:
                missing[f].append(s)
    print('  literals found: %d   (gate the RATIO, never the absolute count:'
          ' sites are added on purpose)' % n)
    for f in sorted(TIER, key=lambda k: (-TIER[k], k)):
        c = counts.get(f, 0)
        if TIER[f] == 1:
            ok = (c == n)
            print('  %-11s tier 1  %2d/%-2d  %s' % (f, c, n, 'ok' if ok else 'FAIL'))
            if not ok:
                fails.append('%s %d/%d' % (f, c, n))
                for s in missing[f][:4]:
                    print('        omitted at %s:%d' % (s['path'], s['line']))
        else:
            # A tier-0 field omitted at EVERY site needs no per-site comment:
            # that is the "zero is the default" case, and demanding 18 identical
            # comments is noise, not evidence. The suspicious case is an
            # INCONSISTENT omission -- named somewhere, silently absent elsewhere
            # -- because then the reader cannot tell default from oversight.
            inconsistent = 0 < c < n
            unexplained = []
            if inconsistent:
                for s in missing[f]:
                    words = REASON.get(f, (f,))
                    if not any(w in s['reason'] for w in words):
                        unexplained.append(s)
            note = ('ok (zero is the default everywhere)' if c == 0
                    else 'ok' if not inconsistent else 'ok, inconsistent')
            print('  %-11s tier 0  %2d/%-2d  %s, %d omission(s)' % (f, c, n, note, n - c))
            if unexplained:
                fails.append('%s omitted with no reason at %d site(s)' % (f, len(unexplained)))
                for s in unexplained[:4]:
                    print('        UNEXPLAINED omission at %s:%d (needs a comment above'
                          ' naming %s)' % (s['path'], s['line'], f))
            elif inconsistent:
                for s in missing[f][:4]:
                    print('        explained omission at %s:%d' % (s['path'], s['line']))
    unknown = sorted(set(counts) - set(TIER))
    if unknown:
        fails.append('unclassified fields: ' + ','.join(unknown))
        print('  UNCLASSIFIED (add to the tier table, do not ignore): %s'
              % ', '.join('%s %d/%d' % (u, counts[u], n) for u in unknown))

print()
print('== tier gate B: descriptor state stored vs assigned in rp_init ====')
declared, assigned, err = live_set_write_sites()
src = read('src/render.c')
i = src.find('rp_init(const ame_rp_desc *desc)')
body = ''
if i >= 0:
    j = src.find('{', i)
    depth, k = 0, j
    while k < len(src):
        if src[k] == '{':
            depth += 1
        elif src[k] == '}':
            depth -= 1
            if depth == 0:
                break
        k += 1
    body = strip_comments(src[j:k + 1])
# A WHOLE-STRUCT copy (`S.desc = *desc;`) covers every field by construction and
# is how this looked before S4. It is not a defect and must not be reported as
# one -- otherwise the gate fails on every pre-S4 tree for the wrong reason. The
# defect class is the PER-FIELD copy that misses fields, so the two shapes are
# handled separately and the shape found is printed.
whole = sorted(set(re.findall(r'S\.(\w+)\s*=\s*\*desc\b', body)))
if err:
    print('  FAIL: %s' % err)
    fails.append(err)
elif declared is None:
    if whole:
        print('  shape: whole-struct copy  S.%s = *desc  (covers every field by'
              ' construction)' % ', S.'.join(whole))
        print('  ok: no per-field live set to under-fill')
    else:
        print('  FAIL: no `} live;` member and no whole-struct `S.x = *desc` copy'
              ' -- cannot tell how descriptor state is stored')
        fails.append('descriptor storage not found')
else:
    print('  shape: per-field copy into S.live%s'
          % (' (also whole-copied: S.%s)' % ','.join(whole) if whole else ''))
    print('  declared in `} live;` : %s' % ', '.join(declared))
    print('  assigned in rp_init   : %s' % (', '.join(sorted(assigned)) or '(none)'))
    if 'live' in whole:
        print('  ok: S.live is whole-copied, every field covered')
    else:
        never = [f for f in declared if f not in assigned]
        if never:
            fails.append('S.live never assigned: ' + ','.join(never))
            print('  FAIL: declared but never assigned -> reads zero for the whole'
                  ' session: %s' % ', '.join(never))
            print('        S is static and rp_shutdown memsets it, so an unassigned'
                  ' live field is not "unset", it is permanently false/0.')
            print('        This is the S4 defect: the struct comment enumerated four'
                  ' fields and rp_init assigned one.')
        else:
            print('  ok: every declared live field is assigned')
    extra = sorted(set(assigned) - set(declared))
    if extra:
        print('  NOTE: assigned but not declared (stale?): %s' % ', '.join(extra))

print()
if fails:
    print('TIER GATE: FAIL')
    for f in fails:
        print('  - %s' % f)
    sys.exit(1)
print('TIER GATE: PASS')
PY
