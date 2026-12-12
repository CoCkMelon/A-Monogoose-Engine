#!/bin/sh
# wgsl_reflect_check.sh - the //ame-reflect round trip (W3b.2b.3, #241).
#
# rhi_wgpu.c builds its bind-group layout from the //ame-reflect map
# ALONE; it never reads the WGSL declarations. If the bake's map and the
# WGSL it appends to disagree (a wrong number, a wrong kind, a binding
# the map omits) the layout is wrong and WebGPU rejects the pipeline -
# or, worse, a uniform lands on another resource's binding. This check
# pins both halves of that seam:
#
#   1. the STORED FIXTURE - the baked kernel tools/web_rhi_wgpu_check_main.c
#      feeds the backend under the W3b gate (where the parser's verdict
#      is asserted: link, uniform location, storage + image dispatch) -
#      has a map that matches its own @binding declarations;
#   2. when glslangValidator and naga are on PATH (the CI web-shaders
#      job installs both), the fixture's GLSL source re-bakes to exactly
#      the stored reflect lines, and EVERY variant of the engine corpus
#      satisfies (1) too. Without the toolchain, part 2 is reported as
#      not run - never as passed.
#   3. the same fresh bake proves the CLIP-Z remap: every .vert module
#      carries ame_ndc_z_remap (GL NDC z in [-1, 1] -> WebGPU [0, 1]) and
#      no other stage does.
#
# Usage: sh tools/wgsl_reflect_check.sh [repo-root]
set -eu

ROOT="$(CDPATH= cd -- "${1:-$(dirname -- "$0")/..}" && pwd)"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

# The GLSL the stored fixture was baked from. Kept here, not in shaders/:
# it is a test kernel, and the engine corpus must not grow one.
mkdir -p "$WORK/src/common"
cat > "$WORK/src/reflect_fixture.comp" <<'EOF'
/* the W3b gate's kernel: one std430 buffer, one image, one uniform */
layout(local_size_x = 8, local_size_y = 8) in;
layout(std430, binding = 0) buffer Params { int p[]; };
layout(binding = 1, rgba8) uniform writeonly image2D OUT;
uniform int SCALE;
void main() {
    ivec2 c = ivec2(gl_GlobalInvocationID.xy);
    imageStore(OUT, c, vec4(float(p[0] * SCALE)));
}
EOF

BAKE=0
if command -v glslangValidator >/dev/null 2>&1 && command -v naga >/dev/null 2>&1; then
    BAKE=1
    python3 "$ROOT/tools/shader_wgsl_bake.py" "$WORK/src" "$WORK/fixture" >/dev/null
    python3 "$ROOT/tools/shader_wgsl_bake.py" "$ROOT/shaders" "$WORK/corpus" >/dev/null
fi

python3 - "$ROOT/tools/web_rhi_wgpu_check_main.c" "$WORK" "$BAKE" <<'PY'
import re
import sys
from pathlib import Path

probe, work, bake = Path(sys.argv[1]), Path(sys.argv[2]), sys.argv[3] == "1"


def stored_fixture() -> str:
    # the C string literal assigned to compute_src in the probe
    src = probe.read_text()
    m = re.search(r'static const char compute_src\[\] =\s*((?:"(?:[^"\\]|\\.)*"\s*)+);', src)
    if not m:
        sys.exit("wgsl_reflect_check: no compute_src fixture in " + str(probe))
    parts = re.findall(r'"((?:[^"\\]|\\.)*)"', m.group(1))
    return "".join(parts).encode().decode("unicode_escape")


def reflect_lines(wgsl: str) -> list:
    return [l for l in wgsl.splitlines() if l.startswith("//ame-reflect:")]


