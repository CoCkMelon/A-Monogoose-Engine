/* tests — third-person follow camera (follow.h, S18 / WP7), built
 * per-dimension by CMake: test_follow_2d (the 3D-only refusal) and
 * test_follow_3d (the spring-arm maths). Pinned per the WP: the occlusion
 * raycast/collision maths, the pull-in/return rule, pitch clamps, and the
 * zn/zf guard the s3a/s7 work settled. */
#include "utest.h"
#include <math.h>
#include <string.h>
#include <ame/ame.h>
#include <ame/camera.h>
#include <ame/follow.h>
#include <ame/geometry.h>

#if AME_DIM != 3

static int f_refusal(void) {
    UT_CASE("the follow camera is 3D-only; 2D builds refuse");
    ame_follow_desc d;
    memset(&d, 0, sizeof d);
    float target[3] = {0};
    ame_follow f;
    ame_clear_error();
    UT_ASSERT(ame_follow_make(&f, &d, target, 0.0f, 0.0f)
              == AME_ERR_INVALID_ARGUMENT);
    UT_ASSERT(strstr(ame_last_error_detail(), "3D-only") != NULL);
    UT_OK();
    return 0;
}

int main(void) {
    if (f_refusal()) return 1;
    return ut_done("test_follow");
}

#else /* AME_DIM == 3 */

static ame_follow_desc fdesc(void) {
    ame_follow_desc d;
    memset(&d, 0, sizeof d);
    d.arm_length = 6.0f;
    d.arm_height = 1.0f;
    d.pitch_min_deg = -80.0f;
    d.pitch_max_deg = 45.0f;
    d.fov_deg = 60.0f;
    d.zn = 0.1f;
    d.zf = 500.0f;
    d.return_speed = 4.0f;
    d.skin = 0.05f;
    return d;
}

static int f_make_validation(void) {
    UT_CASE("ame_follow_make validates by field name (zn/zf guard included)");
    ame_follow_desc d = fdesc();
    float target[3] = {0};
    ame_follow f;
    d.arm_length = 0.0f;
    ame_clear_error();
    UT_ASSERT(ame_follow_make(&f, &d, target, 0, 0) == AME_ERR_INVALID_ARGUMENT);
    UT_ASSERT(strstr(ame_last_error_detail(), "arm_length") != NULL);
    d = fdesc();
    d.zn = 5.0f;
    d.zf = 1.0f;
    ame_clear_error();
    UT_ASSERT(ame_follow_make(&f, &d, target, 0, 0) == AME_ERR_INVALID_ARGUMENT);
    UT_ASSERT(strstr(ame_last_error_detail(), "zn") != NULL);
    d = fdesc();
    d.pitch_max_deg = 95.0f;
    ame_clear_error();
    UT_ASSERT(ame_follow_make(&f, &d, target, 0, 0) == AME_ERR_INVALID_ARGUMENT);
    UT_ASSERT(strstr(ame_last_error_detail(), "pitch_max_deg") != NULL);
    d = fdesc();
    d.fov_deg = 0.0f;
    ame_clear_error();
    UT_ASSERT(ame_follow_make(&f, &d, target, 0, 0) == AME_ERR_INVALID_ARGUMENT);
    UT_ASSERT(strstr(ame_last_error_detail(), "fov_deg") != NULL);
    UT_OK();
    return 0;
}

static int f_placement(void) {
    UT_CASE("placement: eye at pivot - dir*arm, looking at the pivot");
    UT_ASSERT(ame_geo_init(8));
    ame_geo_rebuild_broadphase();
    ame_follow_desc d = fdesc();
    float target[3] = {0};
    ame_follow f;
    UT_ASSERT(ame_follow_make(&f, &d, target, 0.0f, 0.0f) == AME_ERR_OK);
    /* yaw=0 pitch=0: dir = +z, so the eye sits at z = -arm_length */
    UT_ASSERT(ame_follow_update(&f, &d, target, 640, 360, 0.016f) == 0);
    UT_ASSERT_NEAR(f.cam.pos.x, 0.0f, 1e-5f);
    UT_ASSERT_NEAR(f.cam.pos.y, 1.0f, 1e-5f);      /* target + arm_height */
    UT_ASSERT_NEAR(f.cam.pos.z, -6.0f, 1e-5f);
    UT_ASSERT_NEAR(f.cam.look.x, 0.0f, 1e-5f);
    UT_ASSERT_NEAR(f.cam.look.y, 1.0f, 1e-5f);
    UT_ASSERT_NEAR(f.cam.look.z, 0.0f, 1e-5f);
    UT_ASSERT(f.cam.kind == AME_CAM_PERSP3D);
    /* yaw 90 deg: the eye swings to -x */
    f.yaw = 1.5707963f;
    (void)ame_follow_update(&f, &d, target, 640, 360, 0.016f);
    UT_ASSERT_NEAR(f.cam.pos.x, -6.0f, 1e-4f);
    UT_ASSERT_NEAR(f.cam.pos.z, 0.0f, 1e-4f);
    ame_geo_shutdown();
    UT_OK();
    return 0;
}

