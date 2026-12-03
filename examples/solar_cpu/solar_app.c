/* solar_cpu — a solar system where the GPU BUILDS THE MESH ONCE.
 *
 * THE SPLIT THIS EXAMPLE DEMONSTRATES:
 *
 *   ONCE, AT STARTUP, ON THE GPU: a compute kernel tessellates the body mesh (a
 *   triangle fan disc, 64 triangles) into a vertex buffer. It is read back ONCE,
 *   at init, and from then on the app draws that mesh for all nine bodies. No
 *   circle is ever generated again.
 *
 *   EVERY FRAME, ON THE CPU: orbital angles and spins are integrated in integer
 *   fixed point and each body is pushed with its own transform matrix.
 *
 * WHY READ IT BACK AT ALL. Because the per-body transform has to be applied
 * somewhere, and doing it on the CPU is the thing this example is contrasting
 * with solar_gpu. rp_compute_read_back is documented as a ONE-OFF INITISATION
 * hook - a full pipeline sync - which is exactly what a startup mesh fetch is;
 * it is not the per-frame feedback the docs warn against. The point is that the
 * TESSELLATION, which is the expensive and awkward part to write twice, runs on
 * the GPU and is fetched once.
 *
 * solar_gpu keeps even this off the CPU: the mesh never leaves the GPU and the
 * transform runs in a kernel every frame. The diff between the two render
 * functions is the whole lesson.
 *
 * INTEGER ORBITS. Angles are 1/64-turn indices through a 16.16 sin/cos table,
 * and time is an integer tick count, so orbit at tick T is the same number on
 * every run and every machine - which is what lets this example and solar_gpu be
 * compared frame for frame.
 */
#include <ame/app.h>
#include <ame/camera.h>
#include <ame/input.h>
#include <ame/mesh.h>
#include <ame/render.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <ame/math.h>

#define NBODY   9
#define SEGS    64            /* triangles in the disc */
/* the batch must hold EVERYTHING one frame pushes, and the orbit rings are the
 * biggest consumer, not the bodies: 9 meshes x 64 tris + 8 orbits x RING_SEGS
 * quads. Sized from the two counts rather than guessed - a short batch drops
 * whatever is pushed last, which here was every planet past Mars. */
#define RING_SEGS 32
#define MAX_QUADS ((NBODY * SEGS) + ((NBODY - 1) * RING_SEGS) + NBODY * 40 + 64)

/* ---- fixed point, the same table the kernel uses --------------------------- */
/* cos(2*pi*i/64) in 16.16, so 65536 is ONE. sin is cos(i-16), i.e.
 * cos6(i + 48) wraps to the quarter turn behind. This table is the
 * ONLY trigonometry in the example: no libm, so the orbit at tick T is
 * a bit-exact integer function of T on every machine, which is what
 * lets this example and solar_gpu be compared frame for frame. */
static const int32_t CS[64] = {
    65536, 65220, 64277, 62714, 60547, 57798, 54491, 50660,
    46341, 41576, 36410, 30893, 25080, 19024, 12785,  6424,
        0, -6424,-12785,-19024,-25080,-30893,-36410,-41576,
   -46341,-50660,-54491,-57798,-60547,-62714,-64277,-65220,
   -65536,-65220,-64277,-62714,-60547,-57798,-54491,-50660,
   -46341,-41576,-36410,-30893,-25080,-19024,-12785, -6424,
        0,  6424, 12785, 19024, 25080, 30893, 36410, 41576,
    46341, 50660, 54491, 57798, 60547, 62714, 64277, 65220
};
static int32_t cos6(int i) { return CS[i & 63]; }
static int32_t sin6(int i) { return CS[(i + 48) & 63]; }

/* ---- bodies ---------------------------------------------------------------- */
typedef struct {
    int32_t orbit_r;      /* 1/256 px, 0 = the star */
    int32_t radius;       /* 1/256 px; stylised, not to scale */
    int32_t period;       /* ticks per revolution */
    int32_t phase;        /* 1/64-turn start offset */
    int32_t spin;         /* ticks per axial rotation */
    int32_t col[4];
    const char *name;
} body_desc;

/* Ordered outward from the sun. Sizes are stylised: real proportions would make
 * the inner planets sub-pixel and Neptune invisible. orbit_r and radius are in
 * 1/256 px at the DESIGN HEIGHT of 540, and both are scaled by the shorter
 * window axis at draw time, so the system fits any window instead of spilling
 * off the edge of a small one. */
