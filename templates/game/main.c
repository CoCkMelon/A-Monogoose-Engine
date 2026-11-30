#include <ame/ame_all.h>

static ame_camera camera;
static ame_cam_desc cam_desc;   /* setup state: the ONE source of truth */
static ame_text_layout hud;     /* baked once per resize: text is not re-laid
                                 * out per frame unless its string changes */
static int hud_pass;             /* a pass with its OWN view: px-space content
                                 * that does not move with the world camera */

int app_init(void) {
    cam_desc = (ame_cam_desc){ .kind = AME_CAM_ORTHO2D, .vw = 800, .vh = 600,
        .pos = { 400, 300, 0 },     /* view centre = window centre */
        .zn = -1000, .zf = 1000, .zoom = 1, .snap = 1 };  /* snap: crisp text */
    camera = camera_make(&cam_desc);
    ame_rp_desc rd = { .width = 800, .height = 600, .max_quads = 16384,
        .clear = { 0.08f, 0.09f, 0.12f, 1.0f },
        .depth_test = true, .blend = true, .cam = camera };
    if (rp_init(&rd) != 0) { ame_log_last_error(); return 1; }
    if (!in_bind_key(AME_ACT_CONFIRM, AME_KEY_SPACE) || !in_bind_key(AME_ACT_CANCEL, AME_KEY_ESCAPE))
        return 1;
    if (text_init(true) < 0) return 1;   /* true: nearest sampling, crisp px */
    /* order sorts ASCENDING and pass 0 sits at AME_RP_ORDER_DEFAULT (1000): a
     * HUD above the world needs > 1000. This was -1: drawn FIRST, underneath. */
    hud_pass = rp_pass_create(&(ame_rp_pass_desc){ .kind = AME_RP_PASS_TEXTURED, .order = AME_RP_ORDER_DEFAULT + 100 });
    app_resize(rd.width, rd.height);
    return 0;
}

/* VARIABLE mode: app_step(dt) runs once per rendered frame and NO logic
 * thread is created. A real-time game returns ame_loop_defaults() with
 * .hz/.max_steps set (FIXED) and implements app_fixed() instead. */
ame_loop_desc app_loop(void) { return (ame_loop_desc){ .mode = AME_LOOP_VARIABLE }; }

int app_step(float dt) { (void)dt; return in_pressed(AME_ACT_CANCEL); }

void app_resize(int w, int h) {
    /* MUST rebuild the projection (app.h). A camera is a VALUE, so re-make
     * it from the descriptor instead of mutating it in place. */
    cam_desc.vw = w; cam_desc.vh = h; cam_desc.pos = ame_v3_(w * 0.5f, h * 0.5f, 0);
    camera = camera_make(&cam_desc); rp_viewport(w, h); rp_set_camera(&camera);
    text_layout_plain("hello", (float)w, AME_TEXT_ALIGN_C, 1.0f, AME_FONT_PIXEL, &hud);
    ame_m4 o = ame_m4_ortho_px_y_up((float)w, (float)h, -1, 1); /* px space */
    rp_pass_view(hud_pass, o.m);
}

int app_render(void) {
    rp_begin_frame();
    rp_push_sprite(&(ame_rp_sprite){
        .tex = rp_white_texture(), .x = 320, .y = 240, .w = 160, .h = 120,
        .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
        .tint = { 0.2f, 0.65f, 0.95f, 1.0f }, .layer = 0, .rot = 0.2f });
    rp_pass_begin(&(ame_rp_pass_frame){ .pass = hud_pass }); /* HUD, no camera */
    ame_text_draw(&(ame_text_draw_arg){
        .layout = &hud, .x = 24, .y = 24, .angle = 0.35f, /* tilted label */
        .tint = { 1, 1, 1, 1 },          /* tint[3] = 0 draws nothing */
        .layer = 1, .face = AME_FONT_PIXEL });
    rp_end_frame();
    return 0;
}
