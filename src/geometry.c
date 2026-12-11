/* ame-next — geometry implementation (physics.txt). One .c owns the world
 * state; pure primitive tests live here too. Deterministic order everywhere. */
#include <ame/geometry.h>
#include <ame/math.h>

#include <float.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

/* broadphase grid: 64x64 bitset table in 2D, 16x16x16 in 3D (fixed budget) */
#if AME_DIM == 2
#  define AME_GEO_GRID_CELLS 64
#  define AME_GEO_HEAD_N     (64 * 64)
#else
#  define AME_GEO_GRID_CELLS 16
#  define AME_GEO_HEAD_N     (16 * 16 * 16)
#endif
/* Word count for a given world size (not a compile-time constant any more). */
#define GEO_WORDS(n) (((n) + 63) / 64)

static inline int geo_ctz64(uint64_t x) {
#if defined(__GNUC__) || defined(__clang__)
    return __builtin_ctzll(x);
#else
    int n = 0;
    if ((x & 0xffffffffull) == 0) { n += 32; x >>= 32; }
    if ((x & 0xffffull) == 0)     { n += 16; x >>= 16; }
    if ((x & 0xffull) == 0)       { n += 8;  x >>= 8;  }
    if ((x & 0xfull) == 0)        { n += 4;  x >>= 4;  }
    if ((x & 0x3ull) == 0)        { n += 2;  x >>= 2;  }
    if ((x & 0x1ull) == 0)        { n += 1;            }
    return n;
#endif
}

/* ------------------------------------------------------------------ */
/* primitive tests                                                      */
/* ------------------------------------------------------------------ */

bool ame_geo_aabb_overlap(ame_aabb a, ame_aabb b) {
    for (int i = 0; i < AME_DIM; i++)
        if (a.c[i] - a.h[i] > b.c[i] + b.h[i] || b.c[i] - b.h[i] > a.c[i] + a.h[i])
            return false;
    return true;
}

bool ame_geo_sphere_overlap(ame_sphere a, ame_sphere b) {
    float d2 = 0.0f;
    for (int i = 0; i < AME_DIM; i++) {
        float d = a.c[i] - b.c[i];
        d2 += d * d;
    }
    return d2 <= (a.r + b.r) * (a.r + b.r);
}

bool ame_geo_aabb_sphere_overlap(ame_aabb b, ame_sphere s) {
    float q[AME_DIM];
    for (int i = 0; i < AME_DIM; i++)
        q[i] = ame_clampf(s.c[i], b.c[i] - b.h[i], b.c[i] + b.h[i]);
    return ame_geo_dist(q, s.c) <= s.r;
}

bool ame_geo_point_in_aabb(const float p[AME_DIM], ame_aabb b) {
    for (int i = 0; i < AME_DIM; i++)
        if (p[i] < b.c[i] - b.h[i] || p[i] > b.c[i] + b.h[i])
            return false;
    return true;
}

bool ame_geo_point_in_sphere(const float p[AME_DIM], ame_sphere s) {
    return ame_geo_dist(p, s.c) <= s.r;
}

float ame_geo_dist(const float a[AME_DIM], const float b[AME_DIM]) {
#if AME_DIM == 2
    return ame_v2_dist(ame_v2_(a[0], a[1]), ame_v2_(b[0], b[1]));
#else
    return ame_v3_dist(ame_v3_(a[0], a[1], a[2]), ame_v3_(b[0], b[1], b[2]));
#endif
}

float ame_geo_seg_closest_pt(ame_seg s, const float p[AME_DIM], float out[AME_DIM]) {
    float ab[AME_DIM], ap[AME_DIM];
    float ab2 = 0.0f, apab = 0.0f;
    for (int i = 0; i < AME_DIM; i++) {
        ab[i] = s.b[i] - s.a[i];
        ap[i] = p[i] - s.a[i];
        ab2 += ab[i] * ab[i];
        apab += ap[i] * ab[i];
    }
    float t = ab2 > 1e-12f ? ame_clampf(apab / ab2, 0.0f, 1.0f) : 0.0f;
    float d2 = 0.0f;
    for (int i = 0; i < AME_DIM; i++) {
        out[i] = s.a[i] + ab[i] * t;
        float d = p[i] - out[i];
        d2 += d * d;
    }
    return d2;
}

#if AME_DIM == 2
bool ame_geo_seg_intersect(ame_seg a, ame_seg b, float out[2]) {
    float p0x = a.a[0], p0y = a.a[1], p1x = a.b[0], p1y = a.b[1];
    float p2x = b.a[0], p2y = b.a[1], p3x = b.b[0], p3y = b.b[1];
    float s1x = p1x - p0x, s1y = p1y - p0y;
    float s2x = p3x - p2x, s2y = p3y - p2y;
    float denom = (-s2x * s1y + s1x * s2y);
    if (denom > -1e-12f && denom < 1e-12f)
        return false; /* parallel */
    float s = (-s1y * (p0x - p2x) + s1x * (p0y - p2y)) / denom;
    float t = ( s2x * (p0y - p2y) - s2y * (p0x - p2x)) / denom;
    if (s >= 0.0f && s <= 1.0f && t >= 0.0f && t <= 1.0f) {
        out[0] = p0x + t * s1x;
        out[1] = p0y + t * s1y;
        return true;
    }
    return false;
}
#endif

