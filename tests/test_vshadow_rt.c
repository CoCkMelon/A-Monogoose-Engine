/* tests — vshadow vs a RAY-TRACED reference (src/vshadow.c ground truth).
 *
 * The field is an edge-distance approximation: silhouette edges carry a
 * penumbra halfwidth = angular-halfsize x travel, and coverage is the
 * analytic disk_alpha of the signed distance over that width. This file
 * brute-forces what a soft shadow SHOULD look like — per texel, stratified
 * samples over the light disk, two-sided Moller-Trumbore against every
 * caster triangle, shadow fraction = occluded sample count — and pins the
 * approximation to it on the scene that motivated the port's travel-scaled
 * sharpness: the memory_game CURSOR CONE, whose tip nearly touches the
 * receiver (travel ~ 0 -> the edge must be a hard contact line) while its
 * base ring floats 0.32 above it (travel ~ 0.36 -> a wide soft band).
 *
 * Known model gap, absorbed by the tolerances: the engine band is the
 * first-order (small-angle) disk projection. Exact projection of a disk of
 * angular radius theta widens the band by up to sqrt(1 + tan^2(gamma))
 * with gamma the light's tilt off the receiver normal (~11% for the
 * memory_game key light). The raytracer is exact; the field is the
 * reference system's rule. They must agree to within that class, not
 * bit-for-bit.
 *
 * Modes:
 *   test_vshadow_rt            CI mode: coarse fields, hard asserts.
 *   test_vshadow_rt --dump DIR writes rt.ppm impl.ppm diff.ppm side.ppm
 *                              at reference quality (256^2, 1024 spp).
 */
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <ame/vshadow.h>

#include "utest.h"

/* ------------------------------------------------------------------ */
/* raytracer                                                           */
/* ------------------------------------------------------------------ */

typedef struct {
    int n;          /* triangle count */
    int cap;
    float *tris;    /* 9 floats each */
} rt_scene;

static void rt_init(rt_scene *s) { s->n = 0; s->cap = 0; s->tris = NULL; }

static void rt_free(rt_scene *s) { free(s->tris); rt_init(s); }

static void rt_add(rt_scene *s, const float a[3], const float b[3],
                   const float c[3])
{
    if (s->n == s->cap) {
        int nc = s->cap ? s->cap * 2 : 32;
        float *nt = realloc(s->tris, (size_t)nc * 9 * sizeof(float));
        if (!nt) {
            fprintf(stderr, "rt: oom\n");
            exit(2);
        }
        s->tris = nt;
        s->cap = nc;
    }
    memcpy(s->tris + (size_t)s->n * 9 + 0, a, 3 * sizeof(float));
    memcpy(s->tris + (size_t)s->n * 9 + 3, b, 3 * sizeof(float));
    memcpy(s->tris + (size_t)s->n * 9 + 6, c, 3 * sizeof(float));
    s->n++;
}

/* two-sided Moller-Trumbore; true when the ray hits within t > 1e-5 */
static bool rt_hit(const float *tri, const float o[3], const float d[3])
{
    float e1[3] = { tri[3] - tri[0], tri[4] - tri[1], tri[5] - tri[2] };
    float e2[3] = { tri[6] - tri[0], tri[7] - tri[1], tri[8] - tri[2] };
    float h[3] = { d[1] * e2[2] - d[2] * e2[1],
                   d[2] * e2[0] - d[0] * e2[2],
                   d[0] * e2[1] - d[1] * e2[0] };
    float a = e1[0] * h[0] + e1[1] * h[1] + e1[2] * h[2];
    if (fabsf(a) < 1e-9f)
        return false;
    float f = 1.0f / a;
    float s[3] = { o[0] - tri[0], o[1] - tri[1], o[2] - tri[2] };
    float u = f * (s[0] * h[0] + s[1] * h[1] + s[2] * h[2]);
    if (u < 0.0f || u > 1.0f)
        return false;
    float q[3] = { s[1] * e1[2] - s[2] * e1[1],
                   s[2] * e1[0] - s[0] * e1[2],
                   s[0] * e1[1] - s[1] * e1[0] };
    float v = f * (d[0] * q[0] + d[1] * q[1] + d[2] * q[2]);
    if (v < 0.0f || u + v > 1.0f)
        return false;
    float t = f * (e2[0] * q[0] + e2[1] * q[1] + e2[2] * q[2]);
    return t > 1e-5f;
}

