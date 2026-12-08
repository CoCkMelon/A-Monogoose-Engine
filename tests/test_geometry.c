/* tests — geometry module (physics.txt), built per-dimension by CMake:
 * test_geometry_2d (AME_2D) and test_geometry_3d (AME_3D). */
#include "utest.h"
#include <float.h>
#include <math.h>
#include <string.h>
#include <stdlib.h>
#include <ame/ame.h>
#include <ame/geometry.h>

static int t_prims(void) {
    UT_CASE("aabb overlap / containment");
    ame_aabb a, b, c;
    for (int i = 0; i < AME_DIM; i++) {
        a.c[i] = 0; a.h[i] = 1;
        b.c[i] = 2.5f; b.h[i] = 1;   /* nearest faces 0.5 apart */
        c.c[i] = 0.5f; c.h[i] = 1;   /* overlapping */
    }
    UT_ASSERT(!ame_geo_aabb_overlap(a, b));
    UT_ASSERT(ame_geo_aabb_overlap(a, c));

    float inside[AME_DIM], outside[AME_DIM];
    for (int i = 0; i < AME_DIM; i++) { inside[i] = 0.5f; outside[i] = 5.0f; }
    UT_ASSERT(ame_geo_point_in_aabb(inside, a));
    UT_ASSERT(!ame_geo_point_in_aabb(outside, a));

    UT_CASE("sphere overlap / dist");
    ame_sphere s1, s2;
    for (int i = 0; i < AME_DIM; i++) { s1.c[i] = 0; s2.c[i] = 1.0f; }
    s1.r = s2.r = 1.0f;              /* centers sqrt(D) apart; radii sum 2 */
    UT_ASSERT(ame_geo_sphere_overlap(s1, s2));
    s2.r = 0.4f;
    UT_ASSERT(!ame_geo_sphere_overlap(s1, s2));
    UT_ASSERT(ame_geo_aabb_sphere_overlap(a, s1));
    UT_ASSERT_NEAR(ame_geo_dist(s1.c, s2.c), sqrtf((float)AME_DIM), 1e-5);
    UT_OK();
    return 0;
}

static int t_ray(void) {
    UT_CASE("ray vs aabb (slab)");
    ame_aabb box;
    for (int i = 0; i < AME_DIM; i++) { box.c[i] = 5; box.h[i] = 1; }
    ame_ray r;
    r.o[0] = 0; r.o[1] = 5; if (AME_DIM == 3) r.o[2] = 5;
    r.d[0] = 1; r.d[1] = 0; if (AME_DIM == 3) r.d[2] = 0;
    r.tmax = 100;
    ame_hit h;
    UT_ASSERT(ame_geo_ray_aabb(r, box, &h));
    UT_ASSERT_NEAR(h.t, 4.0f, 1e-5);
    UT_ASSERT_NEAR(h.p[0], 4.0f, 1e-5);
    UT_ASSERT_NEAR(h.n[0], -1.0f, 1e-5);
    /* too short */
    r.tmax = 3;
    UT_ASSERT(!ame_geo_ray_aabb(r, box, &h));
    /* miss on y */
    r.tmax = 100; r.o[1] = 9;
    UT_ASSERT(!ame_geo_ray_aabb(r, box, &h));

    UT_CASE("ray vs sphere");
    ame_sphere s;
    for (int i = 0; i < AME_DIM; i++) s.c[i] = 5;
    s.r = 1;
    r.o[0] = 0; r.o[1] = 5; if (AME_DIM == 3) r.o[2] = 5;
    r.d[0] = 1; r.d[1] = 0; if (AME_DIM == 3) r.d[2] = 0;
    r.tmax = 100;
    UT_ASSERT(ame_geo_ray_sphere(r, s, &h));
    UT_ASSERT_NEAR(h.t, 4.0f, 1e-5); /* straight at the sphere center */
    UT_OK();
    return 0;
}

#if AME_DIM == 2
static int t_seg2d(void) {
    UT_CASE("2D segment intersection");
    ame_seg a = { .a = { 0, 0 }, .b = { 10, 10 } };
    ame_seg b = { .a = { 0, 10 }, .b = { 10, 0 } };
    float p[2];
    UT_ASSERT(ame_geo_seg_intersect(a, b, p));
    UT_ASSERT_NEAR(p[0], 5, 1e-5);
    UT_ASSERT_NEAR(p[1], 5, 1e-5);
    ame_seg c = { .a = { 20, 20 }, .b = { 30, 30 } };
    UT_ASSERT(!ame_geo_seg_intersect(a, c, p));
    UT_OK();
    return 0;
}
#endif

static int t_world(void) {
    UT_CASE("static world: overlap + raycast via grid");
    ame_geo_reset();
    /* three boxes: ground at y=-1 (wide), wall at x=10, hazard small box */
    ame_aabb g, w, hz;
    for (int i = 0; i < AME_DIM; i++) { g.c[i] = 0; g.h[i] = 20; }
    g.c[1] = -20; g.h[1] = 0.5f;                 /* ground plane slab */
    for (int i = 0; i < AME_DIM; i++) { w.c[i] = 10; w.h[i] = 20; }
    w.h[0] = 0.5f;
    for (int i = 0; i < AME_DIM; i++) { hz.c[i] = 0; hz.h[i] = 0.5f; }
    hz.c[0] = 2; hz.c[1] = 2; if (AME_DIM == 3) hz.c[2] = 2;
    int ig = ame_geo_add_aabb(g, AME_GEO_FLAG_SOLID);
    int iw = ame_geo_add_aabb(w, AME_GEO_FLAG_SOLID);
    int ih = ame_geo_add_aabb(hz, AME_GEO_FLAG_HAZARD);
    UT_ASSERT(ig >= 0 && iw >= 0 && ih >= 0);
    ame_geo_rebuild_broadphase();
    UT_ASSERT(ame_geo_static_count() == 3);

    /* overlap query around the hazard */
    ame_aabb q;
    for (int i = 0; i < AME_DIM; i++) { q.c[i] = 2; q.h[i] = 1; }
    int hits[AME_GEO_MAX_HITS];
    int n = ame_geo_overlap_world(q, hits, AME_GEO_MAX_HITS);
    UT_ASSERT(n >= 1);
    bool found_hz = false;
    for (int i = 0; i < n; i++)
        if (hits[i] == ih) found_hz = true;
    UT_ASSERT(found_hz);

    /* raycast +X from origin hits hazard first (t=1.5) */
    ame_ray r;
    r.o[0] = 0; r.o[1] = 2; if (AME_DIM == 3) r.o[2] = 2;
    r.d[0] = 1; r.d[1] = 0; if (AME_DIM == 3) r.d[2] = 0;
    r.tmax = 100;
    ame_hit hit;
    UT_ASSERT(ame_geo_raycast(r, &hit));
    UT_ASSERT(hit.shape == ih);
    UT_ASSERT_NEAR(hit.t, 1.5f, 1e-4);
    UT_ASSERT_NEAR(hit.n[0], -1.0f, 1e-4);
    UT_ASSERT((hit.flags & AME_GEO_FLAG_HAZARD) != 0);

    /* raycast -X from (2,2): no hit (nothing behind) */
    r.d[0] = -1;
    UT_ASSERT(!ame_geo_raycast(r, &hit));
    UT_OK();
    return 0;
}