bool ame_geo_ray_aabb(ame_ray r, ame_aabb b, ame_hit *out) {
    float tmin = 0.0f, tmax = r.tmax;
    float nmin[AME_DIM];
    for (int i = 0; i < AME_DIM; i++) nmin[i] = 0.0f;

    for (int i = 0; i < AME_DIM; i++) {
        if (r.d[i] > -1e-12f && r.d[i] < 1e-12f) {
            if (r.o[i] < b.c[i] - b.h[i] || r.o[i] > b.c[i] + b.h[i])
                return false;
            continue;
        }
        float inv = 1.0f / r.d[i];
        float t1 = (b.c[i] - b.h[i] - r.o[i]) * inv;
        float t2 = (b.c[i] + b.h[i] - r.o[i]) * inv;
        float sign = -1.0f;
        if (t1 > t2) { float tmp = t1; t1 = t2; t2 = tmp; sign = 1.0f; }
        if (t1 > tmin) {
            tmin = t1;
            for (int k = 0; k < AME_DIM; k++) nmin[k] = 0.0f;
            nmin[i] = sign;
        }
        if (t2 < tmax) tmax = t2;
        if (tmin > tmax)
            return false;
    }
    if (tmin <= 0.0f) {
        /* ray starts inside (or on) the box: no entry face exists.
         * Deterministic embedded normal: the dominant travel axis,
         * opposing the direction (the face being headed toward). */
        int ax = 0;
        float best = -1.0f;
        for (int i = 0; i < AME_DIM; i++) {
            float a = fabsf(r.d[i]);
            if (a > best) {
                best = a;
                ax = i;
            }
        }
        for (int i = 0; i < AME_DIM; i++)
            nmin[i] = 0.0f;
        nmin[ax] = r.d[ax] > 0.0f ? -1.0f : 1.0f;
        tmin = 0.0f;
    }
    out->t = tmin;
    for (int i = 0; i < AME_DIM; i++) {
        out->p[i] = r.o[i] + r.d[i] * tmin;
        out->n[i] = nmin[i];
    }
    out->shape = -1;
    out->flags = 0;
    return true;
}

bool ame_geo_ray_sphere(ame_ray r, ame_sphere s, ame_hit *out) {
    /* full quadratic in t (t in |d| units, matching ray_aabb):
     *    |o + t d - c|^2 = r^2  ->  a t^2 + 2b t + c = 0
     * with a = d.d (NOT assumed 1 - the old code silently required a
     * unit direction and returned wrong t for any other length) */
    float oc[AME_DIM];
    float a = 0.0f, b = 0.0f, c = 0.0f;
    for (int i = 0; i < AME_DIM; i++) {
        oc[i] = r.o[i] - s.c[i];
        a += r.d[i] * r.d[i];
        b += oc[i] * r.d[i];
        c += oc[i] * oc[i];
    }
    c -= s.r * s.r;
    if (a < 1e-12f)
        return false; /* zero-length direction cannot hit */
    b /= a;
    c /= a;
    float disc = b * b - c;
    if (disc < 0.0f)
        return false;
    float sq = sqrtf(disc);
    float t = -b - sq;
    if (t < 0.0f)
        t = -b + sq; /* starts inside: report the EXIT (t in front) */
    if (t < 0.0f || t > r.tmax)
        return false;
    out->t = t;
    for (int i = 0; i < AME_DIM; i++) {
        out->p[i] = r.o[i] + r.d[i] * t;
        out->n[i] = out->p[i] - s.c[i];
    }
    /* normalize normal */
    float len = 0.0f;
    for (int i = 0; i < AME_DIM; i++) len += out->n[i] * out->n[i];
    len = sqrtf(len);
    if (len > 1e-12f)
        for (int i = 0; i < AME_DIM; i++) out->n[i] /= len;
    out->shape = -1;
    out->flags = 0;
    return true;
}

/* --- distance queries --------------------------------------------------- */

float ame_geo_point_aabb_dist2(const float p[AME_DIM], ame_aabb b) {
    float q, d2 = 0.0f;
    for (int i = 0; i < AME_DIM; i++) {
        if (p[i] < b.c[i] - b.h[i])
            q = b.c[i] - b.h[i] - p[i];
        else if (p[i] > b.c[i] + b.h[i])
            q = p[i] - b.c[i] - b.h[i];
        else
            continue; /* inside on this axis contributes 0 */
        d2 += q * q;
    }
    return d2;
}

float ame_geo_point_sphere_dist(const float p[AME_DIM], ame_sphere s) {
    return ame_geo_dist(p, s.c) - s.r;
}

/* --- capsule ------------------------------------------------------------ */

float ame_geo_capsule_point_dist2(ame_capsule c, const float p[AME_DIM]) {
    float out[AME_DIM];
    float d2 = ame_geo_seg_closest_pt(c.seg, p, out);
    float dr = sqrtf(d2) - c.r;
    return dr > 0.0f ? dr * dr : 0.0f; /* inside the capsule: 0 */
}

bool ame_geo_capsule_overlap_sphere(ame_capsule c, ame_sphere s) {
    float out[AME_DIM];
    float d2 = ame_geo_seg_closest_pt(c.seg, s.c, out);
    float rr = c.r + s.r;
    return d2 <= rr * rr;
}