static const body_desc BODY[NBODY] = {
    {     0, 22 * 256,     1,  0,   300, { 255, 214,  92, 255 }, "Sun"     },
    {  60 * 256,  4 * 256,  1800,  3,  400, { 190, 170, 150, 255 }, "Mercury" },
    {  85 * 256,  6 * 256,  4600, 11,  700, { 232, 196, 120, 255 }, "Venus"   },
    { 112 * 256,  7 * 256,  7500, 23,  600, {  92, 148, 232, 255 }, "Earth"   },
    { 138 * 256,  5 * 256, 14000,  5,  620, { 214, 106,  70, 255 }, "Mars"    },
    { 172 * 256, 12 * 256, 24000, 17,  300, { 214, 178, 140, 255 }, "Jupiter" },
    { 205 * 256, 10 * 256, 38000, 29,  320, { 226, 206, 150, 255 }, "Saturn"  },
    { 228 * 256,  7 * 256, 52000,  7,  500, { 150, 214, 220, 255 }, "Uranus"  },
    { 245 * 256,  7 * 256, 70000, 19,  520, {  92, 120, 220, 255 }, "Neptune" }
};

/* ---- state ----------------------------------------------------------------- */
typedef struct {
    int32_t tick;         /* integer clock: the only time source */
    int32_t selected;
    int32_t speed;        /* 1..8 ticks per step */
    int32_t paused;
} solar_state;
AME_SNAP_DEFINE(solar_state)
static solar_state g_logic;
static solar_state_snap g_snap;

/* the ONE mesh, built on the GPU at startup */
static ame_mesh g_disc;
static int g_disc_buf;    /* released after the one-time fetch */

static ame_camera CAM;
static ame_cam_desc CAM_desc;
static float g_vw = 1280.0f, g_vh = 720.0f;
/* 16.16 scale of the shorter axis against the 540 design height, so a
 * body table written in px fits any window without per-body maths */
static int32_t g_fit = 65536;

ame_loop_desc app_loop(void) { return ame_loop_defaults(); }

/* ---- THE KERNEL -----------------------------------------------------------
 * A triangle fan disc of SEGS triangles, emitted in ITERLEAVED ame_mesh_vert
 * order (pos3, nrm3, uv2 = 8 floats) so the fetched bytes are directly usable as
 * a mesh with no repacking. Integer angles go through the same 16.16 table as
 * the C side, so the mesh's vertices are bit-identical to what a C loop with
 * this table would produce - which is what makes the GPU work verifiable.
 *
 * Emitting TRIANGLES rather than quads is deliberate: the draw path's mesh entry
 * point takes a triangle list, and a disc is not a quad grid. The unit disc is
 * generated once and scaled per body, so the tessellation cost is paid once.
 */
