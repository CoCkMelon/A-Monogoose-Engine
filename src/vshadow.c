/* ame-next — vshadow: vertex-projected shadows (ame/vshadow.h).
 *
 * One projected soup feeds both outputs. build() filters the caster
 * triangles to the light-facing ones, projects their vertices onto the
 * receiver plane (parallel for a directional light, radiating from the
 * light position for a point light), emits the projected triangles as
 * the sharp mesh, and cancels interior half-edges (the reference's
 * halfMap trick) so only silhouette segments remain for the soft field.
 *
 * The field is the reference's step 5 simplified for PLANAR receivers:
 * containment in the projected soup is the umbra, distance to the
 * nearest silhouette segment is the penumbra coordinate, and
 * disk_alpha() supplies the circular-segment falloff. Interior edges
 * are cancelled BEFORE the field, so two adjacent caster triangles
 * never paint a seam across the middle of their shared shadow.
 *
 * Cancellation is a sort-and-sweep over directed half-edges keyed by
 * quantized projected endpoints: a shared edge appears twice with
 * opposite direction and drops out; anything left is silhouette. The
 * reference drops duplicate boundary edges too ("degenerate or
 * duplicate silhouette edges ... paint a faint half-shadow") - this
 * does the same in the sweep.
 */
#include <ame/vshadow.h>
#include <ame/error.h>

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define VSH_PI 3.14159265358979f
#define VSH_EPS_DIR 1e-6f
#define VSH_EPS_FACE 1e-4f
#define VSH_MIN_T 0.01f
#define VSH_QSCALE 100000.0f /* quantization for endpoint identity */

typedef struct {
    float q[6]; /* projected 2D coords of 3 verts (u,v pairs) */
} vsh_ptri;

/* a directed silhouette candidate: projected endpoints, the TRAVEL of
 * each endpoint (world vertex-to-projection distance; plus the endpoint's
 * light distance for the point kind) and the quantized identity keys.
 * The penumbra width is NOT one number per edge any more: it is evaluated
 * per texel from the endpoint travels, so an edge that spans a travel
 * range (a cone silhouette from its touching tip to its floating rim) is
 * hard at the contact end and softens with height - the raytraced
 * reference in tests/test_vshadow_rt.c pins the profile. */
typedef struct {
    float ax, ay, bx, by;
    float ta, tb;         /* endpoint travels (world) */
    float la, lb;         /* endpoint-to-light distances (point kind) */
    int32_t ka[2], kb[2]; /* quantized endpoints */
    int dir;              /* canonical order flag for the sweep */
} vsh_hedge;

typedef struct {
    float ax, ay, bx, by; /* boundary segment in plane coords */
    float ta, tb;         /* endpoint travels (world) */
    float la, lb;         /* endpoint-to-light distances (point kind) */
    float wmax;           /* width bound over the segment (scatter bbox) */
} vsh_edge;

struct ame_vshadow {
    /* receiver plane + fixed basis */
    float rp[3], rn[3];
    float bu[3], bv[3];

    /* light */
    int light_kind; /* 0 = directional, 1 = point */
    float ldir[3];  /* travel direction (kind 0; NOT assumed unit) */
    float lpos[3];  /* position (kind 1) */
    float penumbra;
    bool cull; /* caster back-face culling (see the header) */

    /* caster soup: 9 floats per world triangle */
    float (*tris)[9];
    int tri_count, tri_cap;

    /* build products */
    ame_mesh out; /* projected triangles (module-owned arrays) */
    int out_cap;  /* triangles allocated in out */
    vsh_ptri *ptris;
    int ptri_count, ptri_cap;
    vsh_hedge *half;
    int half_count, half_cap;
    vsh_edge *edges;
    int edge_count, edge_cap;

    /* field scratch (grown on demand; the field rasterizes instead of
     * testing every texel against every triangle/edge - the reference's
     * step-5 bucketing idea in plane space) */
    uint8_t *f_inside;
    float *f_dist;
    float *f_w;
    int f_cap; /* texels allocated */
};

/* --- small vector helpers (the module stays math.h + core only) ---------- */

