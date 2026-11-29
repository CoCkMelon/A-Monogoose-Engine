#!/bin/sh
# api_counts.sh v2 — S3 (API leanness 2) baseline / acceptance counters.
#
# Every number in the S3 brief comes from here. The script prints the COMMAND
# above each number so a reviewer can re-run the one-liner by hand, and prints a
# POSITIVE HIT beside every count so a misspelled needle shows up as an
# implausible clean sweep rather than a plausible zero.
#
# usage: sh tools/api_counts.sh [repo-root]
#
# Baseline at df5c2eec (the pre-S3 trunk) is committed beside this script as
# tools/baseline_df5c2eec.txt. Acceptance = the diff between that file and a
# run at the post-S3 sha. Run it from the repo root: the baseline header
# records "sha : (no git)" because it was produced in a detached copy, so
# always state the tree a run was measured at when quoting its numbers.

set -u
ROOT="${1:-.}"
cd "$ROOT" || { echo "no such root: $ROOT" >&2; exit 2; }
miss=0
need() { [ -e "$1" ] || { echo "MISSING: $1" >&2; miss=1; }; }
for p in include/ame/camera.h include/ame/render.h include/ame/text.h src/camera.c src/render.c src/text.c src/debug_watch.c templates/game/main.c; do need "$p"; done
[ "$miss" -eq 0 ] || { echo "not an ame repo root" >&2; exit 2; }

CAM='camera_desc|camera_ortho2d|camera_persp3d|camera_pos|camera_look|camera_up|camera_fov_deg|camera_depth_range|camera_zoom|camera_snap|camera_viewport|camera_build'
TD='text_draw_screen|text_draw_world'