/* --- audit fixes + spec additions (session 9) -------------------------- */
static ame_aabb box_at(float cx, float cy, float cz, float h) {
    ame_aabb b;
    float c[3] = { cx, cy, cz };
    for (int i = 0; i < AME_DIM; i++) { b.c[i] = c[i]; b.h[i] = h; }
    return b;
}

static int t_audit(void) {
    UT_CASE("ray/sphere accepts any direction length (t in |d| units)");
    {
        ame_ray r;
        memset(&r, 0, sizeof r);
        ame_sphere s;
        for (int i = 0; i < AME_DIM; i++) s.c[i] = 0;
        s.r = 1;
        r.o[0] = -5; /* 5 units back along x */
        r.d[0] = 2.0f; /* |d| = 2 -> entry at t = 2 (|d| units) */
        r.tmax = 10;
        ame_hit h;
        UT_ASSERT(ame_geo_ray_sphere(r, s, &h));
        UT_ASSERT_NEAR(h.t, 2.0f, 1e-4f); /* was 1.28 with the old bug */
        r.d[0] = 1.0f;
        r.tmax = 5;
        UT_ASSERT(ame_geo_ray_sphere(r, s, &h));
        UT_ASSERT_NEAR(h.t, 4.0f, 1e-4f);
    }

    UT_CASE("ray/aabb from inside: t=0 with a NONZERO normal");
    {
        ame_ray r;
        memset(&r, 0, sizeof r);
        ame_aabb b = box_at(0, 0, 0, 1);
        r.o[0] = 0.1f; /* inside */
        r.d[0] = 0.7071f; r.d[1] = 0.7071f; /* dominant axis tie: x wins */
        r.tmax = 10;
        ame_hit h;
        UT_ASSERT(ame_geo_ray_aabb(r, b, &h));
        UT_ASSERT(h.t == 0.0f);
        float len2 = 0;
        for (int i = 0; i < AME_DIM; i++) len2 += h.n[i] * h.n[i];
        UT_ASSERTF(len2 > 0.99f, "embedded normal must be unit (got %f)",
                   sqrtf(len2));
    }

    UT_CASE("distance queries: point-aabb/sphere");
    {
        ame_aabb b = box_at(0, 0, 0, 1);
        float p[AME_DIM];
        for (int i = 0; i < AME_DIM; i++) p[i] = 3.0f;
        UT_ASSERT_NEAR(ame_geo_point_aabb_dist2(p, b), AME_DIM * 4.0f,
                       1e-4f);
        for (int i = 0; i < AME_DIM; i++) p[i] = 0.5f;
        UT_ASSERT(ame_geo_point_aabb_dist2(p, b) == 0.0f); /* inside */
        ame_sphere s;
        for (int i = 0; i < AME_DIM; i++) s.c[i] = 0;
        s.r = 2;
        for (int i = 0; i < AME_DIM; i++) p[i] = 3.0f;
        UT_ASSERT_NEAR(ame_geo_point_sphere_dist(p, s),
                       ame_geo_dist(p, s.c) - 2.0f, 1e-4f);
        for (int i = 0; i < AME_DIM; i++) p[i] = 0;
        UT_ASSERT(ame_geo_point_sphere_dist(p, s) == -2.0f); /* center */
    }

    UT_CASE("capsule overlaps + point distance (spec shape)");
    {
        /* capsule ON THE X AXIS: a=(-2,0), b=(2,0), r=0.5 - the same
         * construction is valid in 2D and 3D */
        ame_capsule cap;
        memset(&cap, 0, sizeof cap);
        cap.seg.a[0] = -2;
        cap.seg.b[0] = 2;
        cap.r = 0.5f;

        ame_sphere s;
        memset(&s, 0, sizeof s);
        s.c[0] = 2.8f; /* 0.8 from the segment END along the axis */
        s.r = 0.4f;    /* 0.5 + 0.4 = 0.9 > 0.8 -> overlap */
        UT_ASSERT(ame_geo_capsule_overlap_sphere(cap, s));
        s.r = 0.2f; /* 0.7 < 0.8 -> clear */
        UT_ASSERT(!ame_geo_capsule_overlap_sphere(cap, s));

        UT_ASSERT(!ame_geo_capsule_overlap_aabb(cap, box_at(2.9f, 0, 0,
                                                            0.15f)));
        UT_ASSERT(ame_geo_capsule_overlap_aabb(cap, box_at(2.3f, 0, 0,
                                                           0.2f)));

        float p[AME_DIM];
        memset(p, 0, sizeof p);
        p[0] = 3.0f; /* 1 past the end; dist2 = (1 - 0.5)^2 = 0.25 */
        UT_ASSERT_NEAR(ame_geo_capsule_point_dist2(cap, p), 0.25f, 1e-3f);
    }

    UT_CASE("obb: containment + separating axis (spec shape)");
    {
        ame_obb o = ame_geo_obb_from_aabb(box_at(0, 0, 0, 1));
        float p[AME_DIM];
        for (int i = 0; i < AME_DIM; i++) p[i] = 0.5f;
        UT_ASSERT(ame_geo_point_in_obb(p, o));
        for (int i = 0; i < AME_DIM; i++) p[i] = 1.5f;
        UT_ASSERT(!ame_geo_point_in_obb(p, o));

        ame_obb a = ame_geo_obb_from_aabb(box_at(0, 0, 0, 1));
        ame_obb b2 = ame_geo_obb_from_aabb(box_at(0, 0, 0, 1));
        float cs = cosf(0.7853981634f), sn = sinf(0.7853981634f);
        b2.u[0][0] = cs; b2.u[0][1] = -sn; /* 45 deg in the xy plane */
        b2.u[1][0] = sn; b2.u[1][1] = cs;
        UT_ASSERT(ame_geo_obb_overlap(a, b2)); /* concentric */
        b2.c[0] = 2.6f;
        UT_ASSERT(!ame_geo_obb_overlap(a, b2)); /* separated */
        b2.c[0] = 1.9f;
        /* rotated corners reach to 1.9? half-diagonal is sqrt(2) ~1.414
         * plus 1.0 face -> SAT must report overlap here */
        UT_ASSERT(ame_geo_obb_overlap(a, b2));
    }
    return 0;
}

