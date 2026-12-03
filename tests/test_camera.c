/* tests — camera math (pure CPU): the picking round-trip that was broken
 * (bad vp_inv) and is now analytic. Project world -> px -> ray; the ray must
 * pass EXACTLY through the world point. Guards hover/click alignment. */
#include "utest.h"
#include <ame/ame.h>
#include <ame/camera.h>
#include <ame/math.h>

static ame_v3 proj(const ame_camera *c, ame_v3 p) {
    float x = c->vp.m[0]*p.x + c->vp.m[4]*p.y + c->vp.m[8]*p.z + c->vp.m[12];
    float y = c->vp.m[1]*p.x + c->vp.m[5]*p.y + c->vp.m[9]*p.z + c->vp.m[13];
    float w = c->vp.m[3]*p.x + c->vp.m[7]*p.y + c->vp.m[11]*p.z + c->vp.m[15];
    return ame_v3_((x / w * 0.5f + 0.5f) * (float)c->vw,
                   (1.0f - (y / w * 0.5f + 0.5f)) * (float)c->vh, 0);
}

static float ray_miss(const ame_camera *c, ame_v3 world, float sx, float sy) {
    float o[3], d[3];
    camera_screen_ray(c, sx, sy, o, d);
    ame_v3 ov = ame_v3_(o[0], o[1], o[2]), dv = ame_v3_(d[0], d[1], d[2]);
    float t = ame_v3_dot(ame_v3_sub(world, ov), dv);
    return ame_v3_dist(ame_v3_add(ov, ame_v3_scale(dv, t)), world);
}

/* ORACLE for camera_screen_ray's analytic path: unproject the SAME pixel through
 * the c->vp_inv that camera_make baked and take the direction from the eye. If
 * the analytic basis and the baked matrix ever disagree, this says so - which is
 * exactly how the degenerate-up collapse was found. There is no m4*v4 in the
 * public math API (the engine uploads the matrix and lets the shader transform),
 * so the multiply is hand-rolled, column-major per ame_m4_look_at's layout. The
 * 2D-style defaults use a NEGATIVE zn, so the NDC z=-1 plane sits behind the eye
 * and pos - world is the forward direction. */
static ame_v3 unproj_dir(const ame_camera *c, float sx, float sy) {
    const float *m = c->vp_inv.m;
    float nx = (sx / (float)c->vw) * 2.0f - 1.0f;
    float ny = 1.0f - (sy / (float)c->vh) * 2.0f;
    float px = m[0] * nx + m[4] * ny + m[8] * -1.0f + m[12];
    float py = m[1] * nx + m[5] * ny + m[9] * -1.0f + m[13];
    float pz = m[2] * nx + m[6] * ny + m[10] * -1.0f + m[14];
    float pw = m[3] * nx + m[7] * ny + m[11] * -1.0f + m[15];
    if (pw != 0.0f) { px /= pw; py /= pw; pz /= pw; }
    return ame_v3_norm(ame_v3_sub(c->pos, ame_v3_(px, py, pz)));
}

