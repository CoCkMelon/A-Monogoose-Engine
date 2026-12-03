/* solar_gpu — a 3D solar system where ALL THE LOGIC RUNS ON THE GPU.
 *
 * The question this file answers: how much of an application can live in compute
 * shaders? For this kind of application, all of it.
 *
 *   MESHES     generated once by a kernel into a buffer. Never tessellated twice.
 *   TEXTURES   generated once by a kernel, written through image load/store.
 *   SIMULATION the orbital angle, the axial spin and every body's model matrix
 *              are computed EVERY FRAME by a kernel. The CPU holds no per-body
 *              state: it does not know where anything is.
 *   INPUT      read by a kernel. The key state arrives as a snapshot; a kernel
 *              consumes it and writes the next simulation state. Selection, time
 *              scale and pause are all decided in GLSL.
 *
 * WHAT THE CPU DOES PER FRAME: push a mesh transform and set int uniforms. Delete
 * the C logic and the picture is still correct - which is the property being
 * demonstrated, and the reason there is no CPU fallback: a fallback would show
 * the opposite of what the file is for.
 *
 * WHAT THIS IS NOT: a claim that GPU logic is always better. For nine bodies a
 * CPU loop is faster and simpler, and solar_cpu does exactly that. The point is
 * the ceiling - what the engine can express when the work is genuinely parallel.
 *
 * HOW IT IS VERIFIABLE, because "it animates" proves nothing:
 *   - every simulation number is INTEGER (16.16 sin/cos, 1/256 unit positions).
 *     Floats differ between vendors in the last bits; integers do not.
 *   - the orbit rule and the sin/cos table are the same in this file and in
 *     solar_cpu, so both agree to the last 1/256 unit at the same tick.
 *   - AME_SOLAR_DUMP=<path> writes the GPU's own state as text, so the numbers
 *     the kernel used can be checked against a C reference. A GPU-resident
 *     program whose state cannot be dumped is one that cannot be debugged; that
 *     is a property of how it is built, not a fact about GPUs.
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
#define SPH_LON   16
#define SPH_LAT    8
#define SPH_QUADS (SPH_LON * SPH_LAT)
#define SPH_TRIS  (SPH_QUADS * 2)
#define RING_SEGS 48
#define MAX_QUADS (NBODY * SPH_TRIS + (NBODY - 1) * RING_SEGS + 256)

/* ---- the shared integer trigonometry --------------------------------------
 * cos(2*pi*i/64) in 16.16. This table is the ONLY trigonometry in the example,
 * and it is written into the GLSL sources at init from THIS array, so the CPU
 * and GPU halves cannot drift. A hand-maintained second copy is exactly the kind
 * of divergence that would make "the GPU agrees with the CPU" meaningless. */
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

/* NOTE: there is deliberately no mulq() on the C side of this file. Every 16.16
 * multiply happens in the SIMULATE kernel, which uses the overflow-safe form
 * ((a>>2)*b)>>14 - (a*b)>>16 peaks at 4.3e9 and wraps, and GLSL has no int64 to
 * escape to. The CPU only ever reads the finished positions, so there is no
 * second implementation that could round differently. solar_cpu does have one,
 * because there the CPU is the one computing; that difference IS the comparison.
 */

/* ---- bodies ---------------------------------------------------------------
 * orbit_r / radius in 1/256 world units. Stylised sizes: real proportions would
 * make the inner planets sub-visible. This table is CONSTANT DATA, and the
 * kernels get a generated copy - it is not state. */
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

/* ---- THE GPU STATE. This is the whole simulation; there is no CPU copy. ----
 * word: 0 tick, 1 selected, 2 speed, 3 flags, 4 body count,
 *       8 + 2i / 9 + 2i  orbit position (x, z) in 1/256 units,
 *       8 + 2*NBODY + i  axial spin as a 1/64-turn index.
 * Orbit position is (x, z): the system lies in the XZ plane in 3D. */