static int t_world2(void) {
    UT_CASE("per-shape exact ray test (spheres are not boxes)");
    {
        ame_geo_reset();
        ame_sphere sph;
        memset(&sph, 0, sizeof sph);
        sph.c[0] = 2;
        sph.r = 0.5f;
        int id = ame_geo_add_sphere(sph, 0);
        ame_geo_rebuild_broadphase();
        ame_ray r;
        memset(&r, 0, sizeof r);
        r.o[1] = 1.5f; /* crosses the bbox, MISSES the sphere */
        r.d[0] = 1;
        r.tmax = 10;
        ame_hit h;
        UT_ASSERT(!ame_geo_ray_shape(id, r, &h)); /* exact: no hit */
        r.o[1] = 0.3f; /* inside the bbox too -> real hit */
        UT_ASSERT(ame_geo_ray_shape(id, r, &h));
        UT_ASSERT(id == h.shape);
    }

    UT_CASE("mesh -> primitive proxies (spec: per-part approximation)");
    {
        ame_geo_reset();
        float v[8 * AME_DIM];
        int vi = 0;
        for (int k = 0; k < 4; k++) {
            for (int i = 0; i < AME_DIM; i++)
                v[vi * AME_DIM + i] = i == 0 ? -2.0f - 0.1f * k : 0;
            vi++;
        }
        for (int k = 0; k < 4; k++) {
            for (int i = 0; i < AME_DIM; i++)
                v[vi * AME_DIM + i] = i == 0 ? 2.0f + 0.1f * k : 0;
            vi++;
        }
        int added = ame_geo_add_mesh_proxies(v, vi,
                                             AME_DIM * sizeof(float), 4);
        ame_geo_rebuild_broadphase();
        printf("    proxies added: %d\n", added);
        UT_ASSERTF(added >= 2, "two blobs -> at least two proxies");
        ame_ray r;
        memset(&r, 0, sizeof r);
        r.d[0] = 1;
        r.tmax = 20;
        ame_hit h;
        UT_ASSERT(ame_geo_raycast(r, &h));
        UT_ASSERT(h.shape >= 0);
        UT_ASSERT(h.t < 3.0f); /* enters the -2 blob first */
        ame_aabb mid = box_at(0, 0, 0, 0.4f);
        UT_ASSERT(ame_geo_overlap_world(mid, (int[AME_GEO_MAX_HITS]){ 0 },
                                        AME_GEO_MAX_HITS) == 0);
    }

    UT_CASE("broadphase early-out: outside rays miss, edge rays hit");
    {
        ame_geo_reset();
        ame_geo_add_aabb(box_at(0, 0, 0, 1), 0);
        ame_geo_rebuild_broadphase();
        ame_ray r;
        memset(&r, 0, sizeof r);
        r.o[0] = -100;
        r.o[1] = 50;
        r.d[0] = 1;
        r.tmax = 10; /* far outside the world */
        ame_hit h;
        UT_ASSERT(!ame_geo_raycast(r, &h));
        r.o[0] = -50;
        r.o[1] = 0;
        r.tmax = 60; /* long edge ray hits */
        UT_ASSERT(ame_geo_raycast(r, &h));
        UT_ASSERT_NEAR(h.t, 49.0f, 1e-3f);
    }

    UT_CASE("issue #32: six-shape spanning box must not drop earlier cells");
    {
        ame_geo_reset();
        const float pts[5][3] = {
            { -40.0f, -40.0f, -20.0f },
            { -20.0f,  15.0f,  10.0f },
            {   0.0f,   0.0f,   0.0f },
            {  25.0f, -10.0f, -15.0f },
            {  40.0f,  40.0f,  25.0f },
        };
        for (int k = 0; k < 5; k++)
            UT_ASSERT(ame_geo_add_aabb(
                          box_at(pts[k][0], pts[k][1], pts[k][2], 0.5f),
                          AME_GEO_FLAG_SOLID) == k);
        /* large spanning box inserted LAST touches all 4096 cells */
        UT_ASSERT(ame_geo_add_aabb(box_at(0, 0, 0, 50.0f),
                                   AME_GEO_FLAG_TRIGGER) == 5);
        ame_geo_rebuild_broadphase();

        for (int k = 0; k < 5; k++) {
            int hits[AME_GEO_MAX_HITS];
            int n = ame_geo_overlap_world(
                box_at(pts[k][0], pts[k][1], pts[k][2], 0.25f), hits,
                AME_GEO_MAX_HITS);
            UT_ASSERTF(n == 2 && hits[0] == k && hits[1] == 5,
                       "shape %d dropped by spanning box (n=%d, hits[0]=%d)",
                       k, n, n > 0 ? hits[0] : -1);
        }

        /* reverse insertion order (spanning box FIRST, small boxes AFTER) */
        ame_geo_reset();
        UT_ASSERT(ame_geo_add_aabb(box_at(0, 0, 0, 50.0f),
                                   AME_GEO_FLAG_TRIGGER) == 0);
        for (int k = 0; k < 5; k++)
            UT_ASSERT(ame_geo_add_aabb(
                          box_at(pts[k][0], pts[k][1], pts[k][2], 0.5f),
                          AME_GEO_FLAG_SOLID) == k + 1);
        ame_geo_rebuild_broadphase();
        for (int k = 0; k < 5; k++) {
            int hits[AME_GEO_MAX_HITS];
            int n = ame_geo_overlap_world(
                box_at(pts[k][0], pts[k][1], pts[k][2], 0.25f), hits,
                AME_GEO_MAX_HITS);
            UT_ASSERTF(n == 2 && hits[0] == 0 && hits[1] == k + 1,
                       "reverse order mismatch for shape %d (n=%d)", k, n);
        }
    }

    UT_CASE("issue #32: randomized world + spanning shapes match brute-force oracle");
    {
        uint32_t rng = 0x32badc0du;
        #define NEXT_U32() (rng = rng * 1664525u + 1013904223u)
        #define RAND_F(lo, hi) \
            ((lo) + ((float)(NEXT_U32() >> 8) / 16777216.0f) * ((hi) - (lo)))

        typedef struct {
            bool is_sphere;
            ame_aabb box;
            ame_sphere sph;
            uint32_t flags;
        } oracle_shape;
        static oracle_shape oshapes[256];

        for (int trial = 0; trial < 5; trial++) {
            ame_geo_reset();
            int count = 180;
            for (int i = 0; i < count; i++) {
                memset(&oshapes[i], 0, sizeof oshapes[i]);
                oshapes[i].flags = (uint32_t)(1u << (i % 3));
                /* include a few giant shapes spanning the entire 4096-cell grid */
                float half = (i == 0 || i == 77 || i == count - 1)
                                 ? 55.0f
                                 : RAND_F(0.25f, 4.0f);
                if (i % 4 == 0 && half < 10.0f) {
                    oshapes[i].is_sphere = true;
                    for (int k = 0; k < AME_DIM; k++)
                        oshapes[i].sph.c[k] = RAND_F(-45.0f, 45.0f);
                    oshapes[i].sph.r = half;
                    UT_ASSERT(ame_geo_add_sphere(oshapes[i].sph,
                                                 oshapes[i].flags) == i);
                } else {
                    oshapes[i].is_sphere = false;
                    for (int k = 0; k < AME_DIM; k++) {
                        oshapes[i].box.c[k] = (half > 20.0f)
                                                  ? 0.0f
                                                  : RAND_F(-45.0f, 45.0f);
                        oshapes[i].box.h[k] = half;
                    }
                    UT_ASSERT(ame_geo_add_aabb(oshapes[i].box,
                                               oshapes[i].flags) == i);
                }
            }
            ame_geo_rebuild_broadphase();

            /* 60 random overlap queries vs brute-force oracle */
            for (int q = 0; q < 60; q++) {
                ame_aabb qbox;
                memset(&qbox, 0, sizeof qbox);
                for (int k = 0; k < AME_DIM; k++) {
                    qbox.c[k] = RAND_F(-60.0f, 60.0f);
                    qbox.h[k] = RAND_F(0.2f, 12.0f);
                }
                int got[AME_GEO_MAX_HITS];
                int gn = ame_geo_overlap_world(qbox, got, AME_GEO_MAX_HITS);

                int exp_idx[AME_GEO_MAX_HITS];
                int en = 0;
                for (int i = 0; i < count; i++) {
                    bool ov = oshapes[i].is_sphere
                                  ? ame_geo_aabb_sphere_overlap(qbox, oshapes[i].sph)
                                  : ame_geo_aabb_overlap(qbox, oshapes[i].box);
                    if (ov && en < AME_GEO_MAX_HITS)
                        exp_idx[en++] = i;
                }
                UT_ASSERTF(gn == en,
                           "trial %d q %d overlap count %d != oracle %d",
                           trial, q, gn, en);
                for (int j = 0; j < gn; j++)
                    UT_ASSERTF(got[j] == exp_idx[j],
                               "trial %d q %d idx[%d]=%d != %d",
                               trial, q, j, got[j], exp_idx[j]);
            }

            /* 60 random raycast queries vs brute-force oracle */
            for (int q = 0; q < 60; q++) {
                ame_ray r;
                memset(&r, 0, sizeof r);
                for (int k = 0; k < AME_DIM; k++) {
                    r.o[k] = RAND_F(-65.0f, 65.0f);
                    r.d[k] = RAND_F(-1.0f, 1.0f);
                }
                r.d[0] = fabsf(r.d[0]) < 0.05f ? 0.5f : r.d[0];
                r.tmax = RAND_F(5.0f, 150.0f);

                ame_hit got;
                bool ghit = ame_geo_raycast(r, &got);

                ame_hit exp;
                exp.t = FLT_MAX;
                exp.shape = -1;
                exp.flags = 0;
                bool ehit = false;
                for (int i = 0; i < count; i++) {
                    ame_hit h;
                    bool hit = oshapes[i].is_sphere
                                   ? ame_geo_ray_sphere(r, oshapes[i].sph, &h)
                                   : ame_geo_ray_aabb(r, oshapes[i].box, &h);
                    if (hit && h.t < exp.t) {
                        exp = h;
                        exp.shape = i;
                        exp.flags = oshapes[i].flags;
                        ehit = true;
                    }
                }
                UT_ASSERTF(ghit == ehit,
                           "trial %d ray %d hit %d != oracle %d",
                           trial, q, ghit, ehit);
                if (ehit) {
                    UT_ASSERTF(got.shape == exp.shape,
                               "trial %d ray %d shape %d != oracle %d",
                               trial, q, got.shape, exp.shape);
                    UT_ASSERT_NEAR(got.t, exp.t, 1e-5f);
                }
            }
        }
        #undef NEXT_U32
        #undef RAND_F
    }

    UT_CASE("touching faces right on cell boundaries (ULP edge)");
    {
        ame_geo_reset();
        /* World spans [0, 100] with 16/8 cells; place boxes so faces sit
         * right on fractional cell boundaries and query exact touching faces. */
        ame_aabb anchor_lo = { .c = { 0.0f }, .h = { 1.0f } };
        ame_aabb anchor_hi = { .c = { 0.0f }, .h = { 1.0f } };
        for (int k = 0; k < AME_DIM; k++) {
            anchor_lo.c[k] = 1.0f;
            anchor_hi.c[k] = 99.0f;
        }
        ame_geo_add_aabb(anchor_lo, 1);
        ame_geo_add_aabb(anchor_hi, 1);

        int grid_n = (AME_DIM == 3) ? 8 : 16;
        float span = 100.0f + 1e-3f;
        float cell = span / (float)grid_n;
        for (int step = 1; step < grid_n; step++) {
            float seam = (float)step * cell;
            ame_aabb left = {0};
            for (int k = 0; k < AME_DIM; k++) {
                left.c[k] = (k == 0) ? seam - 0.5f : 50.0f;
                left.h[k] = 0.5f;
            }
            int idx = ame_geo_add_aabb(left, 1);
            ame_geo_rebuild_broadphase();

            ame_aabb q = left;
            q.c[0] = seam + 0.5f; /* touches left.c[0] + left.h[0] == seam */
            int hits[AME_GEO_MAX_HITS];
            int n = ame_geo_overlap_world(q, hits, AME_GEO_MAX_HITS);
            bool found = false;
            for (int i = 0; i < n; i++)
                if (hits[i] == idx) found = true;
            UT_ASSERTF(found, "touching face at step=%d seam=%.7f missed", step, seam);
            ame_geo_reset();
            ame_geo_add_aabb(anchor_lo, 1);
            ame_geo_add_aabb(anchor_hi, 1);
        }
    }
    return 0;
}

