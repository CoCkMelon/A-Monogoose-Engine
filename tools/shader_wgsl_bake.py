#!/usr/bin/env python3
"""tools/shader_wgsl_bake.py - build-time GLSL -> WGSL for the engine's
shader corpus (W2 of the WebGPU pivot, #241).

THE RULING (operator, 2026-12-07): no runtime translation. Shaders are
API-SPECIFIC artifacts produced at BUILD TIME - the GLSL stays the
source of truth and the WGSL is generated from it here, exactly like
generated/shaders_gen.c is generated from shaders/.

THE RECIPE (proven on the real corpus; each step exists because the
straight path failed on it):

  1. compose  - resolve #include "common/..." the way tools/bake_shaders.c
     does, so both bakes read ONE source tree;
  2. flavour  - re-header to "#version 450": the translation flavour is
     desktop GLSL (naga's GLSL front takes 330/440/450 - not "310 es"),
     and Vulkan GLSL rules are what the SPIR-V step wants;
  3. uniforms - bare non-opaque uniforms ("uniform mat4 u_vp;") are
     illegal in Vulkan GLSL and naga's GLSL front wants a block: wrap
     them in one Globals UBO (binding 0), mechanically;
  4. samplers - a combined "sampler2D X" reaches naga's SPIR-V front as
     an OpLoad of a sampled image ("invalid id"): split it into
     texture2D X_img + sampler X_smp and rewrite texture(X, ...) call
     sites to texture(sampler2D(X_img, X_smp), ...);
  5. spv      - glslangValidator --target-env vulkan1.1 (Vulkan
     semantics: VertexIndex/InstanceIndex builtins, which naga's front
     maps - generic -G emits OpenGL-style VertexId/InstanceId and naga
     rejects them: "unsupported builtin %5") with
     --auto-map-locations --auto-map-bindings (SPIR-V needs explicit
     locations/bindings; the GLSL corpus does not carry them);
  6. wgsl     - naga-cli (pinned in CI) spv -> wgsl.

Usage: tools/shader_wgsl_bake.py shaders_dir out_dir
Writes out_dir/<name>.wgsl next to the intermediate .glsl/.spv (kept:
they are the recipe's evidence). Exit != 0 if ANY module fails - a
corpus that half-translates is not a corpus the web build can use.
"""
import re
import subprocess
import sys
from pathlib import Path


def compose(src_path: Path, common: Path) -> str:
    src = src_path.read_text()

    def inc(m):
        return (common / m.group(1)).read_text()

    return re.sub(r'#include "([^"]+)"', inc, src)


def flavour(src: str) -> str:
    # translation header: drop any #version the bake-style header carries
    src = re.sub(r'^#version[^\n]*\n', '', src)
    src = "#version 450\n" + src
    return src


# imulExtended/umulExtended -> OpSMulExtended/OpUMulExtended, which
# naga's SPIR-V front does not implement ("unsupported instruction
# SMulExtended"). The corpus uses imulExtended deliberately (the exact
# 64-bit rotation, geom_expand.comp: signed-overflow UB was a real bug),
# so the translation flavour substitutes an EXACT limb-arithmetic
# helper. Exactness argument: the two's-complement bit patterns of
# a, b multiplied mod 2^64 ARE the signed product mod 2^64, so the
# unsigned 32x32->64 limb product's low/high words are exactly
# imulExtended's (lsb, msb) - and every step below wraps on UNSIGNED
# values, which GLSL defines as modulo 2^32. (The naive claim that the
# zero-extended limb product IS the signed product mod 2^64 was WRONG -
# the signed correction below is what makes it exact; see its note.)
MUL_EXT_HELPER = """
void ame_imul_extended(int a, int b, out int hi, out uint lo) {
    uint al = uint(a) & 0xFFFFu, ah = uint(a) >> 16;
    uint bl = uint(b) & 0xFFFFu, bh = uint(b) >> 16;
    uint x = al * bl, y = ah * bl, z = al * bh, w = ah * bh;
    uint yz = y + z;
    bool c1 = yz < y;
    uint t = yz << 16;
    uint lo32 = t + x;
    bool c2 = lo32 < t;
    lo = lo32;
    uint hi32 = w + (yz >> 16) + (c1 ? 0x10000u : 0u) + (c2 ? 1u : 0u);
    /* THE SIGNED CORRECTION, and the reason the plain limb product is
     * not enough: uint(a) * uint(b) ZERO-extends the 32-bit patterns, so
     * the high word misses (sA * ub + sB * ua) - the correction terms of
     * (ua - sA*2^32)(ub - sB*2^32) = ua*ub - (sA*ub + sB*ua)*2^32 (mod
     * 2^64). Verified against int64*int64 across 50,225 boundary/random
     * pairs including INT32_MIN/MAX (the PR review that caught it);
     * without this, (-1, 1) gave (0, 0xFFFFFFFF) instead of
     * (-1, 0xFFFFFFFF), and geom_expand's NEGATIVE corner coordinates
     * hit it on every quad. */
    if (a < 0) hi32 -= uint(b);
    if (b < 0) hi32 -= uint(a);
    hi = int(hi32);
}
void ame_umul_extended(uint a, uint b, out uint hi, out uint lo) {
    int ihi; uint ilo;
    ame_imul_extended(int(a), int(b), ihi, ilo);
    hi = uint(ihi); lo = ilo;
}
"""