static const char *DISC_KERNEL =
"layout(local_size_x = 64) in;\n"
"layout(std430, binding = 0) buffer Out { float v[]; };\n"
"uniform int u0;   /* segments */\n"
"\n"
"const int CS[64] = int[64](\n"
"    65536, 65220, 64277, 62714, 60547, 57798, 54491, 50660, \n"
"    46341, 41576, 36410, 30893, 25080, 19024, 12785, 6424, \n"
"    0, -6424, -12785, -19024, -25080, -30893, -36410, -41576, \n"
"    -46341, -50660, -54491, -57798, -60547, -62714, -64277, -65220, \n"
"    -65536, -65220, -64277, -62714, -60547, -57798, -54491, -50660, \n"
"    -46341, -41576, -36410, -30893, -25080, -19024, -12785, -6424, \n"
"    0, 6424, 12785, 19024, 25080, 30893, 36410, 41576, \n"
"    46341, 50660, 54491, 57798, 60547, 62714, 64277, 65220);\n"
"\n"
"void emit(uint t, uint c, int ax, int ay, int bx, int by)\n"
"{\n"
"    /* vertex index = triangle*3 + corner; 8 floats each */\n"
"    uint base = (t * 3u + c) * 8u;\n"
"    float x = 0.0, y = 0.0;\n"
"    /* CS[] is 16.16 fixed point, so 65536 is ONE, not 256: dividing by 256\n"
"     * here made every body 256 units across and the whole system a spray of\n"
"     * spikes. The C side divides the product by 65536 for the same reason.\n"
"     */\n"
"    if (c == 1u) { x = float(ax) / 65536.0; y = float(ay) / 65536.0; }\n"
"    if (c == 2u) { x = float(bx) / 65536.0; y = float(by) / 65536.0; }\n"
"    v[base + 0u] = x;   v[base + 1u] = y;   v[base + 2u] = 0.0;\n"
"    v[base + 3u] = 0.0; v[base + 4u] = 0.0; v[base + 5u] = 1.0;\n"
"    /* uv: centre of the unit disc, then the two rim points remapped to 0..1 */\n"
"    v[base + 6u] = 0.5 + x * 0.5;\n"
"    v[base + 7u] = 0.5 + y * 0.5;\n"
"}\n"
"\n"
"void main()\n"
"{\n"
"    uint t = gl_GlobalInvocationID.x;\n"
"    int segs = u0;\n"
"    if (int(t) >= segs) return;\n"
"    int a0 = int(t) * 64 / segs;\n"
"    int a1 = (int(t) + 1) * 64 / segs;\n"
"    int c0 = CS[a0 & 63], s0 = CS[(a0 + 48) & 63];\n"
"    int c1 = CS[a1 & 63], s1 = CS[(a1 + 48) & 63];\n"
"    /* unit radius in 1/256 px */\n"
"    int x0 = c0, y0 = s0, x1 = c1, y1 = s1;\n"
"    emit(t, 0u, x0, y0, x1, y1);   /* centre */\n"
"    emit(t, 1u, x0, y0, x1, y1);   /* rim a */\n"
"    emit(t, 2u, x0, y0, x1, y1);   /* rim b */\n"
"}\n";

/* Build the mesh ONCE on the GPU, then fetch it ONCE. */
static bool build_mesh_once(void) {
    enum { VERTS = SEGS * 3, STRIDE = 8 };
    size_t bytes = (size_t)VERTS * STRIDE * sizeof(float);
    g_disc_buf = rp_compute_buffer(bytes);
    if (g_disc_buf <= 0) {
        ame_log(AME_LOG_ERROR, "solar_cpu: %s", ame_last_error());
        return false;
    }
    ame_error_code rc = rp_compute_run(&(ame_rp_compute_desc){
        .count = SEGS, .uniforms = { SEGS }, .uniform_count = 1
    }, DISC_KERNEL, g_disc_buf);
    if (rc != AME_ERR_OK) {
        ame_log(AME_LOG_ERROR, "solar_cpu: disc kernel: %s", ame_last_error());
        return false;
    }

    /* OWN THE RESULT. This copy is the ONE readback in the app, at init: the
     * docs allow exactly this (a one-off initialisation fetch), and it is what
     * makes the CPU-transform split of this example possible at all. */
    ame_mesh_init(&g_disc);
    g_disc.verts = (ame_mesh_vert *)malloc(bytes);
    g_disc.idx = malloc(sizeof(unsigned int) * (size_t)VERTS);
    if (!g_disc.verts || !g_disc.idx) {
        ame_log(AME_LOG_ERROR, "solar_cpu: mesh allocation failed");
        return false;
    }
    if (!rp_compute_read_back(g_disc_buf, g_disc.verts, bytes)) {
        ame_log(AME_LOG_ERROR, "solar_cpu: %s", ame_last_error());
        return false;
    }
    g_disc.vert_count = VERTS;
    g_disc.idx_count = VERTS;
    for (int i = 0; i < VERTS; i++)
        g_disc.idx[i] = (unsigned int)i;   /* the kernel already emitted in
                                            * triangle order */
    g_disc.owned = 1;
    /* the buffer has served its purpose; the mesh is the mesh from here on */
    rp_compute_buffer_free(g_disc_buf);
    g_disc_buf = 0;
    return true;
}