bool ame_geo_capsule_overlap_aabb(ame_capsule c, ame_aabb b) {
    /* EXACT segment-vs-AABB squared distance, no iteration.
     *
     * dist2(P(t), box) over P(t) = a + t*(b-a) is convex and piecewise
     * quadratic; its kinks are exactly the slab crossings (where P(t)
     * enters/leaves [mn,mx] on some axis), at most 2 per axis. The
     * minimum is therefore either at t=0, t=1, a slab crossing, or a
     * per-piece stationary point (linear equation in t). We evaluate
     * all candidates (<= 2*DIM+2 kinks + one stationary point per
     * interval) — ~10 point evals instead of the old 48-step
     * golden-section search's ~96, and exact rather than 1e-6-span
     * approximate. Deterministic, no allocation. */
    float d2[AME_DIM], mn[AME_DIM], mx[AME_DIM];
    for (int i = 0; i < AME_DIM; i++) {
        d2[i] = c.seg.b[i] - c.seg.a[i];
        mn[i] = b.c[i] - b.h[i];
        mx[i] = b.c[i] + b.h[i];
    }
    float rr = c.r * c.r;

    /* degenerate segment: plain point test */
    float dlen2 = 0.0f;
    for (int i = 0; i < AME_DIM; i++)
        dlen2 += d2[i] * d2[i];
    if (dlen2 < 1e-24f)
        return ame_geo_point_aabb_dist2(c.seg.a, b) <= rr;

    /* candidate kink parameters (endpoints + slab crossings in (0,1)) */
    float ts[2 + 2 * 3]; /* AME_DIM <= 3 */
    int nts = 0;
    ts[nts++] = 0.0f;
    ts[nts++] = 1.0f;
    for (int i = 0; i < AME_DIM; i++) {
        if (fabsf(d2[i]) < 1e-30f)
            continue; /* parallel to this slab pair: no crossing */
        float t_lo = (mn[i] - c.seg.a[i]) / d2[i];
        float t_hi = (mx[i] - c.seg.a[i]) / d2[i];
        if (t_lo > 0.0f && t_lo < 1.0f)
            ts[nts++] = t_lo;
        if (t_hi > 0.0f && t_hi < 1.0f)
            ts[nts++] = t_hi;
    }
    /* insertion sort the (tiny) kink list */
    for (int i = 1; i < nts; i++) {
        float k = ts[i];
        int j = i;
        while (j > 0 && ts[j - 1] > k) {
            ts[j] = ts[j - 1];
            j--;
        }
        ts[j] = k;
    }

    float best = ame_geo_point_aabb_dist2(c.seg.a, b);
    if (best <= rr)
        return true;
    {
        float d1 = ame_geo_point_aabb_dist2(c.seg.b, b);
        if (d1 < best)
            best = d1;
        if (best <= rr)
            return true;
    }
    for (int k = 2; k < nts; k++) { /* kinks (0/1 already evaluated) */
        float p[AME_DIM];
        for (int i = 0; i < AME_DIM; i++)
            p[i] = c.seg.a[i] + d2[i] * ts[k];
        float dk = ame_geo_point_aabb_dist2(p, b);
        if (dk < best)
            best = dk;
        if (best <= rr)
            return true;
    }
    /* per-interval stationary points: on an interval with a fixed
     * outside-axis set O, d/dt dist2 = 2*sum_{i in O}(a_i + t*d_i -
     * clamp_i)*d_i = 0 is linear in t; clamp the root into the
     * interval and evaluate it. */
    for (int k = 0; k + 1 < nts; k++) {
        float t0 = ts[k], t1 = ts[k + 1];
        if (t1 - t0 < 1e-9f)
            continue; /* duplicate kink */
        float tm = 0.5f * (t0 + t1);
        float num = 0.0f, den = 0.0f;
        int outside = 0;
        for (int i = 0; i < AME_DIM; i++) {
            float pm = c.seg.a[i] + d2[i] * tm;
            float cl;
            if (pm < mn[i])
                cl = mn[i];
            else if (pm > mx[i])
                cl = mx[i];
            else
                continue; /* inside this slab on the whole interval */
            outside++;
            num += (cl - c.seg.a[i]) * d2[i];
            den += d2[i] * d2[i];
        }
        if (!outside)
            return true; /* interval midpoint is inside the box */
        if (den < 1e-30f)
            continue;
        float tstar = num / den;
        if (tstar < t0)
            tstar = t0;
        else if (tstar > t1)
            tstar = t1;
        float p[AME_DIM];
        for (int i = 0; i < AME_DIM; i++)
            p[i] = c.seg.a[i] + d2[i] * tstar;
        float ds = ame_geo_point_aabb_dist2(p, b);
        if (ds < best)
            best = ds;
        if (best <= rr)
            return true;
    }
    return best <= rr;
}

/* --- oriented box -------------------------------------------------------- */

ame_obb ame_geo_obb_from_aabb(ame_aabb b) {
    ame_obb o;
    o.c[0] = b.c[0];
    o.c[1] = b.c[1];
    o.h[0] = b.h[0];
    o.h[1] = b.h[1];
#if AME_DIM == 3
    o.c[2] = b.c[2];
    o.h[2] = b.h[2];
#endif
    for (int i = 0; i < AME_DIM; i++)
        for (int j = 0; j < AME_DIM; j++)
            o.u[i][j] = i == j ? 1.0f : 0.0f;
    return o;
}

bool ame_geo_point_in_obb(const float p[AME_DIM], ame_obb o) {
    for (int i = 0; i < AME_DIM; i++) {
        float local_i = 0.0f; /* (p - c) . u[i] */
        for (int j = 0; j < AME_DIM; j++)
            local_i += (p[j] - o.c[j]) * o.u[i][j];
        if (local_i < -o.h[i] || local_i > o.h[i])
            return false;
    }
    return true;
}

