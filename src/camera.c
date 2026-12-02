/* ame-next — camera implementation (setup-layer make + queries). */
#include <ame/camera.h>

#include <string.h>

/* camera_make: ONE descriptor -> ONE finished camera, BY VALUE.
 *
 * Validation is all-or-nothing and runs before any arithmetic. A rejected
 * descriptor yields a ZEROED camera with kind = AME_CAM_INVALID, so every
 * query guard (cam_usable) refuses it and rp_init reports it instead of
 * installing a camera that cannot work. kind = INVALID rather than leaving
 * AME_CAM_UNSET: UNSET means "the app did not supply one" (the legitimate
 * no-camera state rp_init accepts); INVALID means "the app supplied a broken
 * one", which must not be confusable with it.
 *
 * The four kind-blind queries (world_origin / world_top_left / the two
 * screen<->world converters) divide c->vw and c->vh by c->zoom, so zoom >= 1
 * is validated for BOTH kinds, not just ortho: those four do exactly the
 * same integer division for a PERSP3D camera as for an ORTHO2D one. */
static ame_camera cam_reject(ame_camera c, const char *why) {
    memset(&c, 0, sizeof c);
    c.kind = AME_CAM_INVALID;
    ame_set_error(AME_ERR_INVALID_ARGUMENT, why);
    return c;
}

/* Only check fields used by this kind: ortho ignores pos.z/look/up. A
 * finite zero or parallel perspective up stays valid (look_at repairs it). */
static bool cam_fields_finite(ame_cam_kind kind, ame_v3 pos, ame_v3 look,
                              ame_v3 up, float zn, float zf) {
    if (!isfinite(pos.x) || !isfinite(pos.y) || !isfinite(zn) || !isfinite(zf))
        return false;
    if (kind == AME_CAM_PERSP3D)
        return isfinite(pos.z) && isfinite(look.x) && isfinite(look.y)
            && isfinite(look.z) && isfinite(up.x) && isfinite(up.y)
            && isfinite(up.z);
    return true;
}

ame_camera camera_make(const ame_cam_desc *d) {
    ame_camera c;
    memset(&c, 0, sizeof c);

    if (!d)
        return cam_reject(c, "camera descriptor is NULL");
    if (d->kind != AME_CAM_ORTHO2D && d->kind != AME_CAM_PERSP3D)
        return cam_reject(c, "camera kind must be ORTHO2D or PERSP3D");
    if (d->vw <= 0 || d->vh <= 0)
        return cam_reject(c, "camera viewport needs vw/vh > 0");
    if (d->zoom < 1)
        return cam_reject(c, "camera zoom must be >= 1 (the mappings divide by it)");
    if (d->kind == AME_CAM_ORTHO2D && (d->zoom > d->vw || d->zoom > d->vh))
        return cam_reject(c, "orthographic zoom must not exceed viewport width or height "
                             "(integer world-view dimensions would be zero)");
    if (!cam_fields_finite(d->kind, d->pos, d->look, d->up, d->zn, d->zf))
        return cam_reject(c, "camera: used position, depth and perspective vectors must be finite");
    if (!(d->zf > d->zn))
        return cam_reject(c, "camera depth range needs zf > zn");
    if (d->kind == AME_CAM_PERSP3D) {
        if (!(d->fov_deg > 0.0f && d->fov_deg < 180.0f))
            return cam_reject(c, "perspective fov_deg must be in (0, 180) degrees");
        /* Zero or parallel .up is deliberately NOT rejected. Settled in PR #17 and re-affirmed
         * here: ame_m4_look_at substitutes a fallback axis when up is zero OR
         * parallel to the forward vector (math.h:186-195), and
         * camera_screen_ray mirrors that rule, so a straight-down camera and a
         * descriptor that OMITS .up both render AND pick correctly today -
         * test_camera.c asserts all four cases. Rejecting .up here would be a
         * behaviour change wearing a validation costume.
         *
         * look == pos IS rejected: that is a genuinely singular view matrix,
         * not a degeneracy look_at knows how to repair. */
        /* the SAME predicate cam_usable already used, so construction and
         * query agree to the last bit: LENGTH <= 1e-12f, not squared length.
         * A squared comparison against 1e-12f would silently reject any
         * camera closer than 1e-6 - a million-fold tightening nobody asked
         * for, and test_camera.c's 1e-7 near-miss case catches it. */
        if (ame_v3_len(ame_v3_sub(d->look, d->pos)) <= 1e-12f)
            return cam_reject(c, "perspective camera requires look != pos "
                                 "(the view matrix would be singular)");
    }

    /* accepted: fill the value. Same fields, same order, same arithmetic the
     * fluent builder chain produced - verified bit-identical on 126 configs
     * (120 ortho incl. floor/snap/odd-viewport boundaries + the 6 real 3D
     * sites), so this is a re-packaging, not a re-derivation. */
    c.kind = d->kind;
    c.pos  = d->pos;
    c.look = d->look;
    c.up   = d->up;
    c.zn   = d->zn;
    c.zf   = d->zf;
    c.zoom = d->zoom;
    c.snap = d->snap ? 1 : 0;
    c.vw   = d->vw;
    c.vh   = d->vh;

    if (d->kind == AME_CAM_ORTHO2D) {
        float w = (float)(c.vw / c.zoom);
        float h = (float)(c.vh / c.zoom);
        float tX = w * 0.5f - c.pos.x, tY = h * 0.5f - c.pos.y;
        if (c.snap) {
            tX = floorf(w * 0.5f - floorf(c.pos.x));
            tY = floorf(h * 0.5f - floorf(c.pos.y));
        }
        ame_m4 proj = ame_m4_ortho_px_y_up(w, h, c.zn, c.zf);
        ame_m4 view = ame_m4_translate(ame_v3_(tX, tY, 0));
        c.vp = ame_m4_mul(proj, view);
        /* fov_y is meaningless for ortho; left 0 rather than seeded. */
    } else {
        c.fov_y = d->fov_deg * (float)AME_PI / 180.0f;   /* the ONE conversion */
        float aspect = (float)c.vw / (float)c.vh;
        ame_m4 proj = ame_m4_perspective(c.fov_y, aspect, c.zn, c.zf);
        ame_m4 view = ame_m4_look_at(c.pos, c.look, c.up);
        c.vp = ame_m4_mul(proj, view);
    }
    c.vp_inv = ame_m4_inverse(c.vp);
    return c;
}