static int f_look_clamp(void) {
    UT_CASE("look: pitch clamps to the range, yaw is free");
    ame_follow_desc d = fdesc();
    float target[3] = {0};
    ame_follow f;
    UT_ASSERT(ame_follow_make(&f, &d, target, 0.0f, 0.0f) == AME_ERR_OK);
    ame_follow_look(&f, &d, 10.0f, -5.0f); /* pitch would be -5 rad */
    UT_ASSERT(f.pitch >= -80.0f * 3.1415926f / 180.0f - 1e-5f);
    UT_ASSERT_NEAR(f.pitch, -80.0f * 3.1415926f / 180.0f, 1e-5f);
    UT_ASSERT_NEAR(f.yaw, 10.0f, 1e-5f);
    ame_follow_look(&f, &d, 0.0f, 5.0f);
    UT_ASSERT_NEAR(f.pitch, 45.0f * 3.1415926f / 180.0f, 1e-5f);
    /* make() clamps an out-of-range starting pitch too */
    UT_ASSERT(ame_follow_make(&f, &d, target, 0.0f, 2.0f) == AME_ERR_OK);
    UT_ASSERT_NEAR(f.pitch, 45.0f * 3.1415926f / 180.0f, 1e-5f);
    UT_OK();
    return 0;
}

static int add_box3(float cx, float cy, float cz, float hx, float hy,
                    float hz, uint32_t flags) {
    ame_aabb b;
    b.c[0] = cx; b.c[1] = cy; b.c[2] = cz;
    b.h[0] = hx; b.h[1] = hy; b.h[2] = hz;
    UT_ASSERT(ame_geo_add_aabb(b, flags) >= 0);
    return 0;
}

static int f_occlusion(void) {
    UT_CASE("occlusion: instant pull-in to the clear distance, OCCLUDED");
    UT_ASSERT(ame_geo_init(8));
    /* the wall face at z = -2.5, between the pivot (z=0) and the eye (z=-6) */
    if (add_box3(0.0f, 1.0f, -3.0f, 2.0f, 2.0f, 0.5f, AME_GEO_FLAG_SOLID)) return 1;
    ame_geo_rebuild_broadphase();
    ame_follow_desc d = fdesc();
    float target[3] = {0};
    ame_follow f;
    UT_ASSERT(ame_follow_make(&f, &d, target, 0.0f, 0.0f) == AME_ERR_OK);
    unsigned flags = ame_follow_update(&f, &d, target, 640, 360, 0.016f);
    UT_ASSERT(flags & AME_FOLLOW_OCCLUDED);
    /* hit at z=-2.5 (t=2.5 from the pivot): arm = 2.5 - skin */
    UT_ASSERT_NEAR(f.arm, 2.5f - d.skin, 1e-3f);
    UT_ASSERT_NEAR(f.cam.pos.z, -(2.5f - d.skin), 1e-3f);
    UT_ASSERT(f.cam.pos.z > -2.5f); /* the eye is CLEAR of the wall face */

    UT_CASE("occlusion ignores trigger volumes (a volume is not a wall)");
    ame_geo_shutdown();
    UT_ASSERT(ame_geo_init(8));
    if (add_box3(0.0f, 1.0f, -3.0f, 2.0f, 2.0f, 0.5f, AME_GEO_FLAG_TRIGGER)) return 1;
    ame_geo_rebuild_broadphase();
    UT_ASSERT(ame_follow_make(&f, &d, target, 0.0f, 0.0f) == AME_ERR_OK);
    flags = ame_follow_update(&f, &d, target, 640, 360, 0.016f);
    UT_ASSERT(flags == 0);
    UT_ASSERT_NEAR(f.arm, 6.0f, 1e-5f);
    ame_geo_shutdown();
    UT_OK();
    return 0;
}

static int f_return(void) {
    UT_CASE("return: the arm grows at return_speed and stops at arm_length");
    UT_ASSERT(ame_geo_init(8));
    if (add_box3(0.0f, 1.0f, -3.0f, 2.0f, 2.0f, 0.5f, AME_GEO_FLAG_SOLID)) return 1;
    ame_geo_rebuild_broadphase();
    ame_follow_desc d = fdesc();
    float target[3] = {0};
    ame_follow f;
    UT_ASSERT(ame_follow_make(&f, &d, target, 0.0f, 0.0f) == AME_ERR_OK);
    (void)ame_follow_update(&f, &d, target, 640, 360, 0.016f);
    float pulled = f.arm;
    UT_ASSERT(pulled < 3.0f);
    /* the wall is GONE (new world without it) - the arm returns smoothly */
    ame_geo_shutdown();
    UT_ASSERT(ame_geo_init(8));
    ame_geo_rebuild_broadphase();
    float dt = 0.25f;
    (void)ame_follow_update(&f, &d, target, 640, 360, dt);
    UT_ASSERT_NEAR(f.arm, pulled + d.return_speed * dt, 1e-4f);
    /* many steps later: settled at arm_length, never past it */
    for (int i = 0; i < 40; i++)
        (void)ame_follow_update(&f, &d, target, 640, 360, dt);
    UT_ASSERT_NEAR(f.arm, 6.0f, 1e-4f);
    ame_geo_shutdown();
    UT_OK();
    return 0;
}

int main(void) {
    if (f_make_validation()) return 1;
    if (f_placement())      return 1;
    if (f_look_clamp())     return 1;
    if (f_occlusion())      return 1;
    if (f_return())         return 1;
    return ut_done("test_follow");
}

#endif /* AME_DIM */