bool ame_geo_obb_overlap(ame_obb a, ame_obb b) {
    /* separating axis test over: A axes, B axes, (3D) crosses */
    float d[AME_DIM];
    for (int j = 0; j < AME_DIM; j++)
        d[j] = b.c[j] - a.c[j];
    float axes[2 * AME_DIM + AME_DIM * AME_DIM][AME_DIM];
    int n = 0;
    for (int i = 0; i < AME_DIM; i++) {
        for (int j = 0; j < AME_DIM; j++)
            axes[n][j] = a.u[i][j];
        n++;
        for (int j = 0; j < AME_DIM; j++)
            axes[n][j] = b.u[i][j];
        n++;
    }
#if AME_DIM == 3
    for (int i = 0; i < 3; i++)
        for (int k = 0; k < 3; k++) {
            float cr[3];
            for (int j = 0; j < 3; j++)
                cr[j] = a.u[i][(j + 1) % 3] * b.u[k][(j + 2) % 3]
                      - a.u[i][(j + 2) % 3] * b.u[k][(j + 1) % 3];
            float len = 0.0f;
            for (int j = 0; j < 3; j++)
                len += cr[j] * cr[j];
            if (len < 1e-10f)
                continue; /* parallel axes: covered by the base axes */
            for (int j = 0; j < 3; j++)
                axes[n][j] = cr[j];
            n++;
        }
#endif
    for (int k = 0; k < n; k++) {
        float ra = 0.0f, rb = 0.0f, dist = 0.0f;
        for (int j = 0; j < AME_DIM; j++)
            dist += d[j] * axes[k][j];
        for (int i = 0; i < AME_DIM; i++) {
            float pi = 0.0f;
            for (int j = 0; j < AME_DIM; j++)
                pi += axes[k][j] * a.u[i][j];
            ra += a.h[i] * fabsf(pi);
            float qi = 0.0f;
            for (int j = 0; j < AME_DIM; j++)
                qi += axes[k][j] * b.u[i][j];
            rb += b.h[i] * fabsf(qi);
        }
        if (fabsf(dist) > ra + rb)
            return false; /* separating axis found */
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* static world + uniform grid broadphase                               */
/* ------------------------------------------------------------------ */

typedef struct {
    ame_aabb  box;
    ame_sphere sph;
    bool      is_sphere;
    uint32_t  flags;
} ame_gshape;


static struct {
    /* Inline default + an optional world attached by ame_geo_init(): shapes and
     * the per-cell bitset both follow the app's size, and NOTHING else in this
     * file may grow the grid - the cell count stays AME_GEO_GRID_CELLS^DIM so
     * pruning is identical at every size. */
    ame_gshape shapes[AME_GEO_MAX_STATIC];
    int count;
    float world_min[AME_DIM];
    float world_max[AME_DIM];
    float cell;
    int  dim_n[3];
    /* Per-cell candidate bitset: each shape can belong to every cell its
     * AABB touches without overwriting another cell's list (issue #32). */
    uint64_t cell_bits[AME_GEO_HEAD_N][GEO_WORDS(AME_GEO_MAX_STATIC)];
    /* grown world: one block holding `cap` shapes then the cell bitset */
    ame_gshape *heap_shapes;
    uint64_t   *heap_bits;
    int         cap;      /* world size in force; 0 == the inline default */
    uint32_t    tag;      /* W_TAG when the heap fields are live */
} W;

/* Written by ame_geo_init and nowhere else. */
#define W_TAG 0x47454f51u   /* "GEOQ" */

/* THE ONE PLACE THAT KNOWS WHICH WORLD IS LIVE. Every accessor below goes
 * through these three, so "inline or heap" cannot be answered differently in
 * two places - the failure mode that made the particle accessor return heap[0]
 * for every field. */
static ame_gshape *geo_shapes(void) {
    return W.tag == W_TAG && W.heap_shapes ? W.heap_shapes : W.shapes;
}
static uint64_t *geo_bits(void) {
    return W.tag == W_TAG && W.heap_bits ? W.heap_bits : &W.cell_bits[0][0];
}
/* The capacity in force. `W.cap` is authoritative for ANY explicit
 * ame_geo_init(n) - including n <= AME_GEO_MAX_STATIC, which stays on the
 * inline arrays but is still a size the caller asked for. It used to answer
 * AME_GEO_MAX_STATIC for every small request, so init(10) silently gave 1024
 * and ame_geo_capacity() disagreed with the world that was actually in force.
 * W.tag == 0 (nothing initialised yet, or after shutdown) is the only case
 * that means "the inline default". */
static int geo_cap(void) {
    if (W.tag == W_TAG && W.cap > 0)
        return W.cap;
    return AME_GEO_MAX_STATIC; /* never initialised: the documented default */
}
/* bytes of the bitset for a given size: cells x words x 8 */
static size_t geo_bits_bytes(int n) {
    return (size_t)AME_GEO_HEAD_N * (size_t)GEO_WORDS(n) * sizeof(uint64_t);
}

/* Memoised query scratch: the candidate bitset that ame_geo_raycast() and
 * ame_geo_overlap_world() share (#264). Both are hot-path - raycast runs
 * per pick/bullet, overlap per trigger/physics step - and each used to
 * calloc() + free() its own cand[] on EVERY call. This is the same
 * "fixed-budget scratch" shape the per-cell min/max buffers use below:
 * allocated once, grown only when the world's capacity grows (which
 * happens at ame_geo_init, never mid-walk), zeroed per call.
 *
 * THREAD CONTRACT: same as W itself. The geometry world is a
 * single-threaded module state with no locks; two threads querying at
 * once already race on W. The walk below calls only the pure per-shape
 * predicates (ame_geo_ray_sphere / ame_geo_aabb_overlap and kin) - if a
 * walk ever calls BACK into a world query, give each function its own
 * scratch instead of sharing this one.
 *
 * Freed by ame_geo_shutdown() so an init/shutdown/init cycle stays
 * allocation-exact. */
static uint64_t *geo_cand;
static int      geo_cand_words;
static uint64_t *geo_cand_get(int words) {
    if (geo_cand_words < words) {
        uint64_t *p = realloc(geo_cand, (size_t)words * sizeof *p);
        if (!p) return NULL;
        geo_cand = p;
        geo_cand_words = words;
    }
    memset(geo_cand, 0, (size_t)words * sizeof *geo_cand);
    return geo_cand;
}

int ame_geo_capacity(void) { return geo_cap(); }

void ame_geo_shutdown(void) {
    if (W.tag == W_TAG) {
        free(W.heap_shapes);
        free(W.heap_bits);
    }
    W.heap_shapes = NULL;
    W.heap_bits = NULL;
    W.cap = 0;
    W.tag = 0;
    W.count = 0;
    free(geo_cand);
    geo_cand = NULL;
    geo_cand_words = 0;
}

bool ame_geo_init(int max_static) {
    if (max_static < 0) {
        ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                       "ame_geo_init: %d shapes is negative", max_static);
        return false;
    }
    int want = max_static == 0 ? AME_GEO_MAX_STATIC : max_static;
    if (want > AME_GEO_MAX_STATIC_CAP) {
        ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                       "ame_geo_init: %d static shapes needs %zu B of shapes "
                       "and %zu B of cells, past the %d limit", want,
                       (size_t)want * sizeof(ame_gshape),
                       geo_bits_bytes(want), AME_GEO_MAX_STATIC_CAP);
        return false;
    }
    ame_gshape *sh = NULL;
    uint64_t *bits = NULL;
    if (want > AME_GEO_MAX_STATIC) {
        sh = calloc((size_t)want, sizeof *sh);
        /* calloc: the bitset must start ZEROED, and the rebuild memsets it on
         * every call anyway - but a zeroed first read is the difference between
         * "no candidates" and "garbage candidates" if anything queries before
         * a rebuild */
        bits = calloc(1, geo_bits_bytes(want));
        if (!sh || !bits) {
            /* leave the previous world EXACTLY as it was */
            free(sh);
            free(bits);
            ame_set_errorf(AME_ERR_OUT_OF_MEMORY,
                           "ame_geo_init: no memory for %d static shapes "
                           "(%zu B shapes + %zu B cells)", want,
                           (size_t)want * sizeof(ame_gshape),
                           geo_bits_bytes(want));
            return false;
        }
    }
    if (W.tag == W_TAG) {
        free(W.heap_shapes);
        free(W.heap_bits);
    }
    W.heap_shapes = sh;
    W.heap_bits = bits;
    /* `want` for EVERY accepted size: a world of 10 shapes is still the size
     * the caller asked for, not the 1024 default that happens to be the
     * inline array's extent. tag is set even when nothing was allocated -
     * it means "init ran", which is what makes cap authoritative. */
    W.cap = want;
    W.tag = W_TAG;
    ame_geo_reset();          /* clears count, bounds and the live bitset */
    return true;
}