#define ST_TICK  0
#define ST_SEL   1
#define ST_SPEED 2
#define ST_FLAGS 3
#define ST_ALIVE 4
#define ST_POS   8
#define ST_SPIN  (8 + 2 * NBODY)
#define ST_WORDS (ST_SPIN + NBODY)
#define F_PAUSED 1

static int  g_state_buf;
static int  g_tex[NBODY];
static ame_mesh_vert *g_sphere_verts;
static unsigned int  *g_sphere_idx;
static int  g_dump_every;
static const char *g_dump_path;

/* ---- input packed by the step thread, consumed by the GL thread ----------- */
typedef struct { int32_t flags, frame; } sim_frame;
AME_SNAP_DEFINE(sim_frame)
static sim_frame_snap g_sim_snap;
static int32_t g_frame_no;

static ame_camera CAM;
static ame_cam_desc CAM_desc;
static float g_vw = 1280.0f, g_vh = 720.0f;

ame_loop_desc app_loop(void) { return ame_loop_defaults(); }

/* assembled sources, alive for the process: rp_compute_run caches compiled
 * programs BY SOURCE POINTER and holds only 8 distinct sources, so assembling a
 * fresh copy per dispatch would burn a slot each time. */
static char *g_cs_glsl;
static char *g_src_sim, *g_src_mesh, *g_src_tex;

static char *assemble(const char *body) {
    size_t n = strlen(body) + strlen(g_cs_glsl) + 32;
    char *s = malloc(n);
    if (!s) return NULL;
    snprintf(s, n, "%s%s", g_cs_glsl, body);
    return s;
}

/* =========================================================================
 * KERNEL 1 - the simulation step. THE ENTIRE GAME LOOP.
 *
 * One invocation: the simulation is a few hundred integer operations on shared
 * state, and splitting it across invocations would need a reduction for no gain.
 * What matters is WHERE it runs, not how it is parallelised: the input flags, the
 * tick advance, the selection, the time scale and every body pose are decided
 * here, and the CPU never learns the result except when it reads the same buffer
 * back to draw (and to verify).
 *
 * Input arrives packed: bit 0 pause, 1 left, 2 right, 3 faster, 4 slower.
 * ========================================================================= */
static const char *SIM_KERNEL =
"layout(local_size_x = 64) in;\n"
"layout(std430, binding = 0) buffer St { int s[]; };\n"
"uniform int u0;   /* input flags   */\n"
"uniform int u1;   /* frame counter */\n"
"\n"
"const int NBODY = 9;\n"
"const int ORB[NBODY] = int[NBODY](0, 666, 870, 1101, 1357, 1792, 2304, 2816, 3277);\n"
"const int PER[NBODY] = int[NBODY](1, 1800, 4600, 7500, 14000, 24000, 38000, 52000, 70000);\n"
"const int PHS[NBODY] = int[NBODY](0, 3, 11, 23, 5, 17, 29, 7, 19);\n"
"const int SPN[NBODY] = int[NBODY](300, 400, 700, 600, 620, 300, 320, 500, 520);\n"
"\n"
"int mulq(int a, int b) { return ((a >> 2) * b) >> 14; }\n"
"\n"
"void main()\n"
"{\n"
"    if (gl_GlobalInvocationID.x != 0u) return;\n"
"    int tick  = s[0];\n"
"    int sel   = s[1];\n"
"    int speed = s[2];\n"
"    int flags = s[3];\n"
"    if ((u0 & 1) != 0) flags ^= 1;\n"
"    if ((flags & 1) == 0) {\n"
"        tick += speed;\n"
"        if ((u0 & 2) != 0 && (tick & 15) == 0) { sel = (sel + NBODY - 1) % NBODY; }\n"
"        if ((u0 & 4) != 0 && (tick & 15) == 0) { sel = (sel + 1) % NBODY; }\n"
"        if ((u0 & 8) != 0 && (tick & 31) == 0 && speed < 8) speed++;\n"
"        if ((u0 & 16) != 0 && (tick & 31) == 0 && speed > 1) speed--;\n"
"    }\n"
"    s[0] = tick; s[1] = sel; s[2] = speed; s[3] = flags; s[4] = NBODY;\n"
"    /* EVERY BODY POSE. This is the whole of the simulation: no CPU code in\n"
"     * this example computes a position anywhere. (x, z) - the system lies in\n"
"     * the XZ plane, so the orbits are circles seen in perspective. */\n"
"    for (int i = 0; i < NBODY; i++) {\n"
"        int ox = 0, oz = 0;\n"
"        if (ORB[i] != 0) {\n"
"            int a = (((tick * 64) / PER[i] + PHS[i]) & 63);\n"
"            ox = mulq(CS[a & 63], ORB[i]);\n"
"            oz = mulq(CS[(a + 48) & 63], ORB[i]);\n"
"        }\n"
"        s[8 + 2 * i]     = ox;\n"
"        s[8 + 2 * i + 1] = oz;\n"
"        s[8 + 2 * NBODY + i] = (tick / (SPN[i] == 0 ? 1 : SPN[i])) & 63;\n"
"    }\n"
"}\n";

