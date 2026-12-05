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

/* A DETERMINISTIC STROKE FOR HEADLESS CAPTURES (AME_LINE_DEMO=1).
 *
 * WHY THIS EXISTS - it is a golden-gate correctness issue, not a convenience.
 * This app draws only where the mouse has been HELD (see app_fixed below), and
 * headless there is no mouse at all. So every headless capture of this app was a
 * BLANK FRAME: measured, app_line_draw.ppm contained exactly ONE colour -
 * 0x14171f, the clear colour - across all 57600 pixels.
 *
 * That made two checks meaningless while both reported success:
 *   - the pinned golden could not regress: a renderer that drew nothing, or
 *     nothing correctly, produced the identical picture;
 *   - "the CPU sort and the pipeline sort produce the same pixels" compared two
 *     EMPTY images, which are equal for any sort, including a broken one.
 * The pixel-equality test was sound in construction and vacuous in fact.
 *
 * The stroke is a deterministic function of the frame index - no clock, no RNG,
 * no input - so two runs of the SAME build are byte-identical and a difference
 * can only come from a rendering change. It deliberately crosses itself and
 * sweeps many keys, so the ORDER of overlapping segments matters: a sort that
 * disagrees with the reference changes the picture instead of hiding in it.
 *
 * Off by default: an ordinary run is unchanged, and the demo never touches a
 * real pointer. */
/* A DIFFERENT COLOUR PER SEGMENT, AND THIS IS LOAD-BEARING. */
static const float *line_demo_tint(int i) {
    static const float hue[6][3] = {
        { 0.90f, 0.30f, 0.25f }, { 0.95f, 0.70f, 0.20f },
        { 0.35f, 0.80f, 0.35f }, { 0.25f, 0.60f, 0.90f },
        { 0.65f, 0.40f, 0.90f }, { 0.95f, 0.50f, 0.75f },
    };
    return hue[i % 6];
}

static int g_demo_mode;   /* latched at init, read by app_render */

/* Turn the demo scene on. There is nothing to pre-build: app_render draws it
 * from constants, so this only latches the mode - and it runs at INIT because
 * the capture harness renders frame 1 and writes the file BEFORE the first
 * app_fixed() call (measured: "RENDER frame.n=0" appears four times, then
 * "FIXED ... n=1"), so anything seeded per step never reaches the picture. */
static void line_demo_seed(void) {
    const char *demo = getenv("AME_LINE_DEMO");
    g_demo_mode = (demo && demo[0] && strcmp(demo, "0") != 0) ? 1 : 0;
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
        /* The CPU counting sort. AME_SORT_PIPELINE=1 raises this to the
         * pipeline for the whole engine (see rp_init), so this app needs no hook
         * of its own - and neither does any other capture app, which is the
         * point: the switch used to be wired per app and only this one had it.
         *
         * If the pipeline is requested and cannot run, rp_init REFUSES rather
         * than downgrading: a capture labelled "pipeline" must never have been
         * drawn by the CPU sort. */
        .sort_mode = RP_SORT_CPU,
        /* The naive sRGB pipeline (docs/color.txt). This app is the colour
         * showcase on purpose: AME_LINE_DEMO draws overlapping TRANSLUCENT
         * quads - the exact case the old pipeline got wrong (a 50% black over
         * white stored 0.5 instead of mixing linear light and encoding ~0.74)
         * - and app_line_draw.ppm pins the corrected picture in the golden
         * gate, re-recorded in linear space (tools/golden_gate.sh carries the
         * evidence and the old reference). */
        .srgb = true,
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
    line_demo_seed();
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

    if (g_demo_mode) {
        /* THE DEMO SCENE, and its shape is the whole point.
         *
         * WHY NOT THE STROKE. The polyline this app draws is built from segments
         * that BARELY OVERLAP, and a mutation test showed the consequence: a
         * deliberately unstable scatter (reversing arrival order within a
         * bucket) produced a BYTE-IDENTICAL capture. The picture was non-blank
         * and still blind to the bug it was supposed to expose - overlap area is
         * what makes draw order visible, and thin segments meeting end to end
         * have almost none.
         *
         * So the demo draws a STAIRCASE of heavily overlapping translucent quads:
         *   - every quad is in ONE bucket (same pass, same texture, same layer),
         *     so the scatter's arrival order is the only thing deciding the
         *     order they are drawn in;
         *   - each quad has a DIFFERENT tint, because compositing a single colour
         *     is commutative and hides any permutation;
         *   - each overlaps its neighbour by most of its width, so a swap
         *     changes thousands of blended pixels, not a sliver.
         * That is the same shape tests/test_sort_switch builds, which is the
         * shape that DOES fail under the unstable-scatter mutation.
         *
         * It reads no clock, no RNG and no input, so the capture is a pure
         * function of the build. */
        int tex = rp_white_texture();
        rp_begin_frame();
        for (int i = 0; i < 24; i++) {
            float x = 20.0f + 14.0f * (float)i;
            const float *c = line_demo_tint(i);
            rp_push_quad(&(ame_rp_quad){
                .tex = tex,
                .p0 = { x, 30.0f, 0 }, .p1 = { x + 120.0f, 30.0f, 0 },
                .p2 = { x + 120.0f, 150.0f, 0 }, .p3 = { x, 150.0f, 0 },
                .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
                .tint = { c[0], c[1], c[2], 0.45f },
                .layer = 7.0f });
        }
        rp_end_frame();
        return 0;
    }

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