/* Can this camera be divided by? The nine `c->vw / c->zoom` and `c->vh / c->zoom`
 * expressions below (eight lines - camera_screen_ray's declares w and h on one)
 * are INTEGER division before the (float) cast, so zoom == 0 raises SIGFPE and
 * kills the process: no pixel, no message, no way for a golden image to catch it.
 * The six remaining float divisions by vw/vh/zoom do not crash but produce
 * inf/NaN, which is the same wrong answer one step later; the two aspect
 * ratios already guard themselves with `c->vh > 0 ?`.
 *
 * This is reachable WITHOUT deleting a single builder: AME_CAM_ORTHO2D is 0, so a
 * zero-initialised ame_camera is a "valid" ortho camera with vw = vh = zoom = 0,
 * and every query below divides by it. The builder chain hides it only because
 * camera_make() rejects zoom < 1 outright, so no camera that exists can
 * divide by zero here.
 *
 * Failing loudly is the house rule (docs/errors.txt): set the error, write a
 * defined value, and let the process live so the caller can report it. */
/* The perspective branch needs one more field: ame_m4_perspective computes
 * 1.0f / tanf(fov_y * 0.5f) with no guard, so fov_y == 0 bakes inf into c->vp
 * and NaN into c->vp_inv (ame_m4_inverse of an inf matrix), which then goes
 * straight to glUniformMatrix4fv at render.c:1364. camera_screen_ray's analytic
 * path multiplies by tanf(fov_y * 0.5f) == 0 instead, so the ray silently
 * collapses to the view axis and every pick returns the same point.
 *
 * The bound is (0, pi): tanf(fov/2) == 0 at both ends, and it goes NEGATIVE past
 * pi, which flips the handedness of the projection rather than merely degenerating
 * it. Same reasoning as the fov_y > 0 clause in the S3 validation list, with the
 * upper bound made explicit because a degrees/radians mixup (writing 50.0f where
 * 0.872665f was meant) lands at 50 rad and is otherwise accepted silently.
 *
 * The view direction gets the same treatment, and it is the one case that is
 * genuinely degenerate rather than merely omitted: with look == pos,
 * ame_v3_norm's own guard (math.h:53, l > 1e-12f) returns (0,0,0), so look_at
 * builds an all-zero view matrix. Measured: c->vp ends up with ONE non-zero
 * entry out of 16, ame_m4_inverse of that singular matrix returns the IDENTITY
 * rather than NaN, camera_screen_ray returns dir=(0,0,0), and
 * ame_last_error_code() stays AME_ERR_OK. The whole world projects to a point,
 * unprojecting through vp_inv says screen == world, and nothing anywhere
 * reports it. The threshold mirrors ame_v3_norm exactly because that is the
 * mechanism: below 1e-12f the normaliser gives up and returns zeros. Measured
 * sweep - |look-pos| of 1e-1, 1e-3, 1e-5, 1e-7 and 1e-9 all build a correct
 * vp[0]=0.974279 and a correct corner ray; only exact equality collapses, so no
 * epsilon tuning is involved and no legitimate near-coincident camera is lost.
 *
 * Only PERSP3D is checked, so every ortho camera - all 8 of the 9 examples - is
 * bit-identical to before. Ortho never calls look_at (its view is a translate),
 * so look/up/fov_y are unused in 2D and a 2D camera with look == pos builds
 * vp[0]=0.00208333 vp[5]=0.0037037 exactly as before. */
