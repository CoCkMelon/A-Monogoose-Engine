/* ame-next — third-person follow camera (follow.h, S18 / WP7).
 *
 * Assembly on geometry + camera_make only. The occlusion cast is
 * SOLID-only: candidates from the broadphase, exact per-shape rays
 * (ame_geo_ray_shape), nearest SOLID wins - a trigger volume between the
 * player and the camera is a volume, not a wall, and must not occlude.
 *
 * Arm rule (follow.h): shrink INSTANTLY to the clear distance on a hit,
 * grow SMOOTHLY toward the target at return_speed. One rule covers both
 * "pull in on hit" and "smooth return".
 */
#include <ame/error.h>
#include <ame/follow.h>
#include <ame/geometry.h>

#include <math.h>
#include <string.h>

#define F_MAX_CAND 32

#if AME_DIM != 3

/* the follow camera is 3D-only: a side-scroller has no spring arm */
ame_error_code ame_follow_make(ame_follow *out, const ame_follow_desc *d,
                               const float target_pos[3], float yaw,
                               float pitch) {
    (void)out; (void)d; (void)target_pos; (void)yaw; (void)pitch;
    ame_set_error(AME_ERR_INVALID_ARGUMENT,
                  "ame_follow_make: the follow camera is 3D-only "
                  "(AME_2D has no spring arm)");
    return AME_ERR_INVALID_ARGUMENT;
}

void ame_follow_look(ame_follow *f, const ame_follow_desc *d,
                     float dyaw, float dpitch) {
    (void)f; (void)d; (void)dyaw; (void)dpitch;
    ame_set_error(AME_ERR_INVALID_ARGUMENT,
                  "ame_follow_look: the follow camera is 3D-only");
}

unsigned ame_follow_update(ame_follow *f, const ame_follow_desc *d,
                           const float target_pos[3], int vw, int vh,
                           float dt) {
    (void)f; (void)d; (void)target_pos; (void)vw; (void)vh; (void)dt;
    ame_set_error(AME_ERR_INVALID_ARGUMENT,
                  "ame_follow_update: the follow camera is 3D-only");
    return 0;
}

#else /* AME_DIM == 3 */

/* the view direction (camera -> pivot): yaw about +y, pitch the elevation */
static void f_dir(float yaw, float pitch, float out[3]) {
    float cp = cosf(pitch);
    out[0] = sinf(yaw) * cp;
    out[1] = sinf(pitch);
    out[2] = cosf(yaw) * cp;
}

/* nearest SOLID hit along the pivot -> end segment (triggers and hazards
 * never occlude). On hit, *t_out is the world distance from the pivot. */
static bool f_occlude(const float pivot[3], const float end[3], float *t_out) {
    ame_ray r;
    float seglen2 = 0.0f;
    for (int i = 0; i < 3; i++) {
        r.o[i] = pivot[i];
        r.d[i] = end[i] - pivot[i];
        seglen2 += r.d[i] * r.d[i];
    }
    r.tmax = 1.0f; /* t is measured in |d| units (geometry.h) */
    float seglen = sqrtf(seglen2);
    float mn[3], mx[3];
    for (int i = 0; i < 3; i++) {
        mn[i] = pivot[i] < end[i] ? pivot[i] : end[i];
        mx[i] = pivot[i] > end[i] ? pivot[i] : end[i];
    }
    ame_aabb box;
    for (int i = 0; i < 3; i++) {
        box.c[i] = (mn[i] + mx[i]) * 0.5f;
        box.h[i] = (mx[i] - mn[i]) * 0.5f + 1e-3f;
    }
    int cand[F_MAX_CAND];
    int n = ame_geo_overlap_world(box, cand, F_MAX_CAND);
    if (n > F_MAX_CAND)
        n = F_MAX_CAND;
    bool hit = false;
    float best = 1e30f;
    for (int j = 0; j < n; j++) {
        if (!(ame_geo_shape_flags(cand[j]) & AME_GEO_FLAG_SOLID))
            continue;
        ame_hit h;
        if (!ame_geo_ray_shape(cand[j], r, &h))
            continue;
        float t = h.t * seglen; /* |d| units -> world */
        if (t < best) {
            best = t;
            hit = true;
        }
    }
    if (hit)
        *t_out = best;
    return hit;
}

