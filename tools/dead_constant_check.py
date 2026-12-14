#!/usr/bin/env python3
"""dead_constant_check.py - recorded constants must have an executable referent.

WHY THIS EXISTS (issue #3). This tree accumulated FOUR pieces of evidence that
were true when written and guard nothing, and all four had the same shape: a
number recorded somewhere that no command in the tree ever produces or compares.

    1. tools/smoke.sh's flavor pin      - a shell var that parses to `null`
    2. smooth depth shadow (render.c)   - tracked, never compared  [see T2]
    3. golden_gate.sh's 8993d783...     - a compiler matrix recorded as PROSE
    4. `git log -S` on 8993d783...
       -> it changed inside 51fe0c1, a comment-only commit (14 lines, no test).
          That is the proof: the number was re-measured by hand and retyped.

Instance 3 is what this gate is built for. golden_gate.sh asserted "the coverage
field is byte-identical under gcc -O0/-O3 and clang -O2/-O3 (md5 8993d783...)"
and NOTHING in the tree could verify or refute it - not a script, not a test,
not an artifact. A reader had to take it on faith, and the sentence made the
file look maintained, which is worse than no sentence at all.

THE RULE (agreed in issue #3):
    any recorded constant (hash, pin, threshold, expected value) must be
    produced or compared by a command that exists in the tree.

THE CHECKABLE HALF OF IT. A hash is DEAD when
    (a) it appears inside a COMMENT in a gate/tool script, and
    (b) the same hash appears NOWHERE ELSE in the tree.
(b) is the mechanical form of "nothing produces or compares it": if a script
compared the golden against it, the hash would appear in that comparison; if a
command produced it, it would appear in the record-mode call site. One
occurrence, in a comment, is the signature of a number that was typed once.

WHAT IT DELIBERATELY DOES NOT FLAG
  - a hash that also appears in code (compared, or a pinned URL) - it is live;
  - a hash that appears in a comment AND in code - live, the comment explains it;
  - a hash in CHANGELOGs / docs/ history prose - those are logs, not claims.
    They are excluded by scanning only tools/ + .github/, where a claim reads as
    an assertion about the current tree.

HISTORY vs CLAIM. `golden_gate.sh` legitimately records SUPERSEDED references
("Updated from 9e27c0f1... after fixing #150", "PREVIOUS reference b2ee0e36").
Those are history, not claims: nobody is asked to believe anything about the
current tree. Exempting them by English is a slippery slope, so the exemption is
a NARROW, DECLARED word list (HISTORY_WORDS below) and every exemption is
COUNTED AND PRINTED. A silent exemption would be the same disease this gate
exists to catch, one level up.

A word-list exemption is only safe while it stays short and auditable. If it
starts growing, the right answer is an explicit inline marker in the source
that the author writes deliberately - not another regex.

SHAPE 2: THE PROSE-PROOF. The same disease has a second form, found by running
the single-occurrence scan over the whole tree after shape 1 was fixed:

    docs/compute.txt:490
      "The frame rendered before and after the change is BYTE-IDENTICAL
       (md5 360b9845...), so the tessellation, winding, packed vertex slots
       and normals all survived the rewrite exactly."

Same signature: one occurrence, in prose, nothing reproduces it. Shape 1 found
it ONLY because it happened to live in a gate script; the scan below found it in
docs/. A proof sentence ("byte-identical", "verified", "confirmed") sitting next
to a hash that nothing produces is the same dead claim in a different room.

The check: a line that contains a COMPARISON CLAIM and a hash, where the hash
appears exactly once in the tree, is reported. The claim words are the ones that
assert an equality was checked (byte-identical / reproduced / verified). This is
deliberately conservative - the hash must ALSO be unreferenced - so a live
golden that is genuinely compared never trips it.

USAGE
    python3 tools/dead_constant_check.py [root]
Exit: 0 clean, 1 dead constants found, 2 usage/IO error.
"""
import os
import re
import sys

# 32 hex (md5), 40 (sha1), 64 (sha256). Word boundaries so a 40-char sha is not
# also matched as its own 32-char prefix: the alternation is longest-first and
# the lookarounds keep neighbours out.
HEX_RE = re.compile(r'(?<![0-9a-fA-F])([0-9a-fA-F]{64}|[0-9a-fA-F]{40}|[0-9a-fA-F]{32})(?![0-9a-fA-F])')