void ame_geo_reset(void) {
    W.count = 0;
    for (int i = 0; i < AME_DIM; i++) { W.world_min[i] = 0; W.world_max[i] = 0; }
    W.cell = 1.0f;
    W.dim_n[0] = W.dim_n[1] = W.dim_n[2] = 0;
    memset(geo_bits(), 0, geo_bits_bytes(geo_cap()));
}

int ame_geo_add_aabb(ame_aabb box, uint32_t flags) {
    if (W.count >= geo_cap())
        return -1;
    ame_gshape *s = &geo_shapes()[W.count];
    s->box = box;
    s->is_sphere = false;
    s->flags = flags;
    return W.count++;
}

int ame_geo_add_sphere(ame_sphere sph, uint32_t flags) {
    if (W.count >= geo_cap())
        return -1;
    ame_gshape *s = &geo_shapes()[W.count];
    s->sph = sph;
    s->is_sphere = true;
    s->flags = flags;
    return W.count++;
}

static void shape_aabb(const ame_gshape *s, ame_aabb *b) {
    if (s->is_sphere) {
        for (int i = 0; i < AME_DIM; i++) {
            b->c[i] = s->sph.c[i];
            b->h[i] = s->sph.r;
        }
    } else {
        *b = s->box;
    }
}

ame_aabb ame_geo_static_aabb(int i) {
    ame_aabb b = {0};
    if (i >= 0 && i < W.count)
        shape_aabb(&geo_shapes()[i], &b);
    return b;
}

int ame_geo_static_count(void) { return W.count; }

bool ame_geo_ray_shape(int shape, ame_ray r, ame_hit *out) {
    if (!out || shape < 0 || shape >= W.count)
        return false;
    ame_gshape *s = &geo_shapes()[shape];
    bool hit = s->is_sphere ? ame_geo_ray_sphere(r, s->sph, out)
                            : ame_geo_ray_aabb(r, s->box, out);
    if (hit) {
        out->shape = shape;
        out->flags = s->flags;
    }
    return hit;
}

/* closest point on the segment to an AABB. Fixed-iteration clamp: the
 * distance along the parametrised segment is convex in t, so clamping
 * converges; three passes are exact for every non-grazing pair and the
 * grazing case is measure-zero. Deterministic, no allocation. Returns the
 * squared distance and fills the closest-point pair. */
static float seg_aabb_closest(ame_seg s, ame_aabb b,
                              float ps[AME_DIM], float pb[AME_DIM]) {
    float ab[AME_DIM], ab2 = 0.0f;
    for (int i = 0; i < AME_DIM; i++) {
        ab[i] = s.b[i] - s.a[i];
        ab2 += ab[i] * ab[i];
    }
    float t = 0.0f;
    if (ab2 > 0.0f) {
        float ac = 0.0f;
        for (int i = 0; i < AME_DIM; i++)
            ac += (b.c[i] - s.a[i]) * ab[i];
        t = ac / ab2;
        if (t < 0.0f) t = 0.0f;
        if (t > 1.0f) t = 1.0f;
    }
    for (int it = 0; it < 3; it++) {
        for (int i = 0; i < AME_DIM; i++) {
            float p = s.a[i] + t * ab[i];
            float mn = b.c[i] - b.h[i], mx = b.c[i] + b.h[i];
            pb[i] = p < mn ? mn : (p > mx ? mx : p);
        }
        if (ab2 > 0.0f) {
            float ac = 0.0f;
            for (int i = 0; i < AME_DIM; i++)
                ac += (pb[i] - s.a[i]) * ab[i];
            t = ac / ab2;
            if (t < 0.0f) t = 0.0f;
            if (t > 1.0f) t = 1.0f;
        }
    }
    float d2 = 0.0f;
    for (int i = 0; i < AME_DIM; i++) {
        ps[i] = s.a[i] + t * ab[i];
        float mn = b.c[i] - b.h[i], mx = b.c[i] + b.h[i];
        pb[i] = ps[i] < mn ? mn : (ps[i] > mx ? mx : ps[i]);
        float q = ps[i] - pb[i];
        d2 += q * q;
    }
    return d2;
}

bool ame_geo_shape_capsule(int shape, ame_capsule c) {
    if (shape < 0 || shape >= W.count)
        return false;
    const ame_gshape *s = &geo_shapes()[shape];
    return s->is_sphere ? ame_geo_capsule_overlap_sphere(c, s->sph)
                        : ame_geo_capsule_overlap_aabb(c, s->box);
}