int app_init(void) {
    /* keyboard, not mouse: a solar system has no pointer */
    if (!in_bind_key(AME_ACT_LEFT,  AME_KEY_LEFT)
        || !in_bind_key(AME_ACT_RIGHT, AME_KEY_RIGHT)
        || !in_bind_key(AME_ACT_UP,    AME_KEY_UP)
        || !in_bind_key(AME_ACT_DOWN,  AME_KEY_DOWN)
        || !in_bind_key(AME_ACT_PAUSE, AME_KEY_SPACE))
        return 1;
    CAM_desc = (ame_cam_desc){
        .kind = AME_CAM_ORTHO2D,
        .vw = (int)g_vw, .vh = (int)g_vh,
        .pos = { g_vw * 0.5f, g_vh * 0.5f, 0.0f },
        .zn = -4000.0f, .zf = 4000.0f,
        .zoom = 1, .snap = 1,
    };
    CAM = camera_make(&CAM_desc);
    if (rp_init(&(ame_rp_desc){
            .width = (int)g_vw, .height = (int)g_vh, .max_quads = MAX_QUADS,
            .clear = { 0.01f, 0.012f, 0.03f, 1.0f },
            .cam = CAM, .depth_test = false, .blend = true }) != AME_ERR_OK) {
        return 1;
    }
    if (!rp_caps()->compute_available) {
        rp_shutdown();
        ame_log(AME_LOG_ERROR,
                "solar_cpu: compute is unavailable on this context, and this "
                "example exists to show the GPU mesh path. See docs/compute.txt "
                "for which platforms have it.");
        return 1;
    }
    if (!build_mesh_once()) {
        rp_shutdown();
        return 1;
    }
    memset(&g_logic, 0, sizeof g_logic);
    g_logic.speed = 2;
    solar_state_snap_init(&g_snap);
    solar_state_publish(&g_snap, &g_logic);
    return 0;
}

/* ---- every frame, on the CPU: where each body is --------------------------- */
int app_fixed(float dt) {
    (void)dt;   /* fixed-rate loop: ticks advance by the step, never by wall
                 * time, so a replay of N ticks is identical */
    if (in_held(AME_ACT_PAUSE))
        g_logic.paused = !g_logic.paused;
    if (!g_logic.paused) {
        g_logic.tick += g_logic.speed;
        if (in_held(AME_ACT_LEFT) && (g_logic.tick & 15) == 0)
            g_logic.selected = (g_logic.selected + NBODY - 1) % NBODY;
        if (in_held(AME_ACT_RIGHT) && (g_logic.tick & 15) == 0)
            g_logic.selected = (g_logic.selected + 1) % NBODY;
        if (in_held(AME_ACT_UP) && (g_logic.tick & 31) == 0 && g_logic.speed < 8)
            g_logic.speed++;
        if (in_held(AME_ACT_DOWN) && (g_logic.tick & 31) == 0 && g_logic.speed > 1)
            g_logic.speed--;
    }
    solar_state_publish(&g_snap, &g_logic);
    return 0;
}

void app_resize(int w, int h) {
    g_vw = (float)w;
    g_vh = (float)h;
    g_fit = (int32_t)(((float)(w < h ? w : h) / 540.0f) * 65536.0f);
    CAM_desc.vw = w;
    CAM_desc.vh = h;
    CAM_desc.pos = ame_v3_(g_vw * 0.5f, g_vh * 0.5f, 0.0f);
    CAM = camera_make(&CAM_desc);
    rp_viewport(w, h);
    rp_set_camera(&CAM);
}

/* body centre in world px, and its spin as a 1/64-turn index. Pure integer. */
static void body_pose(const body_desc *b, int32_t tick,
                      float *ox, float *oy, int32_t *spin) {
    if (b->orbit_r == 0) {
        *ox = g_vw * 0.5f;
        *oy = g_vh * 0.5f;
    } else {
        int32_t a = (int32_t)(((int64_t)tick * 64 / b->period + b->phase) & 63);
        *ox = g_vw * 0.5f + (float)(((cos6(a) >> 2) * b->orbit_r >> 14) * g_fit >> 16) / 256.0f;
        *oy = g_vh * 0.5f + (float)(((sin6(a) >> 2) * b->orbit_r >> 14) * g_fit >> 16) / 256.0f;
    }
    *spin = (tick / (b->spin ? b->spin : 1)) & 63;
}