/* A world LARGER than the compile-time default, checked against brute force.
 * The point is not "8000 shapes fit" (an array that grew would pass that) but
 * that the broadphase still prunes correctly at the new size: a bitset stride
 * left at the old word count, or a room count that did not follow the grid,
 * silently returns the WRONG candidates - and the existing #32 case would not
 * notice because it only ever builds small worlds. */
static int t_big_world(void) {
    UT_CASE("a world past the default size keeps the #32 guarantees");
    {
        const int N = 4000;              /* far past AME_GEO_MAX_STATIC */
        UT_ASSERTF(ame_geo_init(N), "ame_geo_init(%d) failed: %s", N,
                   ame_last_error());
        UT_ASSERTF(ame_geo_capacity() == N, "capacity reads %d, not %d",
                   ame_geo_capacity(), N);

        /* a deterministic lattice: every shape distinct, none overlapping
         * exactly, so an exact-count oracle is meaningful */
        int added = 0;
        for (int i = 0; i < N; i++) {
            ame_aabb b;
            memset(&b, 0, sizeof b);
            float x = (float)(i % 64) * 1.5f;
            float y = (float)((i / 64) % 64) * 1.5f;
            b.c[0] = x; b.h[0] = 0.4f;
            b.c[1] = y; b.h[1] = 0.4f;
#if AME_DIM == 3
            b.c[2] = (float)(i / 4096) * 1.5f; b.h[2] = 0.4f;
#endif
            if (ame_geo_add_aabb(b, AME_GEO_FLAG_SOLID) >= 0)
                added++;
        }
        fprintf(stderr, "\n  big world: %d of %d shapes added\n", added, N);
        UT_ASSERTF(added == N, "%d of %d shapes fit a %d-sized world", added, N,
                   ame_geo_capacity());
        ame_geo_rebuild_broadphase();

        /* ORACLE: a query box around one lattice cell must return exactly the
         * shapes whose AABBs overlap it, compared against a brute-force scan.
         * Run it at several positions so different cells (and therefore
         * different bitset words) are exercised. */
        for (int probe = 0; probe < 6; probe++) {
            int i = (probe * 617) % N;
            ame_aabb q;
            memset(&q, 0, sizeof q);
            float x = (float)(i % 64) * 1.5f;
            float y = (float)((i / 64) % 64) * 1.5f;
            q.c[0] = x; q.h[0] = 0.9f;
            q.c[1] = y; q.h[1] = 0.9f;
#if AME_DIM == 3
            q.c[2] = (float)(i / 4096) * 1.5f; q.h[2] = 0.9f;
#endif
            int got[AME_GEO_MAX_HITS];
            int n = ame_geo_overlap_world(q, got, AME_GEO_MAX_HITS);
            /* brute force over the same shapes, recomputed here */
            int want = 0;
            for (int k = 0; k < N; k++) {
                ame_aabb b;
                memset(&b, 0, sizeof b);
                b.c[0] = (float)(k % 64) * 1.5f; b.h[0] = 0.4f;
                b.c[1] = (float)((k / 64) % 64) * 1.5f; b.h[1] = 0.4f;
#if AME_DIM == 3
                b.c[2] = (float)(k / 4096) * 1.5f; b.h[2] = 0.4f;
#endif
                if (ame_geo_aabb_overlap(q, b))
                    want++;
            }
            UT_ASSERTF(n == want,
                       "probe %d: broadphase returned %d overlaps, brute force "
                       "finds %d (a %.0f box at %g,%g) - the bitset stride or "
                       "word count did not follow the world size",
                       probe, n, want, (double)q.h[0],
                       (double)q.c[0], (double)q.c[1]);
            /* every returned index must be a real overlap, sorted-free check */
            for (int k = 0; k < n; k++)
                UT_ASSERTF(got[k] >= 0 && got[k] < N,
                           "probe %d returned index %d outside 0..%d", probe,
                           got[k], N - 1);
        }

        /* a ray across the whole world still hits something plausible */
        ame_ray r;
        memset(&r, 0, sizeof r);
        r.o[0] = -5.0f;
        r.d[0] = 1.0f;
        r.tmax = 200.0f;
        ame_hit h;
        UT_ASSERTF(ame_geo_raycast(r, &h), "a ray across a %d-shape world "
                   "hit nothing", N);

        /* shrinking back to the default must restore the inline world */
        UT_ASSERTF(ame_geo_init(0), "ame_geo_init(0) failed");
        UT_ASSERTF(ame_geo_capacity() == AME_GEO_MAX_STATIC,
                   "init(0) must mean the default (%d), reads %d",
                   AME_GEO_MAX_STATIC, ame_geo_capacity());
        int fit = 0;
        for (int i = 0; i < 2048; i++) {
            ame_aabb b;
            memset(&b, 0, sizeof b);
            b.c[0] = (float)i * 3.0f;
            b.h[0] = 0.4f;
            b.h[1] = 0.4f;
#if AME_DIM == 3
            b.h[2] = 0.4f;
#endif
            if (ame_geo_add_aabb(b, 0) >= 0)
                fit++;
        }
        UT_ASSERTF(fit == AME_GEO_MAX_STATIC,
                   "after shrinking, the default cap must bind again (got %d)",
                   fit);

        /* refusals leave the world alone */
        ame_clear_error();
        UT_ASSERTF(!ame_geo_init(-3), "a negative size must be refused");
        UT_ASSERTF(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT,
                   "and refused for the right reason");
        ame_clear_error();
        UT_ASSERTF(!ame_geo_init(100000000),
                   "100M shapes must be refused, not attempted");
        UT_ASSERTF(ame_geo_capacity() == AME_GEO_MAX_STATIC,
                   "a refused init must leave the world untouched");
        ame_geo_shutdown();
    }
    return 0;
}

