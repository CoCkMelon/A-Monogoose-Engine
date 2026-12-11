/* ame-next shader module: the LIT pass fragment shader.
 * Branchless shadow: amt = 0 subtracts exactly 0.0, so output stays
 * BIT-IDENTICAL to the unshadowed path when shadows are off. */
uniform sampler2D u_tex;
//ame-sampler-kind u_stex depth
uniform sampler2D u_stex;
uniform float u_shadow_amt;
uniform float u_stexel;
in vec2 v_uv;
in vec4 v_col;
in vec4 v_shadow;
in vec3 v_diff;
in vec2 v_ndl_lit;
out vec4 o_col;
#include "shadow_recv.glsl"
void main() {
    /* The texture is sampled ONCE and used twice: once for the shaded
     * colour, and once for the shadow term. The shadow removes the
     * DIRECT DIFFUSE light, and the diffuse light a surface reflects is
     * its albedo times the light - so the amount removed has to carry
     * the albedo too. Subtracting the raw v_diff (which has no texture
     * in it) removed the same amount from every surface: a dark
     * TEXTURED surface in shadow was driven below zero and came out pure
     * black, taking its ambient and its point lighting with it. With
     * t.rgb == 1 (the engine's white texture) this is bit-identical to
     * the old form, which is what keeps every golden render unchanged. */
    vec4 t = texture(u_tex, v_uv);
    vec4 c = t * v_col;
    vec3 sc = v_shadow.xyz / v_shadow.w * 0.5 + 0.5;
    float sh = 1.0;
    if (u_shadow_amt > 0.5 && v_ndl_lit.y > 0.0 &&
        sc.x > 0.0 && sc.x < 1.0 && sc.y > 0.0 &&
        sc.y < 1.0 && sc.z > 0.0 && sc.z < 1.0) {
        sh = ame_shadow_pcf(u_stex, sc, v_ndl_lit.x, u_stexel);
    }
    c.rgb = c.rgb - t.rgb * v_diff * (1.0 - sh) * u_shadow_amt;
    o_col = c;
}
