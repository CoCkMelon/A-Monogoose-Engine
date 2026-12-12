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

After naga, two text passes with a mandatory re-parse (a failed re-parse
fails the bake): depth_wgsl_rewrite collapses depth sampler pairs, and
vertex_z_remap maps every .vert entry point's clip z from GL's [-1, 1]
to WebGPU's [0, 1] (z' = z * 0.5 + 0.5 * w).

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

# std140/WGSL layout for the merged block (see wrap_uniforms): (SIZE, byte
# ALIGNMENT) per GLSL type. A vec3 is the trap: it ALIGNS to 16 but is only
# 12 bytes, so the scalar after it sits at +12, not +16. Same rule in
# std140 and in WGSL's struct layout (vec3<f32> size 12, align 16), which
# is what naga lays the merged struct out with - so these are the offsets
# the GPU will actually read, not a convenient approximation of them.
UNIFORM_LAYOUT = {
    "float": (4, 4), "int": (4, 4), "uint": (4, 4), "bool": (4, 4),
    "vec2": (8, 8), "ivec2": (8, 8), "uvec2": (8, 8),
    "vec3": (12, 16), "ivec3": (12, 16), "uvec3": (12, 16),
    "vec4": (16, 16), "ivec4": (16, 16), "uvec4": (16, 16),
    # a matNxN is N COLUMNS, each rounded up to a vec4 slot
    "mat2": (16, 8), "mat3": (48, 16), "mat4": (64, 16),
}

def wrap_uniforms(src: str, module_stage: str) -> str:
    plain, opaque = [], []
    # DEPTH SAMPLERS. GLSL cannot say "this sampler2D holds depth" and
    # WGSL cannot float-sample a depth texture (texture_depth_2d takes
    # textureLoad/textureSampleCompare only), so the knowledge is
    # DECLARED where it lives - in the shader source:
    #   //ame-sampler-kind NAME depth
    # Read the markers BEFORE the token rewrites below - those rewrite the
    # marker's own name. The pair-split still runs (valid GLSL needs the
    # combined sampler); depth_wgsl_rewrite() collapses the pair in the
    # WGSL afterwards.
    depth_names = set(re.findall(r'//ame-sampler-kind\s+(\w+)\s+depth\b', src))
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
    # ONE UNIFORM BLOCK PER MODULE, NOT ONE PER UNIFORM.
    # WebGPU caps DYNAMIC uniform buffers per PIPELINE LAYOUT at 8
    # (maxDynamicUniformBuffersPerPipelineLayout; the spec's default, the
    # guaranteed baseline, and what adapters actually hand out - Chromium's
    # SwiftShader adapter reports exactly 8 and REJECTS requiredLimits
    # above it). A vert/frag pair reflects its bindings into ONE layout, so
    # the per-uniform shape put a 3D program's 8 vertex + 2 fragment
    # uniforms (memory_game's lit pair) over that cap: the BindGroupLayout
    # failed, then the PipelineLayout, then every draw. Merging the module's
    # plain uniforms into a single std140 block spends ONE dynamic buffer
    # per module, so the pair costs 2 no matter how many uniforms it
    # declares.
    #
    # The merged block is std140-shaped, and the reflect map describes it:
    #   //ame-reflect: NAME BINDING uniform TYPE OFFSET SIZE STRIDE
    # One line per uniform and one `block` line naming the block extent.
    # glsl map is NAME -> ONE block at offset 0, so the backend skips to
    # each uniform's offset inside a single ring block per program.
    if plain:
        b = next_binding()
        fields = []
        off, align = 0, 1
        for ty, name in plain:
            size, base = UNIFORM_LAYOUT[ty]
            off = (off + base - 1) // base * base
            fields.append((ty, name, off))
            reflect.append(f"{name} {b} uniform {ty} {off} {size} {base}")
            off += size
            if base > align:
                align = base
        # Round the struct's SIZE up to its own alignment. naga rejects a
        # binding whose minBindingSize is short of what the shader reads
        # ("the shader uses more bytes of the buffer (32) than the layout's
        # minBindingSize (24)"), and rounding UP is never short. (WGSL
        # itself does NOT round - a struct's size is the last member's end
        # rounded to the struct alignment in some tooling and the raw end in
        # others; rounding up is legal under both and the tail is never
        # read.)
        off = (off + align - 1) // align * align
        reflect.append(f"block {b} {off}")
        block += (f"layout(binding={b}) uniform ame_u_globals {{\n"
                  + "".join(f"    {ty} {name};\n"
                            for ty, name, _ in fields) + "};\n")
    for ty, name in opaque:
        b = next_binding()
        block += f"layout(binding={b}) uniform texture2D {name}_img;\n"
        block += f"layout(binding={next_binding()}) uniform sampler {name}_smp;\n"
        # depth2d carries NO sampler at B+1 in the final WGSL (the pair is
        # collapsed post-naga; the hole in the binding space is harmless)
        reflect.append(f"{name} {b} {'depth2d' if name in depth_names else 'texture2d'}")
    block += "".join(f"//ame-reflect: {r}\n" for r in reflect)
    # the reflect map is appended to the WGSL OUTPUT (naga regenerates
    # the text and drops GLSL comments) - the shim reads it there
    wrap_uniforms.last_reflect = reflect
    wrap_uniforms.last_depth = sorted(depth_names)
    return inject_top(src, block) if block else src