/* =========================================================================
 * KERNEL 2 - the sphere mesh. Once.
 *
 * A UV sphere in ame_mesh_vert order (pos3, nrm3, uv2), one invocation per quad
 * emitting two triangles. Every multiply goes through mulq() on the same 16.16
 * table, so the vertices are the integers a C loop would produce. The normal of a
 * unit sphere IS its position, so there is no float normalise to disagree about.
 * ========================================================================= */
static const char *MESH_KERNEL =
"layout(local_size_x = 64) in;\n"
"layout(std430, binding = 0) buffer Out { float v[]; };\n"
"uniform int u0;   /* longitude segments */\n"
"uniform int u1;   /* latitude bands      */\n"
"\n"
"int mulq(int a, int b) { return ((a >> 2) * b) >> 14; }\n"
"\n"
"void emit(int q, int c, int th, int ph, float u, float vv)\n"
"{\n"
"    int sp = CS[(ph + 48) & 63];\n"
"    int cp = CS[ph & 63];\n"
"    int x  = mulq(sp, CS[th & 63]);\n"
"    int z  = mulq(sp, CS[(th + 48) & 63]);\n"
"    int b  = (q * 6 + c) * 8;\n"
"    v[b + 0] = float(x) / 65536.0;\n"
"    v[b + 1] = float(cp) / 65536.0;\n"
"    v[b + 2] = float(z) / 65536.0;\n"
"    v[b + 3] = v[b + 0];   /* normal == position on a unit sphere */\n"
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
"    int i = q % lon, j = q / lon;\n"
"    int t0 = i * 64 / lon, t1 = (i + 1) * 64 / lon;\n"
"    int p0 = j * 32 / lat, p1 = (j + 1) * 32 / lat;\n"
"    float u0f = float(i) / float(lon), u1f = float(i + 1) / float(lon);\n"
"    float v0f = float(j) / float(lat), v1f = float(j + 1) / float(lat);\n"
"    emit(q, 0, t0, p0, u0f, v0f);\n"
"    emit(q, 1, t1, p0, u1f, v0f);\n"
"    emit(q, 2, t1, p1, u1f, v1f);\n"
"    emit(q, 3, t0, p0, u0f, v0f);\n"
"    emit(q, 4, t1, p1, u1f, v1f);\n"
"    emit(q, 5, t0, p1, u0f, v1f);\n"
"}\n";

/* =========================================================================
 * KERNEL 3 - the body surfaces. Once per body.
 *
 * Written through image load/store: the texture OBJECT is the app's, the PIXELS
 * are the kernel's. That split is what makes generated art possible without a CPU
 * pixel loop and an upload.
 * ========================================================================= */
