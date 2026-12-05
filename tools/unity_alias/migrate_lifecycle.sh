#!/bin/sh
# migrate_lifecycle.sh — rewrite an example's app_* hook DEFINITIONS to the
# Unity-style aliases and add the opt-in include.
#
# Why a script and not a sed one-liner: the replacement must touch only the
# DEFINITION lines and the include block, never a call site or a comment that
# happens to contain the name, and it must be idempotent so it can be re-run.
#
# usage: sh tools/unity_alias/migrate_lifecycle.sh examples/biscuit/app.c
set -eu
f="${1:?usage: migrate_lifecycle.sh <app.c>}"
[ -f "$f" ] || { echo "no such file: $f" >&2; exit 2; }

if grep -q 'include <ame/unity.h>' "$f"; then
    echo "already migrated: $f"; exit 0
fi

python3 - "$f" <<'PY'
import re, sys, pathlib
p = pathlib.Path(sys.argv[1]); s = p.read_text()
orig = s

# 1. definitions only: a hook signature at the start of a line. Call sites,
#    comments and declarations in headers are deliberately left alone.
defs = [
    (r'^ame_loop_desc app_loop\(void\)',            'ame_loop_desc Setup(void)'),
    (r'^int app_init\(void\)',                      'int Awake(void)'),
    (r'^int app_fixed\(float dt\)',                 'int FixedUpdate(float dt)'),
    (r'^int app_step\(float dt\)',                  'int Update(float dt)'),
    (r'^int app_render\(void\)',                    'int OnRender(void)'),
    (r'^void app_resize\(int w, int h\)',           'void OnResize(int w, int h)'),
    (r'^void app_quit\(void\)',                     'void OnDestroy(void)'),
    (r'^int app_event\(const ame_ev \*\w*\)',       'int OnEvent(const ame_ev *event)'),
]
for pat, rep in defs:
    s = re.sub(pat, rep, s, flags=re.M)

# 2. the opt-in include, inserted after the last local #include so it can never
#    rewrite an engine declaration
lines = s.split('\n')
last = max(i for i, l in enumerate(lines) if l.startswith('#include'))
block = ['', '/* OPT-IN: Unity-style names for the engine lifecycle (include/ame/unity.h).',
         ' * Adds no code: every alias is an #define to the symbol below, so this file',
         ' * still defines app_init / app_fixed / app_render under the names the engine',
         ' * links against. */',
         '#include <ame/unity.h>']
lines[last+1:last+1] = block
s = '\n'.join(lines)

if s == orig:
    print(f"no lifecycle definitions found in {p}"); sys.exit(1)
p.write_text(s)
print(f"migrated {p}")
PY

echo "verify:"
grep -n '^ame_loop_desc Setup\|^int Awake\|^int FixedUpdate\|^int Update(\|^int OnRender\|^void OnResize\|^void OnDestroy\|^int OnEvent' "$f" || true