/* THE SMALL-REQUEST BUG (regression guard): ame_geo_init(n) for n <= the
 * default used to keep the inline arrays but report AME_GEO_MAX_STATIC, so
 * init(10) silently gave a 1024-shape world and ame_geo_capacity() described
 * a world that was not in force. A caller sizing its world DOWN - to prove an
 * overflow path, or to keep a level's budget tight - got a world 100x bigger
 * than it asked for, and the refusal at capacity never fired. */
static int t_small_world_request(void) {
    UT_CASE("ame_geo_init(n) honours n even when n is below the default");
    {
        const int SMALL = 10;
        UT_ASSERT(ame_geo_init(SMALL));
        UT_ASSERTF(ame_geo_capacity() == SMALL,
                   "init(%d) must be the capacity in force, got %d", SMALL,
                   ame_geo_capacity());

        /* add exactly SMALL shapes, then the next one must be refused */
        for (int i = 0; i < SMALL; i++)
            UT_ASSERT(ame_geo_add_aabb(box_at((float)i, 0, 0, 0.4f),
                                       AME_GEO_FLAG_SOLID) == i);
        UT_ASSERTF(ame_geo_add_aabb(box_at(99, 0, 0, 0.4f),
                                    AME_GEO_FLAG_SOLID) == -1,
                   "the %dth shape must be refused, not stored", SMALL + 1);
        ame_geo_rebuild_broadphase();
        {
            int hits[AME_GEO_MAX_HITS];
            ame_aabb all = box_at(0, 0, 0, 1e4f);
            UT_ASSERT(ame_geo_overlap_world(all, hits, AME_GEO_MAX_HITS)
                      == SMALL);
        }

        /* n == default is explicit, and 0 means the default */
        UT_ASSERT(ame_geo_init(AME_GEO_MAX_STATIC));
        UT_ASSERT(ame_geo_capacity() == AME_GEO_MAX_STATIC);
        UT_ASSERT(ame_geo_init(0));
        UT_ASSERT(ame_geo_capacity() == AME_GEO_MAX_STATIC);

        /* a refused init leaves the size alone */
        UT_ASSERT(ame_geo_init(SMALL));
        UT_ASSERT(!ame_geo_init(-1));
        UT_ASSERT(ame_geo_capacity() == SMALL);
        ame_geo_shutdown();
        /* after shutdown: the documented default, not 0 */
        UT_ASSERT(ame_geo_capacity() == AME_GEO_MAX_STATIC);
    }
    return 0;
}