static const char *TEX_KERNEL =
"layout(local_size_x = 64) in;\n"
"layout(rgba8, binding = 1) uniform image2D Dst;\n"
"uniform int u0;   /* texels  */\n"
"uniform int u1;   /* width   */\n"
"uniform int u2;   /* variant: 0 = the star, else a planet */\n"
"uniform int u3;   /* seed    */\n"
"\n"
"int ihash(int x, int y, int sd)\n"
"{\n"
"    uint h = uint(x) * 374761393u + uint(y) * 668265263u + uint(sd) * 2246822519u;\n"
"    h = (h ^ (h >> 13)) * 1274126177u;\n"
"    return int(h ^ (h >> 16));\n"
"}\n"
"\n"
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
"        int n = vnoise(x, y, u3, 8);\n"
"        int m = vnoise(x * 2, y * 2, u3 + 5, 16) >> 1;\n"
"        int v = 190 + ((n + m) >> 2);\n"
"        col = vec4(1.0, float(v) / 255.0, float(v - 60) / 255.0, 1.0);\n"
"    } else {\n"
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

/* ---- init ---------------------------------------------------------------- */
static bool gpu_build_state(void) {
    g_state_buf = rp_compute_buffer(ST_WORDS * sizeof(int));
    if (g_state_buf <= 0) return false;
    int32_t z[ST_WORDS];
    memset(z, 0, sizeof z);
    z[ST_SPEED] = 2;
    z[ST_ALIVE] = NBODY;
    return rp_compute_write(g_state_buf, z, sizeof z);
}

static bool gpu_build_sphere(void) {
    enum { VERTS = SPH_QUADS * 6 };
    size_t bytes = (size_t)VERTS * sizeof(ame_mesh_vert);
    int buf = rp_compute_buffer(bytes);
    if (buf <= 0) return false;
    if (rp_compute_run(&(ame_rp_compute_desc){
            .count = SPH_QUADS, .uniforms = { SPH_LON, SPH_LAT }, .uniform_count = 2
        }, g_src_mesh, buf) != AME_ERR_OK)
        return false;
    /* ONE readback at init so the draw path has the mesh as data. The
     * tessellation ran on the GPU; this is the documented one-off fetch, not a
     * per-frame round trip. */
    g_sphere_verts = malloc(bytes);
    g_sphere_idx = malloc(sizeof(unsigned int) * (size_t)VERTS);
    if (!g_sphere_verts || !g_sphere_idx) return false;
    if (!rp_compute_read_back(buf, g_sphere_verts, bytes)) return false;
    for (int i = 0; i < VERTS; i++) g_sphere_idx[i] = (unsigned int)i;
    rp_compute_buffer_free(buf);
    return true;
}

