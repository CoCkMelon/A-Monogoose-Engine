/* tests — vshadow: vertex-projected shadows (src/vshadow.c). HEADLESS,
 * CPU-only: the projection math, the light-facing filter, caster culling,
 * silhouette edge cancellation and the soft coverage field. No GL, no
 * rp - the module only fills an ame_mesh and a byte grid.
 *
 * The soft-profile numbers are the reference system's analytic
 * circular-segment coverage (disk_alpha), so "the port behaves like the
 * original" is checkable here for the falloff itself.
 *
 * WINDING NOTE: for a quad on the xz-plane given p0..p3 clockwise when
 * viewed from +y (p0 = -x-z, p1 = +x-z, p2 = +x+z, p3 = -x+z), the
 * UP-FACING (light-facing) triangles are (p0,p3,p2) and (p0,p2,p1) -
 * cross(e1,e2) = +y. The opposite order faces -y and is culled.
 */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include <ame/vshadow.h>

#include "utest.h"

#define NEAR(a, b) UT_ASSERT_NEAR((a), (b), 1e-4)

static int count_tris(const ame_mesh *m) { return m->idx_count / 3; }

/* the two up-facing tris of an xz-plane quad (a macro so UT_ASSERT's
 * early return exits main, not a helper) */
#define ADD_QUAD_UP(vs, p0, p1, p2, p3)                                      \
    do {                                                                     \
        UT_ASSERT(ame_vshadow_add_tri((vs), (p0), (p3), (p2)) >= 0);          \
        UT_ASSERT(ame_vshadow_add_tri((vs), (p0), (p2), (p1)) >= 0);          \
    } while (0)

