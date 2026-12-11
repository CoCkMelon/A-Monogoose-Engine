/* tests — kinematic character controller (kinematic.h, S17 / WP5), built
 * per-dimension by CMake: test_kinematic_2d (AME_2D) and test_kinematic_3d
 * (AME_3D). The worlds here ARE the greybox level: floor slab, wall, step,
 * ledge, overhang, and a sphere for inclined contacts (a sphere's radial
 * normal is the true surface normal; baked ramps arrive as OBB/triangle
 * proxies in WP6 and present the same normal shape).
 *
 * Pinned per the WP: slope, step, wall slide, fall, ceiling, determinism. */
#include "utest.h"
#include <math.h>
#include <string.h>
#include <ame/ame.h>
#include <ame/geometry.h>
#include <ame/kinematic.h>

/* the standard test actor: r=0.5, h=1.8, step 0.5, slopes <= 40 deg */
static ame_kin_desc kdesc(void) {
    ame_kin_desc d;
    memset(&d, 0, sizeof d);
    d.radius = 0.5f;
    d.height = 1.8f;
    d.step_height = 0.5f;
    d.slope_deg = 40.0f;
    d.gravity = 20.0f;
    d.max_fall = 40.0f;
    d.skin = 0.01f;
    return d;
}

/* a big floor slab with its top at y = top */
static int add_floor(float top, float half_x, float half_z) {
    ame_aabb b;
    for (int i = 0; i < AME_DIM; i++) {
        b.c[i] = 0.0f;
        b.h[i] = half_x;
    }
    b.c[1] = top - 1.0f;
    b.h[1] = 1.0f;
#if AME_DIM == 3
    b.h[2] = half_z;
#else
    (void)half_z;
#endif
    UT_ASSERT(ame_geo_add_aabb(b, AME_GEO_FLAG_SOLID) >= 0);
    return 0;
}

/* a box of half-extents hx, hy(, hz) centred at (cx, cy(, cz)) */
static int add_box(float cx, float cy, float hx, float hy, float hz) {
    ame_aabb b;
    for (int i = 0; i < AME_DIM; i++) {
        b.c[i] = 0.0f;
        b.h[i] = hx;
    }
    b.c[0] = cx;
    b.c[1] = cy;
    b.h[1] = hy;
#if AME_DIM == 3
    b.c[2] = 0.0f;
    b.h[2] = hz;
#else
    (void)hz;
#endif
    UT_ASSERT(ame_geo_add_aabb(b, AME_GEO_FLAG_SOLID) >= 0);
    return 0;
}

static void set_wish(float w[AME_DIM], float vx, float vz) {
    memset(w, 0, sizeof(float) * AME_DIM);
    w[0] = vx;
#if AME_DIM == 3
    w[2] = vz;
#else
    (void)vz;
#endif
}

static const float DT = 1.0f / 60.0f;

/* --- fall: gravity, LANDED, rest on the floor ---------------------------- */
static int k_fall_land(void) {
    UT_CASE("fall under gravity, land, rest on the floor");
    UT_ASSERT(ame_geo_init(16));
    if (add_floor(0.0f, 50.0f, 50.0f)) return 1;
    ame_geo_rebuild_broadphase();
    ame_kin_desc d = kdesc();
    float spawn[AME_DIM];
    memset(spawn, 0, sizeof spawn);
    spawn[1] = 2.0f;
    ame_kin k;
    UT_ASSERT(ame_kin_make(&k, &d, spawn) == AME_ERR_OK);
    float w[AME_DIM];
    set_wish(w, 0.0f, 0.0f);
    bool landed = false;
    for (int i = 0; i < 300; i++) {
        unsigned f = ame_kin_step(&k, &d, w, 0.0f, DT);
        if (f & AME_KIN_LANDED)
            landed = true;
        UT_ASSERT(k.pos[1] > -0.1f); /* never through the floor */
    }
    UT_ASSERT(landed);
    UT_ASSERT(k.grounded && k.walkable);
    UT_ASSERT_NEAR(k.pos[1], 0.0f, 0.05f);
    ame_geo_shutdown();
    UT_OK();
    return 0;
}