int main(void) {
    printf("=== test_camera ===\n");

    UT_CASE("matrix inverse: M * inv(M) == I");
    {
        ame_m4 mats[5];
        mats[0] = ame_m4_translate(ame_v3_(3, -4, 5));
        mats[1] = ame_m4_mul(ame_m4_rot_y(0.7f), ame_m4_scale(ame_v3_(2, 2, 2)));
        mats[2] = ame_m4_perspective(0.9f, 16.0f / 9.0f, 0.1f, 100.0f);
        ame_camera c;
        c = camera_make(&(ame_cam_desc){
            .kind = AME_CAM_PERSP3D,
            .pos = { 0, 3.2f, 3.4f },
            .look = { 0, 0, 0 },
            .up = { 0.0f, 1.0f, 0.0f },
            .fov_deg = 50,
            .zn = 0.1f, .zf = 100,
            .zoom = 1, .snap = 0,
            .vw = 1280, .vh = 720,
        });
        mats[3] = c.vp;
        mats[4] = ame_m4_look_at(ame_v3_(1, 2, 3), ame_v3_(-2, 0, 4),
                                 ame_v3_(0, 1, 0));
        for (int i = 0; i < 5; i++) {
            ame_m4 prod = ame_m4_mul(mats[i], ame_m4_inverse(mats[i]));
            for (int k = 0; k < 16; k++) {
                float want = (k % 5 == 0) ? 1.0f : 0.0f;
                UT_ASSERTF(fabsf(prod.m[k] - want) < 1e-3f,
                           "mat %d: m[%d]=%.5f want %.1f", i, k, prod.m[k], want);
            }
        }
    }

    UT_CASE("picking round-trip: px ray passes through the world point");
    {
        ame_camera c;
        c = camera_make(&(ame_cam_desc){
            .kind = AME_CAM_PERSP3D,
            .pos = { 0, 3.2f, 3.4f },
            .look = { 0, 0, 0 },
            .up = { 0.0f, 1.0f, 0.0f },
            .fov_deg = 50,
            .zn = 0.1f, .zf = 100,
            .zoom = 1, .snap = 0,
            .vw = 1280, .vh = 720,
        });
        /* the game's 4x4 board spots + midpoints */
        for (int gy = 0; gy < 4; gy++)
            for (int gx = 0; gx < 4; gx++) {
                ame_v3 w = ame_v3_(-1.875f + 0.625f + gx * 1.25f, 0.0f,
                                   -1.875f + 0.625f + gy * 1.25f);
                ame_v3 s = proj(&c, w);
                float miss = ray_miss(&c, w, s.x, s.y);
                UT_ASSERTF(miss < 1e-3f, "card(%d,%d) px(%.0f,%.0f) miss %.4f",
                           gx, gy, s.x, s.y, miss);
            }
        /* off-center screen points too */
        float pts[][2] = { {1,1}, {1279,719}, {640,360}, {213,537} };
        for (unsigned i = 0; i < 4; i++) {
            float o[3], d[3];
            camera_screen_ray(&c, pts[i][0], pts[i][1], o, d);
            float len = sqrtf(d[0]*d[0] + d[1]*d[1] + d[2]*d[2]);
            UT_ASSERT_NEAR(len, 1.0f, 1e-5); /* normalized direction */
        }
    }

    UT_CASE("2D: screen<->world corners + straight ray");
    {
        /* world is world_y_up (coords.txt); screen is px_y_down. A 800x600
         * view centred at (400,300) covers world x 0..800, y 0..600, so the
         * screen's TOP-left pixel is world (0, 600), not (0,0). */
        ame_camera c;
        c = camera_make(&(ame_cam_desc){
            .kind = AME_CAM_ORTHO2D,
            .pos = { 400, 300, 0 },
            .zn = -1000.0f, .zf = 1000.0f,
            .zoom = 1, .snap = 1,
            .vw = 800, .vh = 600,
        });
        float w2[2];
        camera_screen_y_down_to_world_y_up(&c, 0, 0, w2);
        UT_ASSERT_NEAR(w2[0], 0.0f, 1e-4);   /* screen x 0 = world x 0 */
        UT_ASSERT_NEAR(w2[1], 600.0f, 1e-4); /* screen TOP  = world TOP y */
        camera_screen_y_down_to_world_y_up(&c, 800, 600, w2);
        UT_ASSERT_NEAR(w2[0], 800.0f, 1e-3);
        UT_ASSERT_NEAR(w2[1], 0.0f, 1e-3);   /* screen BOTTOM = world y 0 */
        /* round trip through the inverse */
        float sx2[2];
        camera_world_y_up_to_screen_y_down(&c, 250, 100, sx2);
        UT_ASSERT_NEAR(sx2[0], 250.0f, 1e-3);
        UT_ASSERT_NEAR(sx2[1], 500.0f, 1e-3); /* 600 - 100 */
        camera_screen_y_down_to_world_y_up(&c, sx2[0], sx2[1], w2);
        UT_ASSERT_NEAR(w2[0], 250.0f, 1e-3);
        UT_ASSERT_NEAR(w2[1], 100.0f, 1e-3);
        /* higher world y is CLOSER TO THE TOP of the screen: smaller screen y */
        float lo[2], hi[2];
        camera_world_y_up_to_screen_y_down(&c, 0, 100, lo);
        camera_world_y_up_to_screen_y_down(&c, 0, 500, hi);
        UT_ASSERT(hi[1] < lo[1]);
        float o[3], d[3];
        camera_screen_ray(&c, 400, 300, o, d);
        UT_ASSERT_NEAR(o[0], 400.0f, 1e-3);
        UT_ASSERT_NEAR(o[1], 300.0f, 1e-3);
        UT_ASSERT_NEAR(d[2], -1.0f, 1e-6);
    }

    UT_CASE("odd viewports: world origin stays INTEGRAL (crisp text)");
    {
        /* regression (audit): 1281x721 centered camera used to put the
         * origin at (-0.5,-0.5) - every glyph half a px off the grid,
         * soft at any font size. The translation floors; the leftover
         * half px falls at the far edge. */
        int ws[] = { 1280, 1281, 1365, 1023, 641 };
        int hs[] = { 720, 721, 767, 767, 641 };
        for (int k = 0; k < 5; k++) {
            ame_camera c2 = camera_make(&(ame_cam_desc){
                .kind = AME_CAM_ORTHO2D,
                .vw = ws[k], .vh = hs[k],
                .pos = { (float)ws[k] * 0.5f, (float)hs[k] * 0.5f, 0.0f },
                .zn = -1000.0f, .zf = 1000.0f,
                .zoom = 1, .snap = 1,
            });
            float ox, oy, tx2, ty2;
            camera_world_origin_y_up(&c2, &ox, &oy);      /* lower-left */
            camera_world_top_left_y_up(&c2, &tx2, &ty2);  /* top-left */
            UT_ASSERTF(ox == floorf(ox) && oy == floorf(oy),
                       "%dx%d lower-left (%.2f,%.2f) not integral", ws[k],
                       hs[k], (double)ox, (double)oy);
            UT_ASSERTF(tx2 == floorf(tx2) && ty2 == floorf(ty2),
                       "%dx%d top-left (%.2f,%.2f) not integral", ws[k],
                       hs[k], (double)tx2, (double)ty2);
            /* the two corners differ by exactly the view height */
            UT_ASSERTF(ty2 - oy == (float)hs[k],
                       "%dx%d corners differ by %.1f, not view height", ws[k],
                       hs[k], (double)(ty2 - oy));
            /* world<->window round trip at the corners stays exact */
            float out2[2];
            camera_screen_y_down_to_world_y_up(&c2, 0, 0, out2);
            UT_ASSERTF(out2[0] == floorf(out2[0]) && out2[1] == floorf(out2[1]),
                       "%dx%d corner world (%.2f,%.2f) not integral",
                       ws[k], hs[k], (double)out2[0], (double)out2[1]);
            UT_ASSERTF(out2[1] == ty2,
                       "%dx%d screen (0,0) should be the TOP-left y %.1f, got %.1f",
                       ws[k], hs[k], (double)ty2, (double)out2[1]);
            /* issue #88: camera_screen_ray must agree with
             * camera_screen_y_down_to_world_y_up and baked vp on odd snapped viewports */
            float sw2[2], ro[3], rd[3];
            camera_screen_y_down_to_world_y_up(&c2, 100.0f, 200.0f, sw2);
            camera_screen_ray(&c2, 100.0f, 200.0f, ro, rd);
            UT_ASSERT_NEAR(ro[0], sw2[0], 1e-5f);
            UT_ASSERT_NEAR(ro[1], sw2[1], 1e-5f);
            UT_ASSERT_NEAR(rd[2], -1.0f, 1e-5f);
            ame_v3 sp = proj(&c2, ame_v3_(ro[0], ro[1], 0.0f));
            UT_ASSERT_NEAR(sp.x, 100.0f, 1e-4f);
            UT_ASSERT_NEAR(sp.y, 200.0f, 1e-4f);
        }
    }

    /* Regression: a camera that cannot be divided by must fail loudly instead
     * of raising SIGFPE. AME_CAM_ORTHO2D is 0, so a zero-initialised
     * ame_camera is a "valid" ortho camera with vw = vh = zoom = 0, and every
     * query below used to reach `c->vw / c->zoom` as 0 / 0 and kill the
     * process. Nine integer divisions across five functions; no golden image
     * can catch it, because the process dies before writing one. */
    UT_CASE("degenerate camera: all six entry points refuse instead of dividing by zero");
    {
        ame_camera z;
        memset(&z, 0, sizeof z);
        float ox = -1, oy = -1, out[2] = { -1, -1 };
        float o[3] = { -1, -1, -1 }, d[3] = { -1, -1, -1 };

        ame_clear_error();
        camera_world_origin_y_up(&z, &ox, &oy);
        UT_ASSERT(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT);
        UT_ASSERTF(ox == 0 && oy == 0, "origin not zeroed: (%.2f,%.2f)",
                   (double)ox, (double)oy);

        ox = oy = -1;
        ame_clear_error();
        camera_world_top_left_y_up(&z, &ox, &oy);
        UT_ASSERT(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT);
        UT_ASSERTF(ox == 0 && oy == 0, "top-left not zeroed: (%.2f,%.2f)",
                   (double)ox, (double)oy);

        out[0] = out[1] = -1;
        ame_clear_error();
        camera_screen_y_down_to_world_y_up(&z, 10, 20, out);
        UT_ASSERT(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT);
        UT_ASSERTF(out[0] == 0 && out[1] == 0, "screen->world not zeroed: (%.2f,%.2f)",
                   (double)out[0], (double)out[1]);

        out[0] = out[1] = -1;
        ame_clear_error();
        camera_world_y_up_to_screen_y_down(&z, 10, 20, out);
        UT_ASSERT(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT);
        UT_ASSERTF(out[0] == 0 && out[1] == 0, "world->screen not zeroed: (%.2f,%.2f)",
                   (double)out[0], (double)out[1]);

        ame_clear_error();
        camera_screen_ray(&z, 10, 20, o, d);
        UT_ASSERT(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT);
        UT_ASSERTF(o[0] == 0 && o[1] == 0 && o[2] == 0 && d[0] == 0 && d[1] == 0
                   && d[2] == 0, "ray not zeroed: o(%.2f,%.2f,%.2f) d(%.2f,%.2f,%.2f)",
                   (double)o[0], (double)o[1], (double)o[2],
                   (double)d[0], (double)d[1], (double)d[2]);

        /* camera_build is GONE (S3): zoom = 0 is now refused at CONSTRUCTION.
         * The old test proved that build() would not bake a matrix from a
         * zoom = 0 camera; the equivalent claim today is that camera_make
         * refuses to produce such a camera at all. */
        ame_clear_error();
        ame_camera z0 = camera_make(&(ame_cam_desc){
            .kind = AME_CAM_ORTHO2D, .vw = 800, .vh = 600,
            .zn = -1000.0f, .zf = 1000.0f, .zoom = 0, .snap = 1,
        });
        UT_ASSERT(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT);
        UT_ASSERTF(z0.kind == AME_CAM_INVALID,
                   "zoom = 0 descriptor produced kind %d, not INVALID",
                   (int)z0.kind);
        /* and the INVALID camera it produced is refused by every query, so a
         * caller that ignores the error still cannot divide by zero */
        ame_clear_error();
        camera_world_origin_y_up(&z0, &ox, &oy);
        UT_ASSERT(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT);
        UT_ASSERTF(ox == 0 && oy == 0, "INVALID camera was not refused: (%.2f,%.2f)",
                   (double)ox, (double)oy);
    }

    /* The guard must not change anything a real camera does: same vp bytes,
     * no error, and re-making from the same descriptor reproduces it. */
    UT_CASE("camera_make is reproducible and refuses zoom = 0 at construction");
    {
        /* camera_make does not CLEAR a stale error on success (the engine-wide
         * convention: only an explicit clear resets it), so clear first - the
         * previous case deliberately left one behind. */
        ame_clear_error();
        ame_camera c = camera_make(&(ame_cam_desc){
            .kind = AME_CAM_ORTHO2D, .vw = 800, .vh = 600,
            .pos = { 400.0f, 300.0f, 0.0f },
            .zn = -1000.0f, .zf = 1000.0f, .zoom = 1, .snap = 1,
        });
        UT_ASSERT(ame_last_error_code() == AME_ERR_OK);
        ame_m4 good_vp = c.vp, good_inv = c.vp_inv;

        float ox = 12345.0f, oy = 12345.0f;
        ame_clear_error();
        camera_world_origin_y_up(&c, &ox, &oy);
        UT_ASSERT(ame_last_error_code() == AME_ERR_OK);
        /* snapped, pos at the exact view centre: w*0.5 - floor(pos) floors to 0.
         * Assert the CONTRACT (integral, and the untouched sentinel is gone),
         * not a literal - the same reason the odd-viewport case above does. */
        UT_ASSERTF(ox != 12345.0f && oy != 12345.0f, "origin was not written");
        UT_ASSERTF(ox == floorf(ox) && oy == floorf(oy),
                   "valid camera lost integrality: origin (%.2f,%.2f)",
                   (double)ox, (double)oy);
        UT_ASSERTF(ox == 0.0f && oy == 0.0f,
                   "snapped centred camera should origin at (0,0), got (%.2f,%.2f)",
                   (double)ox, (double)oy);

        /* camera_make refuses zoom = 0, so a camera that EXISTS cannot have it.
         * The remaining hazard is a descriptor that REUSES a field: re-making
         * from an unchanged descriptor must reproduce the same bytes, which is
         * the property that lets app_resize re-make freely. */
        ame_cam_desc d;
        d.kind = AME_CAM_ORTHO2D; d.vw = 800; d.vh = 600;
        d.pos = ame_v3_(400.0f, 300.0f, 0.0f);
        d.zn = -1000.0f; d.zf = 1000.0f; d.zoom = 1; d.snap = 1;
        ame_camera again = camera_make(&d);
        UT_ASSERT(ame_last_error_code() == AME_ERR_OK);
        UT_ASSERT(memcmp(&again.vp, &good_vp, sizeof again.vp) == 0
                  && memcmp(&again.vp_inv, &good_inv, sizeof again.vp_inv) == 0);

        d.zoom = 0;
        ame_clear_error();
        ame_camera bad = camera_make(&d);
        UT_ASSERT(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT);
        UT_ASSERT(bad.kind == AME_CAM_INVALID);
    }

    /* ame_m4_perspective computes 1.0f / tanf(fov_y * 0.5f) with no guard, so
     * fov_y == 0 baked inf into vp and NaN into vp_inv; the analytic ray path
     * multiplied by tanf(0) == 0 and silently collapsed every pick onto the view
     * axis. tanf(fov/2) is also 0 at pi and NEGATIVE past it, which flips the
     * projection's handedness rather than merely degenerating it - and a
     * degrees/radians mixup (50.0f where 0.872665f was meant) lands at 50 rad,
     * which the old `fov_y > 0` reading accepts. */
    UT_CASE("perspective fov_deg outside (0, 180) is refused at construction");
    {
        /* ame_m4_perspective computes 1.0f / tanf(fov_y * 0.5f) with no guard,
         * so fov_y == 0 baked inf into vp and NaN into vp_inv; the analytic ray
         * path multiplied by tanf(0) == 0 and silently collapsed every pick
         * onto the view axis. tanf(fov/2) is also 0 at pi and NEGATIVE past
         * it, which flips the projection's handedness rather than merely
         * degenerating it - and a degrees/radians mixup (50.0f where 0.872665f
         * was meant) lands at 50 rad, which an `fov_y > 0` reading ACCEPTS.
         *
         * S3 moved the check to the DESCRIPTOR, where the field is named
         * fov_deg and is therefore in degrees: the 50.0f mixup is no longer an
         * error at all (50 degrees is legal), and the (0,180) bound is read in
         * the same units the caller wrote. */
        ame_cam_desc d = {
            .kind = AME_CAM_PERSP3D,
            .pos = { 0.0f, 3.2f, 3.4f },
            .look = { 0.0f, 0.0f, 0.0f },
            .up = { 0.0f, 1.0f, 0.0f },
            .zn = 0.1f, .zf = 100.0f,
            .zoom = 1, .snap = 0,
            .vw = 1280, .vh = 720,
        };

        /* the sane case first: 50 degrees, as examples/memory_game uses */
        d.fov_deg = 50.0f;
        ame_clear_error();
        ame_camera c = camera_make(&d);
        UT_ASSERT(ame_last_error_code() == AME_ERR_OK);
        UT_ASSERTF(isfinite(c.vp.m[0]) && isfinite(c.vp.m[5]) && isfinite(c.vp.m[10]),
                   "valid fov produced a non-finite vp");
        ame_m4 good_vp = c.vp;
        float o[3], d_ray[3];
        camera_screen_ray(&c, 640.0f, 360.0f, o, d_ray);
        UT_ASSERTF(isfinite(d_ray[0]) && isfinite(d_ray[1]) && isfinite(d_ray[2]),
                   "valid fov produced a non-finite ray");

        float bad[] = { 0.0f, -1.0f, 180.0f, 181.0f, 360.0f };
        const char *why[] = { "0 degrees (inf through 1/tan)", "negative degrees",
                              "exactly 180 (tan half-angle is inf)",
                              "past 180 (handedness flips)", "360 degrees" };
        for (int i = 0; i < 5; i++) {
            d.fov_deg = bad[i];
            ame_clear_error();
            ame_camera r = camera_make(&d);
            UT_ASSERTF(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT,
                       "fov_deg %g (%s) was not refused", (double)bad[i], why[i]);
            UT_ASSERTF(r.kind == AME_CAM_INVALID,
                       "fov_deg %g (%s) produced kind %d, not INVALID",
                       (double)bad[i], why[i], (int)r.kind);
            /* the rejected camera carries NO vp: nothing stale, nothing baked */
            UT_ASSERTF(memcmp(&r.vp, &good_vp, sizeof r.vp) != 0,
                       "fov_deg %g (%s) left the accepted vp bytes behind",
                       (double)bad[i], why[i]);
            ame_clear_error();
            camera_screen_ray(&r, 640.0f, 360.0f, o, d_ray);
            UT_ASSERTF(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT,
                       "screen_ray accepted fov_deg %g (%s)", (double)bad[i], why[i]);
            UT_ASSERTF(d_ray[0] == 0 && d_ray[1] == 0 && d_ray[2] == 0,
                       "screen_ray left a non-zero direction for fov_deg %g (%s)",
                       (double)bad[i], why[i]);
        }

        /* the bound must not reject a legitimate wide fov: 179 degrees is legal */
        d.fov_deg = 179.0f;
        ame_clear_error();
        ame_camera w = camera_make(&d);
        UT_ASSERTF(ame_last_error_code() == AME_ERR_OK,
                   "179 deg is inside (0, 180) and must be accepted");
        UT_ASSERTF(isfinite(w.vp.m[5]), "179 deg produced a non-finite vp");
    }

    UT_CASE("degenerate up: the analytic ray still matches the baked vp");
    {
        /* ame_m4_look_at substitutes a fallback axis when forward is parallel to
         * up (math.h:186-195), so a top-down 3D camera RENDERS - but
         * camera_screen_ray had no matching substitution. ame_v3_norm's own zero
         * guard (math.h:53) turned cross(f,up)==0 into s=(0,0,0), hence
         * u=(0,0,0), hence dir=norm(f) for EVERY pixel. The frame was right,
         * picking returned the same point everywhere, and nothing reported it.
         * Refusing these cameras would be wrong: a top-down camera with the
         * world-up convention is legitimate and works today, so the ray path has
         * to mirror the header's rule instead of rejecting the input. */
        const float px[4][2] = { { 480, 270 }, { 0, 0 }, { 960, 0 }, { 0, 540 } };
        const char *why[4] = { "baseline, up not parallel to f",
                               "top-down, f PARALLEL to up",
                               "zeroed up (a descriptor that omits .up)",
                               "top-down, up ANTIPARALLEL to f" };
        ame_v3 pos[4], look[4], up[4];
        pos[0] = ame_v3_(0, 0, 0);   look[0] = ame_v3_(0, 0, -1); up[0] = ame_v3_(0, 1, 0);
        pos[1] = ame_v3_(0, 10, 0);  look[1] = ame_v3_(0, 0, 0);  up[1] = ame_v3_(0, 1, 0);
        pos[2] = ame_v3_(0, 0, 0);   look[2] = ame_v3_(0, 0, -1); up[2] = ame_v3_(0, 0, 0);
        pos[3] = ame_v3_(0, 10, 0);  look[3] = ame_v3_(0, 0, 0);  up[3] = ame_v3_(0, -1, 0);
        for (int i = 0; i < 4; i++) {
            ame_clear_error();
            ame_camera c = camera_make(&(ame_cam_desc){
                .kind = AME_CAM_PERSP3D,
                .pos = pos[i], .look = look[i], .up = up[i],
                /* zn is NEGATIVE: this case inherited the seeded range and
                 * never called camera_depth_range. unproj_dir's sign
                 * convention depends on it (see the oracle's comment). */
                .fov_deg = 60.0f, .zn = -1000.0f, .zf = 1000.0f,
                .zoom = 1, .snap = 0, .vw = 960, .vh = 540,
            });
            UT_ASSERTF(ame_last_error_code() == AME_ERR_OK,
                       "%s: a degenerate up must still be ACCEPTED "
                       "(look_at substitutes; camera_make must not reject it)",
                       why[i]);
            UT_ASSERTF(isfinite(c.vp.m[0]) && isfinite(c.vp.m[5])
                       && isfinite(c.vp_inv.m[5]),
                       "%s: build produced a non-finite vp/vp_inv", why[i]);
            ame_v3 centre = ame_v3_(0, 0, 0);
            int off_centre = 0;
            for (int p = 0; p < 4; p++) {
                float o[3], d[3];
                camera_screen_ray(&c, px[p][0], px[p][1], o, d);
                UT_ASSERTF(isfinite(d[0]) && isfinite(d[1]) && isfinite(d[2]),
                           "%s: ray dir not finite at px %g,%g",
                           why[i], (double)px[p][0], (double)px[p][1]);
                ame_v3 dv = ame_v3_(d[0], d[1], d[2]);
                float agree = ame_v3_dot(dv, unproj_dir(&c, px[p][0], px[p][1]));
                UT_ASSERTF(agree > 0.9999f,
                           "%s: analytic ray diverges from the baked vp at px %g,%g"
                           " (dot %g)", why[i], (double)px[p][0], (double)px[p][1],
                           (double)agree);
                if (p == 0) centre = dv;
                else if (ame_v3_dist(dv, centre) > 1e-4f) off_centre++;
            }
            /* the collapse detector: before the fix all three off-centre pixels
             * returned the CENTRE ray (dot 0.647, about 50 degrees off) */
            UT_ASSERTF(off_centre == 3,
                       "%s: rays COLLAPSED onto the view axis - only %d of 3 "
                       "off-centre pixels differ from the centre ray",
                       why[i], off_centre);
        }
    }

    UT_CASE("perspective look == pos is refused; ortho is not, near-misses still build");
    {
        /* look == pos is the one genuinely degenerate camera rather than an omitted
         * field. ame_v3_norm's guard (math.h:53) returns zeros, look_at builds an
         * all-zero view matrix, and measured at 960x540 the result is a c->vp with
         * ONE non-zero entry of 16, a vp_inv that comes back as the IDENTITY
         * (ame_m4_inverse of a singular matrix, no diagnostic), dir=(0,0,0) from
         * camera_screen_ray, and ame_last_error_code() == AME_ERR_OK throughout.
         * The whole world projects to a point and nothing reports it. */
        ame_cam_desc base = {
            .kind = AME_CAM_PERSP3D,
            .pos = { 1.0f, 2.0f, 3.0f },
            .look = { 0.0f, 0.0f, -1.0f },
            .up = { 0.0f, 1.0f, 0.0f },
            .fov_deg = 50.0f, .zn = -1000.0f, .zf = 1000.0f,  /* seeded, as before */
            .zoom = 1, .snap = 0, .vw = 960, .vh = 540,
        };
        ame_clear_error();
        ame_camera c = camera_make(&base);
        UT_ASSERTF(ame_last_error_code() == AME_ERR_OK, "the sane baseline must be accepted");
        UT_ASSERTF(isfinite(c.vp.m[0]) && c.vp.m[0] != 0.0f, "baseline vp collapsed");
        ame_m4 good_vp = c.vp;

        const float pp[2][3] = { { 0, 0, 0 }, { 1.0f, 2.0f, 3.0f } };
        for (int i = 0; i < 2; i++) {
            ame_cam_desc bad = base;
            bad.pos  = ame_v3_(pp[i][0], pp[i][1], pp[i][2]);
            bad.look = ame_v3_(pp[i][0], pp[i][1], pp[i][2]);
            ame_clear_error();
            ame_camera r = camera_make(&bad);
            UT_ASSERTF(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT,
                       "look == pos at (%g,%g,%g) was not refused at construction",
                       (double)pp[i][0], (double)pp[i][1], (double)pp[i][2]);
            UT_ASSERTF(r.kind == AME_CAM_INVALID,
                       "look == pos produced kind %d, not INVALID", (int)r.kind);
            /* the INVALID camera carries no vp, so nothing stale can be used */
            UT_ASSERTF(memcmp(&r.vp, &good_vp, sizeof r.vp) != 0,
                       "look == pos at (%g,%g,%g) left the accepted vp behind",
                       (double)pp[i][0], (double)pp[i][1], (double)pp[i][2]);
            float o[3], d[3];
            ame_clear_error();
            camera_screen_ray(&r, 480.0f, 270.0f, o, d);
            UT_ASSERTF(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT,
                       "screen_ray accepted look == pos at (%g,%g,%g)",
                       (double)pp[i][0], (double)pp[i][1], (double)pp[i][2]);
            UT_ASSERTF(d[0] == 0 && d[1] == 0 && d[2] == 0,
                       "screen_ray left a non-zero direction for look == pos");
        }

        /* the threshold mirrors ame_v3_norm (l > 1e-12f) because that IS the
         * mechanism, so near-coincident cameras stay legitimate: measured fine at
         * 1e-1, 1e-3, 1e-5, 1e-7 and 1e-9, collapsing only at exact equality */
        const float eps[3] = { 1e-5f, 1e-7f, 1e-9f };
        for (int i = 0; i < 3; i++) {
            ame_cam_desc near = base;
            near.look = ame_v3_(0, 0, 0);
            near.pos  = ame_v3_(0, 0, eps[i]);
            ame_clear_error();
            ame_camera n = camera_make(&near);
            UT_ASSERTF(ame_last_error_code() == AME_ERR_OK,
                       "|look-pos| = %g is above ame_v3_norm's 1e-12f and must be accepted",
                       (double)eps[i]);
            UT_ASSERTF(isfinite(n.vp.m[0]) && n.vp.m[0] != 0.0f,
                       "|look-pos| = %g produced a collapsed vp", (double)eps[i]);
        }

        /* ortho is out of scope: the 2D branch never calls look_at, so look and
         * up are unused and look == pos must keep being accepted */
        ame_cam_desc o2 = {
            .kind = AME_CAM_ORTHO2D,
            .pos = { 0, 0, 0 }, .look = { 0, 0, 0 },
            .zn = -1000.0f, .zf = 1000.0f,
            .zoom = 1, .snap = 1, .vw = 960, .vh = 540,
        };
        ame_clear_error();
        ame_camera oc = camera_make(&o2);
        UT_ASSERTF(ame_last_error_code() == AME_ERR_OK,
                   "ORTHO2D must not be refused for look == pos (unused in 2D)");
        UT_ASSERTF(isfinite(oc.vp.m[0]) && oc.vp.m[0] != 0.0f, "ORTHO2D vp collapsed");
    }

    UT_OK();

    UT_CASE("non-finite camera inputs are rejected; unused 2D fields stay unused");
    {
        ame_cam_desc base3 = {
            .kind = AME_CAM_PERSP3D, .pos = {0,3,4}, .look = {0,0,0},
            .up = {0,1,0}, .fov_deg = 50, .zn = 0.1f, .zf = 100,
            .zoom = 1, .snap = 0, .vw = 1280, .vh = 720,
        };
        ame_cam_desc base2 = {
            .kind = AME_CAM_ORTHO2D, .pos = {0,0,0}, .look = {0,0,0},
            .up = {0,0,0}, .fov_deg = 0, .zn = -1, .zf = 1,
            .zoom = 1, .snap = 0, .vw = 1280, .vh = 720,
        };
        const float invalid[] = {NAN, INFINITY, -INFINITY};
        /* Use explicit pointers to actual members, not pointer arithmetic across
         * struct members (the C language does not make those an array). */
        for (int kind = 0; kind < 2; kind++) {
            for (int field = 0; field < (kind ? 11 : 4); field++) {
                for (int j = 0; j < 3; j++) {
                    ame_cam_desc d = kind ? base3 : base2;
                    float *p3[] = {&d.pos.x, &d.pos.y, &d.pos.z,
                                   &d.look.x, &d.look.y, &d.look.z,
                                   &d.up.x, &d.up.y, &d.up.z, &d.zn, &d.zf};
                    float *p2[] = {&d.pos.x, &d.pos.y, &d.zn, &d.zf};
                    *(kind ? p3[field] : p2[field]) = invalid[j];
                    ame_clear_error();
                    ame_camera bad = camera_make(&d);
                    UT_ASSERTF(bad.kind == AME_CAM_INVALID,
                               "kind %d field %d invalid value %d accepted", kind, field, j);
                    UT_ASSERTF(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT,
                               "kind %d field %d invalid value %d lacked error", kind, field, j);
                    for (int k = 0; k < 16; k++)
                        UT_ASSERTF(bad.vp.m[k] == 0 && bad.vp_inv.m[k] == 0,
                                   "rejection retained matrix data");
                }
            }
        }
        /* A zero or parallel up works via the existing fallback; unused 2D
         * fields have never influenced a mapping and must not become required. */
        base3.up = ame_v3_(0, 0, 0);
        ame_clear_error();
        ame_camera zero_up = camera_make(&base3);
        UT_ASSERT(zero_up.kind == AME_CAM_PERSP3D);
        UT_ASSERT(ame_last_error_code() == AME_ERR_OK);
        base2.pos.z = NAN; base2.look = ame_v3_(NAN, NAN, NAN);
        base2.up = ame_v3_(NAN, NAN, NAN); base2.fov_deg = NAN;
        ame_clear_error();
        ame_camera unused = camera_make(&base2);
        UT_ASSERT(unused.kind == AME_CAM_ORTHO2D);
        UT_ASSERT(ame_last_error_code() == AME_ERR_OK);
        float xy[2]; camera_screen_y_down_to_world_y_up(&unused, 0, 0, xy);
        UT_ASSERT(isfinite(xy[0]) && isfinite(xy[1]));
    }
    UT_OK();

    UT_CASE("queries refuse a camera whose used fields became non-finite");
    {
        ame_cam_desc d = {
            .kind = AME_CAM_PERSP3D, .pos = {0,3,4}, .look = {0,0,0},
            .up = {0,1,0}, .fov_deg = 50, .zn = 0.1f, .zf = 100,
            .zoom = 1, .snap = 0, .vw = 1280, .vh = 720,
        };
        ame_camera c = camera_make(&d);
        c.look.x = NAN; /* cameras should be read-only; guards handle bad values */
        float o[3] = {1,1,1}, r[3] = {1,1,1};
        ame_clear_error(); camera_screen_ray(&c, 100, 100, o, r);
        UT_ASSERT(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT);
        UT_ASSERT(o[0] == 0 && o[1] == 0 && o[2] == 0);
        UT_ASSERT(r[0] == 0 && r[1] == 0 && r[2] == 0);
    }
    UT_OK();
    UT_CASE("ortho zoom must leave at least one world pixel in each dimension");
    {
        ame_cam_desc d = { .kind = AME_CAM_ORTHO2D,
            .pos = {0,0,0}, .look = {0,0,0}, .up = {0,0,0},
            .fov_deg = 0, .zn = -1, .zf = 1, .zoom = 1, .snap = 0,
            .vw = 100, .vh = 50 };
        /* Each dimension can independently become zero after integer division. */
        const int sizes[3][3] = {{100,50,51}, {50,100,51}, {50,50,51}};
        for (int i=0; i<3; i++) {
            d.vw=sizes[i][0]; d.vh=sizes[i][1]; d.zoom=sizes[i][2];
            ame_clear_error(); ame_camera bad = camera_make(&d);
            UT_ASSERTF(bad.kind == AME_CAM_INVALID,
                       "vw=%d vh=%d zoom=%d: zero world extent accepted",
                       d.vw,d.vh,d.zoom);
            UT_ASSERT(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT);
            for (int j=0; j<16; j++)
                UT_ASSERT(bad.vp.m[j] == 0 && bad.vp_inv.m[j] == 0);
        }
        /* Equality with the smaller dimension is legal: quotient is one. */
        d.vw=100; d.vh=50; d.zoom=50;
        ame_clear_error(); ame_camera edge = camera_make(&d);
        UT_ASSERT(edge.kind == AME_CAM_ORTHO2D);
        UT_ASSERT(ame_last_error_code() == AME_ERR_OK);
        for (int j=0; j<16; j++)
            UT_ASSERT(isfinite(edge.vp.m[j]) && isfinite(edge.vp_inv.m[j]));
        UT_ASSERT(edge.vp.m[0] == 1.0f && edge.vp.m[5] == 2.0f);

        /* Perspective does not build an ortho projection: retain its existing
         * zoom behavior rather than imposing a new viewport-sized limit. */
        d.kind=AME_CAM_PERSP3D; d.pos=ame_v3_(0,3,4); d.look=ame_v3_(0,0,0);
        d.up=ame_v3_(0,1,0); d.fov_deg=50; d.zn=.1f; d.zf=100; d.zoom=101;
        ame_clear_error(); ame_camera p = camera_make(&d);
        UT_ASSERT(p.kind == AME_CAM_PERSP3D);
        UT_ASSERT(ame_last_error_code() == AME_ERR_OK);
        for (int j=0; j<16; j++)
            UT_ASSERT(isfinite(p.vp.m[j]) && isfinite(p.vp_inv.m[j]));
    }
    UT_OK();

    UT_CASE("queries reject a malformed ortho camera with zero world extent");
    {
        ame_cam_desc d = { .kind=AME_CAM_ORTHO2D,
            .pos={0,0,0}, .look={0,0,0}, .up={0,0,0}, .fov_deg=0,
            .zn=-1, .zf=1, .zoom=1, .snap=0, .vw=100, .vh=50 };
        ame_camera c = camera_make(&d);
        c.zoom=51; /* value should be read-only; simulate a malformed camera */
        float x=7, y=7, a[2]={7,7}, o[3]={7,7,7}, r[3]={7,7,7};
        ame_clear_error(); camera_world_origin_y_up(&c,&x,&y);
        UT_ASSERT(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT);
        UT_ASSERT(x == 0 && y == 0);
        x=7; y=7; ame_clear_error(); camera_world_top_left_y_up(&c,&x,&y);
        UT_ASSERT(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT);
        UT_ASSERT(x == 0 && y == 0);
        ame_clear_error(); camera_screen_y_down_to_world_y_up(&c,10,20,a);
        UT_ASSERT(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT);
        UT_ASSERT(a[0] == 0 && a[1] == 0);
        a[0]=7; a[1]=7; ame_clear_error();
        camera_world_y_up_to_screen_y_down(&c,10,20,a);
        UT_ASSERT(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT);
        UT_ASSERT(a[0] == 0 && a[1] == 0);
        ame_clear_error(); camera_screen_ray(&c,10,20,o,r);
        UT_ASSERT(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT);
        UT_ASSERT(o[0] == 0 && o[1] == 0 && o[2] == 0);
        UT_ASSERT(r[0] == 0 && r[1] == 0 && r[2] == 0);
    }
    UT_OK();
    return ut_done("test_camera");
}
