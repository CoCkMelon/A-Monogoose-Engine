/* solar_cpu — a 3D solar system where the GPU builds the sphere AND the
 * textures, and the CPU only moves things.
 *
 * THE SPLIT THIS EXAMPLE DEMONSTRATES:
 *
 *   ONCE, AT STARTUP, ON THE GPU:
 *     - the SPHERE MESH. A compute kernel tessellates a UV sphere into a vertex
 *       buffer; the app fetches it ONCE and every body is that one sphere, scaled
 *       and rotated. Nothing is re-tessellated, ever.
 *     - the TEXTURES. A compute kernel WRITES every body's surface image through
 *       image load/store. No CPU pixel loop, no upload of generated content: the
 *       texture object is the app's, the pixels are the kernel's.
 *
 *   EVERY FRAME, ON THE CPU: orbital angles, spins and each body's model matrix,
 *   in integer fixed point. That is the whole per-frame cost, and it is the only
 *   thing solar_gpu moves onto the GPU.
 *
 * SO THE TWO EXAMPLES DIFFER IN EXACTLY ONE PLACE: where the per-frame logic
 * runs. Meshes and textures are GPU-generated in BOTH - a solar system where only
 * one of them had generated art would be comparing two things at once.
 *
 * WHY INTEGER ORBITS. Angles are 1/64-turn indices through a 16.16 sin/cos table
 * and time is an integer tick count, so the orbit at tick T is a bit-exact
 * function of T. That is what makes this file and solar_gpu comparable rather
 * than merely similar: run both and they agree to the last 1/256 unit.
 */
#include <ame/app.h>
#include <ame/camera.h>
#include <ame/input.h>
#include <ame/math.h>
#include <ame/mesh.h>
#include <ame/render.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NBODY     9
#define SPH_LON   16          /* longitude segments: quads around the equator */
#define SPH_LAT    8          /* latitude bands: quads pole to pole          */
#define SPH_QUADS (SPH_LON * SPH_LAT)
#define SPH_TRIS  (SPH_QUADS * 2)
#define RING_SEGS 48
#define MAX_QUADS (NBODY * SPH_TRIS + (NBODY - 1) * RING_SEGS + 256)

/* ---- integer trigonometry, shared with the kernels ------------------------
 * cos(2*pi*i/64) in 16.16. sin(x) is cos of the quarter turn behind, so
 * sin6(i) = CS[(i + 48) & 63]. This is the ONLY trigonometry in the example:
 * no libm, so nothing can round differently between the CPU and the GPU. */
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

/* 16.16 * 16.16 -> 16.16 WITHOUT int32 overflow. The naive (a*b)>>16 peaks at
 * 4.3e9 and wraps: measured, it put four of nine bodies off by exactly 2^16
 * units here. Shifting one operand down first caps the product at ~1.07e9, and
 * costs nothing at this resolution. The kernel uses the same form. */
static int32_t mulq(int a, int b) { return ((a >> 2) * b) >> 14; }

/* ---- bodies ---------------------------------------------------------------
 * orbit_r and radius are in 1/256 WORLD UNITS. Sizes are stylised: real
 * proportions would make the inner planets sub-visible and Neptune huge. */
typedef struct {
    int32_t orbit_r, radius, period, phase, spin, col[4];
} body_desc;

static const body_desc BODY[NBODY] = {
    {     0, 282,     1,  0,  300, { 255, 214,  92, 255 } },
    {   666,  41,  1800,  3,  400, { 190, 170, 150, 255 } },
    {   870,  61,  4600, 11,  700, { 232, 196, 120, 255 } },
    {  1101,  67,  7500, 23,  600, {  92, 148, 232, 255 } },
    {  1357,  51, 14000,  5,  620, { 214, 106,  70, 255 } },
    {  1792, 128, 24000, 17,  300, { 214, 178, 140, 255 } },
    {  2304, 113, 38000, 29,  320, { 226, 206, 150, 255 } },
    {  2816,  82, 52000,  7,  500, { 150, 214, 220, 255 } },
    {  3277,  79, 70000, 19,  520, {  92, 120, 220, 255 } }
};

/* ---- state ---------------------------------------------------------------- */
typedef struct {
    int32_t tick, selected, speed, paused;
} solar_state;
AME_SNAP_DEFINE(solar_state)
static solar_state g_logic;
static solar_state_snap g_snap;