uint32_t ame_geo_shape_flags(int shape) {
    if (shape < 0 || shape >= W.count)
        return 0;
    return geo_shapes()[shape].flags;
}

bool ame_geo_shape_capsule_contact(int shape, ame_capsule c,
                                   float n[AME_DIM], float *depth) {
    if (!n || !depth || shape < 0 || shape >= W.count)
        return false;
    const ame_gshape *s = &geo_shapes()[shape];
    float ps[AME_DIM], pb[AME_DIM], dist;
    if (s->is_sphere) {
        (void)ame_geo_seg_closest_pt(c.seg, s->sph.c, ps);
        dist = 0.0f;
        for (int i = 0; i < AME_DIM; i++) {
            pb[i] = ps[i] - s->sph.c[i];
            dist += pb[i] * pb[i];
        }
        dist = sqrtf(dist);
        *depth = c.r + s->sph.r - dist;
        if (*depth < 0.0f)
            return false;
        if (dist > 1e-6f) {
            for (int i = 0; i < AME_DIM; i++)
                n[i] = pb[i] / dist;
        } else {
            for (int i = 0; i < AME_DIM; i++)
                n[i] = 0.0f;
            n[1] = 1.0f; /* centre-on-segment degenerate: push up */
        }
        return true;
    }
    dist = sqrtf(seg_aabb_closest(c.seg, s->box, ps, pb));
    *depth = c.r - dist;
    if (*depth < 0.0f)
        return false;
    if (dist > 1e-6f) {
        for (int i = 0; i < AME_DIM; i++)
            n[i] = (ps[i] - pb[i]) / dist;
        return true;
    }
    /* the segment point is INSIDE the box (bad spawn): least-penetration
     * axis of the deepest segment point - a recovery path, not a resting
     * contact. */
    {
        int best = 1;
        float best_pen = 1e30f;
        for (int i = 0; i < AME_DIM; i++) {
            float pen = s->box.h[i] - fabsf(ps[i] - s->box.c[i]);
            if (pen < best_pen) {
                best_pen = pen;
                best = i;
            }
        }
        for (int i = 0; i < AME_DIM; i++)
            n[i] = 0.0f;
        n[best] = ps[best] >= s->box.c[best] ? 1.0f : -1.0f;
        *depth = c.r + best_pen;
    }
    return true;
}

int ame_geo_add_mesh_proxies(const float *verts, int vert_count,
                             int vstride_bytes, int cells_per_axis) {
    if (!verts || vert_count <= 0 || vstride_bytes < (int)(AME_DIM * sizeof(float))
        || cells_per_axis < 1)
        return 0;
    /* bound the cloud */
    float mn[AME_DIM], mx[AME_DIM];
    for (int i = 0; i < AME_DIM; i++) {
        mn[i] = 1e30f;
        mx[i] = -1e30f;
    }
    for (int v = 0; v < vert_count; v++) {
        const float *p = (const float *)((const uint8_t *)verts
                                         + (size_t)v * (size_t)vstride_bytes);
        for (int i = 0; i < AME_DIM; i++) {
            if (!isfinite(p[i])) {
                ame_set_error(AME_ERR_INVALID_ARGUMENT,
                              "ame_geo_add_mesh_proxies: non-finite vertex coordinate");
                return 0;
            }
            if (p[i] < mn[i])
                mn[i] = p[i];
            if (p[i] > mx[i])
                mx[i] = p[i];
        }
    }
    double ext[AME_DIM];
    for (int i = 0; i < AME_DIM; i++)
        ext[i] = (double)mx[i] - (double)mn[i] + 1e-4;
    /* per-cell min/max scratch (fixed budget, no malloc) */
    if (cells_per_axis > 16)
        cells_per_axis = 16;
    static float cell_mn[16 * 16 * 16][AME_DIM];
    static float cell_mx[16 * 16 * 16][AME_DIM];
    static bool cell_used[16 * 16 * 16];
    int total = 1;
    int dims[3] = { cells_per_axis, cells_per_axis, 1 };
#if AME_DIM == 3
    dims[2] = cells_per_axis;
    total = cells_per_axis * cells_per_axis * cells_per_axis;
#else
    total = cells_per_axis * cells_per_axis;
#endif
    memset(cell_used, 0, (size_t)total * sizeof(bool));
    for (int v = 0; v < vert_count; v++) {
        const float *p = (const float *)((const uint8_t *)verts
                                         + (size_t)v * (size_t)vstride_bytes);
        int cell = 0, stride = 1;
        for (int i = AME_DIM - 1; i >= 0; i--) {
            int gi = (int)(((double)p[i] - (double)mn[i]) / ext[i] * dims[i]);
            gi = gi < 0 ? 0 : (gi > dims[i] - 1 ? dims[i] - 1 : gi);
            cell += gi * stride;
            stride *= dims[i];
        }
        if (!cell_used[cell]) {
            cell_used[cell] = true;
            for (int i = 0; i < AME_DIM; i++) {
                cell_mn[cell][i] = p[i];
                cell_mx[cell][i] = p[i];
            }
        } else {
            for (int i = 0; i < AME_DIM; i++) {
                if (p[i] < cell_mn[cell][i])
                    cell_mn[cell][i] = p[i];
                if (p[i] > cell_mx[cell][i])
                    cell_mx[cell][i] = p[i];
            }
        }
    }
    /* The loop used to stop at `W.count < geo_cap()` and just return the
     * smaller count, so a world too small for the mesh produced "added=37"
     * for a 64-cell mesh - indistinguishable from a mesh that only occupied
     * 37 cells. A partial collision proxy is geometry that silently is not
     * there: you walk through part of the machine. The handler cannot widen
     * the world (it is level data sized by the CALLER via ame_geo_init), so
     * refuse LOUDLY and clean up the proxies this call already added, leaving
     * the world exactly as it was. */
    int needed = 0;
    for (int cell = 0; cell < total; cell++)
        if (cell_used[cell])
            needed++;
    if (W.count + needed > geo_cap()) {
        ame_set_errorf(AME_ERR_OUT_OF_MEMORY,
                       "ame_geo: mesh needs %d proxies but the world holds "
                       "%d more of %d - call ame_geo_init(%d) at level load",
                       needed, geo_cap() - W.count, geo_cap(),
                       W.count + needed);
        return 0;
    }
    int added = 0;
    for (int cell = 0; cell < total; cell++) {
        if (!cell_used[cell])
            continue;
        ame_aabb b;
        for (int i = 0; i < AME_DIM; i++) {
            b.c[i] = 0.5f * (cell_mn[cell][i] + cell_mx[cell][i]);
            b.h[i] = 0.5f * (cell_mx[cell][i] - cell_mn[cell][i]);
        }
        if (ame_geo_add_aabb(b, AME_GEO_FLAG_SOLID) >= 0)
            added++;
    }
    return added;
}