/* deterministic xorshift32 */
static uint32_t rt_rng(uint32_t *st)
{
    uint32_t x = *st;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *st = x;
    return x;
}

static float rt_u01(uint32_t *st) { return (float)(rt_rng(st) >> 8) * (1.0f / 16777216.0f); }

/* The receiver is the y = rp_y plane, rn = +Y, so the engine basis is
 * fixed: bu = +X, bv = -Z (vshadow's vsh_basis for +Y). Texel centres
 * use the field's own macros mirrored exactly. */
typedef struct {
    float rp[3];        /* receiver point */
    float ldir[3];      /* travel direction (TOWARD the plane), any length */
    float pen;          /* angular halfsize (tan theta) = light disk radius */
    int res;            /* square field */
    float half;         /* window half-extent */
    float cu, cv;       /* window centre in plane coords */
    int samples;
} rt_params;

/* shadow-fraction field, row-major like ame_vshadow_field's out grid */
static void rt_field(const rt_scene *sc, const rt_params *p, float *out)
{
    /* toward-light unit direction and its perpendicular basis */
    float dl[3] = { -p->ldir[0], -p->ldir[1], -p->ldir[2] };
    float ln = sqrtf(dl[0] * dl[0] + dl[1] * dl[1] + dl[2] * dl[2]);
    dl[0] /= ln; dl[1] /= ln; dl[2] /= ln;
    float helper[3] = { 1, 0, 0 };
    if (fabsf(dl[0]) > 0.9f) {
        helper[0] = 0; helper[1] = 0; helper[2] = 1;
    }
    float e1[3] = { dl[1] * helper[2] - dl[2] * helper[1],
                    dl[2] * helper[0] - dl[0] * helper[2],
                    dl[0] * helper[1] - dl[1] * helper[0] };
    float en = sqrtf(e1[0] * e1[0] + e1[1] * e1[1] + e1[2] * e1[2]);
    e1[0] /= en; e1[1] /= en; e1[2] /= en;
    float e2[3] = { dl[1] * e1[2] - dl[2] * e1[1],
                    dl[2] * e1[0] - dl[0] * e1[2],
                    dl[0] * e1[1] - dl[1] * e1[0] };

    float du = 2.0f * p->half / (float)p->res;
    const float GA = 0.6180339887f; /* golden angle stride on the disk */
    for (int j = 0; j < p->res; j++) {
        float v = p->cv + ((j + 0.5f) * du) - p->half;
        for (int i = 0; i < p->res; i++) {
            float u = p->cu + ((i + 0.5f) * du) - p->half;
            /* plane point: rp + bu*u + bv*v with bu=+X, bv=-Z */
            float o[3] = { p->rp[0] + u, p->rp[1], p->rp[2] - v };
            uint32_t st = ((uint32_t)(j * p->res + i) * 2654435761u) | 1u;
            int hits = 0;
            for (int k = 0; k < p->samples; k++) {
                /* equal-area stratified disk: radius sqrt((k+jit)/N) */
                float rr = sqrtf(((float)k + rt_u01(&st)) / (float)p->samples);
                float aa = 6.28318530718f * fmodf((float)k * GA + rt_u01(&st), 1.0f);
                float sc2 = p->pen * rr;
                float ux = sc2 * cosf(aa), uy = sc2 * sinf(aa);
                float d[3] = { dl[0] + ux * e1[0] + uy * e2[0],
                               dl[1] + ux * e1[1] + uy * e2[1],
                               dl[2] + ux * e1[2] + uy * e2[2] };
                for (int t = 0; t < sc->n; t++) {
                    if (rt_hit(sc->tris + (size_t)t * 9, o, d)) {
                        hits++;
                        break;
                    }
                }
            }
            out[j * p->res + i] = (float)hits / (float)p->samples;
        }
    }
}

/* ------------------------------------------------------------------ */
/* scenes                                                              */
/* ------------------------------------------------------------------ */

/* the memory_game cursor cone, hot pose: apex 0.02 above the aim plane,
 * height 0.30, base radius 0.09, 8-gon. Closed shell: 8 side tris
 * (apex, ring k, ring k+1) + 8 base-fan tris (bc, ring k, ring k+1). */