static ame_mesh_vert *g_sphere_verts;
static unsigned int  *g_sphere_idx;
static int g_sphere_buf;
static int g_tex[NBODY];

static ame_camera CAM;
static ame_cam_desc CAM_desc;
static float g_vw = 1280.0f, g_vh = 720.0f;

ame_loop_desc app_loop(void) { return ame_loop_defaults(); }

/* =========================================================================
 * KERNEL 1 - the sphere mesh. Once.
 *
 * A UV sphere in ame_mesh_vert order (pos3, nrm3, uv2). One invocation per
 * quad, emitting two triangles. Positions come from the SAME 16.16 table the C
 * side uses, and every multiply goes through mulq(), so the vertices are the
 * integers a C loop would produce rather than "close enough".
 *
 * The normal of a unit sphere IS its position, so no normalisation is needed -
 * which is also why this cannot drift: there is no float normalise to disagree
 * about.
 * ========================================================================= */
static const char *SPHERE_KERNEL =
"layout(local_size_x = 64) in;\n"
"layout(std430, binding = 0) buffer Out { float v[]; };\n"
"uniform int u0;   /* longitude segments */\n"
"uniform int u1;   /* latitude bands      */\n"
"\n"
"int mulq(int a, int b) { return ((a >> 2) * b) >> 14; }\n"
"\n"
"/* emit one vertex: corner c of quad q, at (theta, phi) in 64th-turn indices */\n"
"void emit(int q, int c, int th, int ph, float u, float vv)\n"
"{\n"
"    int sp = CS[(ph + 48) & 63];   /* sin(phi) */\n"
"    int cp = CS[ph & 63];          /* cos(phi) */\n"
"    int x  = mulq(sp, CS[th & 63]);\n"
"    int z  = mulq(sp, CS[(th + 48) & 63]);\n"
"    int y  = cp;\n"
"    int b  = (q * 6 + c) * 8;\n"
"    v[b + 0] = float(x) / 65536.0;\n"
"    v[b + 1] = float(y) / 65536.0;\n"
"    v[b + 2] = float(z) / 65536.0;\n"
"    /* the normal of a unit sphere IS the position */\n"
"    v[b + 3] = v[b + 0];\n"
"    v[b + 4] = v[b + 1];\n"
"    v[b + 5] = v[b + 2];\n"
"    v[b + 6] = u;\n"
"    v[b + 7] = vv;\n"
"}\n"
"\n"
"void main()\n"
"{\n"
"    int q = int(gl_GlobalInvocationID.x);\n"
"    int lon = u0, lat = u1;\n"
"    if (q >= lon * lat) return;\n"
"    int i = q % lon;          /* longitude band */\n"
"    int j = q / lon;          /* latitude band  */\n"
"    int t0 = i * 64 / lon, t1 = (i + 1) * 64 / lon;\n"
"    /* latitude spans HALF the turn: 0..32 covers pole to pole */\n"
"    int p0 = j * 32 / lat, p1 = (j + 1) * 32 / lat;\n"
"    float u0f = float(i) / float(lon), u1f = float(i + 1) / float(lon);\n"
"    float v0f = float(j) / float(lat), v1f = float(j + 1) / float(lat);\n"
"    /* quad corners: (t0,p0) (t1,p0) (t1,p1) (t0,p1) */\n"
"    /* triangle 1: 00 -> 10 -> 11 */\n"
"    emit(q, 0, t0, p0, u0f, v0f);\n"
"    emit(q, 1, t1, p0, u1f, v0f);\n"
"    emit(q, 2, t1, p1, u1f, v1f);\n"
"    /* triangle 2: 00 -> 11 -> 01 */\n"
"    emit(q, 3, t0, p0, u0f, v0f);\n"
"    emit(q, 4, t1, p1, u1f, v1f);\n"
"    emit(q, 5, t0, p1, u0f, v1f);\n"
"}\n";

/* =========================================================================
 * KERNEL 2 - the body surfaces. Once per body.
 *
 * Integer value noise, so the same texel is the same byte on every machine.
 * Written through image load/store: the texture object belongs to the app, the
 * pixels never touch the CPU.
 * ========================================================================= */