void ame_geo_rebuild_broadphase(void) {
    ame_aabb b = {0};
    for (int i = 0; i < AME_DIM; i++) {
        W.world_min[i] = 1e30f;
        W.world_max[i] = -1e30f;
    }
    for (int i = 0; i < W.count; i++) {
        shape_aabb(&geo_shapes()[i], &b);
        for (int k = 0; k < AME_DIM; k++) {
            if (b.c[k] - b.h[k] < W.world_min[k]) W.world_min[k] = b.c[k] - b.h[k];
            if (b.c[k] + b.h[k] > W.world_max[k]) W.world_max[k] = b.c[k] + b.h[k];
        }
    }
    if (W.count == 0) {
        W.cell = 1.0f;
        W.dim_n[0] = W.dim_n[1] = W.dim_n[2] = 0;
        memset(geo_bits(), 0, geo_bits_bytes(geo_cap()));
        return;
    }
    float extent = 0.0f;
    for (int i = 0; i < AME_DIM; i++)
        extent = fmaxf(extent, W.world_max[i] - W.world_min[i] + 1e-3f);
    W.cell = extent / AME_GEO_GRID_CELLS;
    W.dim_n[0] = AME_GEO_GRID_CELLS;
#if AME_DIM == 3
    W.dim_n[1] = AME_GEO_GRID_CELLS;
    W.dim_n[2] = AME_GEO_GRID_CELLS;
#else
    W.dim_n[1] = AME_GEO_GRID_CELLS;
    W.dim_n[2] = 1;
#endif
    memset(geo_bits(), 0, geo_bits_bytes(geo_cap()));

    /* insert each shape into every cell its AABB touches */
    const float inv_cell = 1.0f / W.cell;
    const float eps = W.cell * 1e-5f;
    for (int i = 0; i < W.count; i++) {
        shape_aabb(&geo_shapes()[i], &b);
        int lo[3], hi[3];
        for (int k = 0; k < 3; k++) {
            if (k >= AME_DIM) { lo[k] = hi[k] = 0; continue; }
            lo[k] = (int)floorf((b.c[k] - b.h[k] - W.world_min[k] - eps) * inv_cell);
            hi[k] = (int)floorf((b.c[k] + b.h[k] - W.world_min[k] + eps) * inv_cell);
            lo[k] = lo[k] < 0 ? 0 : (lo[k] > AME_GEO_GRID_CELLS - 1 ? AME_GEO_GRID_CELLS - 1 : lo[k]);
            hi[k] = hi[k] < 0 ? 0 : (hi[k] > AME_GEO_GRID_CELLS - 1 ? AME_GEO_GRID_CELLS - 1 : hi[k]);
        }
        int word = i >> 6;
        uint64_t bit = 1ull << (i & 63);
        for (int z = lo[2]; z <= hi[2]; z++)
        for (int y = lo[1]; y <= hi[1]; y++)
        for (int x = lo[0]; x <= hi[0]; x++) {
            int cell = x + W.dim_n[0] * (y + W.dim_n[1] * z);
            if (cell < 0 || cell >= AME_GEO_HEAD_N) continue;
            /* geo_bits() is a flat block of (words) per cell: index it as
             * cell * words + word, never as a 2-D array whose stride is a
             * compile-time constant - the stride follows the app's world size */
            geo_bits()[(size_t)cell * (size_t)GEO_WORDS(geo_cap()) + (size_t)word]
                |= bit;
        }
    }
}