static void cone_scene(rt_scene *s, float apex_y, float ch, float r,
                       float bc_out[3], float apex_out[3])
{
    rt_init(s);
    float apex[3] = { 0, apex_y, 0 };
    float bc[3] = { 0, apex_y + ch, 0 };
    if (bc_out)
        memcpy(bc_out, bc, sizeof bc);
    if (apex_out)
        memcpy(apex_out, apex, sizeof apex);
    for (int k = 0; k < 8; k++) {
        float a0 = (float)k * 0.7853981634f;
        float a1 = (float)(k + 1) * 0.7853981634f;
        float b0[3] = { bc[0] + cosf(a0) * r, bc[1], bc[2] + sinf(a0) * r };
        float b1[3] = { bc[0] + cosf(a1) * r, bc[1], bc[2] + sinf(a1) * r };
        rt_add(s, apex, b0, b1);
        rt_add(s, bc, b0, b1);
    }
}

/* memory_game key light (mem_app.c): travel direction, penumbra 0.13 */
static const float KEY_DIR[3] = { -0.35f, -0.9f, -0.25f };
#define KEY_PEN 0.13f

/* project a world point onto y = rp_y along ldir; plane coords (u,v) */
static void proj_uv(const float v3[3], const float ldir[3], float rp_y,
                    float out_uv[2])
{
    float t = (v3[1] - rp_y) / (-ldir[1]);
    float p[3] = { v3[0] + ldir[0] * t, rp_y, v3[2] + ldir[2] * t };
    out_uv[0] = p[0];
    out_uv[1] = -p[2];
}

/* ------------------------------------------------------------------ */
/* comparison helpers                                                  */
/* ------------------------------------------------------------------ */

static void stats(const float *rt, const uint8_t *impl, int n, float *mean,
                  float *maxd)
{
    double sum = 0;
    float mx = 0;
    for (int i = 0; i < n; i++) {
        float d = fabsf(rt[i] - (float)impl[i] / 255.0f);
        sum += d;
        if (d > mx)
            mx = d;
    }
    *mean = (float)(sum / n);
    *maxd = mx;
}

/* bilinear sample of the byte field at plane coords (u,v) */
static float samp(const uint8_t *cov, const rt_params *p, float u, float v)
{
    float du = 2.0f * p->half / (float)p->res;
    float fi = (u - p->cu + p->half) / du - 0.5f;
    float fj = (v - p->cv + p->half) / du - 0.5f;
    if (fi < 0) fi = 0;
    if (fj < 0) fj = 0;
    if (fi > p->res - 1.001f) fi = p->res - 1.001f;
    if (fj > p->res - 1.001f) fj = p->res - 1.001f;
    int i0 = (int)fi, j0 = (int)fj;
    float fu = fi - i0, fv = fj - j0;
    float a = cov[j0 * p->res + i0] / 255.0f;
    float b = cov[j0 * p->res + i0 + 1] / 255.0f;
    float c = cov[(j0 + 1) * p->res + i0] / 255.0f;
    float d = cov[(j0 + 1) * p->res + i0 + 1] / 255.0f;
    return (a * (1 - fu) + b * fu) * (1 - fv) + (c * (1 - fu) + d * fu) * fv;
}

/* walk the coverage profile from plane point A toward B (and on to
 * `over` past B); return the 10%->90% transition WIDTH (world units) of
 * the FIRST rise near A and of the LAST fall before the walk ends. The
 * tip end of the cone axis must rise HARD (low travel), the far rim end
 * must fall SOFT (high travel). */