/* --- wall: horizontal motion blocked, slide keeps the tangential part ---- */
static int k_wall_slide(void) {
    UT_CASE("wall slide: blocked normal, tangential motion kept");
    UT_ASSERT(ame_geo_init(16));
    if (add_floor(0.0f, 50.0f, 50.0f)) return 1;
    /* wall face at x = 1.5, tall and deep */
    if (add_box(2.0f, 1.0f, 0.5f, 1.0f, 5.0f)) return 1;
    ame_geo_rebuild_broadphase();
    ame_kin_desc d = kdesc();
    float spawn[AME_DIM];
    memset(spawn, 0, sizeof spawn);
    ame_kin k;
    UT_ASSERT(ame_kin_make(&k, &d, spawn) == AME_ERR_OK);
    float w[AME_DIM];
    set_wish(w, 2.0f, 1.0f); /* diagonal: into the wall, along it */
    bool wall = false;
    for (int i = 0; i < 120; i++) {
        unsigned f = ame_kin_step(&k, &d, w, 0.0f, DT);
        if (f & AME_KIN_WALL)
            wall = true;
    }
    UT_ASSERT(wall);
    UT_ASSERT(k.pos[0] <= 1.5f - d.radius + 0.02f); /* stopped at the wall */
    UT_ASSERT(k.pos[0] >= 1.5f - d.radius - 0.10f); /* and right at it */
    UT_ASSERT(k.grounded);
#if AME_DIM == 3
    UT_ASSERT(k.pos[2] > 1.0f); /* slid ~2 m along the wall in 2 s */
#endif
    ame_geo_shutdown();
    UT_OK();
    return 0;
}

/* --- step-up: a climbable step is climbed; a tall one is not ------------- */
static int k_step(void) {
    UT_CASE("step-up: climbs 0.4 with step_height 0.5");
    UT_ASSERT(ame_geo_init(16));
    if (add_floor(0.0f, 50.0f, 50.0f)) return 1;
    if (add_box(5.0f, 0.2f, 3.0f, 0.2f, 5.0f)) return 1; /* top at 0.4, x in [2, 8] */
    ame_geo_rebuild_broadphase();
    ame_kin_desc d = kdesc();
    float spawn[AME_DIM];
    memset(spawn, 0, sizeof spawn);
    ame_kin k;
    UT_ASSERT(ame_kin_make(&k, &d, spawn) == AME_ERR_OK);
    float w[AME_DIM];
    set_wish(w, 2.0f, 0.0f);
    bool stepped = false;
    for (int i = 0; i < 100; i++) {
        unsigned f = ame_kin_step(&k, &d, w, 0.0f, DT);
        if (f & AME_KIN_STEPPED)
            stepped = true;
    }
    UT_ASSERT(stepped);
    UT_ASSERT(k.pos[0] > 2.5f);
    UT_ASSERT(k.grounded && k.walkable);
    UT_ASSERT_NEAR(k.pos[1], 0.4f, 0.05f);
    ame_geo_shutdown();

    UT_CASE("step-too-high: 0.8 > step_height is a wall, not a step");
    UT_ASSERT(ame_geo_init(16));
    if (add_floor(0.0f, 50.0f, 50.0f)) return 1;
    if (add_box(5.0f, 0.4f, 3.0f, 0.4f, 5.0f)) return 1; /* top at 0.8 */
    ame_geo_rebuild_broadphase();
    UT_ASSERT(ame_kin_make(&k, &d, spawn) == AME_ERR_OK);
    bool wall = false, climbed = false;
    for (int i = 0; i < 100; i++) {
        unsigned f = ame_kin_step(&k, &d, w, 0.0f, DT);
        if (f & AME_KIN_WALL)
            wall = true;
        if (k.pos[1] > 0.2f)
            climbed = true;
    }
    UT_ASSERT(wall);
    UT_ASSERT(!climbed);
    UT_ASSERT(k.pos[0] <= 2.0f - d.radius + 0.02f);
    ame_geo_shutdown();
    UT_OK();
    return 0;
}

