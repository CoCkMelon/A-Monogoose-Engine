/* ame-next — ONE camera module for 2D and 3D (loop.txt NAMING, render.txt).
 *
 * A camera is a SETUP-layer value (principles two-layer rule): fill an
 * ame_cam_desc once at init, call camera_make() ONCE to get a finished
 * ame_camera by value, then treat it as read-only every frame. There is no
 * separate build step and no chained setters: a struct-literal descriptor you can name
 * in a literal is a descriptor a reviewer can check in one place, and a
 * field you omit is visible rather than inherited from a constructor's seed.
 * AME_2D builds the pixel-perfect ortho camera; AME_3D the perspective one.
 * There are no camera2d/camera3d files.
 *
 * 2D: integer-snapped position, INTEGER zoom steps only (render.txt rule 4);
 * the 2D world is world_y_up, screens are px_y_down (coords.txt).
 * 3D: position + look + fov; provides screen->ray for picking.
 */
#ifndef AME_CAMERA_H
#define AME_CAMERA_H

#include <ame/ame.h>
#include <ame/math.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum { AME_CAM_UNSET = 0, AME_CAM_ORTHO2D, AME_CAM_PERSP3D,
               AME_CAM_INVALID } ame_cam_kind;

/* ORDER: the enum's zero is AME_CAM_UNSET, so an omitted .kind in a zeroed
 * descriptor is an ERROR rather than a silent 2D camera. Do not renumber. */

typedef struct {
    /* descriptor (setup layer) */
    ame_cam_kind kind;
    ame_v3 pos;        /* 2D: world px; 3D: eye */
    ame_v3 look;       /* 3D only */
    ame_v3 up;         /* 3D only, default (0,1,0) */
    float fov_y;       /* 3D: radians */
    float zn, zf;
    int   zoom;        /* 2D: integer zoom steps (1,2,3..) */
    int   snap;        /* 2D: snap camera position to whole pixels */
    int   vw, vh;      /* viewport px */
    /* computed by camera_make (read-only afterwards) */
    ame_m4 vp;         /* view-projection */
    ame_m4 vp_inv;
} ame_camera;

/* --- setup: ONE descriptor in, ONE finished camera out --------------------
 * Fill the descriptor and call camera_make. Every field the camera needs is
 * named here, so an omission is visible in the literal rather than inherited
 * from a seed. Field tiers (principles.txt): vw/vh/zn/zf/zoom/snap are
 * REQUIRED for both kinds. .up is REQUIRED in the sense that a 3D author
 * should always state it, but a ZERO .up is not rejected: look_at substitutes
 * a fallback axis and camera_screen_ray mirrors that rule, so an omitted .up
 * renders and picks correctly (settled in PR #17, asserted in test_camera.c).
 *
 * Validation is all-or-nothing and happens before any arithmetic: kind must
 * be ORTHO2D or PERSP3D, vw/vh > 0, zoom >= 1, zf > zn; ORTHO2D also
 * requires zoom <= vw and zoom <= vh (integer world-view dimensions stay
 * nonzero); PERSP3D requires fov_deg in (0, 180) with look != pos.
 * Used floating-point fields must be
 * finite: pos.x/y and zn/zf for both kinds; additionally pos.z and all look/up
 * components for PERSP3D. Unused 2D pos.z/look/up/fov_deg are not checked.
 * A finite zero or view-parallel .up remains accepted (see above).
 * A rejected descriptor returns a
 * zeroed camera with kind = AME_CAM_INVALID and sets AME_ERR_INVALID_ARGUMENT
 * (rp_init then reports it: a camera that cannot work is never silently
 * installed). "impossible descriptor" is a caller bug, not a camera mode.
 *
 * fov_deg is DEGREES. The stored ame_camera.fov_y is radians; camera_make is
 * the only place the conversion happens, so a caller never writes a radian
 * value into a field named _deg (which was a 61x zoom-in trap). */
typedef struct {
    ame_cam_kind kind;   /* ORTHO2D or PERSP3D (UNSET/INVALID are rejected) */
    ame_v3 pos;          /* 2D: view CENTRE in world px; 3D: eye */
    ame_v3 look;         /* 3D only: the point looked at (must differ from pos) */
    ame_v3 up;           /* 3D only: e.g. (0,1,0); zero is tolerated */
    float  fov_deg;      /* 3D only: vertical FOV in DEGREES, (0,180) */
    float  zn, zf;       /* depth range; zf > zn */
    int    zoom;         /* >= 1; 2D must also be <= vw and <= vh */
    int    snap;         /* 2D: snap the view to whole pixels */
    int    vw, vh;       /* viewport px, both > 0 */
} ame_cam_desc;

/* Build a finished camera. Returns BY VALUE (196 B: the descriptor plus
 * vp/vp_inv). Never fails silently - see the validation note above. */
ame_camera camera_make(const ame_cam_desc *d);

/* --- queries (pure) -------------------------------------------------------- */

/* 2D WORLD SPACE IS world_y_up (coords.txt): +x right, +y UP, gravity is -y.
 * Screen input is px_y_down (origin = window top-left). These two functions
 * are THE boundary between them; nothing else in the engine flips y.
 *
 * world_y_up px at the view's LOWER-LEFT and TOP-LEFT corners (ortho2d).
 * INTEGRAL whenever the camera snaps - the crisp-text guarantee for any
 * viewport size, in either corner convention. */
void camera_world_origin_y_up(const ame_camera *c, float *ox, float *oy);
void camera_world_top_left_y_up(const ame_camera *c, float *ox, float *oy);

/* px_y_down window px -> world_y_up on the z=0 plane. */
void camera_screen_y_down_to_world_y_up(const ame_camera *c, float sx, float sy,
                                       float out[2]);
/* inverse: world_y_up -> px_y_down window px. */
void camera_world_y_up_to_screen_y_down(const ame_camera *c, float wx, float wy,
                                       float out[2]);

/* 3D: window px -> world-space ray (origin + normalized dir). */
void camera_screen_ray(const ame_camera *c, float sx, float sy,
                       float out_origin[3], float out_dir[3]);

#ifdef __cplusplus
}
#endif

#endif /* AME_CAMERA_H */