static void profile_widths(const uint8_t *cov, const rt_params *p,
                           const float auv[2], const float buv[2],
                           float pre, float over, float *rise_a,
                           float *fall_b)
{
    const int N = 2000;
    float ax = buv[0] - auv[0], ay = buv[1] - auv[1];
    float len = sqrtf(ax * ax + ay * ay);
    ax /= len; ay /= len;
    float s0 = -pre, s1 = len + over;
    /* found-flags, not sentinels: the tip rise legitimately starts at a
     * NEGATIVE s (the floor band begins before the apex projection) */
    float s_rise_lo = 0, s_rise_hi = 0, s_fall_lo = 0, s_fall_hi = 0;
    bool f_rise_lo = false, f_rise_hi = false, f_fall_lo = false,
         f_fall_hi = false;
    float prev = samp(cov, p, auv[0] + ax * s0, auv[1] + ay * s0);
    for (int k = 1; k <= N; k++) {
        float s = s0 + (s1 - s0) * (float)k / (float)N;
        float c = samp(cov, p, auv[0] + ax * s, auv[1] + ay * s);
        if (prev < 0.1f && c >= 0.1f && !f_rise_lo) {
            s_rise_lo = s;
            f_rise_lo = true;
        }
        if (prev < 0.9f && c >= 0.9f && f_rise_lo && !f_rise_hi) {
            s_rise_hi = s;
            f_rise_hi = true;
        }
        if (prev > 0.9f && c <= 0.9f) {
            s_fall_lo = s; /* keeps updating: LAST fall wins */
            f_fall_lo = true;
            f_fall_hi = false;
        }
        if (prev > 0.1f && c <= 0.1f && f_fall_lo && !f_fall_hi) {
            s_fall_hi = s;
            f_fall_hi = true;
        }
        prev = c;
    }
    *rise_a = (f_rise_lo && f_rise_hi && s_rise_hi > s_rise_lo)
                  ? s_rise_hi - s_rise_lo
                  : -1.0f;
    *fall_b = (f_fall_lo && f_fall_hi && s_fall_hi > s_fall_lo)
                  ? s_fall_hi - s_fall_lo
                  : -1.0f;
}

/* max |impl - rt| along the same axis walk: the contact transition must
 * track the raytraced truth point by point, not just in aggregate */
static float profile_axis_maxdiff(const uint8_t *cov, const float *rt,
                                  const rt_params *p, const float auv[2],
                                  const float buv[2], float pre, float over)
{
    const int N = 600;
    float ax = buv[0] - auv[0], ay = buv[1] - auv[1];
    float len = sqrtf(ax * ax + ay * ay);
    ax /= len; ay /= len;
    float s0 = -pre, s1 = len + over;
    float du = 2.0f * p->half / (float)p->res;
    float mx = 0;
    for (int k = 0; k <= N; k++) {
        float s = s0 + (s1 - s0) * (float)k / (float)N;
        float u = auv[0] + ax * s, v = auv[1] + ay * s;
        float fi = (u - p->cu + p->half) / du - 0.5f;
        float fj = (v - p->cv + p->half) / du - 0.5f;
        if (fi < 0 || fj < 0 || fi > p->res - 1.001f || fj > p->res - 1.001f)
            continue;
        int i0 = (int)fi, j0 = (int)fj;
        float fu = fi - i0, fv = fj - j0;
        float a = rt[j0 * p->res + i0], b = rt[j0 * p->res + i0 + 1];
        float c = rt[(j0 + 1) * p->res + i0], d = rt[(j0 + 1) * p->res + i0 + 1];
        float cr = (a * (1 - fu) + b * fu) * (1 - fv)
                 + (c * (1 - fu) + d * fu) * fv;
        float ci = samp(cov, p, u, v);
        float df = fabsf(ci - cr);
        if (df > mx)
            mx = df;
    }
    return mx;
}

/* ------------------------------------------------------------------ */
/* PPM dump                                                            */
/* ------------------------------------------------------------------ */

static void ppm(const char *path, const float *f, int res, float scale)
{
    FILE *fp = fopen(path, "wb");
    if (!fp) {
        fprintf(stderr, "rt: cannot write %s\n", path);
        exit(2);
    }
    fprintf(fp, "P6\n%d %d\n255\n", res, res);
    for (int j = res - 1; j >= 0; j--) { /* PPM rows top-down: v flips */
        for (int i = 0; i < res; i++) {
            int g = (int)(255.0f * (1.0f - f[j * res + i] * scale) + 0.5f);
            if (g < 0) g = 0;
            if (g > 255) g = 255;
            unsigned char c = (unsigned char)g;
            fwrite(&c, 1, 1, fp);
            fwrite(&c, 1, 1, fp);
            fwrite(&c, 1, 1, fp);
        }
    }
    fclose(fp);
}