def _depth_load(img: str, uv: str) -> str:
    # GL's plain depth read on a NEAREST sampler is a clamped point fetch;
    # textureLoad is the only float fetch texture_depth_2d allows
    # textureDimensions is vec2<u32>; the load wants vec2<i32> coords
    dim = f"vec2<i32>(textureDimensions({img}))"
    # textureLoad returns f32; GL's texture(depth, uv) returned a vec4
    # whose .r/.x the corpus reads - wrap it so every swizzle still works
    return (f"vec4<f32>(textureLoad({img}, clamp(vec2<i32>(({uv}) * "
            f"vec2<f32>({dim})), vec2<i32>(0), {dim} - vec2<i32>(1)), 0), "
            f"0.0, 0.0, 1.0)")


def depth_wgsl_rewrite(wgsl: str, depth_names) -> str:
    """Collapse each depth sampler's (texture, sampler) pair in naga's
    WGSL output: the sampler var/param/argument goes away, the texture
    becomes texture_depth_2d, and every textureSample(...) becomes the
    clamped textureLoad(...) above. naga's output shape is deterministic
    for the pinned version - and every variant is re-parsed afterwards,
    so a shape change fails the bake instead of shipping broken WGSL."""
    for name in depth_names:
        img, smp = f"{name}_img", f"{name}_smp"
        wgsl = wgsl.replace(f"var {img}: texture_2d<f32>;",
                            f"var {img}: texture_depth_2d;")
        # naga puts @group/@binding on their own lines above the var: an
        # orphaned attribute would duplicate onto the next declaration
        # ("repeated attribute") - swallow the attribute run with it
        wgsl = re.sub(rf"(?:@\w+[^\n]*\n\s*)*var {smp}: sampler;\s*\n",
                      "", wgsl)
        # parameter lists (naga emits img then smp; cover the reverse too)
        wgsl = wgsl.replace(f"{img}: texture_2d<f32>, {smp}: sampler,",
                            f"{img}: texture_depth_2d,")
        wgsl = wgsl.replace(f"{smp}: sampler, {img}: texture_2d<f32>,",
                            f"{img}: texture_depth_2d,")
        wgsl = wgsl.replace(f"{img}: texture_2d<f32>", f"{img}: texture_depth_2d")
        # textureSample(img, smp, UV) -> textureLoad(img, clamp(...), 0)
        out = []
        i = 0
        call = f"textureSample({img}, {smp},"
        while True:
            j = wgsl.find(call, i)
            if j < 0:
                out.append(wgsl[i:])
                break
            out.append(wgsl[i:j])
            k = j + len(call)
            depth = 1
            while k < len(wgsl) and depth:
                if wgsl[k] == "(":
                    depth += 1
                elif wgsl[k] == ")":
                    depth -= 1
                k += 1
            uv = wgsl[j + len(call):k - 1].strip()
            out.append(_depth_load(img, uv))
            i = k
        wgsl = "".join(out)
        # call arguments LAST: dropping them earlier would destroy the
        # textureSample pattern the rewrite above matches on
        wgsl = re.sub(rf"\b{img}, {smp},", f"{img},", wgsl)
        wgsl = re.sub(rf"\b{img}, {smp}\)", f"{img})", wgsl)
    return wgsl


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


def _matching(src: str, start: int, open_ch: str, close_ch: str) -> int:
    depth = 0
    for i in range(start, len(src)):
        if src[i] == open_ch:
            depth += 1
        elif src[i] == close_ch:
            depth -= 1
            if depth == 0:
                return i
    return -1