def check(name: str, wgsl: str) -> list:
    """Every reflected binding must be declared at that number with the
    kind the map names, and every @binding must be claimed by the map."""
    decls = {}
    for num, decl in re.findall(r'@group\(0\)\s*@binding\((\d+)\)\s*\n?\s*(var[^;]*;)', wgsl):
        decls[int(num)] = decl
    errors, claimed = [], set()
    for line in reflect_lines(wgsl):
        words = line.split()[1:]
        if len(words) < 3:
            errors.append(f"{name}: malformed line {line!r}")
            continue
        if words[0] == "block":
            # "block BINDING EXTENT": the merged std140 block's extent. It
            # must name a binding the map otherwise claims, and the extent
            # must cover every member's offset+size.
            if len(words) != 3 or not words[1].isdigit() or not words[2].isdigit():
                errors.append(f"{name}: malformed block line {line!r}")
                continue
            b, extent = int(words[1]), int(words[2])
            if not decls.get(b, "").startswith("var<uniform>"):
                errors.append(f"{name}: block {line!r} has no var<uniform> at "
                              f"@binding({b})")
            for ml in reflect_lines(wgsl):
                mw = ml.split()[1:]
                if len(mw) == 7 and mw[2] == "uniform" and mw[1].isdigit() \
                        and int(mw[1]) == b:
                    end = int(mw[4]) + int(mw[5])
                    if end > extent:
                        errors.append(f"{name}: {ml!r} ends at {end}, past the "
                                      f"block extent {extent}")
            claimed.add(b)
            continue
        rname, num, kind, rest = words[0], words[1], words[2], words[3:]
        if not num.isdigit():
            errors.append(f"{name}: {rname}: binding {num!r} is not a number")
            continue
        b = int(num)
        decl = decls.get(b, "")
        if kind == "uniform":
            # the merged-block shape: TYPE OFFSET SIZE STRIDE
            ok = len(rest) == 4 and rest[0][:1].isalpha() and \
                all(x.isdigit() for x in rest[1:]) and \
                decl.startswith("var<uniform>")
        elif kind == "texture2d":
            ok = not rest and "texture_2d<f32>" in decl and \
                ": sampler" in decls.get(b + 1, "")
            claimed.add(b + 1)
        elif kind == "depth2d":
            # textureLoad-fetched depth: texture_depth_2d, and the bake
            # collapses the sampler pair away - nothing at b+1
            ok = not rest and "texture_depth_2d" in decl
        elif kind == "storage":
            ok = not rest and decl.startswith("var<storage")
        elif kind == "image2d":
            ok = len(rest) == 1 and \
                f"texture_storage_2d<{rest[0]},write>" in decl.replace(" ", "")
        else:
            ok = False
        claimed.add(b)
        if not ok:
            errors.append(f"{name}: {line!r} disagrees with @binding({b}): "
                          f"{decl or 'no declaration'}")
    for b in sorted(set(decls) - claimed):
        errors.append(f"{name}: @binding({b}) is not in the reflect map "
                      f"(the backend's layout would omit it)")
    return errors


fixture = stored_fixture()
errors = check("stored fixture", fixture)
kinds = {l.split()[3] for l in reflect_lines(fixture)}
if not {"storage", "image2d", "uniform"} <= kinds:
    errors.append(f"stored fixture: covers {sorted(kinds)}, "
                  f"needs storage, image2d and uniform")
checked = 1
if bake:
    baked = (work / "fixture" / "reflect_fixture.comp.wgsl").read_text()
    if reflect_lines(baked) != reflect_lines(fixture):
        errors.append("stored fixture: its reflect lines differ from a fresh "
                      f"bake: {reflect_lines(baked)} vs {reflect_lines(fixture)}")
    for path in sorted((work / "corpus").glob("*.wgsl")):
        errors += check(path.name, path.read_text())
        checked += 1
    verts = 0
    for path in sorted((work / "corpus").glob("*.wgsl")):
        text = path.read_text()
        if ".vert" in path.name:
            if "ame_ndc_z_remap" not in text or "p.z * 0.5 + 0.5 * p.w" not in text:
                errors.append(f"{path.name}: no vertex z remap "
                              f"(GL NDC [-1, 1] -> WebGPU [0, 1])")
            else:
                verts += 1
        elif "ame_ndc_z_remap" in text:
            errors.append(f"{path.name}: z remap leaked outside the vertex stage")
    if verts == 0:
        errors.append("no .vert module was baked - the z remap check saw nothing")
for e in errors:
    print("FAIL " + e)
if errors:
    sys.exit(1)
print(f"wgsl reflect check: OK ({checked} module(s); fresh bake "
      f"{'compared' if bake else 'NOT RUN - glslangValidator/naga absent'})")
PY