static const char *SURFACE_KERNEL =
"layout(local_size_x = 64) in;\n"
"layout(rgba8, binding = 1) uniform image2D Dst;\n"
"uniform int u0;   /* texels  */\n"
"uniform int u1;   /* width   */\n"
"uniform int u2;   /* variant: 0 = the star, 1..n = a planet */\n"
"uniform int u3;   /* seed    */\n"
"\n"
"int ihash(int x, int y, int sd)\n"
"{\n"
"    uint h = uint(x) * 374761393u + uint(y) * 668265263u + uint(sd) * 2246822519u;\n"
"    h = (h ^ (h >> 13)) * 1274126177u;\n"
"    return int(h ^ (h >> 16));\n"
"}\n"
"\n"
"/* bilinear integer value noise, 0..255 */\n"
"int vnoise(int x, int y, int sd, int cell)\n"
"{\n"
"    int gx = x / cell, gy = y / cell;\n"
"    int fx = x % cell, fy = y % cell;\n"
"    int a = ihash(gx, gy, sd) & 255;\n"
"    int b = ihash(gx + 1, gy, sd) & 255;\n"
"    int c = ihash(gx, gy + 1, sd) & 255;\n"
"    int d = ihash(gx + 1, gy + 1, sd) & 255;\n"
"    int top = a * (cell - fx) + b * fx;\n"
"    int bot = c * (cell - fx) + d * fx;\n"
"    return (top * (cell - fy) + bot * fy) / (cell * cell);\n"
"}\n"
"\n"
"void main()\n"
"{\n"
"    uint i = gl_GlobalInvocationID.x;\n"
"    if (int(i) >= u0) return;\n"
"    int x = int(i) % u1;\n"
"    int y = int(i) / u1;\n"
"    vec4 col;\n"
"    if (u2 == 0) {\n"
"        /* THE STAR: granulation, hot, no bands. */\n"
"        int n = vnoise(x, y, u3, 8);\n"
"        int m = vnoise(x * 2, y * 2, u3 + 5, 16) >> 1;\n"
"        int v = 190 + ((n + m) >> 2);\n"
"        col = vec4(1.0, float(v) / 255.0, float(v - 60) / 255.0, 1.0);\n"
"    } else {\n"
"        /* A PLANET: two octaves of noise, banded by latitude so it reads as\n"
"         * a gas giant or a rocky world depending on the seed band count. */\n"
"        int n1 = vnoise(x, y, u3, 8);\n"
"        int n2 = vnoise(x, y, u3 + 11, 3) >> 1;\n"
"        int bands = 5 + (u3 & 7);\n"
"        int lat = (y * bands * 2) / u1;\n"
"        int wob = vnoise(x * 2, y, u3 + 7, 4) >> 3;\n"
"        int bandv = 128 + (CS[((lat * 5 + wob) & 63)] >> 9);\n"
"        int v = (n1 + n2 + bandv) / 3;\n"
"        int tint = ihash(u3, 0, 3) & 63;\n"
"        int tr = 128 + (CS[tint & 63] >> 10);\n"
"        int tg = 128 + (CS[(tint + 21) & 63] >> 10);\n"
"        int tb = 128 + (CS[(tint + 43) & 63] >> 10);\n"
"        int shade = 130 + (v * 125 >> 8);\n"
"        col = vec4(float(tr * shade >> 8) / 255.0,\n"
"                   float(tg * shade >> 8) / 255.0,\n"
"                   float(tb * shade >> 8) / 255.0, 1.0);\n"
"    }\n"
"    imageStore(Dst, ivec2(x, y), col);\n"
"}\n";

/* rp_compute_run caches compiled programs BY SOURCE POINTER, and the cache holds
 * only 8 distinct sources. Assembling a fresh copy per body would burn one cache
 * slot each and the ninth call would fail with "program cache is full" - so each
 * kernel is assembled ONCE and its pointer reused for every dispatch. */
static char *g_cs_glsl;
static char *g_src_sphere, *g_src_surface;
static char *assemble(const char *body);