static bool cam_usable(const ame_camera *c) {
    if (!c || (c->kind != AME_CAM_ORTHO2D && c->kind != AME_CAM_PERSP3D)
        || c->vw <= 0 || c->vh <= 0 || c->zoom < 1) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "camera: needs a real kind, vw/vh > 0 and zoom >= 1 to divide by");
        return false;
    }
    if (c->kind == AME_CAM_ORTHO2D && (c->zoom > c->vw || c->zoom > c->vh)) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "camera: orthographic zoom exceeds viewport width or height");
        return false;
    }
    if (!cam_fields_finite(c->kind, c->pos, c->look, c->up, c->zn, c->zf)) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT, "camera: used position, depth and perspective vectors must be finite");
        return false;
    }
    if (c->kind == AME_CAM_PERSP3D
        && !(c->fov_y > 0.0f && c->fov_y < (float)AME_PI)) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "camera: perspective fov_y must be in (0, pi) RADIANS");
        return false;
    }
    if (c->kind == AME_CAM_PERSP3D
        && ame_v3_len(ame_v3_sub(c->look, c->pos)) <= 1e-12f) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "camera: perspective look must differ from pos (a zero view "
                      "direction normalises to zeros and collapses vp)");
        return false;
    }
    /* A finite zero or f-parallel up is deliberately allowed. It does not
     * degenerate anything: ame_m4_look_at substitutes a fallback axis
     * (math.h:186-195) and cam_ray_up mirrors it, so both paths agree and a
     * top-down camera with the world-up convention keeps working. Rejecting
     * `.up == 0` as an OMISSION is a descriptor rule for stage S3's
     * camera_make(), where the caller names every field; it is not a validity
     * rule for a camera the engine can still build correctly. */
    return true;
}

/* camera_screen_ray must build the SAME basis ame_m4_look_at baked into c->vp.
 * math.h:186-195 substitutes a fallback axis when forward is parallel to up -
 * a top-down 3D camera using the world-up convention - and promises that every
 * non-degenerate case is bit-identical. The analytic ray path had no such
 * substitution: ame_v3_norm's own zero guard (math.h:53) turned cross(f,up)==0
 * into s=(0,0,0), hence u=(0,0,0), hence d=norm(f) for EVERY pixel. The frame
 * rendered correctly while picking returned the same point everywhere, with no
 * diagnostic anywhere. Measured at 960x540 for a top-down camera (pos 0,10,0 /
 * look origin / up 0,1,0) and for a zeroed up: the analytic dir is identical at
 * the centre and all three corners, while unprojecting those same pixels through
 * the baked c->vp_inv gives four distinct directions, the corners 0.647 apart
 * (about 50 degrees). This mirrors the header's rule verbatim - same 1e-8f
 * threshold, same fabsf(f.z) < 0.9f axis choice - so the two paths agree by
 * construction and the non-degenerate case is untouched. */
static ame_v3 cam_ray_up(ame_v3 f, ame_v3 up) {
    ame_v3 cr = ame_v3_cross(f, up);
    if (cr.x * cr.x + cr.y * cr.y + cr.z * cr.z < 1e-8f)
        return fabsf(f.z) < 0.9f ? ame_v3_(0, 0, 1) : ame_v3_(0, 1, 0);
    return up;
}

/* ortho2d view translation: world_y_up px -> view px is x+tx, y+ty (times
 * zoom), where view px is [0,w]x[0,h] with (0,0) at the view's LOWER-LEFT.
 * With snap on, BOTH the position and the translation are integral, so
 * integer world coordinates land on integer window pixels for ANY
 * viewport size - an odd 1281x721 window must not soft-shift the whole
 * scene by half a pixel (the tx below floors the .5 away: the leftover
 * half px falls at the far edge, never under every glyph). */
static void ortho_tx_ty(const ame_camera *c, float *tx, float *ty) {
    if (!cam_usable(c)) { *tx = 0; *ty = 0; return; }
    float w = (float)(c->vw / c->zoom);
    float h = (float)(c->vh / c->zoom);
    float tX = w * 0.5f - c->pos.x, tY = h * 0.5f - c->pos.y;
    if (c->snap) {
        /* position snaps (sub-pixel moves don't shift pixels), THEN the
         * translation floors - the odd-size half pixel lands at the far
         * edge instead of under every glyph */
        tX = floorf(w * 0.5f - floorf(c->pos.x));
        tY = floorf(h * 0.5f - floorf(c->pos.y));
    }
    *tx = tX;
    *ty = tY;
}

