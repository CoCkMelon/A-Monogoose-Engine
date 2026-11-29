/* S1 probe: app installs a camera (via rp_init desc or rp_set_camera)
 * WITHOUT implementing app_resize. Must fail loudly at startup. */
#include <ame/ame_all.h>
#include <stdlib.h>
#include <string.h>

ame_loop_desc app_loop(void) {
    return (ame_loop_desc){ .mode = AME_LOOP_VARIABLE };
}

int app_init(void) {
    ame_camera cam;
    cam = camera_make(&(ame_cam_desc){
        .kind = AME_CAM_ORTHO2D,
        .vw = 64, .vh = 64,
        .pos = { 32.0f, 32.0f, 0.0f },
        .zn = -1000.0f, .zf = 1000.0f,
        .zoom = 1,
        .snap = 1,
    });

    const char *mode = getenv("PROBE_CAMERA_MODE");
/* the two modes differ ONLY in how the camera reaches the renderer:
     * descriptor field here, rp_set_camera below */
    int via_desc = !mode || strcmp(mode, "desc") == 0;
    ame_rp_desc d = {
        .width = 64, .height = 64,
        .max_quads = 16384,
        .clear = { 0.08f, 0.09f, 0.12f, 1.0f },
        .cam = via_desc ? cam : (ame_camera){ 0 },  /* .cam is a VALUE, not a call */
        .depth_test = true,
        .blend = true,
    };
    if (rp_init(&d) != 0)
        return 1;
    if (mode && strcmp(mode, "set_camera") == 0)
        rp_set_camera(&cam);
    return 0;
}

int app_step(float dt) {
    (void)dt;
    ame_request_quit();
    return 0;
}

int app_render(void) {
    rp_begin_frame();
    rp_end_frame();
    return 0;
}