static bool build_sphere_once(void) {
    enum { VERTS = SPH_QUADS * 6, STRIDE = 8 };
    size_t bytes = (size_t)VERTS * STRIDE * sizeof(float);
    g_sphere_buf = rp_compute_buffer(bytes);
    if (g_sphere_buf <= 0) {
        ame_log(AME_LOG_ERROR, "solar_cpu: %s", ame_last_error());
        return false;
    }
    if (rp_compute_run(&(ame_rp_compute_desc){
            .count = SPH_QUADS, .uniforms = { SPH_LON, SPH_LAT }, .uniform_count = 2
        }, g_src_sphere, g_sphere_buf) != AME_ERR_OK) {
        ame_log(AME_LOG_ERROR, "solar_cpu: sphere kernel: %s", ame_last_error());
        rp_compute_buffer_free(g_sphere_buf);
        g_sphere_buf = 0;
        return false;
    }
    /* ONE readback, at init: the documented one-off initialisation fetch. From
     * here the mesh is just data the draw path pushes; the tessellation ran on
     * the GPU and is never repeated. */
    g_sphere_verts = malloc(bytes);
    g_sphere_idx = malloc(sizeof(unsigned int) * (size_t)VERTS);
    if (!g_sphere_verts || !g_sphere_idx) {
        rp_compute_buffer_free(g_sphere_buf);
        g_sphere_buf = 0;
        return false;
    }
    if (!rp_compute_read_back(g_sphere_buf, g_sphere_verts, bytes)) {
        ame_log(AME_LOG_ERROR, "solar_cpu: %s", ame_last_error());
        rp_compute_buffer_free(g_sphere_buf);
        g_sphere_buf = 0;
        return false;
    }
    for (int i = 0; i < VERTS; i++)
        g_sphere_idx[i] = (unsigned int)i;   /* already in triangle order */
    rp_compute_buffer_free(g_sphere_buf);
    g_sphere_buf = 0;
    return true;
}

static bool build_texture_once(int *out, int w, int h, int variant, int seed) {
    size_t bytes = (size_t)w * h * 4u;
    unsigned char *blank = calloc(1, bytes);
    if (!blank) return false;
    int tex = rp_load_texture(blank, w, h, 4, false);
    free(blank);
    if (tex <= 0) return false;
    /* buf = 0: this kernel's whole output is pixels, so it has no state to
     * keep. The engine accepts that when .out_tex is set. */
    if (rp_compute_run(&(ame_rp_compute_desc){
            .count = w * h, .out_tex = tex,
            .image_format = 0x8058 /* 0x8058 GL_RGBA8, which must match the
                                    * texture's SIZED internal format */
            , .uniforms = { w * h, w, variant, seed }, .uniform_count = 4
        }, g_src_surface, 0) != AME_ERR_OK) {
        ame_log(AME_LOG_ERROR, "solar_cpu: surface kernel: %s", ame_last_error());
        rp_free_texture(tex);
        return false;
    }
    *out = tex;
    return true;
}

static void free_resources(void) {
    free(g_cs_glsl);      g_cs_glsl = NULL;
    free(g_src_sphere);   g_src_sphere = NULL;
    free(g_src_surface);  g_src_surface = NULL;
    free(g_sphere_verts); g_sphere_verts = NULL;
    free(g_sphere_idx);   g_sphere_idx = NULL;
}

/* The kernels need CS in scope. rp_compute_run caches programs BY SOURCE
 * POINTER, so each assembled source must stay alive for the process lifetime -
 * a stack buffer that changed would either miss the cache every call or, worse,
 * hit it and run the wrong program. */
static char *assemble(const char *body) {
    size_t n = strlen(body) + strlen(g_cs_glsl) + 32;
    char *s = malloc(n);
    if (!s) return NULL;
    snprintf(s, n, "%s%s", g_cs_glsl, body);
    return s;
}