static float v3dot(const float a[3], const float b[3])
{
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

static void v3sub(const float a[3], const float b[3], float o[3])
{
    o[0] = a[0] - b[0];
    o[1] = a[1] - b[1];
    o[2] = a[2] - b[2];
}

static void v3cross(const float a[3], const float b[3], float o[3])
{
    o[0] = a[1] * b[2] - a[2] * b[1];
    o[1] = a[2] * b[0] - a[0] * b[2];
    o[2] = a[0] * b[1] - a[1] * b[0];
}

static void v3norm(float v[3])
{
    float l = sqrtf(v3dot(v, v));
    if (l > 1e-12f) {
        v[0] /= l;
        v[1] /= l;
        v[2] /= l;
    }
}

static int32_t vsh_quant(float x)
{
    long q = lroundf((double)x * (double)VSH_QSCALE);
    if (q > 2147483647L)
        q = 2147483647L;
    if (q < -2147483647L)
        q = -2147483647L;
    return (int32_t)q;
}

float ame_vshadow_disk_alpha(float t)
{
    if (t >= 1.0f)
        return 1.0f;
    if (t <= -1.0f)
        return 0.0f;
    return 0.5f + (asinf(t) + t * sqrtf(1.0f - t * t)) / VSH_PI;
}

/* --- growth helpers ----------------------------------------------------- */

static bool vsh_grow(void **arr, int *cap, int need, size_t elem)
{
    if (need <= *cap)
        return true;
    int ncap = *cap ? *cap : 16;
    while (ncap < need)
        ncap *= 2;
    void *p = realloc(*arr, (size_t)ncap * elem);
    if (!p) {
        ame_set_error(AME_ERR_OUT_OF_MEMORY, "vshadow");
        return false;
    }
    *arr = p;
    *cap = ncap;
    return true;
}

static bool vsh_out_fit(ame_vshadow *vs, int tri_need)
{
    if (tri_need <= vs->out_cap)
        return true;
    int ncap = vs->out_cap ? vs->out_cap : 32;
    while (ncap < tri_need)
        ncap *= 2;
    ame_mesh_vert *nv = realloc(vs->out.verts,
                                (size_t)ncap * 3 * sizeof *nv);
    if (!nv) {
        ame_set_error(AME_ERR_OUT_OF_MEMORY, "vshadow");
        return false;
    }
    vs->out.verts = nv;
    unsigned int *ni = realloc(vs->out.idx,
                               (size_t)ncap * 3 * sizeof *ni);
    if (!ni) {
        ame_set_error(AME_ERR_OUT_OF_MEMORY, "vshadow");
        return false;
    }
    vs->out.idx = ni;
    vs->out_cap = ncap;
    return true;
}

/* --- lifecycle ---------------------------------------------------------- */

ame_vshadow *ame_vshadow_create(void)
{
    ame_vshadow *vs = calloc(1, sizeof *vs);
    if (!vs) {
        ame_set_error(AME_ERR_OUT_OF_MEMORY, "vshadow create");
        return NULL;
    }
    vs->rn[1] = 1.0f;
    vs->bu[0] = 1.0f;
    vs->bv[2] = -1.0f; /* cross(+Y, +X) */
    vs->light_kind = 0;
    vs->ldir[1] = -1.0f;
    vs->cull = true;
    return vs;
}

void ame_vshadow_destroy(ame_vshadow *vs)
{
    if (!vs)
        return;
    free(vs->tris);
    free(vs->out.verts);
    free(vs->out.idx);
    free(vs->ptris);
    free(vs->half);
    free(vs->edges);
    free(vs->f_inside);
    free(vs->f_dist);
    free(vs->f_w);
    free(vs);
}

static void vsh_basis(ame_vshadow *vs)
{
    const float up[3] = { 0, 1, 0 };
    if (fabsf(vs->rn[1]) < 0.9f) {
        v3cross(up, vs->rn, vs->bu);
        v3norm(vs->bu);
    } else {
        vs->bu[0] = 1.0f;
        vs->bu[1] = 0.0f;
        vs->bu[2] = 0.0f;
    }
    v3cross(vs->rn, vs->bu, vs->bv);
}

void ame_vshadow_receiver(ame_vshadow *vs, const float point[3],
                          const float normal[3])
{
    if (!vs || !point || !normal)
        return;
    memcpy(vs->rp, point, sizeof vs->rp);
    memcpy(vs->rn, normal, sizeof vs->rn);
    v3norm(vs->rn);
    vsh_basis(vs);
}

void ame_vshadow_basis(const ame_vshadow *vs, float bu[3], float bv[3])
{
    if (!vs)
        return;
    if (bu)
        memcpy(bu, vs->bu, sizeof vs->bu);
    if (bv)
        memcpy(bv, vs->bv, sizeof vs->bv);
}

void ame_vshadow_light_dir(ame_vshadow *vs, const float dir[3], float penumbra)
{
    if (!vs || !dir)
        return;
    vs->light_kind = 0;
    memcpy(vs->ldir, dir, sizeof vs->ldir);
    vs->penumbra = penumbra > 0 ? penumbra : 0;
}

void ame_vshadow_light_point(ame_vshadow *vs, const float pos[3],
                             float penumbra)
{
    if (!vs || !pos)
        return;
    vs->light_kind = 1;
    memcpy(vs->lpos, pos, sizeof vs->lpos);
    vs->penumbra = penumbra > 0 ? penumbra : 0;
}

/* --- casters ------------------------------------------------------------ */

int ame_vshadow_add_tri(ame_vshadow *vs, const float p0[3], const float p1[3],
                        const float p2[3])
{
    if (!vs || !p0 || !p1 || !p2)
        return -1;
    if (!vsh_grow((void **)&vs->tris, &vs->tri_cap, vs->tri_count + 1,
                  sizeof *vs->tris))
        return -1;
    float *t = vs->tris[vs->tri_count];
    memcpy(t, p0, 3 * sizeof(float));
    memcpy(t + 3, p1, 3 * sizeof(float));
    memcpy(t + 6, p2, 3 * sizeof(float));
    return vs->tri_count++;
}

int ame_vshadow_add_mesh(ame_vshadow *vs, const ame_mesh *m, const float *xform)
{
    if (!vs || !m || !m->verts || !m->idx)
        return -1;
    int added = 0;
    for (int i = 0; i + 2 < m->idx_count; i += 3) {
        float p[3][3];
        for (int k = 0; k < 3; k++) {
            const float *src = m->verts[m->idx[i + k]].pos;
            if (xform) {
                /* column-major 4x4 (ame_rp_mesh.xform convention) */
                p[k][0] = xform[0] * src[0] + xform[4] * src[1]
                          + xform[8] * src[2] + xform[12];
                p[k][1] = xform[1] * src[0] + xform[5] * src[1]
                          + xform[9] * src[2] + xform[13];
                p[k][2] = xform[2] * src[0] + xform[6] * src[1]
                          + xform[10] * src[2] + xform[14];
            } else {
                memcpy(p[k], src, 3 * sizeof(float));
            }
        }
        if (ame_vshadow_add_tri(vs, p[0], p[1], p[2]) < 0)
            return -1;
        added++;
    }
    return added;
}

void ame_vshadow_clear(ame_vshadow *vs)
{
    if (!vs)
        return;
    vs->tri_count = 0;
}

void ame_vshadow_set_cull(ame_vshadow *vs, bool cull)
{
    if (!vs)
        return;
    vs->cull = cull;
}

/* --- projection --------------------------------------------------------- */

/* Project world point v onto the receiver plane along the light. Fills
 * the 3D plane point and its 2D basis coords. False when the light is
 * parallel to the plane or the plane is not ahead of the light through
 * the vertex (the reference's t <= 0.01 refusal). */
static bool vsh_project(const ame_vshadow *vs, const float v[3], float p3[3],
                        float q[2])
{
    float dv[3], rel[3], tmp[3];
    float dn, t;
    if (vs->light_kind == 0) {
        /* directional: t is the VERTEX-to-plane distance along the
         * travel direction. The reference's t <= 0.01 guard is a
         * LIGHT-space parameter (its light is a point) and must NOT be
         * copied here: a caster 5mm above the receiver has t = 5mm and
         * is perfectly projectable. Only vertices below the receiver
         * are refused. */
        dn = v3dot(vs->ldir, vs->rn);
        if (dn >= -VSH_EPS_DIR)
            return false;
        v3sub(v, vs->rp, rel);
        t = -v3dot(vs->rn, rel) / dn;
        if (t < -1e-3f)
            return false;
        p3[0] = v[0] + vs->ldir[0] * t;
        p3[1] = v[1] + vs->ldir[1] * t;
        p3[2] = v[2] + vs->ldir[2] * t;
    } else {
        /* point light: t is the ray parameter FROM THE LIGHT (t = 1 at
         * the vertex) - the reference's semantics and its 0.01 guard */
        v3sub(v, vs->lpos, dv);
        dn = v3dot(dv, vs->rn);
        if (dn >= -VSH_EPS_DIR)
            return false;
        v3sub(vs->lpos, vs->rp, tmp);
        t = -v3dot(vs->rn, tmp) / dn;
        if (t <= VSH_MIN_T)
            return false;
        p3[0] = vs->lpos[0] + dv[0] * t;
        p3[1] = vs->lpos[1] + dv[1] * t;
        p3[2] = vs->lpos[2] + dv[2] * t;
    }
    v3sub(p3, vs->rp, rel);
    q[0] = v3dot(rel, vs->bu);
    q[1] = v3dot(rel, vs->bv);
    return true;
}

/* penumbra halfwidth at ONE point of an edge, from that point's travel.
 * The reference's sharpness is geometric, not a knob: the band halfwidth
 * is the light's angular halfsize x the caster-to-receiver travel, so an
 * edge is a step where the caster touches the plane and softens with
 * caster height. Both light kinds reduce to angular-halfsize x travel:
 * dir has no light distance (the parameter IS the slope), point divides
 * by it. Evaluated PER TEXEL over the edge's travel span (pass 2): the
 * old one-width-per-edge midpoint value smeared travel-spanning edges -
 * the cursor cone's tip-to-rim silhouette came out uniformly blurred
 * instead of hard at the contact point. */
static float vsh_width_at(const ame_vshadow *vs, float travel, float ld)
{
    if (vs->penumbra <= 0.0f)
        return 0.0f;
    if (vs->light_kind == 0)
        return vs->penumbra * travel;
    if (ld < 1e-4f)
        return vs->penumbra * travel;
    return vs->penumbra * travel / ld;
}

static void vsh_push_half(ame_vshadow *vs, const float a3[3], const float b3[3],
                          const float pa3[3], const float pb3[3],
                          const float qa[2], const float qb[2])
{
    int32_t ka[2] = { vsh_quant(qa[0]), vsh_quant(qa[1]) };
    int32_t kb[2] = { vsh_quant(qb[0]), vsh_quant(qb[1]) };
    int cmp = (ka[0] != kb[0]) ? (ka[0] < kb[0] ? -1 : 1)
                               : (ka[1] != kb[1] ? (ka[1] < kb[1] ? -1 : 1) : 0);
    if (cmp == 0)
        return; /* degenerate projected edge */
    if (!vsh_grow((void **)&vs->half, &vs->half_cap, vs->half_count + 1,
                  sizeof *vs->half))
        return;
    vsh_hedge *h = &vs->half[vs->half_count++];
    /* endpoint travels: world vertex-to-projection distances */
    float da[3], db[3];
    v3sub(pa3, a3, da);
    v3sub(pb3, b3, db);
    float ta = sqrtf(v3dot(da, da)), tb = sqrtf(v3dot(db, db));
    float la = 0.0f, lb = 0.0f;
    if (vs->light_kind != 0) {
        v3sub(a3, vs->lpos, da);
        v3sub(b3, vs->lpos, db);
        la = sqrtf(v3dot(da, da));
        lb = sqrtf(v3dot(db, db));
    }
    if (cmp < 0) {
        memcpy(h->ka, ka, sizeof ka);
        memcpy(h->kb, kb, sizeof kb);
        h->ax = qa[0];
        h->ay = qa[1];
        h->bx = qb[0];
        h->by = qb[1];
        h->ta = ta;
        h->tb = tb;
        h->la = la;
        h->lb = lb;
        h->dir = 0;
    } else {
        memcpy(h->ka, kb, sizeof kb);
        memcpy(h->kb, ka, sizeof ka);
        h->ax = qb[0];
        h->ay = qb[1];
        h->bx = qa[0];
        h->by = qa[1];
        h->ta = tb;
        h->tb = ta;
        h->la = lb;
        h->lb = la;
        h->dir = 1;
    }
}

/* barycentric containment, the reference's pointInTri2D verbatim:
 * a=q[0..1], b=q[2..3], c=q[4..5], v0 = c-a, v1 = b-a, v2 = p-a. */
static bool vsh_in_tri(const float q[6], float u, float v)
{
    float v0x = q[4] - q[0], v0y = q[5] - q[1];
    float v1x = q[2] - q[0], v1y = q[3] - q[1];
    float v2x = u - q[0], v2y = v - q[1];
    float d00 = v0x * v0x + v0y * v0y;
    float d01 = v0x * v1x + v0y * v1y;
    float d02 = v0x * v2x + v0y * v2y;
    float d11 = v1x * v1x + v1y * v1y;
    float d12 = v1x * v2x + v1y * v2y;
    float den = d00 * d11 - d01 * d01;
    if (fabsf(den) < 1e-14f)
        return false;
    float su = (d11 * d02 - d01 * d12) / den;
    float sv = (d00 * d12 - d01 * d02) / den;
    return su >= -1e-4f && sv >= -1e-4f && su + sv <= 1.0f + 1e-4f;
}

/* is this projected segment part of the projected UNION's outline? The
 * topological pair cancellation (one half per winding = interior) is
 * wrong for shells: a cone's true outline edges are shared by two side
 * faces and cancelled into a hard rim, while a topologically-boundary
 * edge that lands INSIDE the union (the near rim arc under an oblique
 * light) survives as a chord that eats the umbra (measured: the core
 * never passed ~0.7). Classify geometrically instead: probe both sides
 * of the segment midpoint against the projected triangles - covered on
 * both sides = interior chord (drop), one side bare = union outline
 * (keep). The probe offset stays above vsh_in_tri's boundary tolerance
 * and far below any scene feature. */
static bool vsh_seg_contour(const ame_vshadow *vs, const vsh_hedge *h)
{
    float ex = h->bx - h->ax, ey = h->by - h->ay;
    float l2 = ex * ex + ey * ey;
    if (l2 < 1e-14f)
        return false; /* coincident endpoints: no band to give */
    float len = sqrtf(l2);
    float nx = -ey / len, ny = ex / len;
    float eps = 1e-3f * (1.0f + len);
    float mx = (h->ax + h->bx) * 0.5f, my = (h->ay + h->by) * 0.5f;
    bool plus = false, minus = false;
    for (int t = 0; t < vs->ptri_count && !(plus && minus); t++) {
        const float *q = vs->ptris[t].q;
        if (!plus && vsh_in_tri(q, mx + nx * eps, my + ny * eps))
            plus = true;
        if (!minus && vsh_in_tri(q, mx - nx * eps, my - ny * eps))
            minus = true;
    }
    return !(plus && minus);
}

/* --- build -------------------------------------------------------------- */

static int vsh_hedge_cmp(const void *pa, const void *pb)
{
    const vsh_hedge *a = pa;
    const vsh_hedge *b = pb;
    for (int i = 0; i < 2; i++) {
        if (a->ka[i] != b->ka[i])
            return a->ka[i] < b->ka[i] ? -1 : 1;
        if (a->kb[i] != b->kb[i])
            return a->kb[i] < b->kb[i] ? -1 : 1;
    }
    return a->dir - b->dir;
}

bool ame_vshadow_build(ame_vshadow *vs)
{
    if (!vs)
        return false;
    vsh_basis(vs);
    vs->out.vert_count = 0;
    vs->out.idx_count = 0;
    vs->ptri_count = 0;
    vs->half_count = 0;
    vs->edge_count = 0;

    for (int t = 0; t < vs->tri_count; t++) {
        const float *s = vs->tris[t];
        float e1[3], e2[3], n[3], cen[3], tolight[3];
        v3sub(s + 3, s, e1);
        v3sub(s + 6, s, e2);
        v3cross(e1, e2, n);
        if (v3dot(n, n) < 1e-12f)
            continue;
        cen[0] = (s[0] + s[3] + s[6]) / 3.0f;
        cen[1] = (s[1] + s[4] + s[7]) / 3.0f;
        cen[2] = (s[2] + s[5] + s[8]) / 3.0f;
        if (vs->light_kind == 0) {
            tolight[0] = -vs->ldir[0];
            tolight[1] = -vs->ldir[1];
            tolight[2] = -vs->ldir[2];
        } else {
            v3sub(vs->lpos, cen, tolight);
        }
        if (vs->cull && v3dot(n, tolight) <= VSH_EPS_FACE)
            continue; /* back face to the light */

        float p3[3][3], q[3][2];
        bool ok = true;
        for (int k = 0; k < 3; k++) {
            if (!vsh_project(vs, s + 3 * k, p3[k], q[k])) {
                ok = false;
                break;
            }
        }
        if (!ok)
            continue;

        if (!vsh_grow((void **)&vs->ptris, &vs->ptri_cap, vs->ptri_count + 1,
                      sizeof *vs->ptris))
            return false;
        vsh_ptri *pt = &vs->ptris[vs->ptri_count++];
        for (int k = 0; k < 3; k++) {
            pt->q[2 * k] = q[k][0];
            pt->q[2 * k + 1] = q[k][1];
        }

        /* half-edges for the outline sweep (original winding); the
         * projected points carry each endpoint's travel */
        vsh_push_half(vs, s, s + 3, p3[0], p3[1], q[0], q[1]);
        vsh_push_half(vs, s + 3, s + 6, p3[1], p3[2], q[1], q[2]);
        vsh_push_half(vs, s + 6, s, p3[2], p3[0], q[2], q[0]);

        /* the sharp mesh: wind toward the plane normal. The 2D cross of
         * the projected tri says which side faces +rn. */
        int i0 = 0, i1 = 1, i2 = 2;
        float cross2 = (q[1][0] - q[0][0]) * (q[2][1] - q[0][1])
                       - (q[1][1] - q[0][1]) * (q[2][0] - q[0][0]);
        if (cross2 < 0.0f) {
            i1 = 2;
            i2 = 1;
        }
        if (!vsh_out_fit(vs, vs->out.vert_count / 3 + 1))
            return false;
        int vo = vs->out.vert_count;
        const int order[3] = { i0, i1, i2 };
        for (int k = 0; k < 3; k++) {
            int oi = order[k];
            ame_mesh_vert *vtx = &vs->out.verts[vo + k];
            memset(vtx, 0, sizeof *vtx);
            vtx->pos[0] = p3[oi][0];
            vtx->pos[1] = p3[oi][1];
            vtx->pos[2] = p3[oi][2];
            vtx->nrm[0] = vs->rn[0];
            vtx->nrm[1] = vs->rn[1];
            vtx->nrm[2] = vs->rn[2];
            vtx->uv[0] = q[oi][0];
            vtx->uv[1] = q[oi][1];
            vs->out.idx[vs->out.idx_count++] = (unsigned int)(vo + k);
        }
        vs->out.vert_count += 3;
    }

    /* outline sweep: group the halves with equal canonical endpoints
     * (duplicate halves and both windings collapse to ONE segment, like
     * the reference's keptEdges duplicate check), then keep only the
     * UNION-OUTLINE segments - vsh_seg_contour decides geometrically,
     * so shells keep their true silhouettes and interior chords drop
     * whichever way the windings happened to fall. */
    if (vs->half_count > 0) {
        qsort(vs->half, (size_t)vs->half_count, sizeof *vs->half,
              vsh_hedge_cmp);
        int i = 0;
        while (i < vs->half_count) {
            int j = i;
            while (j < vs->half_count
                   && vs->half[j].ka[0] == vs->half[i].ka[0]
                   && vs->half[j].ka[1] == vs->half[i].ka[1]
                   && vs->half[j].kb[0] == vs->half[i].kb[0]
                   && vs->half[j].kb[1] == vs->half[i].kb[1])
                j++;
            const vsh_hedge *h = &vs->half[i];
            if (vsh_seg_contour(vs, h)) {
                if (!vsh_grow((void **)&vs->edges, &vs->edge_cap,
                              vs->edge_count + 1, sizeof *vs->edges))
                    return false;
                vsh_edge *e = &vs->edges[vs->edge_count++];
                e->ax = h->ax;
                e->ay = h->ay;
                e->bx = h->bx;
                e->by = h->by;
                e->ta = h->ta;
                e->tb = h->tb;
                e->la = h->la;
                e->lb = h->lb;
                /* the width bound over the segment: both kinds are
                 * ratios of linear interpolations, so the extreme sits
                 * at an endpoint (f - c*g is linear in s). */
                float wa = vsh_width_at(vs, h->ta, h->la);
                float wb = vsh_width_at(vs, h->tb, h->lb);
                e->wmax = wa > wb ? wa : wb;
            }
            i = j;
        }
    }
    vs->out.groups = NULL;
    vs->out.group_count = 0;
    vs->out.owned = 0; /* the module owns the arrays */
    return true;
}

const ame_mesh *ame_vshadow_mesh(const ame_vshadow *vs)
{
    static const ame_mesh empty = { 0 };
    return vs ? &vs->out : &empty;
}

/* --- the soft field ----------------------------------------------------- */

/* squared distance from (u,v) to the segment; *s_out is the closest
 * point's parameter along a->b (the travel interpolation weight) */
static float vsh_seg_dist2(const vsh_edge *e, float u, float v, float *s_out)
{
    float ex = e->bx - e->ax;
    float ey = e->by - e->ay;
    float fx = u - e->ax;
    float fy = v - e->ay;
    float l2 = ex * ex + ey * ey;
    float t = l2 > 1e-14f ? (fx * ex + fy * ey) / l2 : 0.0f;
    if (t < 0.0f)
        t = 0.0f;
    else if (t > 1.0f)
        t = 1.0f;
    *s_out = t;
    float qx = fx - ex * t;
    float qy = fy - ey * t;
    return qx * qx + qy * qy;
}

bool ame_vshadow_field(ame_vshadow *vs, int w, int h, float half_u,
                       float half_v, const float center[3], uint8_t *out)
{
    if (!vs || !out || w <= 0 || h <= 0 || half_u <= 0.0f || half_v <= 0.0f
        || !center)
        return false;

    /* the field rect in PLANE coords: soup/edge coordinates are
     * plane-absolute (relative to the receiver point), samples are
     * center-relative - shift the centre once */
    float crel[3];
    v3sub(center, vs->rp, crel);
    const float cu = v3dot(crel, vs->bu);
    const float cv = v3dot(crel, vs->bv);
    const float du = 2.0f * half_u / (float)w; /* texel size */
    const float dv = 2.0f * half_v / (float)h;

    int n = w * h;
    if (n > vs->f_cap) {
        uint8_t *ni = realloc(vs->f_inside, (size_t)n);
        if (!ni) {
            ame_set_error(AME_ERR_OUT_OF_MEMORY, "vshadow field");
            return false;
        }
        vs->f_inside = ni;
        float *nf = realloc(vs->f_dist, (size_t)n * sizeof *nf);
        if (!nf) {
            ame_set_error(AME_ERR_OUT_OF_MEMORY, "vshadow field");
            return false;
        }
        vs->f_dist = nf;
        float *nw = realloc(vs->f_w, (size_t)n * sizeof *nw);
        if (!nw) {
            ame_set_error(AME_ERR_OUT_OF_MEMORY, "vshadow field");
            return false;
        }
        vs->f_w = nw;
        vs->f_cap = n;
    }
    memset(vs->f_inside, 0, (size_t)n);
    for (int i = 0; i < n; i++)
        vs->f_dist[i] = 1e30f;

    /* texel centre in plane coords, and the inverse (bbox -> texels) */
#define VSH_U_OF(i) (cu + (((i) + 0.5f) * du) - half_u)
#define VSH_V_OF(j) (cv + (((j) + 0.5f) * dv) - half_v)
#define VSH_I_OF(u) ((int)floorf((((u) - cu) + half_u) / du - 0.5f))
#define VSH_J_OF(v) ((int)floorf((((v) - cv) + half_v) / dv - 0.5f))

    /* pass 1: occupancy. Each projected triangle is rasterized over its
     * own bbox instead of every texel testing every triangle. */
    for (int t = 0; t < vs->ptri_count; t++) {
        const float *q = vs->ptris[t].q;
        float u0 = q[0], u1 = q[0], v0 = q[1], v1 = q[1];
        for (int k = 1; k < 3; k++) {
            if (q[2 * k] < u0)
                u0 = q[2 * k];
            if (q[2 * k] > u1)
                u1 = q[2 * k];
            if (q[2 * k + 1] < v0)
                v0 = q[2 * k + 1];
            if (q[2 * k + 1] > v1)
                v1 = q[2 * k + 1];
        }
        int i0 = VSH_I_OF(u0) - 1, i1 = VSH_I_OF(u1) + 1;
        int j0 = VSH_J_OF(v0) - 1, j1 = VSH_J_OF(v1) + 1;
        if (i0 < 0)
            i0 = 0;
        if (j0 < 0)
            j0 = 0;
        if (i1 > w - 1)
            i1 = w - 1;
        if (j1 > h - 1)
            j1 = h - 1;
        for (int j = j0; j <= j1; j++) {
            float vv = VSH_V_OF(j);
            for (int i = i0; i <= i1; i++) {
                int idx = j * w + i;
                if (vs->f_inside[idx])
                    continue;
                if (vsh_in_tri(q, VSH_U_OF(i), vv))
                    vs->f_inside[idx] = 1;
            }
        }
    }

    /* pass 2: distance to the NEAREST silhouette edge AND the width at
     * that nearest point: the edge's endpoint travels interpolate with
     * the closest-point parameter, so a travel-spanning edge (the cone's
     * tip-to-rim silhouette) is hard where it touches the receiver and
     * widens with height instead of blurring at one midpoint value.
     * Each edge scatters over its bbox inflated by its OWN wmax (the
     * bound of its widths) - texels past it cannot leave the saturated
     * levels through this edge, and the exact nearest still wins via
     * the < comparison. */
    for (int e = 0; e < vs->edge_count; e++) {
        const vsh_edge *ed = &vs->edges[e];
        if (ed->wmax <= 0.0f)
            continue; /* zero travel or penumbra off: pass 3 goes binary */
        float u0 = ed->ax < ed->bx ? ed->ax : ed->bx;
        float u1 = ed->ax < ed->bx ? ed->bx : ed->ax;
        float v0 = ed->ay < ed->by ? ed->ay : ed->by;
        float v1 = ed->ay < ed->by ? ed->by : ed->ay;
        int i0 = VSH_I_OF(u0 - ed->wmax) - 1, i1 = VSH_I_OF(u1 + ed->wmax) + 1;
        int j0 = VSH_J_OF(v0 - ed->wmax) - 1, j1 = VSH_J_OF(v1 + ed->wmax) + 1;
        if (i0 < 0)
            i0 = 0;
        if (j0 < 0)
            j0 = 0;
        if (i1 > w - 1)
            i1 = w - 1;
        if (j1 > h - 1)
            j1 = h - 1;
        for (int j = j0; j <= j1; j++) {
            float vv = VSH_V_OF(j);
            for (int i = i0; i <= i1; i++) {
                float sp;
                float d2 = vsh_seg_dist2(ed, VSH_U_OF(i), vv, &sp);
                int idx = j * w + i;
                if (d2 < vs->f_dist[idx]) {
                    vs->f_dist[idx] = d2;
                    vs->f_w[idx] = vsh_width_at(
                        vs, ed->ta + sp * (ed->tb - ed->ta),
                        ed->la + sp * (ed->lb - ed->la));
                }
            }
        }
    }

    /* pass 3: the coverage levels. Sub-texel penumbras are floored at
     * 0.75 texel (the reference's theta floor) so near-contact edges
     * antialias as a short ramp instead of aliasing into stair-steps -
     * the coverage profile itself is unchanged. */
    float w_floor = 0.75f * (du < dv ? du : dv);
    for (int i = 0; i < n; i++) {
        float cov;
        float d2 = vs->f_dist[i];
        float we = vs->f_w[i];
        if (d2 >= 1e30f || we <= 0.0f) {
            cov = vs->f_inside[i] ? 1.0f : 0.0f;
        } else {
            if (we < w_floor)
                we = w_floor;
            float d = sqrtf(d2);
            float t = (vs->f_inside[i] ? d : -d) / we;
            if (t > 1.0f)
                t = 1.0f;
            else if (t < -1.0f)
                t = -1.0f;
            cov = ame_vshadow_disk_alpha(t);
        }
        out[i] = (uint8_t)(cov * 255.0f + 0.5f);
    }
#undef VSH_U_OF
#undef VSH_V_OF
#undef VSH_I_OF
#undef VSH_J_OF
    return true;
}