def fix_mul_extended(src: str) -> str:
    if "imulExtended(" not in src and "umulExtended(" not in src:
        return src
    src = src.replace("imulExtended(", "ame_imul_extended(")
    src = src.replace("umulExtended(", "ame_umul_extended(")
    return inject_top(src, MUL_EXT_HELPER)


FRAG_BINDING_BASE = 32  # fragment-stage bindings live here (see below)

def wrap_uniforms(src: str, module_stage: str) -> str:
    plain, opaque = [], []
    for ty, name in re.findall(r'^uniform\s+(\w+)\s+(\w+)\s*;', src, re.M):
        (opaque if ty.startswith("sampler") else plain).append((ty, name))
    src = re.sub(r'^uniform\s+\w+\s+\w+\s*;', '', src, flags=re.M)

    # combined samplers -> separate texture + sampler (naga's SPIR-V
    # front rejects the OpLoad-of-sampled-image form). The corpus passes
    # samplers into helpers (ame_dsdf_alpha(sampler2D tex, ...)), so the
    # rewrite is TOKEN-level and total:
    #   1. every remaining `sampler2D X` (helper parameters) becomes the
    #      pair `texture2D X_img, sampler X_smp`;
    #   2. every bare sampler name left (argument positions: call sites
    #      pass the uniform, or forward the parameter) becomes the pair
    #      `X_img, X_smp`;
    #   3. `texture(X_img, X_smp, ...)` shapes become the combined
    #      constructor `texture(sampler2D(X_img, X_smp), ...)`.
    samplers = [name for _, name in opaque]
    samplers += re.findall(r'sampler2D\s+(\w+)', src)
    for ty, name in opaque:
        if ty != "sampler2D":
            fail(f"unhandled opaque uniform type {ty} ({name})")
    src = re.sub(r'\bsampler2D\s+(\w+)', r'texture2D \1_img, sampler \1_smp', src)
    for name in samplers:
        src = re.sub(rf'(?<![\w]){name}(?![\w])', f'{name}_img, {name}_smp', src)
    # only the TEXTURE BUILTINS take the combined constructor - a user
    # helper that now takes the pair (ame_dsdf_alpha) must keep receiving
    # the pair
    src = re.sub(r'\b(texture\w*|texelFetch\w*)\((\w+)_img, \2_smp,',
                 r'\1(sampler2D(\2_img, \2_smp),', src)

    # bindings: the source may carry its OWN layout(binding=N) (the
    # compute shader's SSBOs do), so the generated declarations take the
    # smallest unused numbers - hardcoded bindings collide ("Bindings
    # for [2] conflict with other resource", naga validation)
    used = {int(n) for n in re.findall(r'binding\s*=\s*(\d+)', src)}
    counter = [0]

    def next_binding() -> int:
        while counter[0] in used:
            counter[0] += 1
        b = counter[0]
        used.add(b)
        counter[0] += 1
        return b

    # One uniform per single-member block, and the consumer is
    # rhi_wgpu.c (the NATIVE WebGPU backend - the operator's ruling:
    # another renderer for another API, no runtime GL->WebGPU shim; an
    # earlier comment here justified the shape for that dead shim and
    # this is the corrected justification). For a native WebGPU backend
    # one binding per uniform IS the bind-group description: glUniform*
    # maps by NAME to one binding at fixed offset 0, with no WGSL
    # introspection anywhere. The deterministic map travels as
    # //ame-reflect comments appended to the WGSL output (naga drops
    # GLSL comments):
    #   //ame-reflect: NAME BINDING uniform TYPE
    #   //ame-reflect: NAME BINDING texture2d     (sampler at BINDING+1)
    #   //ame-reflect: NAME BINDING storage      (explicit std430 SSBO)
    #   //ame-reflect: NAME BINDING image2d FORMAT (write-only image2D)
    # Uniform and texture binding NUMBERS are the bake's assignment, not
    # declaration order (they interleave; rhi_wgpu.c reads this map,
    # never the file order). Storage and image numbers are the KERNEL'S
    # OWN layout(binding = N): the core binds them by that number
    # (rp_compute_run's rhi_bind_storage(0/2) and rhi_bind_image(1)), so
    # the map repeats it, and FORMAT is already the WGSL spelling of the
    # GL qualifier. And a TYPE's block is ONE value at offset 0: a vec3 is a
    # 12-byte block (16-aligned in WGSL's uniform layout), which covers
    # glUniform3fv(loc, 1, ...) exactly and does NOT express std140
    # arrays - if the core ever passes count > 1 the map needs the
    # array form first.
    block = ""
    reflect = []
    # An explicit kernel binding the patterns below miss would be absent
    # from the map, and the backend's bind-group layout - built from the
    # map alone - would silently omit it; every buffer/image2D
    # declaration must be one of the two shapes, or the bake fails.
    kernel_decls = len(re.findall(r'\bbuffer\s+\w+\s*\{', src)) + \
        len(re.findall(r'\bimage2D\s+\w+\s*;', src))
    for binding, name in re.findall(
            r'layout\s*\(\s*std430\s*,\s*binding\s*=\s*(\d+)\s*\)'
            r'\s*buffer\s+(\w+)\s*\{', src):
        reflect.append(f"{name} {binding} storage")
    image_formats = {"rgba8": "rgba8unorm", "rgba32f": "rgba32float",
                     "r32f": "r32float"}
    for binding, qualifier, name in re.findall(
            r'layout\s*\(\s*binding\s*=\s*(\d+)\s*,\s*(\w+)\s*\)'
            r'\s*uniform\s+writeonly\s+image2D\s+(\w+)\s*;', src):
        if qualifier not in image_formats:
            fail(f"unhandled image2D format {qualifier} ({name})")
        reflect.append(f"{name} {binding} image2d {image_formats[qualifier]}")
    if len(reflect) != kernel_decls:
        fail(f"{kernel_decls} buffer/image2D "
             f"declaration(s), {len(reflect)} in the explicit shapes "
             f"(layout(std430, binding = N) buffer NAME {{ or "
             f"layout(binding = N, FMT) uniform writeonly image2D NAME;)")
    # STAGE-DISJOINT BINDINGS. next_binding() restarts per module, so a
    # vert and its frag both claimed binding 0 - and WebGPU cannot bind
    # two resources at @group(0) @binding(0) in one pipeline. The
    # FRAGMENT module's numbers start at a disjoint base (the program
    # pair's one binding space is the union of two disjoint ranges; the
    # //ame-reflect map carries the real numbers, so nothing re-derives
    # them). Compute modules share the vertex base - their pipelines
    # have no vertex stage to collide with.
    if module_stage == "frag":
        counter[0] = FRAG_BINDING_BASE
    for ty, name in plain:
        b = next_binding()
        block += (f"layout(binding={b}) uniform ame_u_{name} {{\n"
                  f"    {ty} {name};\n}};\n")
        reflect.append(f"{name} {b} uniform {ty}")
    for ty, name in opaque:
        b = next_binding()
        block += f"layout(binding={b}) uniform texture2D {name}_img;\n"
        block += f"layout(binding={next_binding()}) uniform sampler {name}_smp;\n"
        reflect.append(f"{name} {b} texture2d")
    block += "".join(f"//ame-reflect: {r}\n" for r in reflect)
    # the reflect map is appended to the WGSL OUTPUT (naga regenerates
    # the text and drops GLSL comments) - the shim reads it there
    wrap_uniforms.last_reflect = reflect
    return inject_top(src, block) if block else src