/* a mesh proxy set that does not fit must be REFUSED, leaving the world
 * exactly as it was. The old loop stopped at capacity and returned the smaller
 * count, so "added=37" for a 64-cell mesh looked like a mesh that occupied 37
 * cells - and the missing proxies are collision you walk straight through. */
static int t_mesh_proxy_refusal(void) {
    UT_CASE("mesh proxies: too big for the world is refused, not truncated");
    {
        /* 4x4 cells in 2D, each occupied by one distinct vertex spread over a
         * box, so the proxy count is deterministic */
        enum { SIDE = 4, CELLS = SIDE * SIDE };
        float v[CELLS * AME_DIM];
        for (int k = 0; k < CELLS; k++) {
            for (int i = 0; i < AME_DIM; i++)
                v[k * AME_DIM + i] = (float)((k + 1) * 10 + i) * 0.5f;
        }

        /* (a) MEASURE the proxy count in a world with room to spare. The
         * exact number depends on how the grid buckets the vertices, which is
         * not what this test is about - the contract is below. */
        UT_ASSERT(ame_geo_init(4096));
        int need = ame_geo_add_mesh_proxies(v, CELLS, AME_DIM * sizeof(float),
                                            SIDE);
        UT_ASSERTF(need > 1, "the fixture must occupy more than one cell "
                             "(got %d)", need);

        /* (b) a world with room for all but one refuses the WHOLE set and
         * adds nothing - no partial proxy field */
        UT_ASSERT(ame_geo_init(need - 1)); /* also clears it */
        int added = ame_geo_add_mesh_proxies(v, CELLS, AME_DIM * sizeof(float),
                                             SIDE);
        UT_ASSERTF(added == 0,
                   "a mesh that does not fit must add NOTHING, added %d",
                   added);
        /* nothing was added: a follow-up query sees an empty world */
        {
            int hits[AME_GEO_MAX_HITS];
            ame_aabb all = box_at(0, 0, 0, 1e4f);
            ame_geo_rebuild_broadphase();
            UT_ASSERT(ame_geo_overlap_world(all, hits, AME_GEO_MAX_HITS) == 0);
        }
        UT_ASSERT(ame_last_error_code() == AME_ERR_OUT_OF_MEMORY);
        /* the diagnostic must say how much room to make */
        UT_ASSERT(strstr(ame_last_error_detail(), "ame_geo_init") != NULL);

        /* (c) the same mesh STILL fits once the world is big enough - the
         * refusal left no half-state behind, and the count is identical */
        UT_ASSERT(ame_geo_init(need));
        UT_ASSERT(ame_geo_add_mesh_proxies(v, CELLS, AME_DIM * sizeof(float),
                                           SIDE) == need);
        /* and EXACTLY at the limit, a second identical mesh cannot fit */
        UT_ASSERT(ame_geo_add_mesh_proxies(v, CELLS, AME_DIM * sizeof(float),
                                           SIDE) == 0);
        ame_geo_shutdown();
    }
#if AME_DIM == 2
    UT_CASE("mesh proxies (2D): grid splits Y as well as X (issue #76)");
    {
        /* 4 corners of a 10x10 square with cells_per_axis = 4 must produce 4
         * distinct cell proxies (not 2 vertical strips spanning y=[0,10]), and
         * the empty center at (5,5) must NOT overlap any proxy. */
        const float corners[4][2] = {
            { 0.0f, 0.0f },
            { 10.0f, 0.0f },
            { 0.0f, 10.0f },
            { 10.0f, 10.0f },
        };
        UT_ASSERT(ame_geo_init(64));
        int added = ame_geo_add_mesh_proxies(&corners[0][0], 4, sizeof corners[0], 4);
        UT_ASSERTF(added == 4, "expected 4 corner proxies, got %d", added);
        ame_geo_rebuild_broadphase();

        int hits[8];
        ame_aabb center = { .c = { 5.0f, 5.0f }, .h = { 1.0f, 1.0f } };
        int n = ame_geo_overlap_world(center, hits, 8);
        UT_ASSERTF(n == 0, "empty center overlapped %d proxy(ies)", n);
        ame_geo_shutdown();
    }
#endif
    return 0;
}