# Where a hash reads as a CLAIM about the current tree rather than a log entry.
# Shape 1 scans where a CLAIM ABOUT THE TREE reads as an assertion: gate
# scripts and workflows.
SCAN_DIRS = ('tools', '.github')

# Shape 2 (prose proofs) applies to documentation too - a spec that says "the
# frame is byte-identical (md5 ...)" is making the same claim.
PROSE_DIRS = ('tools', '.github', 'docs')

# Words that assert an equality was CHECKED. Paired with a once-only hash, the
# sentence is a proof with no procedure.
PROOF_WORDS = ('byte-identical', 'byte identical', 'bit-identical',
               'reproduced byte', 'reproduces byte')
SCAN_EXT = {'.sh', '.py', '.yml', '.yaml', '.mjs', '.js', '.c', '.h', '.txt', '.md', '.action'}
SCAN_DIR_ACTION_EXT = {'action.yml', 'action.yaml'}

# A whole-tree index is what decides "appears nowhere else", and it must include
# source too - a hash compared in C is live even if no script holds it.
INDEX_EXT = SCAN_EXT | {'.c', '.h', '.cc', '.cpp', '.mjs', '.js', '.json', '.toml', '.obj'}

# File types where a non-comment line is CODE, i.e. where seeing a hash outside a
# comment really does mean something READS or COMPARES it. In a .txt/.md/.json
# file a non-comment line is still prose: docs/compute.txt's "BYTE-IDENTICAL
# (md5 ...)" is not a comparison just because it is not prefixed with '#'.
# Getting this wrong made every hash in docs/ look live, which is exactly the
# class of defect this whole gate is about - a check that reads a category as
# its opposite.
CODE_EXT = {'.sh', '.py', '.c', '.h', '.cc', '.cpp', '.mjs', '.js', '.yml', '.yaml'}

SKIP_DIRS = {'.git', 'build', 'node_modules', '__pycache__', '.cache', 'dist', 'out'}

# A comment that NARRATES A SUPERSEDED value is history, not a claim about the
# current tree. Kept short on purpose and printed whenever it fires (see the
# HISTORY vs CLAIM note in the header) - an unreviewable exemption list would
# reproduce the exact defect this gate exists to catch.
HISTORY_WORDS = ('updated from', 'previous reference', 'previous', 'was replaced',
                 'superseded', 'used to be', 'old reference', 'it was')

# A line that also carries a CI run id is a dated observation of a RUN, not an
# assertion about the current tree ("run 46634612010 (87bba619) <hash>").
RUN_ID_RE = re.compile(r'\brun\s+\d{6,}\b')

# A line that says "every time" / "across N runs" is a SUMMARY OF OBSERVATIONS
# rather than a value the tree is asked to reproduce. Narrow on purpose: the
# phrase only works with an observation count, never plausibly with a hash
# that something is supposed to compare against.
OBSERVATION_PHRASES = ('every time', 'every single time', 'across eight',
                       'across 8', 'across three', 'across 3')

# Shell/python/yaml/c comment markers. A line is a comment when its first
# non-space run of characters starts with one of these.
COMMENT_PREFIXES = ('#', '//', '/*', '*', ';;')


def walk(root, exts, dirs=None):
    """Yield (path, relpath) for files under root with an extension in exts."""
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames[:] = [d for d in dirnames if d not in SKIP_DIRS]
        for fn in filenames:
            ext = os.path.splitext(fn)[1].lower()
            if ext not in exts and fn not in SCAN_DIR_ACTION_EXT:
                continue
            yield os.path.join(dirpath, fn)


def is_comment(line):
    s = line.lstrip()
    return s.startswith(COMMENT_PREFIXES)


def read_text(path):
    try:
        with open(path, 'r', encoding='utf-8', errors='replace') as f:
            return f.read()
    except OSError:
        return None