static void dump_scene(const char *dir, int res, int samples)
{
    rt_scene sc;
    cone_scene(&sc, 0.02f, 0.30f, 0.09f, NULL, NULL);
    rt_params p = { { 0 }, { 0 }, 0, 0, 0, 0, 0, 0 };
    p.rp[1] = 0;
    memcpy(p.ldir, KEY_DIR, sizeof KEY_DIR);
    p.pen = KEY_PEN;
    p.res = res;
    p.half = 0.22f;
    p.cu = -0.11f;
    p.cv = 0.09f; /* z-centre -0.09 -> v = +0.09 */
    p.samples = samples;

    float *rt = malloc((size_t)res * res * sizeof(float));
    uint8_t *impl = malloc((size_t)res * res);
    rt_field(&sc, &p, rt);

    ame_vshadow *vs = ame_vshadow_create();
    const float o[3] = { 0, 0, 0 }, up[3] = { 0, 1, 0 };
    ame_vshadow_receiver(vs, o, up);
    ame_vshadow_light_dir(vs, KEY_DIR, KEY_PEN);
    ame_vshadow_set_cull(vs, false);
    for (int t = 0; t < sc.n; t++)
        ame_vshadow_add_tri(vs, sc.tris + (size_t)t * 9,
                            sc.tris + (size_t)t * 9 + 3,
                            sc.tris + (size_t)t * 9 + 6);
    if (!ame_vshadow_build(vs)) {
        fprintf(stderr, "rt: build failed\n");
        exit(2);
    }
    const float center[3] = { p.cu, 0, -p.cv };
    if (!ame_vshadow_field(vs, res, res, p.half, p.half, center, impl)) {
        fprintf(stderr, "rt: field failed\n");
        exit(2);
    }
    ame_vshadow_destroy(vs);

    float mean, maxd;
    stats(rt, impl, res * res, &mean, &maxd);
    printf("dump %s: res %d spp %d mean|d| %.4f max|d| %.4f\n", dir, res,
           samples, mean, maxd);

    char path[512];
    snprintf(path, sizeof path, "%s/rt.ppm", dir);
    ppm(path, rt, res, 1.0f);
    float *fi = malloc((size_t)res * res * sizeof(float));
    for (int i = 0; i < res * res; i++)
        fi[i] = impl[i] / 255.0f;
    snprintf(path, sizeof path, "%s/impl.ppm", dir);
    ppm(path, fi, res, 1.0f);
    float *fd = malloc((size_t)res * res * sizeof(float));
    for (int i = 0; i < res * res; i++)
        fd[i] = fabsf(rt[i] - impl[i] / 255.0f);
    snprintf(path, sizeof path, "%s/diff.ppm", dir);
    ppm(path, fd, res, 4.0f); /* diff x4 so the shape reads */

    /* side-by-side: rt | impl | diff(x4) */
    snprintf(path, sizeof path, "%s/side.ppm", dir);
    FILE *fp = fopen(path, "wb");
    if (fp) {
        fprintf(fp, "P6\n%d %d\n255\n", res * 3 + 8, res);
        for (int j = res - 1; j >= 0; j--) {
            for (int band = 0; band < 3; band++) {
                if (band) { /* 4 white pixels = 12 bytes, keeps P6 aligned */
                    unsigned char gap[12];
                    memset(gap, 255, sizeof gap);
                    fwrite(gap, 1, sizeof gap, fp);
                }
                for (int i = 0; i < res; i++) {
                    const float *src = band == 0 ? rt : band == 1 ? fi : fd;
                    float sc2 = band == 2 ? 4.0f : 1.0f;
                    int g = (int)(255.0f * (1.0f - src[j * res + i] * sc2) + 0.5f);
                    if (g < 0) g = 0;
                    if (g > 255) g = 255;
                    unsigned char c = (unsigned char)g;
                    fwrite(&c, 1, 1, fp);
                    fwrite(&c, 1, 1, fp);
                    fwrite(&c, 1, 1, fp);
                }
            }
        }
        fclose(fp);
    }
    free(rt);
    free(impl);
    free(fi);
    free(fd);
    rt_free(&sc);
}

/* ------------------------------------------------------------------ */
/* one compared scene                                                  */
/* ------------------------------------------------------------------ */

typedef struct {
    float mean, maxd;      /* |impl - rt| over the window */
    float axis_maxd;       /* |impl - rt| along the tail axis walk */
    float rise_tip;        /* 10-90 width at the tip end (world) */
    float fall_far;        /* 90-10 width at the far rim end (world) */
    uint8_t core;          /* impl coverage at the blob's deep interior */
    float core_rt;
} cmp_result;

/* returns 0 on success; UT_ASSERT's early return needs the int (the
 * helper is called through UT_ASSERT(... == 0) in main) */