/* the hit buffer belongs to the CALLER: the return is the TOTAL found, not
 * the number stored. The old signature was int out[AME_GEO_MAX_HITS] and
 * returned min(total, 64) - so a buffer that was too small looked exactly like
 * a world with 64 overlaps. Anything acting on that (occlusion, hazard
 * damage, "which traps am I standing on") silently under-sees. */
static int t_hit_buffer(void) {
    UT_CASE("hit buffer: the return is the TOTAL, not what fit");
    {
        const int N = 10;
        UT_ASSERT(ame_geo_init(256));
        for (int i = 0; i < N; i++)
            UT_ASSERT(ame_geo_add_aabb(box_at(0.1f * (float)i, 0, 0, 0.5f),
                                       AME_GEO_FLAG_SOLID) == i);
        ame_geo_rebuild_broadphase();

        ame_aabb q = box_at(0.5f, 0, 0, 20.0f);

        /* a buffer that holds everything reports everything */
        int all[AME_GEO_MAX_HITS];
        int n_all = ame_geo_overlap_world(q, all, AME_GEO_MAX_HITS);
        UT_ASSERTF(n_all == N, "expected %d overlaps, got %d", N, n_all);

        /* a SMALLER buffer still reports all N, and fills exactly `max` */
        int small[3] = { -1, -1, -1 };
        int n_small = ame_geo_overlap_world(q, small, 3);
        UT_ASSERTF(n_small == N,
                   "a 3-slot buffer must still report the total %d, got %d",
                   N, n_small);
        /* the kept prefix is the same deterministic ascending order */
        UT_ASSERT(small[0] == all[0] && small[1] == all[1] &&
                  small[2] == all[2]);

        /* one slot */
        int one[1] = { -1 };
        UT_ASSERT(ame_geo_overlap_world(q, one, 1) == N);
        UT_ASSERT(one[0] == all[0]);

        /* max 0 / negative / NULL: refused, reports nothing, writes nothing */
        int guard[2] = { -7, -7 };
        UT_ASSERT(ame_geo_overlap_world(q, guard, 0) == 0);
        UT_ASSERT(ame_geo_overlap_world(q, guard, -5) == 0);
        UT_ASSERT(ame_geo_overlap_world(q, NULL, 4) == 0);
        UT_ASSERT(guard[0] == -7 && guard[1] == -7);
    }

    UT_CASE("hit buffer: a small buffer in a world past the default size");
    {
        /* the two caps compose: a big world whose overlap set is bigger than
         * AME_GEO_MAX_HITS must still be counted exactly through a small
         * buffer. This is the case the old fixed 64-entry array could not
         * express at all. */
        const int N = 3000;
        UT_ASSERT(ame_geo_init(4096));
        for (int i = 0; i < N; i++)
            UT_ASSERT(ame_geo_add_aabb(
                          box_at((float)(i % 100) * 0.05f,
                                 (float)(i / 100) * 0.05f, 0, 0.02f),
                          AME_GEO_FLAG_SOLID) == i);
        ame_geo_rebuild_broadphase();

        ame_aabb q = box_at(2.4f, 15.0f, 0, 400.0f);
        int small[AME_GEO_MAX_HITS];
        int n = ame_geo_overlap_world(q, small, AME_GEO_MAX_HITS);
        UT_ASSERTF(n == N, "big world: expected %d, got %d", N, n);

        /* and the same query with a buffer that fits agrees exactly */
        int *fit = (int *)malloc(sizeof *fit * (size_t)n);
        UT_ASSERT(fit != NULL);
        if (fit) {
            int n2 = ame_geo_overlap_world(q, fit, n);
            UT_ASSERT(n2 == n);
            bool same = true;
            for (int i = 0; i < AME_GEO_MAX_HITS; i++)
                if (fit[i] != small[i]) same = false;
            UT_ASSERTF(same, "a fitting buffer must agree with the prefix");
            free(fit);
        }
        ame_geo_shutdown();
    }
    UT_CASE("raycast with FLT_MAX and huge overlap box clamp cleanly (#141)");
    {
        ame_geo_init(0);
        ame_aabb b = {0};
        for (int i = 0; i < AME_DIM; i++) { b.c[i] = 0.0f; b.h[i] = 1.0f; }
        int sid = ame_geo_add_aabb(b, 1);
        UT_ASSERT(sid == 0);
        ame_geo_rebuild_broadphase();

        ame_ray r = {0};
        r.o[0] = -100.0f;
        r.d[0] = 1.0f;
        r.tmax = FLT_MAX;
        ame_hit h;
        UT_ASSERTF(ame_geo_raycast(r, &h) && h.shape == 0 && fabsf(h.t - 99.0f) < 1e-3f,
                   "raycast with tmax=FLT_MAX must clamp to world bounds (ok=%d t=%f)",
                   ame_geo_raycast(r, &h), h.t);

        ame_aabb big = {0};
        big.c[0] = -5e29f; big.h[0] = 6e29f;
        for (int i = 1; i < AME_DIM; i++) { big.c[i] = 0.0f; big.h[i] = 1.0f; }
        int idx[4];
        UT_ASSERT(ame_geo_overlap_world(big, idx, 4) == 1 && idx[0] == 0);
        ame_geo_shutdown();
    }
    return 0;
}