int app_render(void) {
    static solar_state fr;
    (void)solar_state_latest_copy(&g_snap, &fr);

    rp_begin_frame();

    /* ORBIT PATHS. A circle's radial direction is exact, so each segment is a
     * ring strip between the radii r-half and r+half at the two angles - no
     * perpendicular, no normalisation, nothing that can degenerate. The earlier
     * version took a perpendicular from the segment and produced a bright wedge
     * across the system wherever the arithmetic collapsed; the radial form
     * cannot, because the two radii are the same for every segment. */
    for (int i = 1; i < NBODY; i++) {
        const body_desc *b = &BODY[i];
        float r = (float)b->orbit_r / 256.0f * (float)g_fit / 65536.0f;
        for (int k = 0; k < RING_SEGS; k++) {
            int a0 = k * 64 / RING_SEGS;
            int a1 = (k + 1) * 64 / RING_SEGS;
            float c0 = (float)cos6(a0) / 65536.0f, s0 = (float)sin6(a0) / 65536.0f;
            float c1 = (float)cos6(a1) / 65536.0f, s1 = (float)sin6(a1) / 65536.0f;
            float xi0 = g_vw * 0.5f + c0 * (r - 0.5f), yi0 = g_vh * 0.5f + s0 * (r - 0.5f);
            float xo0 = g_vw * 0.5f + c0 * (r + 0.5f), yo0 = g_vh * 0.5f + s0 * (r + 0.5f);
            float xi1 = g_vw * 0.5f + c1 * (r - 0.5f), yi1 = g_vh * 0.5f + s1 * (r - 0.5f);
            float xo1 = g_vw * 0.5f + c1 * (r + 0.5f), yo1 = g_vh * 0.5f + s1 * (r + 0.5f);
            rp_push_quad(&(ame_rp_quad){
                .tex = rp_white_texture(),
                .p0 = { xi0, yi0, 0 }, .p1 = { xi1, yi1, 0 },
                .p2 = { xo1, yo1, 0 }, .p3 = { xo0, yo0, 0 },
                .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
                .tint = { 0.30f, 0.36f, 0.55f, 0.9f }, .layer = 0 });
        }
    }

    for (int i = 0; i < NBODY; i++) {
        const body_desc *b = &BODY[i];
        float cx, cy;
        int32_t spin;
        body_pose(b, fr.tick, &cx, &cy, &spin);

        /* THE PER-FRAME WORK IS A MATRIX. The mesh was built once on the GPU;
         * all a body needs now is scale * spin * translate, and rp_push_mesh
         * takes exactly that as a column-major 4x4. A body's SHAPE never
         * changes, which is why rebuilding it per frame would be waste. */
        float s = (float)b->radius / 256.0f * (float)g_fit / 65536.0f;
        int32_t c = cos6(spin), sn = sin6(spin);
        float cs = (float)c / 65536.0f, snf = (float)sn / 65536.0f;
        float m[16] = {
            /* column 0 */  s * cs, s * snf, 0, 0,
            /* column 1 */ -s * snf, s * cs, 0, 0,
            /* column 2 */  0, 0, 1, 0,
            /* column 3 */  cx, cy, 0, 1
        };
        rp_push_mesh(&(ame_rp_mesh){
            .tex = rp_white_texture(),
            .verts = g_disc.verts,
            .vert_count = g_disc.vert_count,
            .idx = g_disc.idx,
            .idx_count = g_disc.idx_count,
            .xform = m,
            .tint = { (float)b->col[0] / 255.0f, (float)b->col[1] / 255.0f,
                      (float)b->col[2] / 255.0f, 1.0f },
            .layer = 1.0f });

        /* selected-body highlight ring, drawn on top */
        if (i == fr.selected) {
            float r0 = s * 1.25f, r1 = s * 1.45f;
            for (int k = 0; k < 32; k++) {
                int32_t a0 = k * 2, a1 = (k + 1) * 2;
                float ax = (float)cos6(a0) / 65536.0f;
                float ay = (float)sin6(a0) / 65536.0f;
                float bx2 = (float)cos6(a1) / 65536.0f;
                float by2 = (float)sin6(a1) / 65536.0f;
                rp_push_quad(&(ame_rp_quad){
                    .tex = rp_white_texture(),
                    .p0 = { cx + ax * r0,  cy + ay * r0,  0 },
                    .p1 = { cx + bx2 * r0, cy + by2 * r0, 0 },
                    .p2 = { cx + bx2 * r1, cy + by2 * r1, 0 },
                    .p3 = { cx + ax * r1,  cy + ay * r1,  0 },
                    .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
                    .tint = { 1.0f, 1.0f, 1.0f, 0.5f }, .layer = 2 });
            }
        }
    }
    rp_end_frame();
    return 0;
}