ame_error_code ame_follow_make(ame_follow *out, const ame_follow_desc *d,
                               const float target_pos[3], float yaw,
                               float pitch) {
    if (!out || !d || !target_pos) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "ame_follow_make: null argument");
        return AME_ERR_INVALID_ARGUMENT;
    }
    if (!(d->arm_length > 0.0f)) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "ame_follow_make: arm_length must be > 0");
        return AME_ERR_INVALID_ARGUMENT;
    }
    if (!(d->pitch_min_deg > -90.0f) || !(d->pitch_min_deg <= 0.0f)) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "ame_follow_make: pitch_min_deg must be in (-90, 0]");
        return AME_ERR_INVALID_ARGUMENT;
    }
    if (!(d->pitch_max_deg >= 0.0f) || !(d->pitch_max_deg < 90.0f)) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "ame_follow_make: pitch_max_deg must be in [0, 90)");
        return AME_ERR_INVALID_ARGUMENT;
    }
    if (!(d->fov_deg > 0.0f) || !(d->fov_deg < 180.0f)) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "ame_follow_make: fov_deg must be in (0, 180)");
        return AME_ERR_INVALID_ARGUMENT;
    }
    if (!(d->zf > d->zn)) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "ame_follow_make: zf must exceed zn (the s3a/s7 guard)");
        return AME_ERR_INVALID_ARGUMENT;
    }
    if (!(d->return_speed > 0.0f)) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "ame_follow_make: return_speed must be > 0");
        return AME_ERR_INVALID_ARGUMENT;
    }
    if (!(d->skin > 0.0f)) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "ame_follow_make: skin must be > 0");
        return AME_ERR_INVALID_ARGUMENT;
    }
    memset(out, 0, sizeof *out);
    out->yaw = yaw;
    out->pitch = pitch;
    float pmin = d->pitch_min_deg * 3.14159265358979f / 180.0f;
    float pmax = d->pitch_max_deg * 3.14159265358979f / 180.0f;
    if (out->pitch < pmin)
        out->pitch = pmin;
    if (out->pitch > pmax)
        out->pitch = pmax;
    out->arm = d->arm_length;
    return AME_ERR_OK;
}

void ame_follow_look(ame_follow *f, const ame_follow_desc *d,
                     float dyaw, float dpitch) {
    if (!f || !d) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT, "ame_follow_look: null");
        return;
    }
    f->yaw += dyaw;
    f->pitch += dpitch;
    float pmin = d->pitch_min_deg * 3.14159265358979f / 180.0f;
    float pmax = d->pitch_max_deg * 3.14159265358979f / 180.0f;
    if (f->pitch < pmin)
        f->pitch = pmin;
    if (f->pitch > pmax)
        f->pitch = pmax;
}

unsigned ame_follow_update(ame_follow *f, const ame_follow_desc *d,
                           const float target_pos[3], int vw, int vh,
                           float dt) {
    if (!f || !d || !target_pos) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT, "ame_follow_update: null");
        return 0;
    }
    float pivot[3];
    pivot[0] = target_pos[0];
    pivot[1] = target_pos[1] + d->arm_height;
    pivot[2] = target_pos[2];

    float dir[3];
    f_dir(f->yaw, f->pitch, dir);
    float desired[3];
    for (int i = 0; i < 3; i++)
        desired[i] = pivot[i] - dir[i] * d->arm_length;

    unsigned flags = 0;
    float target_arm = d->arm_length;
    float hit_t;
    if (f_occlude(pivot, desired, &hit_t)) {
        target_arm = hit_t - d->skin;
        if (target_arm < d->skin)
            target_arm = d->skin;
        if (target_arm > d->arm_length)
            target_arm = d->arm_length;
        flags |= AME_FOLLOW_OCCLUDED;
    }
    if (target_arm < f->arm) {
        f->arm = target_arm; /* pull in on hit: instant */
    } else if (target_arm > f->arm) {
        float step = d->return_speed * (dt > 0.0f ? dt : 0.0f);
        f->arm += step; /* smooth return */
        if (f->arm > target_arm)
            f->arm = target_arm;
    }

    float eye[3];
    for (int i = 0; i < 3; i++)
        eye[i] = pivot[i] - dir[i] * f->arm;
    ame_cam_desc cd;
    memset(&cd, 0, sizeof cd);
    cd.kind = AME_CAM_PERSP3D;
    cd.pos.x = eye[0];
    cd.pos.y = eye[1];
    cd.pos.z = eye[2];
    cd.look.x = pivot[0];
    cd.look.y = pivot[1];
    cd.look.z = pivot[2];
    cd.up.x = 0.0f;
    cd.up.y = 1.0f;
    cd.up.z = 0.0f;
    cd.fov_deg = d->fov_deg;
    cd.zn = d->zn;
    cd.zf = d->zf;
    cd.zoom = 1;
    cd.snap = 0;
    cd.vw = vw;
    cd.vh = vh;
    f->cam = camera_make(&cd);
    return flags;
}

#endif /* AME_DIM */
