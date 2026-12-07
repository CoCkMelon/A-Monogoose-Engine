/* ame-next shader module: the POST pass fragment shader. Tint
 * multiply + radial vignette (later effects chain here). */
in vec2 v_uv;
uniform sampler2D u_tex;
uniform vec3 u_tint;
uniform float u_vig;
/* #248 item 2: 1 when the compose destination is an sRGB ATTACHMENT
 * (rp_present_target under the sRGB pipeline) - the hardware encodes on
 * write then, so the shader must hand it linear. 0 for the window and
 * any GL_RGBA8 destination, where this shader IS the one encode point. */
uniform int u_dst_srgb;
out vec4 o_col;
#include "color.glsl"
void main() {
    vec2 d = v_uv - vec2(0.5);
    float f = 1.0 - u_vig * min(1.0, 2.0 * dot(d, d));
    /* the scene target is sRGB-format: texture() hands back LINEAR light
     * (decoded), u_tint arrives decoded, the vignette is a linear scalar */
    vec4 s = texture(u_tex, v_uv);
#ifdef AME_SRGB
    /* the one encode point: linear result -> sRGB store (docs/color.txt)
     * - unless the destination's format already encodes (u_dst_srgb) */
    vec3 lin = s.rgb * u_tint * f;
    o_col = vec4(u_dst_srgb != 0 ? lin : ame_lin_to_srgb(lin), s.a);
#else
    o_col = vec4(s.rgb * u_tint * f, s.a);
#endif
}