static int run_cone_cmp(int res, int samples, float apex_y, float ch,
                        float r, cmp_result *out)
{
    rt_scene sc;
    float bc[3], apex[3];
    cone_scene(&sc, apex_y, ch, r, bc, apex);
    rt_params p = { { 0 }, { 0 }, 0, 0, 0, 0, 0, 0 };
    p.rp[1] = 0;
    memcpy(p.ldir, KEY_DIR, sizeof KEY_DIR);
    p.pen = KEY_PEN;
    p.res = res;
    p.half = 0.22f;
    p.cu = -0.11f;
    p.cv = 0.09f;
    p.samples = samples;

    float *rt = malloc((size_t)res * res * sizeof(float));
    uint8_t *impl = malloc((size_t)res * res);
    rt_field(&sc, &p, rt);

    ame_vshadow *vs = ame_vshadow_create();
    const float o[3] = { 0, 0, 0 }, up[3] = { 0, 1, 0 };
    ame_vshadow_receiver(vs, o, up);
    ame_vshadow_light_dir(vs, KEY_DIR, KEY_PEN);
    ame_vshadow_set_cull(vs, false);
    for (int t = 0; t < sc.n; t++)
        ame_vshadow_add_tri(vs, sc.tris + (size_t)t * 9,
                            sc.tris + (size_t)t * 9 + 3,
                            sc.tris + (size_t)t * 9 + 6);
    UT_ASSERT(ame_vshadow_build(vs));
    const float center[3] = { p.cu, 0, -p.cv };
    UT_ASSERT(ame_vshadow_field(vs, res, res, p.half, p.half, center, impl));

    stats(rt, impl, res * res, &out->mean, &out->maxd);

    /* walk the tail axis: apex projection -> base-centre projection */
    float auv[2], buv[2];
    proj_uv(apex, p.ldir, 0, auv);
    proj_uv(bc, p.ldir, 0, buv);
    profile_widths(impl, &p, auv, buv, 0.05f, 0.16f, &out->rise_tip,
                   &out->fall_far);
    out->axis_maxd = profile_axis_maxdiff(impl, rt, &p, auv, buv, 0.05f, 0.16f);

    /* deep interior: the base circle's projected centre (nearest texel) */
    {
        float du = 2 * p.half / res;
        int ci = (int)((buv[0] - p.cu + p.half) / du);
        int cj = (int)((buv[1] - p.cv + p.half) / du);
        if (ci < 0) ci = 0;
        if (cj < 0) cj = 0;
        if (ci > res - 1) ci = res - 1;
        if (cj > res - 1) cj = res - 1;
        out->core_rt = rt[cj * res + ci];
        out->core = impl[cj * res + ci];
    }

    ame_vshadow_destroy(vs);
    free(rt);
    free(impl);
    rt_free(&sc);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc >= 3 && strcmp(argv[1], "--dump") == 0) {
        int res = 256, spp = 1024;
        if (argc >= 4)
            res = atoi(argv[3]);
        if (argc >= 5)
            spp = atoi(argv[4]);
        dump_scene(argv[2], res, spp);
        return 0;
    }

    /* --- the cursor cone, hot pose (mem_app.c numbers) --------------- */
    cmp_result c;
    UT_ASSERT(run_cone_cmp(96, 384, 0.02f, 0.30f, 0.09f, &c) == 0);
    printf("cone(hot): mean|d|=%.4f max|d|=%.4f axis|d|=%.4f rise_tip=%.4f "
           "fall_far=%.4f core=%u rt=%.3f\n",
           c.mean, c.maxd, c.axis_maxd, c.rise_tip, c.fall_far, c.core,
           c.core_rt);
    /* agreement with the raytraced truth, first-order-band class */
    UT_ASSERT(c.mean <= 0.05f);
    UT_ASSERT(c.maxd <= 0.35f);
    /* the core of a SOLID cone is fully shadowed - interior chords of
     * the open shell must not cut it (the pre-fix failure: ~0.7) */
    UT_ASSERT(c.core >= 250);
    UT_ASSERT(c.core_rt >= 0.95f);
    /* travel-scaled sharpness, ray-verified: the tip (travel 0.022) is a
     * hard contact ramp - the light disk at 2cm allows ~2.6 texels, the
     * rt measures the same - while the far rim (travel 0.355) is a wide
     * soft band ~5x wider. The OLD per-edge midpoint width made both ends
     * the same blur; the raytracer is the referee. */
    UT_ASSERT(c.rise_tip > 0.0f && c.rise_tip <= 0.016f);   /* <= ~3.5 texel */
    UT_ASSERT(c.fall_far >= 0.028f);                        /* >= ~6 texel */
    UT_ASSERT(c.fall_far >= 2.5f * c.rise_tip);
    /* the contact transition tracks the raytraced truth along the axis */
    UT_ASSERT(c.axis_maxd <= 0.20f);

    /* --- height scaling: band width grows with the cone's travel ----- */
    cmp_result lo, hi;
    UT_ASSERT(run_cone_cmp(96, 384, 0.02f, 0.15f, 0.09f, &lo) == 0);
    UT_ASSERT(run_cone_cmp(96, 384, 0.02f, 0.45f, 0.09f, &hi) == 0);
    printf("cone(lo): fall_far=%.4f  cone(hi): fall_far=%.4f\n", lo.fall_far,
           hi.fall_far);
    UT_ASSERT(lo.mean <= 0.05f && hi.mean <= 0.05f);
    UT_ASSERT(lo.fall_far > 0.0f && hi.fall_far > 0.0f);
    /* travel 0.19 vs 0.52 -> widths must scale, not sit at one knob */
    UT_ASSERT(hi.fall_far >= 1.7f * lo.fall_far);
    UT_ASSERT(hi.fall_far <= 4.5f * lo.fall_far);

    /* --- regression: the flat card quad (the golden look) ------------ */
    {
        rt_scene sc;
        rt_init(&sc);
        /* a resting card: 1x1 quad 0.02 above the table, centred at the
         * origin; ADD_QUAD_UP winding so cull-on paths see up-faces too */
        const float q0[3] = { -0.5f, 0.02f, -0.5f }, q1[3] = { 0.5f, 0.02f, -0.5f },
                    q2[3] = { 0.5f, 0.02f, 0.5f }, q3[3] = { -0.5f, 0.02f, 0.5f };
        rt_add(&sc, q0, q3, q2);
        rt_add(&sc, q0, q2, q1);
        rt_params p = { { 0 }, { 0 }, 0, 0, 0, 0, 0, 0 };
        p.rp[1] = 0;
        memcpy(p.ldir, KEY_DIR, sizeof KEY_DIR);
        p.pen = KEY_PEN;
        p.res = 96;
        p.half = 0.8f;
        p.cu = 0;
        p.cv = 0;
        p.samples = 160;
        float *rt = malloc((size_t)96 * 96 * sizeof(float));
        uint8_t *impl = malloc((size_t)96 * 96);
        rt_field(&sc, &p, rt);
        ame_vshadow *vs = ame_vshadow_create();
        const float o[3] = { 0, 0, 0 }, up[3] = { 0, 1, 0 };
        ame_vshadow_receiver(vs, o, up);
        ame_vshadow_light_dir(vs, KEY_DIR, KEY_PEN);
        ame_vshadow_set_cull(vs, false);
        ame_vshadow_add_tri(vs, q0, q3, q2);
        ame_vshadow_add_tri(vs, q0, q2, q1);
        UT_ASSERT(ame_vshadow_build(vs));
        const float center[3] = { 0, 0, 0 };
        UT_ASSERT(ame_vshadow_field(vs, 96, 96, 0.8f, 0.8f, center, impl));
        float mean, maxd;
        stats(rt, impl, 96 * 96, &mean, &maxd);
        printf("quad(rest): mean|d|=%.4f max|d|=%.4f\n", mean, maxd);
        /* the MEAN pins the look. The per-texel max is a resolution
         * artifact here: the resting card's physical band (travel 0.022
         * -> 5.8mm across) is SUB-TEXEL in this window (16.7mm texels),
         * so the field's floored antialiasing ramp differs from the rt's
         * near-step by up to ~half a level on the one texel row that
         * straddles the geometric edge. */
        UT_ASSERT(mean <= 0.02f);
        UT_ASSERT(maxd <= 0.40f);
        ame_vshadow_destroy(vs);
        free(rt);
        free(impl);
        rt_free(&sc);
    }

    printf("vshadow_rt: all checks passed\n");
    return 0;
}