/* --- slopes: the sphere gives the TRUE inclined normal ------------------- */
static int k_slope_walk(void) {
    UT_CASE("walkable slope: conformed, grounded, climbs to the top");
    UT_ASSERT(ame_geo_init(16));
    /* sphere r=5 centred (0,-5): top at y=0, gentle incline. A capsule of
     * radius r RESTS at cy - r + sqrt((R+r)^2 - x^2) - the hemisphere rides
     * the curve, so that (not the raw surface) is the expected height. */
    ame_sphere sp;
    memset(&sp, 0, sizeof sp);
    sp.c[0] = 0.0f;
    sp.c[1] = -5.0f;
    sp.r = 5.0f;
    UT_ASSERT(ame_geo_add_sphere(sp, AME_GEO_FLAG_SOLID) >= 0);
    ame_geo_rebuild_broadphase();
    ame_kin_desc d = kdesc();
    float spawn[AME_DIM];
    memset(spawn, 0, sizeof spawn);
    spawn[0] = -2.0f;
    spawn[1] = -5.5f + sqrtf(30.25f - 4.0f) + 0.02f; /* rest height + 0.02 */
    ame_kin k;
    UT_ASSERT(ame_kin_make(&k, &d, spawn) == AME_ERR_OK);
    float w[AME_DIM];
    set_wish(w, 1.5f, 0.0f);
    int grounded_steps = 0;
    float max_y = spawn[1];
    for (int i = 0; i < 200; i++) {
        (void)ame_kin_step(&k, &d, w, 0.0f, DT);
        if (k.grounded && k.walkable)
            grounded_steps++;
        if (k.pos[1] > max_y)
            max_y = k.pos[1];
        /* conforms to the sphere: the feet track the rest curve */
        float rest = -5.5f + sqrtf(30.25f - k.pos[0] * k.pos[0]);
        UT_ASSERT_NEAR(k.pos[1], rest, 0.03f);
    }
    UT_ASSERT(grounded_steps > 190);
    UT_ASSERT(k.pos[0] > -1.0f);          /* climbed toward the top */
    UT_ASSERT(max_y > spawn[1] + 0.25f);  /* rose ~0.35 to the top */
    ame_geo_shutdown();
    UT_OK();
    return 0;
}

static int k_slope_slide(void) {
    UT_CASE("unwalkable slope: no wish control, slides downhill");
    UT_ASSERT(ame_geo_init(16));
    /* sphere r=1 centred (0,-1): near x=0.85 the normal is ~58 deg */
    ame_sphere sp;
    memset(&sp, 0, sizeof sp);
    sp.c[1] = -1.0f;
    sp.r = 1.0f;
    UT_ASSERT(ame_geo_add_sphere(sp, AME_GEO_FLAG_SOLID) >= 0);
    ame_geo_rebuild_broadphase();
    ame_kin_desc d = kdesc();
    float spawn[AME_DIM];
    memset(spawn, 0, sizeof spawn);
    /* the CAPSULE rests at distance R+r: at x=1.1 the contact normal is
     * ~47 deg - past the 40 deg limit, so this slope is unwalkable */
    spawn[0] = 1.1f;
    spawn[1] = -1.5f + sqrtf(2.25f - 1.21f) + 0.02f;
    ame_kin k;
    UT_ASSERT(ame_kin_make(&k, &d, spawn) == AME_ERR_OK);
    float w[AME_DIM];
    set_wish(w, 0.0f, 0.0f);
    bool slid = false;
    float x0 = k.pos[0];
    for (int i = 0; i < 120; i++) {
        unsigned f = ame_kin_step(&k, &d, w, 0.0f, DT);
        if (f & AME_KIN_SLID)
            slid = true;
    }
    UT_ASSERT(slid);
    UT_ASSERT(k.pos[0] > x0 + 0.1f); /* slid downhill (away from the top) */
    ame_geo_shutdown();
    UT_OK();
    return 0;
}

/* --- ledge: walking off is LEFT, then a fall, then LANDED ---------------- */
static int k_ledge_fall(void) {
    UT_CASE("ledge: LEFT on the way off, LANDED below");
    UT_ASSERT(ame_geo_init(16));
    if (add_floor(0.0f, 50.0f, 50.0f)) return 1;
    if (add_box(-3.0f, 1.0f, 3.0f, 1.0f, 5.0f)) return 1; /* high slab top y=2, ends x=0 */
    ame_geo_rebuild_broadphase();
    ame_kin_desc d = kdesc();
    float spawn[AME_DIM];
    memset(spawn, 0, sizeof spawn);
    spawn[0] = -1.0f;
    spawn[1] = 2.0f;
    ame_kin k;
    UT_ASSERT(ame_kin_make(&k, &d, spawn) == AME_ERR_OK);
    float w[AME_DIM];
    set_wish(w, 1.5f, 0.0f);
    bool left = false, landed = false;
    for (int i = 0; i < 300; i++) {
        unsigned f = ame_kin_step(&k, &d, w, 0.0f, DT);
        if (f & AME_KIN_LEFT)
            left = true;
        if (f & AME_KIN_LANDED)
            landed = true;
    }
    UT_ASSERT(left);
    UT_ASSERT(landed);
    UT_ASSERT(k.grounded);
    UT_ASSERT_NEAR(k.pos[1], 0.0f, 0.05f);
    ame_geo_shutdown();
    UT_OK();
    return 0;
}