def main():
    root = sys.argv[1] if len(sys.argv) > 1 else '.'
    if not os.path.isdir(root):
        print(f'dead_constant: {root} is not a directory', file=sys.stderr)
        return 2

    # --- pass 1: everything, to build the "appears elsewhere" index ---------
    # Every hash occurrence anywhere, with a flag for whether it was in a
    # comment. A hash is live if it has ANY non-comment occurrence.
    total_occurrences = {}   # hash -> count
    live_hashes = set()      # hash -> appears at least once outside a comment

    for path in walk(root, INDEX_EXT):
        text = read_text(path)
        if text is None:
            continue
        for line in text.splitlines():
            hits = HEX_RE.findall(line)
            if not hits:
                continue
            commented = is_comment(line)
            ext = os.path.splitext(path)[1].lower()
            is_code = ext in CODE_EXT
            for h in hits:
                h = h.lower()
                total_occurrences[h] = total_occurrences.get(h, 0) + 1
                if is_code and not commented:
                    live_hashes.add(h)

    # --- pass 2: claims made in comments inside the gate/tool surface -------
    dead = []
    exempted = []
    for path in walk(root, SCAN_EXT):
        rel = os.path.relpath(path, root)
        if not rel.split(os.sep)[0] in SCAN_DIRS:
            continue
        text = read_text(path)
        if text is None:
            continue
        for lineno, line in enumerate(text.splitlines(), 1):
            if not is_comment(line):
                continue
            for h in HEX_RE.findall(line):
                h = h.lower()
                if h in live_hashes:
                    continue          # compared or produced somewhere: live
                low = line.lower()
                if (any(w in low for w in HISTORY_WORDS)
                        or any(w in low for w in OBSERVATION_PHRASES)
                        or RUN_ID_RE.search(low)):
                    exempted.append((rel, lineno, h))
                    continue          # narrated history, not a current claim
                dead.append((rel, lineno, h, line.strip()))

    # --- shape 2: prose proofs in docs/ -----------------------------------
    # A hash that appears exactly once, on a line that also asserts an equality
    # was verified. Scanned in comments AND (unlike shape 1) in doc prose, since
    # docs/compute.txt's "BYTE-IDENTICAL (md5 ...)" is a claim about the tree.
    seen = {d[2] for d in dead} | {e[2] for e in exempted}
    for path in walk(root, SCAN_EXT):
        rel = os.path.relpath(path, root)
        if rel.split(os.sep)[0] not in PROSE_DIRS:
            continue
        text = read_text(path)
        if text is None:
            continue
        lines = text.splitlines()
        for lineno, line in enumerate(lines, 1):
            if not HEX_RE.search(line):
                continue
            # The claim and the hash are usually on the SAME sentence but not
            # the same LINE (prose is wrapped at 78 columns): docs/compute.txt
            # says "is BYTE-IDENTICAL" on line 489 and "(md5 360b9845...)" on
            # 490. Compare against the line plus its two neighbours so a
            # wrapped sentence is read as the one claim it is.
            ctx = ' '.join(lines[max(0, lineno - 3):lineno]).lower()
            if not any(w in ctx for w in PROOF_WORDS):
                continue
            for h in HEX_RE.findall(line):
                h = h.lower()
                if h in live_hashes or h in seen:
                    continue  # compared somewhere, or already reported
                if total_occurrences.get(h, 0) != 1:
                    continue  # referenced more than once: not a lone claim
                dead.append((rel, lineno, h, line.strip()))
                seen.add(h)

    # de-duplicate: the same dead hash restated on several comment lines is one
    # constant, but each site is worth printing so the fix list is complete.
    for rel, lineno, h in exempted:
        print(f'dead_constant: exempt (history) {rel}:{lineno} {h}')

    if not dead:
        print(f'dead_constant: OK - every hash in a gate comment has an '
              f'executable referent ({len(exempted)} history exemption(s))')
        return 0

    uniq = sorted({d[2] for d in dead})
    print(f'dead_constant: FAIL - {len(uniq)} constant(s) recorded in a comment '
          f'with no command in the tree that produces or compares them\n')
    for rel, lineno, h, line in dead:
        print(f'  {rel}:{lineno}  {h}')
        print(f'      {line[:110]}')
    print('\n  A hash that appears ONLY inside a comment is a number somebody typed')
    print('  once. Either give it a runnable referent (a --record mode, a golden')
    print('  comparison, a committed artifact path) or delete the sentence: a dead')
    print('  claim in a gate file costs more than no claim, because it makes the')
    print('  file look maintained.')
    return 1


if __name__ == '__main__':
    sys.exit(main())
