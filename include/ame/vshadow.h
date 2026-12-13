/* ame-next — vshadow: VERTEX-PROJECTED shadows (no shadow map, no extra pass).
 *
 * The cheap half of the shadow trade (render.txt): caster triangles are
 * projected onto a receiver PLANE along the light, CPU-side, once per
 * build; the result is ordinary unlit geometry blended over the receiver
 * (AME_RP_BLEND_ALPHA with a dark tint, or MULT). No depth pre-pass, no
 * 2048^2 buffer, no PCF taps - the cost is a per-frame CPU projection of
 * the caster soup and, for soft edges, one small coverage upload.
 *
 * Recreated from the reference "dynamic-3d-shadow-system" (three.js):
 * its sharp pass is exactly this projection; its soft pass samples a
 * per-vertex alpha field around the silhouette, and disk_alpha() here is
 * that system's analytic circular-segment profile, unchanged:
 *
 *   a(t) = 1/2 + (asin t + t*sqrt(1 - t^2)) / pi      t clamped to [-1, 1]
 *
 * Two outputs per build, both derived from ONE projected soup:
 *   - ame_vshadow_mesh(): the projected triangles themselves (sharp).
 *   - ame_vshadow_field(): a w*h coverage grid on the receiver, for
 *     rp_load_texture(..., comps 1, ...) + rp_update_texture - the soft
 *     look, sampled exactly like the reference's per-vertex grid.
 *
 * Deliberate v1 scope (the reference's other halves are NOT here):
 * planar receivers only (no heightfield Newton solve), no inter-body
 * shadow shells, no BVH semishadow sampling. Casters are world-space
 * triangles (ame_vshadow_add_tri) or ame_mesh instances - procedural
 * quads (flip cards) and baked meshes both land in the same soup.
 *
 * The module owns its scratch and output; it allocates once at create
 * and grows by doubling. No GL, no rp dependency: it only fills
 * ame_mesh and byte buffers, so it is unit-testable without a context.
 */
#ifndef AME_VSHADOW_H
#define AME_VSHADOW_H

#include <ame/ame.h>
#include <ame/mesh.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ame_vshadow ame_vshadow;

/* Create/destroy. NULL on allocation failure (ame_set_error). */
ame_vshadow *ame_vshadow_create(void);
void ame_vshadow_destroy(ame_vshadow *vs);

/* The receiver plane: a point ON the plane and its unit normal (the
 * side the light is on). Defaults to y = 0, +Y. The plane basis used by
 * ame_vshadow_field is FIXED by the normal:
 *   bu = |rn.y| < 0.9 ? normalize(cross((0,1,0), rn)) : (1, 0, 0)
 *   bv = cross(rn, bu)
 * so a caller can build the receiving quad with the same axes. */
void ame_vshadow_receiver(ame_vshadow *vs, const float point[3],
                          const float normal[3]);

/* The receiver basis currently in effect (the rule above), for callers
 * that map field texels onto a receiving quad - the single source of
 * truth so the quad and the field cannot drift apart. Either pointer may
 * be NULL to skip that axis. */
void ame_vshadow_basis(const ame_vshadow *vs, float bu[3], float bv[3]);

/* The light. dir = the direction the light TRAVELS (rp_lighting's
 * convention); projection is parallel. pos = a point-light position;
 * projection radiates from it. penumbra is the light's softness SIZE:
 * the point light's radius in world units, or the directional light's
 * angular radius as a slope (tan theta). The soft-edge halfwidth at the
 * receiver is the angular halfsize times the caster-to-receiver travel
 * (penumbra * travel / light_dist for point, penumbra * travel for
 * dir), so a silhouette edge is a step where the caster touches the
 * receiver and softens with caster height - the reference's shadow
 * sharpness, which is geometric, not a knob. penumbra <= 0 builds the
 * sharp soup only; the field is then a binary coverage mask. */
void ame_vshadow_light_dir(ame_vshadow *vs, const float dir[3],
                           float penumbra);
void ame_vshadow_light_point(ame_vshadow *vs, const float pos[3],
                             float penumbra);

/* Casters for the next build. add_tri appends one world-space triangle
 * and returns its index; add_mesh appends every triangle of m (optional
 * column-major 4x4 xform, same as ame_rp_mesh.xform) and returns the
 * triangle count appended (-1 on bad args). clear() empties the soup
 * (the usual per-frame pattern: clear, add, build). */
int ame_vshadow_add_tri(ame_vshadow *vs, const float p0[3], const float p1[3],
                        const float p2[3]);
int ame_vshadow_add_mesh(ame_vshadow *vs, const ame_mesh *m, const float *xform);
void ame_vshadow_clear(ame_vshadow *vs);

/* Back-face culling of CASTERS (default on): a triangle whose winding
 * faces away from the light at its centroid does not cast. That is the
 * reference's rule and the right one for CLOSED meshes. A single-surface
 * caster (a zero-thickness card face) must block from both sides, so it
 * calls this with cull = false - the engine's own shadow map drew with
 * no face culling for the same reason. */
void ame_vshadow_set_cull(ame_vshadow *vs, bool cull);

/* Project the current soup onto the receiver plane. Light-facing
 * triangles (facing the light at their centroid) whose vertices all
 * project land in the output; the rest are dropped. False only on
 * internal allocation failure. */
bool ame_vshadow_build(ame_vshadow *vs);

/* The projected shadow geometry (triangles wound toward the plane
 * normal; vertex normals = the plane normal, uvs = planar coords).
 * Unlit, draw with AME_RP_BLEND_ALPHA + a dark tint (the tint's alpha
 * is the strength) or AME_RP_BLEND_MULT. Owned by the module; valid
 * until the next build/destroy. Never NULL (an empty mesh is fine). */
const ame_mesh *ame_vshadow_mesh(const ame_vshadow *vs);

/* The soft field: w*h coverage bytes (0 = lit, 255 = full shadow) over
 * a rectangle centred at center ON THE PLANE, half_u along +bu and
 * half_v along +bv (the basis above). Sample (i, j), 0 <= i < w and
 * 0 <= j < h, sits at
 *   center + bu*((i+0.5)/w*2 - 1)*half_u + bv*((j+0.5)/h*2 - 1)*half_v
 * so the receiving quad maps it exactly as
 *   p0 = center - bu*half_u - bv*half_v   (u0,v0) = (0,0)
 *   p1 = center + bu*half_u - bv*half_v   (u1,v0) = (1,0)
 *   p2 = center + bu*half_u + bv*half_v   (u1,v1) = (1,1)
 *   p3 = center - bu*half_u + bv*half_v   (u0,v1) = (0,1)
 * (rp_push_quad's corner/uv order). Inside the sharp shadow coverage
 * saturates at 255; across a silhouette edge it falls off with
 * disk_alpha over the penumbra halfwidth, floored at 0.75 texel (the
 * reference's theta floor) so near-contact edges antialias instead of
 * aliasing. Rasterized (per-triangle and
 * per-edge bounding boxes, like the reference's bucketed step 5), so
 * the cost tracks silhouette size, not grid size times soup size. Grows
 * the module's scratch on demand. Returns false on bad args. */
bool ame_vshadow_field(ame_vshadow *vs, int w, int h,
                       float half_u, float half_v, const float center[3],
                       uint8_t *out);

/* The analytic soft profile, exposed for tests: disk_alpha(1) = 1,
 * disk_alpha(0) = 0.5, disk_alpha(-1) = 0, monotone in between. */
float ame_vshadow_disk_alpha(float t);

#ifdef __cplusplus
}
#endif

#endif /* AME_VSHADOW_H */
