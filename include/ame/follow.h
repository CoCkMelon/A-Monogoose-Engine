/* ame-next — third-person follow camera (docs/follow.txt, S18 / WP7).
 *
 * A spring-arm camera that tracks a target: yaw/pitch look, an arm that
 * pulls in INSTANTLY on occlusion (a solid between the pivot and the
 * camera) and returns SMOOTHLY when clear. Assembly on the geometry
 * queries (ame_geo_raycast family - only SOLID statics occlude; triggers
 * and hazards are volumes, not walls) and on camera_make, so the zn/zf
 * guards and the invalid-descriptor refusal stay where they were settled
 * (s3a/s7): this module never builds a projection of its own.
 *
 * The two-layer rule: ame_follow_desc is SETUP (one struct literal,
 * validated by ame_follow_make); ame_follow is HOT (yaw/pitch/arm and the
 * finished camera value it produces). Call ame_follow_update with the
 * target position and the viewport - from app_render or the fixed step,
 * with that call's dt. Pure math, no allocation, deterministic.
 *
 * 3D only: AME_2D builds refuse at ame_follow_make (a side-scroller has
 * no spring arm to give this module).
 */
#ifndef AME_FOLLOW_H
#define AME_FOLLOW_H

#include <ame/ame.h>
#include <ame/camera.h>

#ifdef __cplusplus
extern "C" {
#endif

/* SETUP (the two-layer rule): one struct literal per camera style. */
typedef struct {
    float arm_length;     /* pivot -> camera distance (> 0) */
    float arm_height;     /* pivot height above the target pos */
    float pitch_min_deg;  /* view-elevation floor, degrees, in (-90, 0]   */
    float pitch_max_deg;  /* view-elevation ceiling, degrees, in [0, 90) */
    float fov_deg;        /* vertical FOV in DEGREES, (0, 180) */
    float zn, zf;         /* depth range: zf > zn (camera_make re-checks) */
    float return_speed;   /* spring return speed when clear (m/s, > 0) */
    float skin;           /* keep-off distance from an occluder (> 0) */
} ame_follow_desc;

/* HOT: the camera's own state. Plain struct, app-owned. */
typedef struct {
    float     yaw;   /* rotation about +y (radians) */
    float     pitch; /* view elevation (radians, positive = looking up) */
    float     arm;   /* the arm in force (pulled in by occlusion) */
    ame_camera cam;  /* the finished camera, rebuilt by every update */
} ame_follow;

/* what the last ame_follow_update did */
enum {
    AME_FOLLOW_OCCLUDED = 1u << 0, /* an occluder pulled the arm in */
};

/* constructor: validate the descriptor and place the camera on the target
 * at (yaw, pitch). AME_ERR_OK == 0; on error the out is untouched and the
 * diagnostic names the offending field (#218 style). AME_2D builds refuse
 * here: the follow camera is 3D-only. */
ame_error_code ame_follow_make(ame_follow *out, const ame_follow_desc *d,
                               const float target_pos[3], float yaw,
                               float pitch);

/* apply look input (radians, already scaled by the app's sensitivity and
 * deadzone). Pitch clamps to [pitch_min_deg, pitch_max_deg]; yaw is free
 * (the trig wraps it - no unwrapping state to corrupt). */
void ame_follow_look(ame_follow *f, const ame_follow_desc *d,
                     float dyaw, float dpitch);

/* one update: track `target_pos` for dt seconds at viewport vw x vh. The
 * arm pulls in instantly when a SOLID occludes the pivot -> camera line and
 * returns toward arm_length at return_speed. Returns the AME_FOLLOW_*
 * flags. The finished camera is f->cam. */
unsigned ame_follow_update(ame_follow *f, const ame_follow_desc *d,
                           const float target_pos[3], int vw, int vh,
                           float dt);

#ifdef __cplusplus
}
#endif

#endif /* AME_FOLLOW_H */
