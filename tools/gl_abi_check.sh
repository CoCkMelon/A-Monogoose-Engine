#!/usr/bin/env bash
# Every entry in AME_GL_FUNCS declares PFNGL<NAME>PROC and binds the symbol
# "gl<fn>". Those two agree only when NAME == uppercase(fn). When they do not,
# the pointer's prototype and the real function's prototype take DIFFERENT
# argument types - and no compiler warns, because the loader hands back a void*
# and the cast is between a data pointer and a function pointer.
#
# Not hypothetical. X(CLEARDEPTH, ClearDepthf) declared the GLdouble prototype
# (glcorearb.h:262) and bound the GLfloat symbol (gl3.h:381), so every
# glClearDepthf(1.0f) passed a double in XMM0 whose low 32 bits the callee read
# as a float: 1.0 -> 0.0, 0.9 -> a large negative (clamped to 0), and
# 0.50000006 -> 1.0842022e-19. GL_DEPTH_CLEAR_VALUE went to 0 for the rest of
# the session, rp_begin_frame clears GL_DEPTH_BUFFER_BIT every frame, and with
# the engine's own glDepthFunc(GL_LEQUAL) nothing depth-tested drew again:
# 23660 px -> 0 px into a target, 4096 px -> 0 px into the window. Measured,
# with the fix verified in both directions (issue #6).
#
# Gate the RATIO and print EVERY mismatch: a truncated failure list is how
# sites stay invisible.
set -eu
ROOT="${1:-$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)}"
cd "$ROOT"
python3 - <<'PY'
import re, sys

try:
    # the list lives in its own header now (src/internal/rp_gl_funcs.h):
    # render.c and the wasm GL check (#241 S3) include it, so the three
    # cannot drift. The boundary anchors below still cover the old home.
    src = open('src/internal/rp_gl_funcs.h').read()
except OSError as e:
    print("GL ABI GATE: FAIL - cannot read src/internal/rp_gl_funcs.h (%s)" % e); sys.exit(1)

m = re.search(r'#define\s+AME_GL_FUNCS\(X\)(.*?)(?=\n/\*\s*NOTE:|\n#ifdef\s+AME_GL_DIRECT|\n#define\s+AME_GL_DECL|\n#endif)',
              src, re.S)
if not m:
    print("GL ABI GATE: FAIL - no AME_GL_FUNCS(X) list found in src/internal/rp_gl_funcs.h;")
    print("      either the loader was renamed (update this gate) or the parse is stale.")
    print("      Refusing to report PASS: an unfound list is not a clean list.")
    sys.exit(1)

body = re.sub(r'/\*.*?\*/', '', m.group(1), flags=re.S)   # comments are not entries
# [\s\\]* not \s*: multi-line entries carry the macro line-continuation
# backslash (X(CHECKFRAMEBUFFERSTATUS, \<newline> CheckFramebufferStatus))
# and those were the entries slipping past the check - the exact
# multi-line shape the CLEARDEPTH incident used.
pairs = re.findall(r'X\([\s\\]*([A-Za-z0-9_]+)[\s\\]*,[\s\\]*([A-Za-z0-9_]+)[\s\\]*\)', body)
if not pairs:
    print("GL ABI GATE: FAIL - the list parsed to 0 entries. That is a stale")
    print("      regex, not a clean tree; see the note above.")
    sys.exit(1)

bad = [(n, f) for n, f in pairs if n != f.upper()]
seen, dup = set(), []
for n, f in pairs:
    if f in seen:
        dup.append(f)
    seen.add(f)

print("  == GL loader ABI: does PFNGL<NAME>PROC match the symbol gl<fn>? ==")
print("  entries parsed from AME_GL_FUNCS: %d" % len(pairs))
for n, f in bad:
    print("    MISMATCH  X(%s, %s)" % (n, f))
    print("        declares PFNGL%sPROC, binds the symbol \"gl%s\"" % (n, f))
    print("        the two prototypes take different argument types, so the call")
    print("        passes the wrong one; the compiler cannot see it (void* cast).")
    print("        fix: X(%s, %s)" % (f.upper(), f))
for f in sorted(set(dup)):
    print("    DUPLICATE  gl%s appears twice in the list (declared twice)" % f)
if bad or dup:
    print("GL ABI GATE: FAIL (%d mismatch, %d duplicated, of %d entries)"
          % (len(bad), len(set(dup)), len(pairs)))
    sys.exit(1)
print("  ok: every entry's prototype name is the uppercase of the symbol it binds")
print("GL ABI GATE: PASS")
PY
