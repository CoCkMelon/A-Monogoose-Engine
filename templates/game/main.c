#include <ame/ame_all.h>

static ame_camera    camera;
static ame_cam_desc camera_desc;   /* setup state: the ONE source of truth */

int app_init(void) {
    camera_desc = (ame_cam_desc){
        .kind = AME_CAM_ORTHO2D,
        .vw = 800, .vh = 600,
        .pos = { 400.0f, 300.0f, 0.0f },   /* view centre = window centre */
        .zn = -1000.0f, .zf = 1000.0f,
        .zoom = 1,
        .snap = 1,                          /* crisp text: whole-pixel view */
    };
    camera = camera_make(&camera_desc);

ame_rp_desc render = {
        .width = 800, .height = 600,
        .max_quads = 16384,
        .cam = camera,
    };
    if (rp_init(&render) != 0) {
        ame_log_last_error();
        return 1;
    }
    if (!in_bind_key(AME_ACT_CONFIRM, AME_KEY_SPACE)
        || !in_bind_key(AME_ACT_CANCEL, AME_KEY_ESCAPE))
        return 1;
    return 0;
}

/* loop declaration (app.h, loop.txt). This template has no simulation
 * clock, so it takes the VARIABLE mode: app_step(dt) is called once per
 * rendered frame with the measured dt, and NO logic thread is created.
 * A real-time game swaps this for:
 *     ame_loop_desc d = ame_loop_defaults();   // FIXED 1000 Hz
 *     d.hz = 120.0; d.max_steps = 2;           // or any rate it wants
 *     return d;
 * and implements app_fixed() instead of app_step(). */
ame_loop_desc app_loop(void) {
    return (ame_loop_desc){ .mode = AME_LOOP_VARIABLE };
}

int app_step(float dt) {
    (void)dt;
    if (in_pressed(AME_ACT_CANCEL))
        return 1;
    return 0;
}

void app_resize(int w, int h) {
    /* app_resize MUST rebuild the projection (app.h): change the descriptor
     * and re-make, never leave a camera sized for the old window. */
    camera_desc.vw = w;
    camera_desc.vh = h;
    camera_desc.pos = ame_v3_(w * 0.5f, h * 0.5f, 0.0f);   /* keep the window centred */
    camera = camera_make(&camera_desc);
    rp_viewport(w, h);
    rp_set_camera(&camera);
}

int app_render(void) {
    rp_begin_frame();
    rp_push_sprite(&(ame_rp_sprite){
        .tex = rp_white_texture(), .x = 320, .y = 240,
        .w = 160, .h = 120, .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
        .tint = { 0.2f, 0.65f, 0.95f, 1.0f }, .layer = 0 });
    rp_end_frame();
    return 0;
}