bool ame_geo_raycast(ame_ray r, ame_hit *best) {
    if (!best)
        return false;
    best->t = FLT_MAX;
    best->shape = -1;
    best->flags = 0;
    if (W.count == 0 || W.dim_n[0] == 0 || r.tmax < 0.0f || isnan(r.tmax))
        return false;
    for (int i = 0; i < AME_DIM; i++) {
        if (!isfinite(r.o[i]) || !isfinite(r.d[i]))
            return false;
    }

    /* v0: walk cells along the ray's clamped world-AABB span. Clamp against
     * world_min/world_max BEFORE floorf() -> (int) so long/infinite rays
     * (e.g. tmax = FLT_MAX) never produce inf/NaN or float-to-int overflow. */
    int lo[3], hi[3];
    const float inv_cell = 1.0f / W.cell;
    const float eps = W.cell * 1e-5f;
    for (int k = 0; k < 3; k++) {
        if (k >= AME_DIM) { lo[k] = hi[k] = 0; continue; }
        float end_k = (r.d[k] == 0.0f || r.tmax == 0.0f)
                          ? r.o[k]
                          : r.o[k] + r.d[k] * r.tmax;
        float rlo = r.o[k] < end_k ? r.o[k] : end_k;
        float rhi = r.o[k] < end_k ? end_k : r.o[k];
        if (rhi < W.world_min[k] || rlo > W.world_max[k])
            return false;
        rlo = fmaxf(rlo, W.world_min[k]);
        rhi = fminf(rhi, W.world_max[k]);
        lo[k] = (int)floorf((rlo - W.world_min[k] - eps) * inv_cell);
        hi[k] = (int)floorf((rhi - W.world_min[k] + eps) * inv_cell);
        lo[k] = lo[k] < 0 ? 0 : (lo[k] > AME_GEO_GRID_CELLS - 1 ? AME_GEO_GRID_CELLS - 1 : lo[k]);
        hi[k] = hi[k] < 0 ? 0 : (hi[k] > AME_GEO_GRID_CELLS - 1 ? AME_GEO_GRID_CELLS - 1 : hi[k]);
    }

    int words = (W.count + 63) >> 6;
    /* cand[] MUST follow the world size: a fixed AME_GEO_WORDS-sized array
     * silently overflowed the moment a world could hold more than 1024 shapes
     * (words > 16), and the overflow writes into whatever follows it. The
     * scratch is memoised (#264: geo_cand_get - allocated once, grown only
     * with the world's capacity) and zeroed through `words`, which is every
     * word the walk below reads. */
    uint64_t *cand = geo_cand_get(words);
    if (!cand) {
        ame_set_error(AME_ERR_OUT_OF_MEMORY,
                      "ame_geo: no memory for the candidate bitset");
        return false;
    }
    for (int z = lo[2]; z <= hi[2]; z++)
    for (int y = lo[1]; y <= hi[1]; y++)
    for (int x = lo[0]; x <= hi[0]; x++) {
        int cell = x + W.dim_n[0] * (y + W.dim_n[1] * z);
        if (cell < 0 || cell >= AME_GEO_HEAD_N) continue;
        const uint64_t *row = geo_bits()
                            + (size_t)cell * (size_t)GEO_WORDS(geo_cap());
        for (int w = 0; w < words; w++)
            cand[w] |= row[w];
    }

    ame_hit h;
    bool any = false;
    for (int w = 0; w < words; w++) {
        uint64_t m = cand[w];
        while (m) {
            int i = (w << 6) + geo_ctz64(m);
            m &= m - 1;
            ame_gshape *s = &geo_shapes()[i];
            bool hit = s->is_sphere ? ame_geo_ray_sphere(r, s->sph, &h)
                                    : ame_geo_ray_aabb(r, s->box, &h);
            if (hit && h.t < best->t) {
                *best = h;
                best->shape = i;
                best->flags = s->flags;
                any = true;
            }
        }
    }
    return any;
}

int ame_geo_overlap_world(ame_aabb box, int *out_indices, int max) {
    if (!out_indices || max <= 0 || W.count == 0 || W.dim_n[0] == 0)
        return 0;
    for (int i = 0; i < AME_DIM; i++) {
        if (!isfinite(box.c[i]) || !isfinite(box.h[i]) || box.h[i] < 0.0f)
            return 0;
    }
    int lo[3], hi[3];
    const float inv_cell = 1.0f / W.cell;
    const float eps = W.cell * 1e-5f;
    for (int k = 0; k < 3; k++) {
        if (k >= AME_DIM) { lo[k] = hi[k] = 0; continue; }
        float blo = box.c[k] - box.h[k];
        float bhi = box.c[k] + box.h[k];
        if (bhi < W.world_min[k] || blo > W.world_max[k])
            return 0;
        blo = fmaxf(blo, W.world_min[k]);
        bhi = fminf(bhi, W.world_max[k]);
        lo[k] = (int)floorf((blo - W.world_min[k] - eps) * inv_cell);
        hi[k] = (int)floorf((bhi - W.world_min[k] + eps) * inv_cell);
        lo[k] = lo[k] < 0 ? 0 : (lo[k] > AME_GEO_GRID_CELLS - 1 ? AME_GEO_GRID_CELLS - 1 : lo[k]);
        hi[k] = hi[k] < 0 ? 0 : (hi[k] > AME_GEO_GRID_CELLS - 1 ? AME_GEO_GRID_CELLS - 1 : hi[k]);
    }

    int words = (W.count + 63) >> 6;
    /* cand[] MUST follow the world size: a fixed AME_GEO_WORDS-sized array
     * silently overflowed the moment a world could hold more than 1024 shapes
     * (words > 16), and the overflow writes into whatever follows it. The
     * scratch is memoised (#264: geo_cand_get - allocated once, grown only
     * with the world's capacity) and zeroed through `words`, which is every
     * word the walk below reads. */
    uint64_t *cand = geo_cand_get(words);
    if (!cand) {
        ame_set_error(AME_ERR_OUT_OF_MEMORY,
                      "ame_geo: no memory for the candidate bitset");
        return 0; /* the count is 0 when nothing could be counted (#264) */
    }
    for (int z = lo[2]; z <= hi[2]; z++)
    for (int y = lo[1]; y <= hi[1]; y++)
    for (int x = lo[0]; x <= hi[0]; x++) {
        int cell = x + W.dim_n[0] * (y + W.dim_n[1] * z);
        if (cell < 0 || cell >= AME_GEO_HEAD_N) continue;
        const uint64_t *row = geo_bits()
                            + (size_t)cell * (size_t)GEO_WORDS(geo_cap());
        for (int w = 0; w < words; w++)
            cand[w] |= row[w];
    }

    /* Walk EVERY candidate and count every hit, but store only the first
     * `max`. Stopping at the buffer size (the old behaviour, hard-wired to
     * AME_GEO_MAX_HITS) made the return value a lie about the world: callers
     * cannot tell "64 overlaps" from "the first 64 of 200". The count is the
     * whole point of this contract, so the cost of walking the remaining
     * candidates is paid even when the buffer is full. */
    int n = 0;
    for (int w = 0; w < words; w++) {
        uint64_t m = cand[w];
        while (m) {
            int i = (w << 6) + geo_ctz64(m);
            m &= m - 1;
            ame_gshape *s = &geo_shapes()[i];
            bool ov = s->is_sphere ? ame_geo_aabb_sphere_overlap(box, s->sph)
                                   : ame_geo_aabb_overlap(box, s->box);
            if (ov) {
                if (n < max)
                    out_indices[n] = i;
                n++;
            }
        }
    }
    return n;
}