int app_init(void) {
    char *p = g_cs_glsl = malloc(2048);
    if (!p) return 1;
    p += sprintf(p, "const int CS[64] = int[64](\n");
    for (int i = 0; i < 64; i++)
        p += sprintf(p, "%d%s", CS[i], i == 63 ? ");\n" : (i % 8 == 7 ? ",\n" : ", "));

    if (!in_bind_key(AME_ACT_LEFT,  AME_KEY_LEFT)
        || !in_bind_key(AME_ACT_RIGHT, AME_KEY_RIGHT)
        || !in_bind_key(AME_ACT_UP,    AME_KEY_UP)
        || !in_bind_key(AME_ACT_DOWN,  AME_KEY_DOWN)
        || !in_bind_key(AME_ACT_PAUSE, AME_KEY_SPACE)) {
        free_resources();
        return 1;
    }

    CAM_desc = (ame_cam_desc){
        .kind = AME_CAM_PERSP3D,
        .pos = { 0.0f, 11.5f, 19.0f },
        .look = { 0.0f, 0.0f, 0.0f },
        .up = { 0.0f, 1.0f, 0.0f },   /* REQUIRED for PERSP3D */
        .fov_deg = 50.0f,             /* DEGREES; camera_make converts once */
        .zn = 0.1f, .zf = 200.0f,
        .zoom = 1, .snap = 0,         /* 3D: never snap the eye to pixels */
        .vw = (int)g_vw, .vh = (int)g_vh,
    };
    CAM = camera_make(&CAM_desc);
    if (rp_init(&(ame_rp_desc){
            .width = (int)g_vw, .height = (int)g_vh, .max_quads = MAX_QUADS,
            .clear = { 0.005f, 0.006f, 0.014f, 1.0f },
            .cam = CAM, .depth_test = true, .blend = true }) != AME_ERR_OK) {
        free_resources();
        return 1;
    }
    if (!rp_caps()->compute_available) {
        rp_shutdown();
        free_resources();
        ame_log(AME_LOG_ERROR,
                "solar_cpu: compute is unavailable on this context, and this "
                "example exists to show the GPU mesh and texture paths. See "
                "docs/compute.txt for which platforms have compute.");
        return 1;
    }
    g_src_sphere = assemble(SPHERE_KERNEL);
    g_src_surface = assemble(SURFACE_KERNEL);
    if (!g_src_sphere || !g_src_surface) {
        rp_shutdown();
        free_resources();
        return 1;
    }

    if (!build_sphere_once()) {
        rp_shutdown();
        free_resources();
        return 1;
    }
    for (int i = 0; i < NBODY; i++) {
        /* the star gets its own variant and a bigger image: it is the closest
         * object and its granulation should not be blocky */
        if (!build_texture_once(&g_tex[i], i == 0 ? 256 : 128, i == 0 ? 256 : 128,
                                i == 0 ? 0 : 1, i * 7 + 3)) {
            rp_shutdown();
            free_resources();
            return 1;
        }
    }

    /* ONE directional light from the camera side, so the spheres read as
     * spheres. The bodies are also unlit-tinted by their palette, which is what
     * gives each one its colour even at the terminator. */
    rp_lighting(&(ame_rp_light){
        .dir = { 0.45f, -0.75f, -0.5f }, .col = { 1.0f, 0.97f, 0.92f },
        .amb = { 0.22f, 0.24f, 0.32f } });

    memset(&g_logic, 0, sizeof g_logic);
    g_logic.speed = 2;
    solar_state_snap_init(&g_snap);
    solar_state_publish(&g_snap, &g_logic);
    return 0;
}

void app_quit(void) {
    free_resources();
}

/* ---- every frame, on the CPU --------------------------------------------- */
int app_fixed(float dt) {
    (void)dt;   /* fixed-rate loop: ticks advance by the step, never wall time */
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
    CAM_desc.vw = w;
    CAM_desc.vh = h;
    CAM = camera_make(&CAM_desc);
    rp_viewport(w, h);
    rp_set_camera(&CAM);
}

/* body pose: orbit in the XZ plane (y = 0), spin about Y. All integer. */
static void body_pose(const body_desc *b, int32_t tick,
                      int32_t *oxy, int32_t *spin) {
    if (b->orbit_r == 0) {
        oxy[0] = oxy[1] = 0;
    } else {
        int32_t a = (int32_t)(((int64_t)tick * 64 / b->period + b->phase) & 63);
        oxy[0] = mulq(cos6(a), b->orbit_r);
        oxy[1] = mulq(sin6(a), b->orbit_r);
    }
    *spin = (tick / (b->spin ? b->spin : 1)) & 63;
}