# occurrences = every textual call-shaped hit (definitions included)
occ() { grep -rhoE "$1" --include='*.c' examples templates tests src 2>/dev/null | wc -l | tr -d ' '; }
# definitions = column-0 definition lines in src/ (function name followed by '(')
def() { grep -hcE "^[A-Za-z_].*[ *]($1)\(" src/*.c 2>/dev/null | awk '{s+=$1} END{print s+0}'; }
# sample hit, so a zero is never reported without a control
sample() { grep -rnoE "$1" --include='*.c' examples templates tests src 2>/dev/null | head -1; }

echo "================================================================"
echo "AME S3 api_counts v2 — baseline"
echo "root: $(pwd)"
echo "sha : $(git rev-parse HEAD 2>/dev/null || echo '(no git)')"
echo "================================================================"

echo
echo "== builder surface: occurrences / definitions / call sites ========"
echo "# grep -rhoE '<family>' --include='*.c' examples templates tests src | wc -l"
c_occ=$(occ "\b($CAM)\(");  c_def=$(def "$CAM");  c_cal=$((c_occ - c_def))
r_occ=$(occ '\brp_desc_[a-z_]+'); r_def=$(def 'rp_desc_[a-z_]+'); r_cal=$((r_occ - r_def))
t_occ=$(occ "\b($TD)\(");   t_def=$(def "$TD");   t_cal=$((t_occ - t_def))
printf 'camera        occ=%-4s def=%-3s call sites=%s\n' "$c_occ" "$c_def" "$c_cal"
printf 'rp_desc_*     occ=%-4s def=%-3s call sites=%s\n' "$r_occ" "$r_def" "$r_cal"
printf 'text_draw     occ=%-4s def=%-3s call sites=%s\n' "$t_occ" "$t_def" "$t_cal"
printf 'TOTAL call sites = %s\n' "$((c_cal + r_cal + t_cal))"
echo "  positive hit (camera)   : $(sample '\b(camera_desc|camera_pos)\(')"
echo "  positive hit (rp_desc)  : $(sample '\brp_desc_[a-z_]+')"
echo "  positive hit (text_draw): $(sample "\b($TD)\(")"
echo "  text_draw engine call sites (src/, excluding text.c definitions):"
grep -rnoE "\b($TD)\(" --include='*.c' src 2>/dev/null | grep -v 'src/text.c' | sed 's/^/    /'

echo
echo "== app-facing LINES (a different metric from call sites) ========="
echo "# grep -rnE '<family>' --include='*.c' examples templates tests | wc -l"
l_cam=$(grep -rnE "\b($CAM)\(" --include='*.c' examples templates tests 2>/dev/null | wc -l | tr -d ' ')
l_rd=$(grep -rnE '\brp_desc_[a-z_]+\(' --include='*.c' examples templates tests 2>/dev/null | wc -l | tr -d ' ')
l_td=$(grep -rnE '\btext_draw_(screen|world)\(' --include='*.c' examples templates tests 2>/dev/null | wc -l | tr -d ' ')
printf 'camera lines=%s  rp_desc lines=%s  text_draw lines=%s  TOTAL=%s\n' "$l_cam" "$l_rd" "$l_td" "$((l_cam + l_rd + l_td))"
echo "  NOTE: lines != calls for camera (nested/chained calls share a line):"
echo "        camera lines=$l_cam calls=$c_cal  (deliberate gap: the churn metric counts LINES,"
echo "        the migration metric counts CALLS; quoting 217 next to 278 mixes them)"
echo "  positive hit: $(grep -rnE '\bcamera_(desc|viewport)\(' --include='*.c' examples templates tests 2>/dev/null | head -1)"

echo
echo "== text_draw signature gate (param-list commas at depth 1) ======="
echo "# join each declaration to its ');', count top-level commas: 0 = migrated"
python3 - <<'PY'
import re
t=open('include/ame/text.h',encoding='utf-8',errors='replace').read()
def commas(decl):
    inner=decl[decl.index('(')+1:decl.rindex(')')]
    depth=0; n=0
    for ch in inner:
        if ch in '([{': depth+=1
        elif ch in ')]}': depth-=1
        elif ch==',' and depth==0: n+=1
    return n
legacy=list(re.finditer(r'(void\s+text_draw_(?:screen|world)\s*\([^;]*\)\s*;)', t, re.S))
for m in legacy:
    decl=' '.join(m.group(1).split())
    print(f'  LEGACY commas at depth 1 = {commas(decl)}   {decl[:88]}')
if not legacy:
    print('  LEGACY text_draw_screen/_world decls: 0  (migrated away)')
# the migrated form: the descriptor + the single entry point
d=re.search(r'\}\s*ame_text_draw_arg\s*;', t)
f=re.search(r'(void\s+ame_text_draw\s*\([^;]*\)\s*;)', t, re.S)
print(f'  ame_text_draw_arg struct : {"present" if d else "MISSING"}')
if f:
    decl=' '.join(f.group(1).split())
    print(f'  ame_text_draw commas at depth 1 = {commas(decl)}   {decl}')
else:
    print('  ame_text_draw decl: MISSING')
# the gate only passes if the NEW form exists and the old form is gone
print('  GATE:', 'PASS' if (d and f and not legacy) else 'FAIL')
PY

echo
echo "== camera division surface (/ c->zoom) ==========================="
echo "# grep -n '/ c->zoom' src/camera.c   -> count, lines, enclosing fn"
echo "expressions : $(grep -c '/ c->zoom' src/camera.c)"
python3 - <<'PY'
import re
src=open('src/camera.c',encoding='utf-8',errors='replace').read().split('\n')
starts=[]
for i,l in enumerate(src,1):
    m=re.match(r'^(?:static\s+)?(?:const\s+)?[A-Za-z_][\w \*]*?\b([A-Za-z_]\w*)\s*\(', l)
    if m and not l.startswith((' ','\t','/','*')):
        starts.append((i,m.group(1)))
def owner(n):
    cur='<none>'
    for i,name in starts:
        if i<=n: cur=name
        else: break
    return cur
lines=[i for i,l in enumerate(src,1) if '/ c->zoom' in l]
print('  lines      :', ' '.join(map(str,lines)))
from collections import Counter
for fn,c in Counter(owner(i) for i in lines).items():
    print(f'  {fn:42s} {c}')
print('  distinct enclosing functions:', len(set(owner(i) for i in lines)))
PY

echo
echo "== rp_init error surface (SCOPED to the function body) ==========="
echo "# negative returns only mean something inside rp_init's body"
# the return type changed to ame_error_code in S3, so match ANY type: a recipe
# pinned to '^int' silently finds nothing and prints an empty body range.
start=$(grep -nE '^[A-Za-z_][A-Za-z0-9_ *]*\brp_init\(' src/render.c | head -1 | cut -d: -f1)
end=$(awk -v s="$start" 'NR>s && /^}/ {print NR; exit}' src/render.c)
echo "  body: render.c:$start-$end"
echo "  legacy return -N  : $(sed -n "${start},${end}p" src/render.c | grep -cE 'return -[0-9]')"
echo "  error-code returns: $(sed -n "${start},${end}p" src/render.c | grep -cE 'return (AME_ERR_|ame_last_error_code)')"
echo "  unscoped control  : $(grep -cE 'return -[0-9]' src/render.c) in whole file (why scoping matters)"
echo "  app callers discarding the result:"
grep -rn 'rp_init(&[a-z]*);' --include='*.c' examples templates 2>/dev/null | sed 's/^/    /'

echo
echo "== S.desc field reads (why the replacement is 20 B) =============="
echo "# grep -c 'S.desc.<field>' src/render.c"
echo "# REPORTS only. The GATE over the same field list is tools/tier_gate.sh:"
echo "#   it names fields by what a ZERO MEANS (tier 1 = zero is wrong or is"
echo "#   refused at startup -> 100% of sites; tier 0 = zero IS the default),"
echo "#   and separately checks that every field declared in rp_state.live is"
echo "#   ASSIGNED in rp_init. This section counts reads; reads are not evidence"
echo "#   of a write, and a field read 5 times and written 0 times reads zero"
echo "#   forever. Run the gate, do not eyeball these numbers."
for f in gles depth_test blend clear cam width height max_quads; do
  printf '  S.desc.%-11s %s\n' "$f" "$(grep -c "S\.desc\.$f" src/render.c)"
done

echo
echo "== public int-returning declarations ============================"
echo "# grep -h ');$' include/ame/*.h | grep -oE '^int [A-Za-z_]+' | sort -u | wc -l"
python3 - <<'PY2'
import glob,re
def decls(kind):
    s=set()
    for f in glob.glob('include/ame/*.h'):
        t=open(f,encoding='utf-8',errors='replace').read()
        for m in re.finditer(r'^\s*%s\s+\**\s*([A-Za-z_]\w*)\s*\(' % kind, t, re.M):
            s.add(m.group(1))
    return s
i=decls('int'); b=decls('bool')
print(f'  int  : {len(i)}   (recipe: ^\\s*int ... ( -- NOT scoped to lines ending ");" )')
print(f'  bool : {len(b)}   (excluded by an int recipe; stated so 42 is not read as all predicates)')
print(f'  int|bool : {len(i|b)}')
PY2
echo "  control: the ');'-scoped recipe sees only $(grep -h ');$' include/ame/*.h | grep -cE '^int\s') single-line int decls"" - multi-line ones (rp_init, ...) are missed, which is why the recipe is stated above the number"

echo
echo "== census (gate the DELTA, never the absolute) ==================="
echo "  declaration lines ending ');' : $(grep -h ');$' include/ame/*.h | wc -l | tr -d ' ')"
echo "  distinct names before first '(' : $(grep -h ');$' include/ame/*.h | grep -oE '[A-Za-z_][A-Za-z0-9_]*\(' | tr -d '(' | sort -u | wc -l | tr -d ' ')"
echo "  NOTE: the ');'-scoped recipe above is prose-sensitive, so its delta"
echo "        understates the migration. Measured name-level truth (comments"
echo "        stripped, wrapped signatures joined, include/ame only):"
echo "        279 -> 259 = -20 : 22 removed (12 camera builders + 8 rp_desc_*"
echo "        + text_draw_screen/world), 2 added (camera_make, ame_text_draw)."
echo "        The recipe prints -13 (240 -> 227) because it cannot see"
echo "        camera_ortho2d/camera_zoom (trailing comment) or text_draw_screen/"
echo "        text_draw_world (wrapped signature), and counts continuation lines."
echo "        ame_v2_lerp/ame_v3_lerp are static inline DEFINITIONS: +2 API"
echo "        surface, 0 declaration names - do not mix the two units."

echo
echo "== reference template ==========================================="
echo "  templates/game/main.c: $(wc -l < templates/game/main.c) total," \
     "$(grep -vcE '^[[:space:]]*$|^[[:space:]]*//|^[[:space:]]*/\*|^[[:space:]]*\*' templates/game/main.c) code lines"
echo "  ACCEPT <= 44; measured floor 35 (no text), full 40"

echo
echo "== Lean mirror =================================================="
echo "  lean/Ame/*.lean : $(ls lean/Ame/*.lean 2>/dev/null | wc -l | tr -d ' ') modules / $(cat lean/Ame/*.lean 2>/dev/null | wc -l | tr -d ' ') lines"

echo
echo "== style gate: withdrawn builder vocabulary ====================="
echo "# three numbers: withdrawn 11 -> 2, survivors named, replacement 0 -> 5"
echo -n "  withdrawn : "
grep -rniE 'mutates? in place|fluent|return the same pointer|cheap to chain|builder style' \
  --include='*.txt' --include='*.md' --include='*.h' --exclude-dir=tools . 2>/dev/null | grep -v agent-sequence.txt | wc -l
echo "  survivors (expected, dated records - do NOT edit):"
grep -rniE 'mutates? in place|fluent|return the same pointer|cheap to chain|builder style' \
  --include='*.txt' --include='*.md' --include='*.h' --exclude-dir=tools . 2>/dev/null | grep -v agent-sequence.txt \
  | grep -E 'AGENT_HANDOFF|BENCH_REPORT' | cut -d: -f1,2 | sed 's/^/    /'
echo "  control, bare 'builder' (do NOT gate on this):"
echo "    --exclude-dir=tools, *.txt/*.md/*.h, minus agent-sequence: $(grep -rniE 'builder' --include='*.txt' --include='*.md' --include='*.h' --exclude-dir=tools . 2>/dev/null | grep -v agent-sequence | wc -l)"
echo "    (load-bearing elsewhere: prefab callbacks, particles doc, README item 2 that survives S3;"
echo "     without --exclude-dir=tools this rises by 3 once baseline_*.txt is committed)"
echo -n "  replacement rule ('struct[ -]literal' in the 5 live files) : "
grep -liE 'struct[ -]literal' docs/principles.txt docs/README.txt docs/agents.txt \
  include/ame/render.h include/ame/camera.h 2>/dev/null | wc -l
echo "    (0 today -> 5 after S3; a deletion-only gate is passable by amputation)"
echo "    hyphen class matters: $(printf 'a struct-literal x\n' | grep -c 'struct literal') vs $(printf 'a struct-literal x\n' | grep -cE 'struct[ -]literal') (plain vs class)"
echo -n "  docs/render.txt stale rp_desc_* references : "
grep -rnoE '\brp_desc_[a-z_]+' --include='*.txt' docs/ 2>/dev/null | grep -v agent-sequence.txt | wc -l
echo "    (4 today -> 2 after S3; the 2 survivors are deliberate historical"
echo "     prose in docs/render.txt explaining WHY .depth_test/.blend/.clear"
echo "     must be stated - deleting them to reach 0 would be amputation)"
echo -n "  docs/ stale text_draw multi-arg references : "
grep -rnoE '\btext_draw_(screen|world)\([^;)]*,' --include='*.txt' docs/ 2>/dev/null | grep -v agent-sequence.txt | wc -l
echo "    (control: docs/ text_draw mentions that are single-arg or prose: $(grep -rnoE '\btext_draw_(screen|world)' --include='*.txt' docs/ 2>/dev/null | grep -v agent-sequence.txt | wc -l) total)"

echo
echo "== goldens ======================================================"
echo "# headless golden recipes; opus example only with AME_OPUS"
grep -rln 'AME_SCREENSHOT' examples/*/*.c 2>/dev/null | sed 's/^/  /'
if grep -rqs 'audio_opus' examples/ 2>/dev/null; then
  echo "  audio_opus present -> 9 goldens with AME_OPUS, 8 without"
fi

echo
echo "================================================================"
echo "done. diff this output against tools/baseline_df5c2eec.txt"
echo "================================================================"