# The engine's shared vertex layout (rhi.h / render.h CUSTOM contract).
# The bake pins these locations EXPLICITLY: auto-map by declaration
# order silently miswires any shader whose `in` order differs (a_uv
# reading a_nrm, a_lit reading a_nrm.x - found by review, invisible to
# the gate mock which compiles no WGSL).
ATTRIB_LOCATION = {"a_pos": 0, "a_nrm": 1, "a_uv": 2, "a_col": 3, "a_lit": 4}


def pin_attrib_locations(src: str) -> str:
    """Give every vertex input its contracted layout(location = N)."""
    for m in re.finditer(r"(?m)^\s*in\s+\w+\s+(\w+)\s*;", src):
        if m.group(1) not in ATTRIB_LOCATION:
            fail(f"vertex input {m.group(1)} has no contracted location "
                 f"({', '.join(ATTRIB_LOCATION)}) - the engine's shared "
                 f"layout cannot bind it")
    return re.sub(r"(?m)^(\s*)(in\s+\w+\s+)(\w+)\s*;",
                  lambda m: f"{m.group(1)}layout(location = "
                            f"{ATTRIB_LOCATION[m.group(3)]}) "
                            f"{m.group(2)}{m.group(3)};",
                  src)


Z_REMAP_HELPER = """fn ame_ndc_z_remap(p: vec4<f32>) -> vec4<f32> {
    return vec4<f32>(p.x, p.y, p.z * 0.5 + 0.5 * p.w, p.w);
}
"""


def vertex_z_remap(wgsl: str) -> str:
    """GL's NDC z is [-1, 1] and the rasterizer maps (z + 1) / 2 to depth;
    WebGPU's clip space is z in [0, 1] directly and clips outside it. The
    engine's vertex shaders do GLSL z math, so every @vertex entry point's
    builtin(position) output is remapped z' = z * 0.5 + 0.5 * w, after naga.
    The caller re-parses the result: a shape naga no longer recognises
    fails the bake instead of shipping broken WGSL."""
    # naga names the position field per output struct; remember which
    # field each struct declares so a struct return can be remapped.
    pos_fields = {}
    for m in re.finditer(r'\bstruct\s+(\w+)\s*\{', wgsl):
        end = _matching(wgsl, m.end() - 1, "{", "}")
        if end < 0:
            fail(f"vertex z remap: unterminated struct {m.group(1)}")
        fm = re.search(r'@builtin\(position\)\s+(\w+)\s*:\s*vec4<f32>',
                       wgsl[m.end():end])
        if fm:
            pos_fields[m.group(1)] = fm.group(1)

    # every @vertex entry point: its return type says where position is
    # (a struct with the builtin field, or the builtin directly).
    entries = []
    for m in re.finditer(r'@vertex\b', wgsl):
        fn = re.compile(r'\bfn\s+\w+\s*\(').search(wgsl, m.end())
        if not fn:
            fail("vertex z remap: @vertex without a following fn")
        pclose = _matching(wgsl, fn.end() - 1, "(", ")")
        arrow = wgsl.find("->", pclose)
        brace = wgsl.find("{", arrow)
        if pclose < 0 or arrow < 0 or brace < 0:
            fail("vertex z remap: cannot read a @vertex signature")
        ret = wgsl[arrow + 2:brace].strip()
        bend = _matching(wgsl, brace, "{", "}")
        if bend < 0:
            fail("vertex z remap: unterminated @vertex body")
        if "@builtin(position)" in ret:
            entries.append((brace + 1, bend, None))
        elif ret in pos_fields:
            entries.append((brace + 1, bend, pos_fields[ret]))
        else:
            fail(f"vertex z remap: @vertex returns {ret!r}, which carries "
                 f"no builtin(position) field")
    if not entries:
        fail("vertex z remap: a .vert module has no @vertex entry point")

    # rewrite the LAST entry first so earlier spans stay valid
    for start, end, field in reversed(entries):
        body = wgsl[start:end]
        out, i, n = [], 0, 0
        for r in re.finditer(r'\breturn\s+([^;]+);', body):
            line = body.rfind("\n", 0, r.start()) + 1
            indent = re.match(r'[ \t]*', body[line:]).group(0)
            expr = r.group(1).strip()
            if field is None:
                repl = f"return ame_ndc_z_remap({expr});"
            else:
                v = f"ame_out_{n}"
                repl = (f"var {v} = {expr};\n"
                        f"{indent}{v}.{field} = ame_ndc_z_remap({v}.{field});\n"
                        f"{indent}return {v};")
                n += 1
            out.append(body[i:r.start()])
            out.append(repl)
            i = r.end()
        out.append(body[i:])
        wgsl = wgsl[:start] + "".join(out) + wgsl[end:]

    # module scope, before the first entry point: unlike the GLSL inject_top
    # path the WGSL's first line can be a struct header, so splitting on the
    # first newline would cut a declaration in half.
    at = wgsl.find("@vertex")
    return wgsl[:at] + Z_REMAP_HELPER + wgsl[at:]