int main(void)
{
    /* --- disk_alpha: the reference's profile, unchanged ------------- */
    NEAR(ame_vshadow_disk_alpha(1.0f), 1.0f);
    NEAR(ame_vshadow_disk_alpha(-1.0f), 0.0f);
    NEAR(ame_vshadow_disk_alpha(0.0f), 0.5f);
    /* 0.5 + (asin(0.5) + 0.5*sqrt(0.75))/pi = 0.804528... */
    NEAR(ame_vshadow_disk_alpha(0.5f), 0.804528f);
    NEAR(ame_vshadow_disk_alpha(2.0f), 1.0f);  /* clamped */
    NEAR(ame_vshadow_disk_alpha(-2.0f), 0.0f); /* clamped */
    float prev = -1.0f;
    for (int i = 0; i <= 20; i++) {
        float a = ame_vshadow_disk_alpha(-1.0f + i * 0.1f);
        UT_ASSERT(a >= prev - 1e-5f);
        prev = a;
    }

    /* --- directional projection onto y = 0 -------------------------- */
    ame_vshadow *vs = ame_vshadow_create();
    UT_ASSERT(vs != NULL);
    const float o[3] = { 0, 0, 0 }, up[3] = { 0, 1, 0 };
    ame_vshadow_receiver(vs, o, up);
    const float down[3] = { 0, -1, 0 };
    ame_vshadow_light_dir(vs, down, 0.0f);

    /* up-facing at y=2: (1,2,3),(1,2,4),(2,2,3); (1,2,3) -> (1,0,3) */
    const float a0[3] = { 1, 2, 3 }, b0[3] = { 2, 2, 3 }, c0[3] = { 1, 2, 4 };
    UT_ASSERT(ame_vshadow_add_tri(vs, a0, c0, b0) == 0);
    UT_ASSERT(ame_vshadow_build(vs));
    const ame_mesh *m = ame_vshadow_mesh(vs);
    UT_ASSERT(count_tris(m) == 1);
    UT_ASSERT(m->vert_count == 3);
    NEAR(m->verts[0].pos[0], 1.0f);
    NEAR(m->verts[0].pos[1], 0.0f);
    NEAR(m->verts[0].pos[2], 3.0f);
    NEAR(m->verts[0].nrm[1], 1.0f);
    /* uv = planar coords (bv = cross(+Y, +X) = -z, so v = -3) */
    NEAR(m->verts[0].uv[0], 1.0f);
    NEAR(m->verts[0].uv[1], -3.0f);

    /* oblique: dir (0,-1,-0.5), v (2,2,2) -> t = 2, proj (2,0,1) */
    ame_vshadow_clear(vs);
    const float obl[3] = { 0, -1, -0.5f };
    ame_vshadow_light_dir(vs, obl, 0.0f);
    const float a1[3] = { 2, 2, 2 }, b1[3] = { 3, 2, 2 }, c1[3] = { 2, 2, 3 };
    UT_ASSERT(ame_vshadow_add_tri(vs, a1, c1, b1) >= 0);
    UT_ASSERT(ame_vshadow_build(vs));
    m = ame_vshadow_mesh(vs);
    UT_ASSERT(count_tris(m) == 1);
    NEAR(m->verts[0].pos[0], 2.0f);
    NEAR(m->verts[0].pos[1], 0.0f);
    NEAR(m->verts[0].pos[2], 1.0f);

    /* --- light-facing filter + caster culling ----------------------- */
    ame_vshadow_clear(vs);
    ame_vshadow_light_dir(vs, down, 0.0f);
    /* (a0,b0,c0) winds to -y: away from the light, culled */
    UT_ASSERT(ame_vshadow_add_tri(vs, a0, b0, c0) >= 0);
    UT_ASSERT(ame_vshadow_build(vs));
    UT_ASSERT(count_tris(ame_vshadow_mesh(vs)) == 0);
    /* both windings: only the up-facing one survives */
    ame_vshadow_clear(vs);
    UT_ASSERT(ame_vshadow_add_tri(vs, a0, c0, b0) >= 0);
    UT_ASSERT(ame_vshadow_add_tri(vs, a0, b0, c0) >= 0);
    UT_ASSERT(ame_vshadow_build(vs));
    UT_ASSERT(count_tris(ame_vshadow_mesh(vs)) == 1);
    /* cull off: a single-surface caster blocks from BOTH sides */
    ame_vshadow_set_cull(vs, false);
    ame_vshadow_clear(vs);
    UT_ASSERT(ame_vshadow_add_tri(vs, a0, b0, c0) >= 0);
    UT_ASSERT(ame_vshadow_build(vs));
    UT_ASSERT(count_tris(ame_vshadow_mesh(vs)) == 1);
    ame_vshadow_set_cull(vs, true);

    /* --- point-light perspective ------------------------------------ */
    ame_vshadow_clear(vs);
    const float lp[3] = { 0, 2, 0 };
    ame_vshadow_light_point(vs, lp, 0.0f);
    const float p0[3] = { -0.5f, 1, -0.5f }, p1[3] = { 0.5f, 1, -0.5f },
                p2[3] = { 0.5f, 1, 0.5f }, p3[3] = { -0.5f, 1, 0.5f };
    ADD_QUAD_UP(vs, p0, p1, p2, p3);
    UT_ASSERT(ame_vshadow_build(vs));
    m = ame_vshadow_mesh(vs);
    UT_ASSERT(count_tris(m) == 2);
    /* light at y=2, caster at y=1: the footprint doubles (0.5 -> 1.0) */
    float maxu = 0;
    for (int i = 0; i < m->vert_count; i++) {
        float u = m->verts[i].uv[0];
        if (u > maxu)
            maxu = u;
    }
    NEAR(maxu, 1.0f);
    /* light at y=4: t = 4/3, footprint half = 0.5*4/3 = 2/3 */
    const float lp2[3] = { 0, 4, 0 };
    ame_vshadow_clear(vs);
    ame_vshadow_light_point(vs, lp2, 0.0f);
    ADD_QUAD_UP(vs, p0, p1, p2, p3);
    UT_ASSERT(ame_vshadow_build(vs));
    m = ame_vshadow_mesh(vs);
    maxu = 0;
    for (int i = 0; i < m->vert_count; i++) {
        float u = m->verts[i].uv[0];
        if (u > maxu)
            maxu = u;
    }
    NEAR(maxu, 2.0f / 3.0f);

    /* --- near-plane casters: the dir-light t is vertex-to-plane, NOT
     * the reference's light-space parameter (a card 5mm above the table
     * must still cast; the original port dropped it via t <= 0.01) --- */
    ame_vshadow_clear(vs);
    ame_vshadow_light_dir(vs, down, 0.0f);
    const float n0[3] = { -0.5f, 0.005f, -0.5f }, n1[3] = { 0.5f, 0.005f, -0.5f },
                n2[3] = { 0.5f, 0.005f, 0.5f }, n3[3] = { -0.5f, 0.005f, 0.5f };
    ADD_QUAD_UP(vs, n0, n1, n2, n3);
    UT_ASSERT(ame_vshadow_build(vs));
    UT_ASSERT(count_tris(ame_vshadow_mesh(vs)) == 2);
    /* below the receiver: refused */
    ame_vshadow_clear(vs);
    const float w0[3] = { -0.5f, -0.02f, -0.5f }, w1[3] = { 0.5f, -0.02f, -0.5f },
                w2[3] = { 0.5f, -0.02f, 0.5f };
    UT_ASSERT(ame_vshadow_add_tri(vs, w0, w2, w1) >= 0);
    UT_ASSERT(ame_vshadow_build(vs));
    UT_ASSERT(count_tris(ame_vshadow_mesh(vs)) == 0);

    /* --- add_mesh with a column-major xform ------------------------- */
    ame_vshadow_clear(vs);
    ame_vshadow_light_dir(vs, down, 0.0f);
    ame_mesh tri;
    memset(&tri, 0, sizeof tri);
    ame_mesh_vert tv[3];
    memset(tv, 0, sizeof tv);
    /* up-facing at y=1 */
    float tp[3][3] = { { 0, 1, 0 }, { 0, 1, 1 }, { 1, 1, 0 } };
    for (int k = 0; k < 3; k++) {
        memcpy(tv[k].pos, tp[k], sizeof tp[k]);
        tv[k].nrm[1] = 1;
    }
    unsigned int ti[3] = { 0, 1, 2 };
    tri.verts = tv;
    tri.vert_count = 3;
    tri.idx = ti;
    tri.idx_count = 3;
    /* translate +5 on x (column-major: m[12] = tx) */
    float xf[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 5, 0, 0, 1 };
    UT_ASSERT(ame_vshadow_add_mesh(vs, &tri, xf) == 1);
    UT_ASSERT(ame_vshadow_build(vs));
    m = ame_vshadow_mesh(vs);
    UT_ASSERT(count_tris(m) == 1);
    NEAR(m->verts[0].pos[0], 5.0f);
    UT_ASSERT(ame_vshadow_add_mesh(vs, &tri, NULL) == 1);

    /* --- the field: sharp ------------------------------------------- */
    /* a 2x2 quad at y=1 (two tris) projects to (-1..1)^2 on the table */
    ame_vshadow_clear(vs);
    const float q0[3] = { -1, 1, -1 }, q1[3] = { 1, 1, -1 },
                q2[3] = { 1, 1, 1 }, q3[3] = { -1, 1, 1 };
    ADD_QUAD_UP(vs, q0, q1, q2, q3);
    UT_ASSERT(ame_vshadow_build(vs));

    enum { W = 64 };
    static uint8_t cov[W * W];
    ame_vshadow_light_dir(vs, down, 0.0f);
    UT_ASSERT(ame_vshadow_field(vs, W, W, 2.0f, 2.0f, o, cov));
    UT_ASSERT(cov[(W / 2) * W + W / 2] == 255); /* centre: full umbra */
    UT_ASSERT(cov[0] == 0);                     /* far corner: lit */
    /* row through the centre: 255 in |u| < 1, 0 at the far edge */
    int row = W / 2;
    UT_ASSERT(cov[row * W + 24] == 255); /* u = -0.469, inside  */
    UT_ASSERT(cov[row * W + 40] == 255); /* u = +0.531, inside  */
    UT_ASSERT(cov[row * W + 4] == 0);    /* u = -1.719, outside */
    UT_ASSERT(cov[row * W + 60] == 0);   /* u = +1.781, outside */

    /* --- field with center != the plane point: samples are
     * center-relative, soup coordinates are plane-absolute ---------- */
    {
        const float offc[3] = { 1.5f, 0, 0 };
        UT_ASSERT(ame_vshadow_field(vs, W, W, 2.0f, 2.0f, offc, cov));
        /* the field spans x in (-0.5, 3.5): left columns hit the
         * shadow (x in -1..1), right columns are lit */
        UT_ASSERT(cov[(W / 2) * W + 0] == 255);
        UT_ASSERT(cov[(W / 2) * W + W - 1] == 0);
    }

    /* --- the field: soft (penumbra band on the silhouette) ---------- */
    ame_vshadow_light_dir(vs, down, 0.5f);
    UT_ASSERT(ame_vshadow_build(vs)); /* rebuild: edges carry widths */
    UT_ASSERT(ame_vshadow_field(vs, W, W, 2.0f, 2.0f, o, cov));
    UT_ASSERT(cov[(W / 2) * W + W / 2] == 255); /* deep inside saturates */
    /* the 128-level crossing must sit on the silhouette (u = +1.0)
     * within one texel step (4/64 = 0.0625): texel i sits at
     * u = (i+0.5)/16 - 2, so the last >=128 texel is i = 47 */
    int last_full = -1;
    for (int i = 0; i < W; i++) {
        if (cov[row * W + i] >= 128)
            last_full = i;
    }
    UT_ASSERT(last_full > 45 && last_full < 49);
    /* monotone decreasing outward across the band */
    for (int i = last_full - 8; i + 1 < W; i++)
        UT_ASSERT(cov[row * W + i + 1] <= cov[row * W + i]);
    UT_ASSERT(cov[row * W + 60] == 0); /* beyond the band: lit */

    /* --- shadow sharpness: the band scales with caster travel ----- */
    /* the same silhouette at two heights, penumbra 0.5 = the dir
     * slope: halfwidth = penumbra * travel, so the near caster's edge
     * is a short floored ramp and the far caster's is a wide band */
    ame_vshadow_clear(vs);
    const float h0[3] = { -1, 0.02f, -1 }, h1[3] = { 1, 0.02f, -1 },
                h2[3] = { 1, 0.02f, 1 }, h3[3] = { -1, 0.02f, 1 };
    ADD_QUAD_UP(vs, h0, h1, h2, h3);
    ame_vshadow_light_dir(vs, down, 0.5f);
    UT_ASSERT(ame_vshadow_build(vs));
    UT_ASSERT(ame_vshadow_field(vs, W, W, 2.0f, 2.0f, o, cov));
    int ramp_near = 0;
    for (int i = 0; i < W; i++) {
        int c = cov[row * W + i];
        if (c > 0 && c < 255)
            ramp_near++;
    }
    /* >= 1 pins the 0.75-texel width floor (raw 0.01 would alias to
     * zero partials); <= 4 pins the sharpening itself */
    UT_ASSERT(ramp_near >= 1 && ramp_near <= 4);
    ame_vshadow_clear(vs);
    ADD_QUAD_UP(vs, q0, q1, q2, q3); /* y=1: travel x50 */
    UT_ASSERT(ame_vshadow_build(vs));
    UT_ASSERT(ame_vshadow_field(vs, W, W, 2.0f, 2.0f, o, cov));
    int ramp_far = 0;
    for (int i = 0; i < W; i++) {
        int c = cov[row * W + i];
        if (c > 0 && c < 255)
            ramp_far++;
    }
    UT_ASSERT(ramp_far >= 10);

    /* --- closed solids keep their silhouette ------------------------ */
    /* a tetrahedron: every shared edge is kept iff its two triangles
     * project to the same side of it (the union's boundary). The old
     * drop-by-winding rule ate every edge of a closed solid and the
     * field came out a hard step with no penumbra at all. */
    ame_vshadow_clear(vs);
    const float e0[3] = { -0.7f, 0.1f, -0.7f }, e1[3] = { 0.7f, 0.1f, -0.7f },
                e2[3] = { 0, 0.1f, 0.8f }, e3[3] = { 0, 0.35f, -0.1f };
    UT_ASSERT(ame_vshadow_add_tri(vs, e0, e2, e1) >= 0);
    UT_ASSERT(ame_vshadow_add_tri(vs, e0, e1, e3) >= 0);
    UT_ASSERT(ame_vshadow_add_tri(vs, e1, e2, e3) >= 0);
    UT_ASSERT(ame_vshadow_add_tri(vs, e2, e0, e3) >= 0);
    ame_vshadow_light_dir(vs, down, 0.4f);
    UT_ASSERT(ame_vshadow_build(vs));
    UT_ASSERT(ame_vshadow_field(vs, W, W, 2.0f, 2.0f, o, cov));
    int tmid = W / 2 + W * (W / 2);
    int trow = W * (W / 2);
    UT_ASSERT(cov[tmid] == 255); /* full core, no interior seam */
    int partial_all = 0;
    for (int i = 0; i < W; i++) {
        int c = cov[trow + i];
        if (c > 0 && c < 255)
            partial_all++;
    }
    /* bands on BOTH sides of the shadow (the row crosses left and
     * right silhouettes); a hard step would give zero */
    UT_ASSERT(partial_all >= 4);

    /* --- interior edges cancel: no seam across a shared edge -------- */
    /* 2x1 rect at y=1 (two quads, four tris): the shared edge at x=0
     * must NOT dip the coverage */
    ame_vshadow_clear(vs);
    const float r0[3] = { -2, 1, -1 }, r1[3] = { 0, 1, -1 },
                r2[3] = { 0, 1, 1 }, r3[3] = { -2, 1, 1 };
    const float s1[3] = { 2, 1, -1 }, s2[3] = { 2, 1, 1 };
    ADD_QUAD_UP(vs, r0, r1, r2, r3);
    ADD_QUAD_UP(vs, r1, s1, s2, r2);
    ame_vshadow_light_dir(vs, down, 0.4f);
    UT_ASSERT(ame_vshadow_build(vs));
    UT_ASSERT(ame_vshadow_field(vs, W, W, 3.0f, 2.0f, o, cov));
    /* the shared edge is at x=0; sample the middle of it (v=0) and
     * nearby interior points: all full umbra, no penumbra seam */
    int mid = W / 2;
    UT_ASSERT(cov[mid * W + mid] == 255);
    UT_ASSERT(cov[mid * W + mid - 1] == 255);
    UT_ASSERT(cov[mid * W + mid + 1] == 255);
    /* the true boundary at u = -2 still softens */
    int edge_lo = 0;
    for (int i = 0; i < W; i++) {
        if (cov[mid * W + i] > 0) {
            edge_lo = i;
            break;
        }
    }
    UT_ASSERT(edge_lo > 2 && edge_lo < 14); /* band starts before u=-2 */

    /* --- empty soup: field is all lit, mesh is empty and safe -------- */
    ame_vshadow_clear(vs);
    UT_ASSERT(ame_vshadow_build(vs));
    UT_ASSERT(count_tris(ame_vshadow_mesh(vs)) == 0);
    UT_ASSERT(ame_vshadow_field(vs, 8, 8, 1.0f, 1.0f, o, cov));
    for (int i = 0; i < 64; i++)
        UT_ASSERT(cov[i] == 0);

    /* --- refusals --------------------------------------------------- */
    UT_ASSERT(!ame_vshadow_field(NULL, 8, 8, 1, 1, o, cov));
    UT_ASSERT(!ame_vshadow_field(vs, 0, 8, 1, 1, o, cov));
    UT_ASSERT(!ame_vshadow_field(vs, 8, 8, 0, 1, o, cov));
    UT_ASSERT(ame_vshadow_add_tri(vs, NULL, b0, c0) == -1);
    UT_ASSERT(ame_vshadow_add_mesh(vs, NULL, NULL) == -1);
    ame_vshadow_destroy(vs);
    ame_vshadow_destroy(NULL); /* must be safe */

    printf("vshadow: all checks passed\n");
    return 0;
}