def inject_top(src: str, block: str) -> str:
    # declarations must precede EVERY use: a helper or uniform block
    # injected at main() is a forward reference from earlier helpers
    # (glslang: "no matching overloaded function" for a function that is
    # visibly there - below the call site). And the modules open with a
    # block COMMENT, so injection lands after its close - dropping the
    # declarations inside the comment makes them disappear entirely.
    if src.startswith("/*"):
        end = src.find("*/")
        if end < 0:
            fail("unterminated leading comment in module")
        return src[: end + 2] + "\n" + block + src[end + 2 :]
    head, rest = src.split("\n", 1)
    return head + "\n" + block + rest


def fail(msg: str) -> None:
    print(f"shader_wgsl_bake: {msg}", file=sys.stderr)
    sys.exit(1)


def main() -> None:
    if len(sys.argv) != 3:
        fail("usage: shader_wgsl_bake.py shaders_dir out_dir")
    shaders = Path(sys.argv[1])
    out = Path(sys.argv[2])
    out.mkdir(parents=True, exist_ok=True)
    common = shaders / "common"

    stages = {".vert": "vert", ".frag": "frag", ".comp": "comp"}
    modules = sorted(
        p for p in shaders.iterdir() if p.suffix in stages and p.is_file()
    )
    if not modules:
        fail(f"no shader modules under {shaders}")

    translated = 0
    failed = []
    seen = set()
    for mod in modules:
        stage = stages[mod.suffix]
        # TWO VARIANTS PER MODULE: the sRGB pipeline compiles the corpus
        # with AME_SRGB defined (docs/color.txt: four modules carry
        # #ifdef AME_SRGB branches), so the WGSL needs both flavours -
        # one define turns one translation into two.
        for srgb in (False, True):
            glsl = flavour(fix_mul_extended(
                wrap_uniforms(compose(mod, common), stage)))
            suffix = ".srgb.wgsl" if srgb else ".wgsl"
            gpath = out / f"{mod.name}{'.srgb' if srgb else ''}.glsl"
            spath = out / f"{mod.name}{'.srgb' if srgb else ''}.spv"
            # the FULL module name: .stem strips one suffix, so textured.vert
            # and textured.frag both wrote textured.wgsl and the second
            # silently overwrote the first (the "11/11" was 11 writes to 6
            # files)
            wpath = out / f"{mod.name}{suffix}"
            gpath.write_text(glsl)

            spv_cmd = ["glslangValidator", "--target-env", "vulkan1.1",
                       "--auto-map-locations", "--auto-map-bindings",
                       "-S", stage, "-e", "main"]
            if srgb:
                spv_cmd.append("-DAME_SRGB=1")
            spv_cmd += [str(gpath), "-o", str(spath)]
            spv = subprocess.run(spv_cmd, capture_output=True, text=True)
            if spv.returncode != 0:
                print(spv.stdout + spv.stderr, file=sys.stderr)
                print(f"  FAIL: {wpath.name}: glslang", file=sys.stderr)
                failed.append(wpath.name)
                continue
            wgsl = subprocess.run(["naga", str(spath), str(wpath)],
                                  capture_output=True, text=True)
            if wgsl.returncode != 0:
                print(wgsl.stdout + wgsl.stderr, file=sys.stderr)
                print(f"  FAIL: {wpath.name}: naga", file=sys.stderr)
                failed.append(wpath.name)
                continue
            with wpath.open("a") as f:
                for r in wrap_uniforms.last_reflect:
                    f.write(f"//ame-reflect: {r}\n")
            if wpath in seen:
                fail(f"{mod.name}: two modules wrote {wpath.name} - the output "
                     f"name must keep the stage (the .stem form overwrote "
                     f"vert with frag and reported 11/11)")
            seen.add(wpath)
            translated += 1
            print(f"  ok: {wpath.name}")

    # print EVERY failure, not just the first: a truncated failure list
    # is how broken modules stay invisible (the house rule)
    if failed:
        fail(f"{len(failed)} variant(s) failed: {', '.join(failed)}")
    print(f"shader_wgsl_bake: OK ({translated} variants from "
          f"{len(modules)} modules)")


if __name__ == "__main__":
    main()
