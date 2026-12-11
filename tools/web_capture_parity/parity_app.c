/* ame-next - W3c.2c's capture-parity probe scene.
 *
 * THE CLAIM UNDER TEST: rhi_wgpu draws what rhi_gl draws. The gate
 * (tools/web_capture_parity_check.sh) builds THIS app twice - GL and
 * -DAME_RHI_WGPU - boots both in a real browser, captures frame 0
 * through the engine's own shot flow, and compares the bytes.
 *
 * WHY THE FRAME RENDERS INTO A TARGET, NOT THE WINDOW. Headless
 * Chromium's software WebGPU (SwiftShader) drops the device at the
 * first CANVAS TEXTURE - getCurrentTexture() alone poisons the queue
 * ("OperationError: A valid external Instance reference no longer
 * exists", "Instance dropped in popErrorScope"; measured here on
 * Chromium 149/156/160, both software adapters - the same failure
 * beni #2267 and geordi #184 document). Offscreen work on the same
 * device is unaffected, so the frame goes into a render target via
 * rp_present_target(T, AME_RP_PRESENT_MANUAL) - the API's own "a
 * screenshot later in the frame" case - and the shot flow's
 * rp_read_pixels reads the frame's own target on BOTH backends. The
 * canvas-present path is not covered here; the boot gates cover it.
 *
 * The scene is line_draw's demo staircase (examples/line_draw) plus
 * solid corner markers: heavily overlapping TRANSLUCENT quads make draw
 * order and blend math visible in the pixels (a permutation changes
 * thousands of them), and pure R/G/B/white corners name a channel-swap
 * bug on sight. No clock, no RNG, no input: frame 0 is a pure function
 * of the build.
 */
#include <ame/app.h>
#include <ame/camera.h>
#include <ame/error.h>
#include <ame/input.h>
#include <ame/render.h>

#include <stdio.h>

static ame_camera CAM;
static ame_cam_desc CAM_desc;
static int g_target;

ame_loop_desc app_loop(void) {
    return ame_loop_defaults();
}

/* line_draw's line_demo_tint, kept byte-identical on purpose */
static const float *parity_tint(int i) {
    static const float hue[6][3] = {
        { 0.90f, 0.30f, 0.25f }, { 0.95f, 0.70f, 0.20f },
        { 0.35f, 0.80f, 0.35f }, { 0.25f, 0.60f, 0.90f },
        { 0.65f, 0.40f, 0.90f }, { 0.95f, 0.50f, 0.75f },
    };
    return hue[i % 6];
}

int app_init(void) {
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
        .max_quads = 4096,
        .clear = { 0.08f, 0.09f, 0.12f, 1.0f },
        .cam = CAM,
        .depth_test = true,
        .blend = true,
        .sort_mode = RP_SORT_CPU,
        .srgb = true,
    };
    if (rp_init(&d)) {
        fprintf(stderr, "parity_app: rp_init failed: %s\n", ame_last_error());
        return 1;
    }
    {
        ame_rp_target_desc td = { .width = 800, .height = 600 };
        g_target = rp_render_target(&td);
    }
    if (g_target <= 0) {
        fprintf(stderr, "parity_app: rp_render_target failed: %s\n",
                ame_last_error());
        return 1;
    }
    /* the frame's pixels live in OUR target; never blit to the window */
    rp_present_target(g_target, AME_RP_PRESENT_MANUAL);
    /* provenance in the capture log: which backend drew this frame */
    fprintf(stderr, "parity_app: renderer=%s target=%d\n",
            rp_gl_renderer() ? rp_gl_renderer() : "(none)", g_target);
    return 0;
}

int app_fixed(float dt) {
    (void)dt;
    return 0;
}

void app_resize(int w, int h) {
    CAM_desc.vw = w;
    CAM_desc.vh = h;
    CAM_desc.pos = ame_v3_(w * 0.5f, h * 0.5f, 0.0f);
    CAM = camera_make(&CAM_desc);
    rp_viewport(w, h);
    rp_set_camera(&CAM);
}

int app_render(void) {
    int tex = rp_white_texture();
    rp_begin_frame();
    /* ROW A - OPAQUE writes (alpha 1): isolates the write path (vertex
     * decode + store encode) from the blend stage. If these match and
     * the blended rows do not, the divergence is the blend unit alone. */
    for (int i = 0; i < 6; i++) {
        const float *c = parity_tint(i);
        float x = 20.0f + 110.0f * (float)i;
        rp_push_quad(&(ame_rp_quad){
            .tex = tex,
            .p0 = { x, 480.0f, 0 }, .p1 = { x + 90.0f, 480.0f, 0 },
            .p2 = { x + 90.0f, 560.0f, 0 }, .p3 = { x, 560.0f, 0 },
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { c[0], c[1], c[2], 1.0f },
            .layer = 5.0f });
    }
    /* ROW B - ONE translucent quad per x slot (alpha 0.45 over clear):
     * a blend result that leaves the convex hull of tint and clear is
     * impossible under src-over - exactly what the staircase showed. */
    for (int i = 0; i < 6; i++) {
        const float *c = parity_tint(i);
        float x = 20.0f + 110.0f * (float)i;
        rp_push_quad(&(ame_rp_quad){
            .tex = tex,
            .p0 = { x, 330.0f, 0 }, .p1 = { x + 90.0f, 330.0f, 0 },
            .p2 = { x + 90.0f, 410.0f, 0 }, .p3 = { x, 410.0f, 0 },
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { c[0], c[1], c[2], 0.45f },
            .layer = 6.0f });
    }
    /* THE STAIRCASE: 24 heavily overlapping translucent quads, one
     * bucket, distinct tints - draw order and blend math become pixels */
    for (int i = 0; i < 24; i++) {
        float x = 20.0f + 14.0f * (float)i;
        const float *c = parity_tint(i);
        rp_push_quad(&(ame_rp_quad){
            .tex = tex,
            .p0 = { x, 30.0f, 0 }, .p1 = { x + 120.0f, 30.0f, 0 },
            .p2 = { x + 120.0f, 150.0f, 0 }, .p3 = { x, 150.0f, 0 },
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { c[0], c[1], c[2], 0.45f },
            .layer = 7.0f });
    }
    /* CORNER MARKERS: opaque 40x40 blocks in pure R/G/B/white - a
     * BGRA/RGBA mix-up or a row flip names itself in the diff */
    {
        const float corners[4][3] = {
            { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 }, { 1, 1, 1 },
        };
        const float px[4] = { 20, 740, 20, 740 };
        const float py[4] = { 560, 560, 420, 420 };
        for (int i = 0; i < 4; i++) {
            const float *c = corners[i];
            rp_push_quad(&(ame_rp_quad){
                .tex = tex,
                .p0 = { px[i], py[i], 0 },
                .p1 = { px[i] + 40.0f, py[i], 0 },
                .p2 = { px[i] + 40.0f, py[i] - 40.0f, 0 },
                .p3 = { px[i], py[i] - 40.0f, 0 },
                .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
                .tint = { c[0], c[1], c[2], 1.0f },
                .layer = 9.0f });
        }
    }
    rp_end_frame();
    return 0;
}
