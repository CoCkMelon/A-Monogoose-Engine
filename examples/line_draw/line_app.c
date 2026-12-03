/* line_draw — small race-free first example: draw with left, clear with right. */
#include <ame/app.h>
#include <ame/camera.h>
#include <ame/input.h>
#include <ame/render.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_PTS 4096

typedef struct {
    float px[MAX_PTS], py[MAX_PTS];
    int n;
} line_state;
AME_SNAP_DEFINE(line_state)

static line_state g_logic;
static line_state_snap g_snap;
static ame_camera CAM;
static ame_cam_desc CAM_desc;   /* setup state: the ONE source of truth */

/* loop declaration (app.h, loop.txt): this app is stepped at a fixed rate,
 * so dt is exactly 1/hz every call and replays stay frame-rate independent.
 * ame_loop_defaults() = FIXED 1000 Hz, 4-step gate: copy and change hz. */
ame_loop_desc app_loop(void) {
    return ame_loop_defaults();
}

/* WHICH SORT THIS RUN USES (docs/compute_geometry.txt (b)). Read once, at
 * init, and REPORTED rather than inferred - a capture's provenance has to be
 * readable, or "this golden was produced by the GPU sort" is a claim nobody can
 * check.
 *
 * IT DOES NOT TEST THE CAPABILITY ITSELF. An earlier version called
 * rp_caps()->compute_available here and refused early; that is meaningless
 * BEFORE rp_init, which is when the GL loader runs and the caps are learned -
 * measured: it reported "compute unavailable (renderer '(none)')" on a machine
 * that has compute, because nothing had been initialised yet. rp_init is the
 * authority (it refuses RP_SORT_PIPELINE without compute), so this only states
 * the INTENT and app_init reports what actually happened. */
static int line_draw_sort_mode(void) {
    const char *v = getenv("AME_SORT_PIPELINE");
    return (v && v[0] && strcmp(v, "0") != 0) ? RP_SORT_PIPELINE : RP_SORT_CPU;
}

int app_init(void) {
    if (!in_bind_button(AME_ACT_CONFIRM, AME_BTN_LEFT)
        || !in_bind_button(AME_ACT_CANCEL, AME_BTN_RIGHT))
        return 1;
    /* world (0,0) = window TOP-LEFT: pos = view center. */
    CAM_desc = (ame_cam_desc){
        .kind = AME_CAM_ORTHO2D,
        .vw = 800, .vh = 600,
        .pos = { 400.0f, 300.0f, 0.0f },
        .zn = -1000.0f, .zf = 1000.0f,
        .zoom = 1,
        .snap = 1,
    };
    CAM = camera_make(&CAM_desc);
ame_rp_desc d = {
        .width = 800, .height = 600,
        .max_quads = 16384,
        .clear = { 0.08f, 0.09f, 0.12f, 1.0f },
        .cam = CAM,
        .depth_test = true,
        .blend = true,
        /* SORTED BY THE PIPELINE WHEN ASKED, so a PINNED CAPTURE can be taken
         * through it - docs/compute_geometry.txt (b). Set by the capture step
         * via AME_SORT_PIPELINE=1; the default is the CPU counting sort, so an
         * ordinary run is unchanged.
         *
         * If the pipeline is requested and cannot run, rp_init REFUSES rather
         * than downgrading - which is the point: a capture labelled "pipeline"
         * must never have been drawn by the CPU sort. */
        .sort_mode = line_draw_sort_mode(),
    };
    if (rp_init(&d)) {
        /* say WHY on stderr, because this app is run headlessly and a refusal
         * that only sets an error string leaves the step with a missing capture
         * and no reason attached */
        fprintf(stderr, "line_draw: rp_init failed (%s sort): %s\n",
                d.sort_mode == RP_SORT_PIPELINE ? "pipeline" : "cpu",
                ame_last_error());
        return 1;
    }
    /* PROVENANCE, stated after init because only now is it knowable: this is
     * the line that lets a capture's log say which sort drew it.
     *
     * TO STDERR, and that is not arbitrary. The capture harness kills the app
     * with SIGKILL once the frame is written (timeout -s KILL), so a line on
     * stdout - block-buffered when it is a pipe - is discarded at exit.
     * Measured: this exact line printed nothing until it moved here. */
    fprintf(stderr, "line_draw: sort=%s compute=%s renderer=%s\n",
           d.sort_mode == RP_SORT_PIPELINE ? "pipeline" : "cpu",
           rp_caps()->compute_available ? "yes" : "no",
           rp_gl_renderer() ? rp_gl_renderer() : "(none)");
    memset(&g_logic, 0, sizeof g_logic);
    line_state_snap_init(&g_snap);
    line_state_publish(&g_snap, &g_logic);
    return 0;
}

int app_fixed(float dt) {
    (void)dt;
    float mx = 0, my = 0;
    in_mouse_pos(&mx, &my);
    /* the canvas is world_y_up while the mouse arrives px_y_down: convert ONCE
     * here through the camera (coords.txt rule 2), then the stroke is plain
     * world geometry - moving the mouse UP draws up. */
    float wpt[2];
    camera_screen_y_down_to_world_y_up(&CAM, mx, my, wpt);
    mx = wpt[0];
    my = wpt[1];
    if (in_held(AME_ACT_CONFIRM) && g_logic.n < MAX_PTS) {
        int n = g_logic.n;
        if (n == 0
            || fabsf(g_logic.px[n - 1] - mx)
             + fabsf(g_logic.py[n - 1] - my) > 3.0f) {
            g_logic.px[n] = mx;
            g_logic.py[n] = my;
            g_logic.n = n + 1;
        }
    }
    if (in_held(AME_ACT_CANCEL))
        g_logic.n = 0;
    /* The snapshot copies the append/reset state as one publication; render
     * never reads a point array while logic is changing it. */
    line_state_publish(&g_snap, &g_logic);
    return 0;
}

void app_resize(int w, int h) {
    /* app_resize MUST rebuild the projection (app.h): change the descriptor
     * and re-make, never leave a camera sized for the old window. */
    CAM_desc.vw = w;
    CAM_desc.vh = h;
    CAM_desc.pos = ame_v3_(w * 0.5f, h * 0.5f, 0.0f);   /* keep the window centred */
    CAM = camera_make(&CAM_desc);
    rp_viewport(w, h);
    rp_set_camera(&CAM);
}

int app_render(void) {
    static line_state frame;
    (void)line_state_latest_copy(&g_snap, &frame);
    rp_begin_frame();
    for (int i = 1; i < frame.n; i++) {
        float dx = frame.px[i] - frame.px[i - 1];
        float dy = frame.py[i] - frame.py[i - 1];
        float len = sqrtf(dx * dx + dy * dy);
        if (len < 0.01f)
            continue;
        float nx = -dy / len * 2.0f, ny = dx / len * 2.0f;
        rp_push_quad(&(ame_rp_quad){ .tex = rp_white_texture(),
            .p0 = { frame.px[i - 1] + nx, frame.py[i - 1] + ny, 0 },
            .p1 = { frame.px[i] + nx, frame.py[i] + ny, 0 },
            .p2 = { frame.px[i] - nx, frame.py[i] - ny, 0 },
            .p3 = { frame.px[i - 1] - nx, frame.py[i - 1] - ny, 0 },
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 0.9f, 0.85f, 0.4f, 1 }, .layer = 0 });
    }
    rp_end_frame();
    return 0;
}