/* --- ceiling: a jump under a low overhang is CEILING, then back down ----- */
static int k_ceiling(void) {
    UT_CASE("ceiling: the jump bumps, vel_y dies, the actor lands again");
    UT_ASSERT(ame_geo_init(16));
    if (add_floor(0.0f, 50.0f, 50.0f)) return 1;
    if (add_box(0.0f, 2.7f, 2.0f, 0.5f, 2.0f)) return 1; /* overhang bottom at 2.2 */
    ame_geo_rebuild_broadphase();
    ame_kin_desc d = kdesc();
    float spawn[AME_DIM];
    memset(spawn, 0, sizeof spawn);
    ame_kin k;
    UT_ASSERT(ame_kin_make(&k, &d, spawn) == AME_ERR_OK);
    float w[AME_DIM];
    set_wish(w, 0.0f, 0.0f);
    bool ceiling = false, after_ceiling_airborne_vel = false;
    for (int i = 0; i < 300; i++) {
        unsigned f = ame_kin_step(&k, &d, w, i == 2 ? 9.0f : 0.0f, DT);
        if (f & AME_KIN_CEILING) {
            ceiling = true;
            if (k.vel[1] <= 0.0f)
                after_ceiling_airborne_vel = true;
        }
    }
    UT_ASSERT(ceiling);
    UT_ASSERT(after_ceiling_airborne_vel);
    UT_ASSERT(k.grounded);
    UT_ASSERT_NEAR(k.pos[1], 0.0f, 0.05f);
    ame_geo_shutdown();
    UT_OK();
    return 0;
}

/* --- determinism: the same inputs give the same trajectory --------------- */
static unsigned run_script(ame_kin *k, const ame_kin_desc *d,
                           unsigned *flags_or) {
    unsigned acc = 0;
    unsigned s = 0x12345678u;
    for (int i = 0; i < 600; i++) {
        s = s * 1664525u + 1013904223u;
        float vx = ((float)((s >> 16) & 255) / 255.0f) * 4.0f - 2.0f;
        float vz = ((float)((s >> 24) & 255) / 255.0f) * 4.0f - 2.0f;
        float w[AME_DIM];
        set_wish(w, vx, vz);
        acc |= ame_kin_step(k, d, w, (i % 137 == 0) ? 8.0f : 0.0f, DT);
    }
    if (flags_or)
        *flags_or = acc;
    return acc;
}

static int k_determinism(void) {
    UT_CASE("determinism: identical inputs give identical trajectories");
    UT_ASSERT(ame_geo_init(32));
    if (add_floor(0.0f, 50.0f, 50.0f)) return 1;
    if (add_box(2.0f, 1.0f, 0.5f, 1.0f, 5.0f)) return 1;
    if (add_box(5.0f, 0.2f, 3.0f, 0.2f, 5.0f)) return 1;
    ame_geo_rebuild_broadphase();
    ame_kin_desc d = kdesc();
    float spawn[AME_DIM];
    memset(spawn, 0, sizeof spawn);
    spawn[1] = 1.0f;
    ame_kin k1, k2;
    UT_ASSERT(ame_kin_make(&k1, &d, spawn) == AME_ERR_OK);
    UT_ASSERT(ame_kin_make(&k2, &d, spawn) == AME_ERR_OK);
    unsigned f1 = 0, f2 = 0;
    run_script(&k1, &d, &f1);
    run_script(&k2, &d, &f2);
    UT_ASSERT(f1 == f2);
    UT_ASSERT(memcmp(&k1, &k2, sizeof k1) == 0); /* bit-identical */
    ame_geo_shutdown();
    UT_OK();
    return 0;
}

/* --- make() validation: the diagnostic names the offending field -------- */
static int k_make_validation(void) {
    UT_CASE("ame_kin_make validates the descriptor by field name");
    ame_kin_desc d = kdesc();
    float spawn[AME_DIM];
    memset(spawn, 0, sizeof spawn);
    ame_kin k;
    d.radius = 0.0f;
    ame_clear_error();
    UT_ASSERT(ame_kin_make(&k, &d, spawn) == AME_ERR_INVALID_ARGUMENT);
    UT_ASSERT(strstr(ame_last_error_detail(), "radius") != NULL);
    d = kdesc();
    d.height = 1.0f; /* < 2*radius */
    ame_clear_error();
    UT_ASSERT(ame_kin_make(&k, &d, spawn) == AME_ERR_INVALID_ARGUMENT);
    UT_ASSERT(strstr(ame_last_error_detail(), "height") != NULL);
    d = kdesc();
    d.slope_deg = 0.0f;
    ame_clear_error();
    UT_ASSERT(ame_kin_make(&k, &d, spawn) == AME_ERR_INVALID_ARGUMENT);
    UT_ASSERT(strstr(ame_last_error_detail(), "slope_deg") != NULL);
    d = kdesc();
    UT_ASSERT(ame_kin_make(&k, &d, spawn) == AME_ERR_OK);
    ame_clear_error();
    UT_ASSERT(ame_kin_step(&k, &d, spawn, 0.0f, 0.0f) == 0);
    UT_ASSERT(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT);
    UT_OK();
    return 0;
}