def fail(msg: str) -> None:
    print(f"shader_wgsl_bake: {msg}", file=sys.stderr)
    sys.exit(1)


def emit_wgsl_table(out_dir: Path, prefix: str) -> None:
    """Write prefix.c/.h: the baked WGSL as the engine's module table.

    Same symbol shape as tools/bake_shaders.c's GLSL table
    (ame_shaders / ame_shader_count / ame_shader_src), so render.c's
    lookup is flavor-agnostic and the BUILD links one table or the
    other. Keys are the module names the engine asks for: the plain
    name and its .srgb twin (WGSL has no runtime #define AME_SRGB - the
    live pipeline picks the key; the GLSL path compiles one source with
    the define). Sorted for byte-reproducibility."""
    entries = sorted(
        (p.name[: -len(".wgsl")], p) for p in out_dir.glob("*.wgsl")
    )
    if not entries:
        fail("no baked .wgsl to tabulate")
    h = prefix + ".h"
    c = prefix + ".c"
    guard = "AME_SHADERS_WGSL_GEN_H"
    with open(h, "w") as f:
        f.write("/* GENERATED by tools/shader_wgsl_bake.py - do not edit. */\n")
        f.write(f"#ifndef {guard}\n#define {guard}\n")
        f.write("typedef struct { const char *name; const char *src; } "
                "ame_shader_src;\n")
        f.write("extern const ame_shader_src ame_shaders[];\n")
        f.write("extern const int ame_shader_count;\n")
        f.write("#endif\n")
    base = h.rsplit("/", 1)[-1]
    with open(c, "w") as f:
        f.write("/* GENERATED by tools/shader_wgsl_bake.py - do not edit. */\n")
        f.write(f'#include "{base}"\n')
        names = []
        for i, (key, path) in enumerate(entries):
            f.write(f"static const char ame_shader_src_{i}[] =\n")
            for line in path.read_text().split("\n"):
                esc = line.replace("\\", "\\\\").replace('"', '\\"')
                f.write(f'"{esc}\\n"\n')
            f.write(";\n")
            names.append((key, i))
        f.write("\nconst ame_shader_src ame_shaders[] = {\n")
        for key, i in names:
            f.write(f'    {{ "{key}", ame_shader_src_{i} }},\n')
        f.write("};\n")
        f.write(f"const int ame_shader_count = {len(names)};\n")


def main() -> None:
    argv = sys.argv[1:]
    gen_prefix = None
    if "--gen" in argv:
        i = argv.index("--gen")
        if i + 1 >= len(argv):
            fail("usage: shader_wgsl_bake.py shaders_dir out_dir [--gen prefix]")
        gen_prefix = argv[i + 1]
        del argv[i:i + 2]
    if len(argv) != 2:
        fail("usage: shader_wgsl_bake.py shaders_dir out_dir [--gen prefix]")
    sys.argv = [sys.argv[0]] + argv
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
            if stage == "vert":
                # pin the vertex inputs to the engine's shared layout
                # (see ATTRIB_LOCATION) - BEFORE glslang, whose
                # auto-map would otherwise assign declaration order
                glsl = pin_attrib_locations(glsl)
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
            final = wpath.read_text()
            rewritten = False
            if getattr(wrap_uniforms, "last_depth", None):
                final = depth_wgsl_rewrite(final, wrap_uniforms.last_depth)
                rewritten = True
            if stage == "vert":
                final = vertex_z_remap(final)
                rewritten = True
            if rewritten:
                with wpath.open("w") as f:
                    f.write(final)
                # text surgery is only trusted because it re-parses
                chk = subprocess.run(["naga", str(wpath), str(wpath) + ".re"],
                                     capture_output=True, text=True)
                if chk.returncode != 0:
                    print(chk.stdout + chk.stderr, file=sys.stderr)
                    fail(f"{wpath.name}: the post-naga rewrite left invalid WGSL")
                (wpath.parent / (wpath.name + ".re")).unlink(missing_ok=True)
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
    if gen_prefix:
        emit_wgsl_table(out, gen_prefix)
        print(f"shader_wgsl_bake: wrote {gen_prefix}.c/.h "
              f"({len(list(out.glob('*.wgsl')))} keys)")


if __name__ == "__main__":
    main()
