#!/usr/bin/env python3
"""api_census.py — the issue #6 Q3 tracked-census RECIPE (auditable).

Classifies every textual reference to each API function name by WHERE it
lives, in SEPARATE columns (the recipe ruling 7736258972; the census is an
instrument, the dispositions are the docs PR's business afterwards):

  own        the name's own declaration/definition lines
  hdr_inline references inside static-inline bodies in headers - including
             calls hidden ON a single-line inline definition line (the
             ame_v2_norm/ame_v2_dot trap: a def-line filter must not erase
             other names' references on that line)
  hdr_macro  references inside #define bodies in headers
  generated  generated paths (src/level_gen.c/.h, tests/assets/*)
  src        other references in src/
  tests      tests/** (excluding the generated paths)
  examples   examples/ and templates/**
  comments   mentions in comments only (comment text is stripped before any
             code classification and counted from the stripped-away text)

Rules, stated so a reviewer can re-derive them:
  1. the name universe is every function declared or static-inline defined
     in include/ame/*.h per DECL_RE below (documented regex; macro NAMES are
     a documented extension, not in v1);
  2. per (name, line), classification priority is own > hdr_macro >
     hdr_inline > generated > src > tests > examples; the comment column is
     additive (a line can carry a code reference and a comment mention);
  3. counts are LINE counts (one name twice on a line counts once).

What this does NOT claim: semantic liveness. Usage evidence is not proof
that an externally consumed API is dead (7736258972). The acceptance test
(tools/api_census_check.sh) plants references of every class and asserts
each lands in its own column; a recipe edit that loses a class fails it.
"""
import re
import sys
from pathlib import Path

DECL_RE = re.compile(
    r'^(?:static\s+inline\s+)?[A-Za-z_][\w\s\*]{0,80}?\b([a-z_][a-z0-9_]{2,})\s*\(',
    re.M)
KEYWORDS = {'return', 'sizeof', 'typeof', 'if', 'for', 'while', 'switch',
            'defined', 'static', 'inline', 'const', 'extern', 'typedef'}
GENERATED_PREFIX = ('src/level_gen.c', 'src/level_gen.h', 'tests/assets/')
INLINE_RE = re.compile(r'^\s*static\s+inline\b')
DEFINE_RE = re.compile(r'^\s*#\s*define\b')
WORD = r'\b%s\b'


def strip_comment(line):
    """Return (code, comment) parts of one line. Not a full C lexer: the
    fixture and the tree's headers use line comments and one-line blocks."""
    out, com = [], []
    i, n, in_block = 0, len(line), False
    while i < n:
        if in_block:
            if line[i:i + 2] == '*/':
                in_block = False
                i += 2
            else:
                com.append(line[i])
                i += 1
        elif line[i:i + 2] == '/*':
            in_block = True
            i += 2
        elif line[i:i + 2] == '//':
            com.append(line[i + 2:])
            break
        else:
            out.append(line[i])
            i += 1
    return ''.join(out), ''.join(com)


def is_own_line(code, n):
    """Is this line a declaration/definition of n itself? n( must be in
    declaration position: nothing statement-shaped before it on the line.
    That is what keeps `return fx_target();` inside fx_1line's body from
    counting as fx_target's own line (the single-line-inline trap)."""
    m = re.search(WORD % re.escape(n) + r'\s*\(', code)
    if not m:
        return False
    if DEFINE_RE.match(code):
        return bool(re.match(r'\s*#\s*define\s+' + re.escape(n) + r'\b', code))
    prefix = code[:m.start()]
    if re.search(r'[;{}=]|\breturn\b', prefix):
        return False
    return bool(re.match(r'^(?:static\s+inline\s+)?[\w\s\*]*$', prefix))


def classify(root):
    root = Path(root)
    names = []
    for h in sorted((root / 'include' / 'ame').glob('*.h')):
        # universe from CODE lines only: a `name(` mention in a doc comment
        # is documentation, not a declaration (measured: it inflated the
        # universe with phantom names).
        for line in h.read_text(errors='replace').splitlines():
            code, _ = strip_comment(line)
            for m in DECL_RE.finditer(code):
                if m.group(1) not in KEYWORDS and m.group(1) not in names:
                    names.append(m.group(1))
    cols = {n: dict.fromkeys(('own', 'hdr_inline', 'hdr_macro', 'generated',
                              'src', 'tests', 'examples', 'comments'), 0)
            for n in names}
    # ONE alternation over all names: the naive per-name-per-line loop is
    # O(names x lines) regex work and timed out on the real tree (measured).
    combined = re.compile(r'\b(?:' + '|'.join(
        sorted((re.escape(n) for n in names), key=len, reverse=True)) + r')\b')

    files = []
    for sub in ('include', 'src', 'tests', 'examples', 'templates'):
        d = root / sub
        if d.is_dir():
            files += [p for p in sorted(d.rglob('*'))
                      if p.suffix in ('.c', '.h') and p.is_file()]
    for p in files:
        r = p.relative_to(root).as_posix()
        generated = r.startswith(GENERATED_PREFIX)
        in_hdr = r.startswith('include/')
        for line in p.read_text(errors='replace').splitlines():
            code, com = strip_comment(line)
            com_hits = set(m.group(0) for m in combined.finditer(com))
            code_hits = set(m.group(0) for m in combined.finditer(code))
            for n in com_hits:
                cols[n]['comments'] += 1          # rule 3: line counts
            for n in code_hits:                    # one hit per line per name
                if is_own_line(code, n):
                    cols[n]['own'] += 1
                elif in_hdr and DEFINE_RE.match(code):
                    cols[n]['hdr_macro'] += 1
                elif in_hdr and INLINE_RE.match(code):
                    cols[n]['hdr_inline'] += 1
                elif generated:
                    cols[n]['generated'] += 1
                elif r.startswith('src/'):
                    cols[n]['src'] += 1
                elif r.startswith('tests/'):
                    cols[n]['tests'] += 1
                else:
                    cols[n]['examples'] += 1
    return names, cols


def main():
    root = sys.argv[1] if len(sys.argv) > 1 else '.'
    names, cols = classify(root)
    tot = dict.fromkeys(('own', 'hdr_inline', 'hdr_macro', 'generated',
                         'src', 'tests', 'examples', 'comments'), 0)
    for n in names:
        for k in tot:
            tot[k] += cols[n][k]
    print("api_census v1 (recipe: see tools/api_census.py docstring)")
    print(f"root: {root}   names: {len(names)}")
    print("column totals (line counts):")
    print("  own={own} hdr_inline={hdr_inline} hdr_macro={hdr_macro} "
          "generated={generated} src={src} tests={tests} examples={examples} "
          "comments={comments}".format(**tot))
    zero = [n for n in names if sum(cols[n][k] for k in
            ('hdr_inline', 'hdr_macro', 'generated', 'src', 'tests',
             'examples')) == 0]
    print(f"names with own-only code references (tail candidates): "
          f"{len(zero)}")
    return 0


if __name__ == '__main__':
    sys.exit(main())