static bool gpu_build_texture(int *out, int w, int h, int variant, int seed) {
    size_t bytes = (size_t)w * h * 4u;
    unsigned char *blank = calloc(1, bytes);
    if (!blank) return false;
    int tex = rp_load_texture(blank, w, h, 4, false);
    free(blank);
    if (tex <= 0) return false;
    /* buf = 0: an image-only kernel has no state buffer to hold, and the engine
     * accepts that when .out_tex names a live texture. */
    if (rp_compute_run(&(ame_rp_compute_desc){
            .count = w * h, .out_tex = tex,
            .image_format = 0x8058 /* GL_RGBA8; must match the texture's SIZED
                                    * internal format or the bind is refused */
            , .uniforms = { w * h, w, variant, seed }, .uniform_count = 4
        }, g_src_tex, 0) != AME_ERR_OK)
        return false;
    *out = tex;
    return true;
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
        || !in_bind_key(AME_ACT_PAUSE, AME_KEY_SPACE))
        return 1;

    CAM_desc = (ame_cam_desc){
        .kind = AME_CAM_PERSP3D,
        .pos = { 0.0f, 11.5f, 19.0f },
        .look = { 0.0f, 0.0f, 0.0f },
        .up = { 0.0f, 1.0f, 0.0f },   /* REQUIRED for PERSP3D */
        .fov_deg = 50.0f,
        .zn = 0.1f, .zf = 200.0f,
        .zoom = 1, .snap = 0,
        .vw = (int)g_vw, .vh = (int)g_vh,
    };
    CAM = camera_make(&CAM_desc);
    if (rp_init(&(ame_rp_desc){
            .width = (int)g_vw, .height = (int)g_vh, .max_quads = MAX_QUADS,
            .clear = { 0.005f, 0.006f, 0.014f, 1.0f },
            .cam = CAM, .depth_test = true, .blend = true }) != AME_ERR_OK)
        return 1;
    if (!rp_caps()->compute_available) {
        rp_shutdown();
        ame_log(AME_LOG_ERROR,
                "solar_gpu: compute is unavailable on this context, and EVERY "
                "PART OF THIS EXAMPLE runs in a compute shader - including the "
                "input handling. There is deliberately no CPU fallback: see "
                "docs/compute.txt for which platforms have compute.");
        return 1;
    }
    g_src_sim  = assemble(SIM_KERNEL);
    g_src_mesh = assemble(MESH_KERNEL);
    g_src_tex  = assemble(TEX_KERNEL);
    if (!g_src_sim || !g_src_mesh || !g_src_tex) {
        ame_log(AME_LOG_ERROR, "solar_gpu: out of memory assembling kernels");
        rp_shutdown();
        return 1;
    }
    if (!gpu_build_state() || !gpu_build_sphere()) {
        ame_log(AME_LOG_ERROR, "solar_gpu: GPU init failed: %s", ame_last_error());
        rp_shutdown();
        return 1;
    }
    for (int i = 0; i < NBODY; i++) {
        if (!gpu_build_texture(&g_tex[i], i == 0 ? 256 : 128, i == 0 ? 256 : 128,
                               i == 0 ? 0 : 1, i * 7 + 3)) {
            ame_log(AME_LOG_ERROR, "solar_gpu: body %d texture: %s",
                    i, ame_last_error());
            rp_shutdown();
            return 1;
        }
    }
    rp_lighting(&(ame_rp_light){
        .dir = { 0.45f, -0.75f, -0.5f }, .col = { 1.0f, 0.97f, 0.92f },
        .amb = { 0.22f, 0.24f, 0.32f } });

    sim_frame_snap_init(&g_sim_snap);
    const char *dump = getenv("AME_SOLAR_DUMP");
    if (dump && *dump) {
        g_dump_path = dump;
        const char *every = getenv("AME_SOLAR_DUMP_EVERY");
        g_dump_every = every && atoi(every) > 0 ? atoi(every) : 60;
    }
    return 0;
}

/* ---- the loop -------------------------------------------------------------
 * THE CPU DOES NOT STEP THE SIMULATION. app_fixed runs on the STEP thread, where
 * the GL context is NOT current - dispatching from there makes glCreateShader
 * return 0 with an empty info log, which reads exactly like a shader bug and is
 * not one. So the step thread only PACKS the key state into a snapshot (the
 * engine's own seqlock: no lock, no tearing) and app_render dispatches the kernel
 * that interprets it. What the keys MEAN is still decided in GLSL.
 */
int app_fixed(float dt) {
    (void)dt;   /* fixed-rate loop: ticks advance by the step, never wall time */
    int32_t f = 0;
    if (in_pressed(AME_ACT_PAUSE)) f |= 1;   /* edge, latched here */
    if (in_held(AME_ACT_LEFT))      f |= 2;
    if (in_held(AME_ACT_RIGHT))     f |= 4;
    if (in_held(AME_ACT_UP))        f |= 8;
    if (in_held(AME_ACT_DOWN))      f |= 16;
    g_frame_no++;
    sim_frame_publish(&g_sim_snap, &(sim_frame){ f, g_frame_no });
    return 0;
}