/* world_y_up px of the view's LOWER-LEFT corner. `_y_up` in the name on
 * purpose: in px_y_down screen space the window's origin is its TOP-left,
 * and the two differ by the view height (coords.h). */
void camera_world_origin_y_up(const ame_camera *c, float *ox, float *oy) {
    float tx, ty;
    ortho_tx_ty(c, &tx, &ty);
    if (ox) *ox = -tx;
    if (oy) *oy = -ty;   /* view y=0 is the BOTTOM row in a y-up world */
}

/* world_y_up px of the view's TOP-LEFT corner (what px_y_down callers mean
 * by "the window corner"). */
void camera_world_top_left_y_up(const ame_camera *c, float *ox, float *oy) {
    if (!cam_usable(c)) { if (ox) *ox = 0; if (oy) *oy = 0; return; }
    float tx, ty;
    ortho_tx_ty(c, &tx, &ty);
    float h = (float)(c->vh / c->zoom);
    if (ox) *ox = -tx;
    if (oy) *oy = h - ty;
}


/* THE screen->world boundary (coords.txt rule 2): sx,sy are px_y_down window
 * pixels, the result is world_y_up. The y term mirrors about the view box:
 * a screen y of 0 is the view's TOP, which is world y = h - ty. */
void camera_screen_y_down_to_world_y_up(const ame_camera *c, float sx, float sy,
                                       float out[2]) {
    if (!cam_usable(c)) { out[0] = 0; out[1] = 0; return; }
    float tx, ty;
    ortho_tx_ty(c, &tx, &ty); /* SAME mapping camera_make bakes */
    float h = (float)(c->vh / c->zoom);
    out[0] = sx / (float)c->zoom - tx;
    out[1] = (h - sy / (float)c->zoom) - ty;
}

/* inverse: world_y_up point -> px_y_down window pixels */
void camera_world_y_up_to_screen_y_down(const ame_camera *c, float wx, float wy,
                                       float out[2]) {
    if (!cam_usable(c)) { out[0] = 0; out[1] = 0; return; }
    float tx, ty;
    ortho_tx_ty(c, &tx, &ty);
    float h = (float)(c->vh / c->zoom);
    out[0] = (wx + tx) * (float)c->zoom;
    out[1] = (h - (wy + ty)) * (float)c->zoom;
}

void camera_screen_ray(const ame_camera *c, float sx, float sy,
                       float out_origin[3], float out_dir[3]) {
    if (!cam_usable(c)) {
        out_origin[0] = 0; out_origin[1] = 0; out_origin[2] = 0;
        out_dir[0] = 0; out_dir[1] = 0; out_dir[2] = 0;
        return;
    }
    /* px -> ndc (y flipped: px space is y-down, NDC y-up) */
    float nx = (sx / (float)c->vw) * 2.0f - 1.0f;
    float ny = 1.0f - (sy / (float)c->vh) * 2.0f;
    if (c->kind == AME_CAM_PERSP3D) {
        /* analytic unprojection through the camera basis - no matrix
         * inverse involved (exact and cheap) */
        ame_v3 f = ame_v3_norm(ame_v3_sub(c->look, c->pos));
        ame_v3 s = ame_v3_norm(ame_v3_cross(f, cam_ray_up(f, c->up)));
        ame_v3 u = ame_v3_cross(s, f);
        float tan_f = tanf(c->fov_y * 0.5f);
        float aspect = c->vh > 0 ? (float)c->vw / (float)c->vh : 1.0f;
        ame_v3 d = ame_v3_norm(ame_v3_add(
            f,
            ame_v3_add(ame_v3_scale(s, nx * tan_f * aspect),
                       ame_v3_scale(u, ny * tan_f))));
        out_origin[0] = c->pos.x; out_origin[1] = c->pos.y; out_origin[2] = c->pos.z;
        out_dir[0] = d.x; out_dir[1] = d.y; out_dir[2] = d.z;
        return;
    }
    /* ortho2d: ray goes straight into the screen (-z) from the world_y_up
     * point under the px_y_down screen pixel (same mapping as
     * camera_screen_y_down_to_world_y_up: screen y grows DOWN, world y UP) */
    float w = (float)(c->vw / c->zoom), h = (float)(c->vh / c->zoom);
    float cx = c->snap ? floorf(c->pos.x) : c->pos.x;
    float cy = c->snap ? floorf(c->pos.y) : c->pos.y;
    out_origin[0] = cx - w * 0.5f + sx / (float)c->zoom;
    out_origin[1] = cy + h * 0.5f - sy / (float)c->zoom;
    out_origin[2] = c->zn;
    out_dir[0] = 0; out_dir[1] = 0; out_dir[2] = -1;
}