/* per-shape capsule queries: the S17 controller's sweep + contact pair */
static int t_shape_capsule(void) {
    UT_CASE("per-shape capsule: exact overlap + contact normal/depth");
    UT_ASSERT(ame_geo_init(8));
    ame_aabb box;
    ame_sphere sph;
    for (int i = 0; i < AME_DIM; i++) {
        box.c[i] = 0.0f;
        box.h[i] = 1.0f;
        sph.c[i] = 0.0f;
    }
    sph.c[0] = 4.0f;
    sph.r = 1.0f;
    int ib = ame_geo_add_aabb(box, AME_GEO_FLAG_SOLID);
    int is = ame_geo_add_sphere(sph, AME_GEO_FLAG_SOLID);
    UT_ASSERT(ib >= 0 && is >= 0);
    ame_geo_rebuild_broadphase();

    /* above the box, touching its top face (y=1): n = up, depth = r-1 */
    ame_capsule c;
    memset(&c, 0, sizeof c);
    for (int i = 0; i < AME_DIM; i++) {
        c.seg.a[i] = 0.0f;
        c.seg.b[i] = 0.0f;
    }
    c.seg.a[1] = 2.0f;
    c.seg.b[1] = 3.0f;
    c.r = 1.02f;
    float n[AME_DIM], depth;
    UT_ASSERT(ame_geo_shape_capsule(ib, c));
    UT_ASSERT(ame_geo_shape_capsule_contact(ib, c, n, &depth));
    UT_ASSERT_NEAR(depth, 0.02f, 1e-4f);
    UT_ASSERT_NEAR(n[1], 1.0f, 1e-5f);
    UT_ASSERT_NEAR(n[0], 0.0f, 1e-5f);
    /* lifted clear: no overlap, no contact */
    c.seg.a[1] = 2.5f;
    c.seg.b[1] = 3.5f;
    UT_ASSERT(!ame_geo_shape_capsule(ib, c));
    UT_ASSERT(!ame_geo_shape_capsule_contact(ib, c, n, &depth));

    /* beside the box: n = +x */
    memset(&c, 0, sizeof c);
    c.seg.a[0] = 2.0f;
    c.seg.b[0] = 2.0f;
    c.seg.a[1] = 0.0f;
    c.seg.b[1] = 1.0f;
    c.r = 1.05f;
    UT_ASSERT(ame_geo_shape_capsule_contact(ib, c, n, &depth));
    UT_ASSERT_NEAR(depth, 0.05f, 1e-4f);
    UT_ASSERT_NEAR(n[0], 1.0f, 1e-5f);

    /* on the sphere: the radial normal IS the surface normal */
    memset(&c, 0, sizeof c);
    c.seg.a[0] = 4.0f;
    c.seg.b[0] = 4.0f;
    c.seg.a[1] = 2.0f;
    c.seg.b[1] = 3.0f;
    c.r = 1.02f;
    UT_ASSERT(ame_geo_shape_capsule(is, c));
    UT_ASSERT(ame_geo_shape_capsule_contact(is, c, n, &depth));
    UT_ASSERT_NEAR(depth, 0.02f, 1e-4f);
    UT_ASSERT_NEAR(n[1], 1.0f, 1e-5f);

    /* inside the box (bad spawn): least-penetration axis recovery */
    memset(&c, 0, sizeof c);
    c.seg.a[1] = 0.0f;
    c.seg.b[1] = 0.5f;
    c.r = 0.1f;
    UT_ASSERT(ame_geo_shape_capsule_contact(ib, c, n, &depth));
    UT_ASSERT(depth > 1.0f); /* r + the box half-extent */
    float nsum = 0.0f;
    for (int i = 0; i < AME_DIM; i++)
        nsum += fabsf(n[i]);
    UT_ASSERT_NEAR(nsum, 1.0f, 1e-5f); /* unit, one axis */

    /* flags + out-of-range are quiet */
    UT_ASSERT(ame_geo_shape_flags(ib) == AME_GEO_FLAG_SOLID);
    UT_ASSERT(ame_geo_shape_flags(-1) == 0);
    UT_ASSERT(ame_geo_shape_flags(99) == 0);
    UT_ASSERT(!ame_geo_shape_capsule(-1, c));
    UT_ASSERT(!ame_geo_shape_capsule_contact(99, c, n, &depth));
    ame_geo_shutdown();
    UT_OK();
    return 0;
}

int main(void) {
    printf("=== test_geometry (%dD) ===\n", AME_DIM);
    if (t_prims()) return 1;
    if (t_ray())  return 1;
#if AME_DIM == 2
    if (t_seg2d()) return 1;
#endif
    if (t_world()) return 1;
    if (t_shape_capsule()) return 1;
    if (t_audit()) return 1;
    if (t_world2()) return 1;
    if (t_big_world()) return 1;
    if (t_small_world_request()) return 1;
    if (t_mesh_proxy_refusal()) return 1;
    if (t_hit_buffer()) return 1;
    UT_CASE("mesh proxies reject non-finite vertices (#203)");
    {
        UT_ASSERT(ame_geo_init(16));
        float bad_verts[2][AME_DIM];
        memset(bad_verts, 0, sizeof bad_verts);
        bad_verts[1][0] = NAN;
        ame_clear_error();
        UT_ASSERT(ame_geo_add_mesh_proxies(&bad_verts[0][0], 2,
                                           sizeof bad_verts[0], 4) == 0);
        UT_ASSERT(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT);
        bad_verts[1][0] = INFINITY;
        ame_clear_error();
        UT_ASSERT(ame_geo_add_mesh_proxies(&bad_verts[0][0], 2,
                                           sizeof bad_verts[0], 4) == 0);
        UT_ASSERT(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT);
        ame_geo_shutdown();
    }
    return ut_done("test_geometry");
}