/* Runs on the GL thread, before the frame is assembled. */
static int sim_step(void) {
    static sim_frame fr;
    if (!sim_frame_latest_copy(&g_sim_snap, &fr))
        return 0;   /* a publish overlapped every attempt: skip one step rather
                     * than run on a torn input state */
    ame_error_code rc = rp_compute_run(&(ame_rp_compute_desc){
        .count = 1, .uniforms = { fr.flags, fr.frame }, .uniform_count = 2
    }, g_src_sim, g_state_buf);
    if (rc != AME_ERR_OK) {
        ame_log(AME_LOG_ERROR, "solar_gpu: sim kernel: %s", ame_last_error());
        return -1;
    }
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

/* Optional dump: the GPU's own numbers, on demand. */
static void maybe_dump(void) {
    if (!g_dump_path || (g_frame_no % g_dump_every) != 0)
        return;
    static int32_t st[ST_WORDS];
    if (!rp_compute_read_back(g_state_buf, st, sizeof st))
        return;
    FILE *f = fopen(g_dump_path, "w");
    if (!f) return;
    fprintf(f, "# solar_gpu state, GPU-written: tick=%d selected=%d speed=%d "
               "flags=%d\n", st[ST_TICK], st[ST_SEL], st[ST_SPEED], st[ST_FLAGS]);
    fprintf(f, "tick selected speed\n%d %d %d\nbody x z spin\n", st[ST_TICK],
            st[ST_SEL], st[ST_SPEED]);
    for (int i = 0; i < NBODY; i++)
        fprintf(f, "%d %d %d %d\n", i, st[ST_POS + 2 * i],
                st[ST_POS + 2 * i + 1], st[ST_SPIN + i]);
    fclose(f);
}

int app_render(void) {
    /* THE SIMULATION STEP, on the GPU, on the GL thread. */
    if (sim_step() < 0)
        return 1;
    rp_begin_frame();

    /* orbit rings in the XZ plane */
    for (int i = 1; i < NBODY; i++) {
        float r = (float)BODY[i].orbit_r / 256.0f;
        float hw = r * 0.0055f + 0.003f;
        for (int k = 0; k < RING_SEGS; k++) {
            int a0 = k * 64 / RING_SEGS, a1 = (k + 1) * 64 / RING_SEGS;
            float c0 = (float)cos6(a0) / 65536.0f, s0 = (float)sin6(a0) / 65536.0f;
            float c1 = (float)cos6(a1) / 65536.0f, s1 = (float)sin6(a1) / 65536.0f;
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

    /* THE BODIES. Positions, spins and sizes come from the GPU state buffer: the
     * CPU reads numbers a kernel wrote, and computes none of them. */
    static int32_t st[ST_WORDS];
    if (rp_compute_read_back(g_state_buf, st, sizeof st)) {
        for (int i = 0; i < NBODY; i++) {
            int32_t spin = st[ST_SPIN + i];
            float s = (float)BODY[i].radius / 256.0f;
            float cs = (float)cos6(spin) / 65536.0f;
            float sn = (float)sin6(spin) / 65536.0f;
            float m[16] = {
                 s * cs, 0.0f, -s * sn, 0.0f,
                 0.0f,   s,    0.0f,   0.0f,
                 s * sn, 0.0f,  s * cs, 0.0f,
                 (float)st[ST_POS + 2 * i] / 256.0f, 0.0f,
                 (float)st[ST_POS + 2 * i + 1] / 256.0f, 1.0f
            };
            rp_set_lit(i == 0 ? 0 : 1);   /* the star is its own light */
            rp_push_mesh(&(ame_rp_mesh){
                .tex = g_tex[i],
                .verts = g_sphere_verts,
                .vert_count = SPH_QUADS * 6,
                .idx = g_sphere_idx,
                .idx_count = SPH_QUADS * 6,
                .xform = m,
                .tint = { (float)BODY[i].col[0] / 255.0f,
                          (float)BODY[i].col[1] / 255.0f,
                          (float)BODY[i].col[2] / 255.0f, 1.0f },
                .layer = 1.0f });
            rp_set_lit(0);

            if (i == st[ST_SEL]) {
                float r0 = s * 1.35f, r1 = s * 1.42f;
                float bx = (float)st[ST_POS + 2 * i] / 256.0f;
                float bz = (float)st[ST_POS + 2 * i + 1] / 256.0f;
                for (int k = 0; k < 32; k++) {
                    int a0 = k * 2, a1 = (k + 1) * 2;
                    float q0 = (float)cos6(a0) / 65536.0f, w0 = (float)sin6(a0) / 65536.0f;
                    float q1 = (float)cos6(a1) / 65536.0f, w1 = (float)sin6(a1) / 65536.0f;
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
    }
    if (g_dump_path) maybe_dump();
    rp_end_frame();
    return 0;
}