/* --- wall: a wall in an EARLIER slice survives a LATER slice's step-up ---
 * The controller moves in SLICES (the delta split into pieces of at most
 * radius/2), and each slice slides on its own. A slice that hits a wall
 * slides along it; a slice that finds a climbable step raises, moves and
 * drops onto it. The wall bit used to be cleared by the step-up, which
 * silently erased a wall an EARLIER slice of the SAME step had reported -
 * the caller was told "the actor climbed" and never learned that it had
 * also been stopped. The scenario needs a lateral axis to slide along
 * (2D has none: a wall there can only be met head-on), so it is 3D-only.
 */
#if AME_DIM == 3

/* a box at (cx,cy,cz) with half-extents (hx,hy,hz) */
static int add_box3(float cx, float cy, float cz,
                    float hx, float hy, float hz) {
    ame_aabb b;
    b.c[0] = cx; b.c[1] = cy; b.c[2] = cz;
    b.h[0] = hx; b.h[1] = hy; b.h[2] = hz;
    UT_ASSERT(ame_geo_add_aabb(b, AME_GEO_FLAG_SOLID) >= 0);
    return 0;
}

static int k_wall_flag_across_slices(void) {
    UT_CASE("a wall in an earlier slice survives a later slice's step-up");
    UT_ASSERT(ame_geo_init(16));
    if (add_floor(0.0f, 50.0f, 50.0f)) return 1;
    /* a tall wall the actor slides along: x[1.5,2.5] y[0,2] z[3,4] */
    if (add_box3(2.0f, 1.0f, 3.5f, 0.5f, 1.0f, 0.5f)) return 1;
    /* a climbable step just beyond the wall's end: x[0,1.5] y[0,0.4] z[4.3,6.3] */
    if (add_box3(0.75f, 0.2f, 5.3f, 0.75f, 0.2f, 1.0f)) return 1;
    ame_geo_rebuild_broadphase();

    ame_kin_desc d = kdesc();
    float spawn[AME_DIM];
    memset(spawn, 0, sizeof spawn);
    spawn[0] = 1.0f;   /* exactly touching the wall's face */
    spawn[2] = 3.5f;
    ame_kin k;
    UT_ASSERT(ame_kin_make(&k, &d, spawn) == AME_ERR_OK);

    /* settle on the floor first: the step-up retry needs a grounded actor */
    float w[AME_DIM];
    set_wish(w, 0.0f, 0.0f);
    for (int i = 0; i < 40; i++)
        (void)ame_kin_step(&k, &d, w, 0.0f, 0.1f);
    UT_ASSERT(k.grounded && k.walkable);

    /* one fast step, mostly along the wall (10 m/s at 0.1 s = 1 m of
     * travel = four slices): the early slices meet the wall, a later one
     * climbs the step */
    set_wish(w, 1.0f, 9.949874f);
    unsigned f = ame_kin_step(&k, &d, w, 0.0f, 0.1f);
    UT_ASSERT(f & AME_KIN_STEPPED);
    /* the wall the early slices hit is still a wall */
    UT_ASSERT(f & AME_KIN_WALL);
    /* and the step really happened: the actor stands on the step */
    UT_ASSERT_NEAR(k.pos[1], 0.4f, 0.05f);
    UT_ASSERT(k.pos[2] > 4.3f);
    ame_geo_shutdown();
    UT_OK();
    return 0;
}

#endif /* AME_DIM == 3 */

int main(void) {
    if (k_fall_land())  return 1;
    if (k_wall_slide()) return 1;
    if (k_step())       return 1;
    if (k_slope_walk()) return 1;
    if (k_slope_slide())return 1;
    if (k_ledge_fall()) return 1;
    if (k_ceiling())    return 1;
    if (k_determinism())return 1;
    if (k_make_validation()) return 1;
#if AME_DIM == 3
    if (k_wall_flag_across_slices()) return 1;
#endif
    return ut_done("test_kinematic");
}