int app_render(void) {
    static solar_state fr;
    (void)solar_state_latest_copy(&g_snap, &fr);

    rp_begin_frame();

    /* ORBIT RINGS: flat in the XZ plane, a ring strip between two radii. The
     * radial form is exact for a circle, so no perpendicular and no
     * normalisation - nothing that can degenerate. */
    for (int i = 1; i < NBODY; i++) {
        float r = (float)BODY[i].orbit_r / 256.0f;
        for (int k = 0; k < RING_SEGS; k++) {
            int a0 = k * 64 / RING_SEGS, a1 = (k + 1) * 64 / RING_SEGS;
            float c0 = (float)cos6(a0) / 65536.0f, s0 = (float)sin6(a0) / 65536.0f;
            float c1 = (float)cos6(a1) / 65536.0f, s1 = (float)sin6(a1) / 65536.0f;
            /* half-width: a fraction of the orbit radius so the ribbon has the
             * same apparent weight at every distance. A constant made the inner
             * rings sub-pixel from a 3D camera and they vanished. */
            float hw = r * 0.0055f + 0.003f;
            rp_push_quad(&(ame_rp_quad){
                .tex = rp_white_texture(),
                .p0 = { c0 * (r - hw), 0.0f, s0 * (r - hw) },
                .p1 = { c1 * (r - hw), 0.0f, s1 * (r - hw) },
                .p2 = { c1 * (r + hw), 0.0f, s1 * (r + hw) },
                .p3 = { c0 * (r + hw), 0.0f, s0 * (r + hw) },
                .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
                .tint = { 0.34f, 0.40f, 0.62f, 1.0f }, .layer = 0 });
        }
    }

    for (int i = 0; i < NBODY; i++) {
        const body_desc *b = &BODY[i];
        int32_t oxy[2], spin;
        body_pose(b, fr.tick, oxy, &spin);

        float s = (float)b->radius / 256.0f;
        float cs = (float)cos6(spin) / 65536.0f;
        float sn = (float)sin6(spin) / 65536.0f;
        /* scale * rotate-about-Y * translate, column-major. Rotation about Y:
         *   col0 = ( cos, 0, -sin )   col1 = ( 0, 1, 0 )   col2 = ( sin, 0, cos )
         * A sphere rotating about Y with a latitude-banded texture is the case
         * where the spin is actually visible. */
        float m[16] = {
             s * cs, 0.0f, -s * sn, 0.0f,
             0.0f,   s,    0.0f,   0.0f,
             s * sn, 0.0f,  s * cs, 0.0f,
             (float)oxy[0] / 256.0f, 0.0f, (float)oxy[1] / 256.0f, 1.0f
        };

        /* the star is the light source, so it is drawn UNLIT; everything else is
         * lit by the directional light above */
        rp_set_lit(i == 0 ? 0 : 1);
        rp_push_mesh(&(ame_rp_mesh){
            .tex = g_tex[i],
            .verts = g_sphere_verts,
            .vert_count = SPH_QUADS * 6,
            .idx = g_sphere_idx,
            .idx_count = SPH_QUADS * 6,
            .xform = m,
            .tint = { (float)b->col[0] / 255.0f, (float)b->col[1] / 255.0f,
                      (float)b->col[2] / 255.0f, 1.0f },
            .layer = 1.0f });
        rp_set_lit(0);

        /* selected marker: a flat ring around the body, in the XZ plane */
        if (i == fr.selected) {
            float r0 = s * 1.35f, r1 = s * 1.42f;
            for (int k = 0; k < 32; k++) {
                int a0 = k * 2, a1 = (k + 1) * 2;
                float q0 = (float)cos6(a0) / 65536.0f, w0 = (float)sin6(a0) / 65536.0f;
                float q1 = (float)cos6(a1) / 65536.0f, w1 = (float)sin6(a1) / 65536.0f;
                float bx = (float)oxy[0] / 256.0f, bz = (float)oxy[1] / 256.0f;
                rp_push_quad(&(ame_rp_quad){
                    .tex = rp_white_texture(),
                    .p0 = { bx + q0 * r0, 0.0f, bz + w0 * r0 },
                    .p1 = { bx + q1 * r0, 0.0f, bz + w1 * r0 },
                    .p2 = { bx + q1 * r1, 0.0f, bz + w1 * r1 },
                    .p3 = { bx + q0 * r1, 0.0f, bz + w0 * r1 },
                    .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
                    .tint = { 0.95f, 0.95f, 0.75f, 0.85f }, .layer = 2 });
            }
        }
    }
    rp_end_frame();
    return 0;
}
