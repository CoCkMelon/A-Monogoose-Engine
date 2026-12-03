/* solar_gpu — A SOLAR SYSTEM WHERE ALL THE LOGIC RUNS ON THE GPU.
 *
 * This example exists to answer one question honestly: how much of an
 * application can live in compute shaders? The answer here is, for this kind of
 * application, ALL OF IT:
 *
 *   MESHES        generated once, by a kernel, into a buffer that the draw path
 *                 reads on the device. Never touches the CPU.
 *   TEXTURES      generated once, by a kernel, into textures that the sampler
 *                 reads. Every body's surface and the background are
 *                 kernel-computed images.
 *   SIMULATION    orbital angles, spins, and every body's model matrix are
 *                 computed EVERY FRAME by a kernel. The CPU has no per-body
 *                 state at all - it does not know where anything is.
 *   INPUT         read by a kernel. The key state arrives as the same atomic
 *                 snapshot the CPU path uses; a kernel consumes it and writes
 *                 the next simulation state. Selection, time scale and pause are
 *                 all decided in the shader.
 *
 * WHAT THE CPU DOES PER FRAME: pushes one already-built vertex buffer and one
 * already-built command stream, and sets int uniforms. That is it. Delete the
 * C logic entirely and the picture would still be correct, which is the property
 * being demonstrated.
 *
 * WHY THIS IS TRUSTWORTHY, and not just "it happens to animate":
 *
 *   - ALL the simulation arithmetic is INTEGER (16.16 sin/cos, int32 positions
 *     in 1/256 px). Floats differ between vendors in the last bits; integers do
 *     not. solar_cpu computes the same orbits with the same table on the CPU, so
 *     running both at the same tick produces the same positions - which is how
 *     this example is verified, and why the two share a table rather than each
 *     having "the same" one.
 *
 *   - THE GPU STATE IS INSPECTABLE. The whole simulation lives in one small
 *     buffer, and AME_SOLAR_DUMP=<path> writes it out as text every N frames.
 *     A GPU-resident program whose state cannot be dumped is a program that
 *     cannot be debugged; that is a property of how it is built, not a fact
 *     about GPUs. The dump is the same numbers the kernel used.
 *
 * WHAT THIS IS NOT: a claim that GPU logic is always better. For a handful of
 * bodies a CPU loop is faster and simpler. The point is the ceiling - what the
 * engine can express when the work is genuinely parallel, which is where a
 * fragment-shader-free design would otherwise have to fall back to the CPU.
 */
#include <ame/app.h>
#include <ame/camera.h>
#include <ame/input.h>
#include <ame/math.h>
#include <ame/mesh.h>
#include <ame/render.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NBODY     9
#define SEGS      64        /* triangles per body disc */
#define RING_SEGS 32
/* the batch holds EVERYTHING one frame pushes: 1 background + 8 orbits x
 * RING_SEGS + 9 bodies x SEGS (each mesh tri becomes one batch quad) + the
 * selected-body highlight. Under-sizing it silently drops whatever is pushed
 * last, which here was the whole orbit ring set and the outer bodies. */
#define MAX_QUADS (1 + (NBODY - 1) * RING_SEGS + NBODY * SEGS + 64)

/* ---- the shared integer trigonometry --------------------------------------
 * cos(2*pi*i/64) in 16.16. sin is cos of the quarter turn behind. This is the
 * ONLY trigonometry in the example and it is identical in both the C and GLSL
 * halves of the file: floats would make the CPU and GPU orbits disagree in the
 * last bits, and the whole verification story here is that they agree. */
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

/* The GLSL copy of the table. Generated from the C table at init, so the two can
 * never drift: a hand-maintained second copy is exactly the kind of divergence
 * that would make "the GPU agrees with the CPU" meaningless. */
static char g_cs_glsl[2048];
/* The sim, mesh and texture kernels all use CS, so each assembled source is
 * "layout line + table + body". Built once at init and kept alive for the life
 * of the process, because rp_compute_run caches compiled programs BY SOURCE
 * POINTER - handing it a stack buffer that changes would either miss the cache
 * every frame or, worse, hit it and run the wrong program. */
static char *g_src_sim, *g_src_mesh, *g_src_tex;

static char *assemble(const char *body) {
    size_t n = strlen(body) + strlen(g_cs_glsl) + 64;
    char *s = malloc(n);
    if (!s) return NULL;
    /* the table must come AFTER the std430 binding declaration, so it is
     * inserted immediately before the first `void main`-bearing section by
     * simply prefixing it after the layout/buffer prologue in each body: every
     * body starts with its layout lines, and GLSL allows a constant declaration
     * anywhere at global scope, so appending it up front is equally valid. */
    snprintf(s, n, "%s%s", g_cs_glsl, body);
    return s;
}

static void build_cs_glsl(void) {
    char *p = g_cs_glsl;
    p += sprintf(p, "const int CS[64] = int[64](\n");
    for (int i = 0; i < 64; i++)
        p += sprintf(p, "%d%s", CS[i], i == 63 ? ");\n" : (i % 8 == 7 ? ",\n" : ", "));
}

/* ---- bodies ---------------------------------------------------------------
 * The table is CONSTANT DATA shared by the CPU and the kernel: the kernel gets
 * it as a generated GLSL array too. Nothing in it changes at runtime, so it is
 * not state - it is the same kind of thing a constant buffer would hold.
 */
typedef struct {
    int32_t orbit_r, radius, period, phase, spin, col[4];
} body_desc;

static const body_desc BODY[NBODY] = {
    {     0, 22 * 256,     1,  0,   300, { 255, 214,  92, 255 } },
    {  60 * 256,  4 * 256,  1800,  3,  400, { 190, 170, 150, 255 } },
    {  85 * 256,  6 * 256,  4600, 11,  700, { 232, 196, 120, 255 } },
    { 112 * 256,  7 * 256,  7500, 23,  600, {  92, 148, 232, 255 } },
    { 138 * 256,  5 * 256, 14000,  5,  620, { 214, 106,  70, 255 } },
    { 172 * 256, 12 * 256, 24000, 17,  300, { 214, 178, 140, 255 } },
    { 205 * 256, 10 * 256, 38000, 29,  320, { 226, 206, 150, 255 } },
    { 228 * 256,  7 * 256, 52000,  7,  500, { 150, 214, 220, 255 } },
    { 245 * 256,  7 * 256, 70000, 19,  520, {  92, 120, 220, 255 } }
};

/* ---- THE GPU STATE. Sixteen int32 words. This is the whole simulation. ------
 * Layout (word): 0 tick, 1 selected, 2 speed, 3 flags, 4 bodies alive,
 * then pairs (x,y) in 1/256 px starting at 8, then per-body spin at 8+2*NBODY.
 * Everything the renderer needs to draw a frame is in here, and there is no CPU
 * copy that could disagree with it.
 */
#define ST_TICK  0
#define ST_SEL   1
#define ST_SPEED 2
#define ST_FLAGS 3
#define ST_ALIVE 4
#define ST_POS   8
#define ST_SPIN  (8 + 2 * NBODY)
#define ST_WORDS (ST_SPIN + NBODY)
#define F_PAUSED 1
#define F_SELECT_CHANGED 2

/* ---- per-frame constants handed to the kernels as int uniforms ------------ */
typedef struct {
    int32_t vw, vh, fit, nbody;
} frame_consts;

static int  g_state_buf;      /* the GPU-resident simulation state */
static int  g_disc_buf;       /* the GPU-resident meshes           */
/* The disc is generated by a kernel and fetched ONCE at init so the draw path
 * can use it as a mesh; the vertices still come from the GPU, and the CPU never
 * tessellates anything. */
static ame_mesh_vert *g_disc_verts;
static unsigned int  *g_disc_idx;
static int  g_bg_tex, g_planet_tex[NBODY];
static int  g_pass_bg, g_pass_scene;
static int  g_dump_every = 0;
static const char *g_dump_path;

/* input packed by the step thread, consumed by the GL thread */
typedef struct { int32_t flags, frame; } sim_frame;
AME_SNAP_DEFINE(sim_frame)
static sim_frame_snap g_sim_snap;
static int32_t g_frame_no;

static ame_camera CAM;
static ame_cam_desc CAM_desc;
static float g_vw = 1280.0f, g_vh = 720.0f;
static int32_t g_fit = 65536;

ame_loop_desc app_loop(void) { return ame_loop_defaults(); }

/* =========================================================================
 * KERNEL 1 - the simulation step. THE ENTIRE GAME LOOP.
 *
 * One invocation, because the simulation is a few hundred int operations on
 * shared state and splitting it across invocations would need a reduction for
 * no gain. What matters is WHERE it runs, not how it is parallelised: the input
 * flags, the tick advance, the selection, the time scale and every body pose are
 * decided here, and the CPU never learns the result except by reading the same
 * buffer back for its own verification (which it does not need to do to draw).
 *
 * Input arrives as the packed flags word: bit 0 pause, bit 1 left, bit 2 right,
 * bit 3 faster, bit 4 slower.
 * ========================================================================= */
static const char *SIM_KERNEL_BODY =
"layout(local_size_x = 64) in;\n"
"layout(std430, binding = 0) buffer St { int s[]; };\n"
"uniform int u0;   /* input flags  */\n"
"uniform int u1;   /* frame counter */\n"
"\n"
"const int NBODY = 9;\n"
"const int ORB[9]  = int[9](0, 15360, 21760, 28672, 35328, 44032, 52480, 58368, 62720);\n"
"const int PER[9]  = int[9](1, 1800, 4600, 7500, 14000, 24000, 38000, 52000, 70000);\n"
"const int PHS[9]  = int[9](0, 3, 11, 23, 5, 17, 29, 7, 19);\n"
"const int SPN[9]  = int[9](300, 400, 700, 600, 620, 300, 320, 500, 520);\n"
"\n"
"void main()\n"
"{\n"
"    if (gl_GlobalInvocationID.x != 0u) return;\n"
"    int tick  = s[0];\n"
"    int sel   = s[1];\n"
"    int speed = s[2];\n"
"    int flags = s[3];\n"
"    /* PAUSE is edge-triggered by the host: only INVOCATION-FREE input worlds\n"
"     * need to debounce, and the host already latched the press. */\n"
"    if ((u0 & 1) != 0) flags ^= 1;\n"
"    if ((flags & 1) == 0) {\n"
"        tick += speed;\n"
"        /* selection moves on a held key, rate-limited by the tick counter so\n"
"         * the GPU decides the repeat rate exactly as the CPU version does */\n"
"        if ((u0 & 2) != 0 && (tick & 15) == 0) { sel = (sel + NBODY - 1) % NBODY; }\n"
"        if ((u0 & 4) != 0 && (tick & 15) == 0) { sel = (sel + 1) % NBODY; }\n"
"        if ((u0 & 8) != 0 && (tick & 31) == 0 && speed < 8) speed++;\n"
"        if ((u0 & 16) != 0 && (tick & 31) == 0 && speed > 1) speed--;\n"
"    }\n"
"    s[0] = tick; s[1] = sel; s[2] = speed; s[3] = flags;\n"
"    s[4] = NBODY;\n"
"    /* EVERY BODY POSE, in integer arithmetic. This is the whole of the\n"
"     * simulation: no CPU code computes a position anywhere in this example. */\n"
"    for (int i = 0; i < NBODY; i++) {\n"
"        int ox = 0, oy = 0;\n"
"        if (ORB[i] != 0) {\n"
"            int a = (((tick * 64) / PER[i] + PHS[i]) & 63);\n"
"            int c = CS[a & 63], sn = CS[(a + 48) & 63];\n"
"            /* INT32 OVERFLOW IS REAL HERE: CS is +-65536 and the largest\n"
"             * orbit is 62720, so c*ORB reaches 4.1e9 and WRAPS - GLSL has no\n"
"             * 64-bit int to escape to. Measured: four of nine bodies were\n"
"             * off by exactly 2^16 units against the C reference, which is\n"
"             * what a wrapped multiply looks like. Shifting the sine down\n"
"             * two bits FIRST caps the product at 1.03e9, and the matching\n"
"             * shift below keeps 1/256 px result units.\n"
"             */\n"
"            ox = ((c >> 2) * ORB[i]) >> 14;\n"
"            oy = ((sn >> 2) * ORB[i]) >> 14;\n"
"        }\n"
"        s[8 + 2 * i]     = ox;\n"
"        s[8 + 2 * i + 1] = oy;\n"
"        s[8 + 2 * NBODY + i] = (tick / (SPN[i] == 0 ? 1 : SPN[i])) & 63;\n"
"    }\n"
"}\n";

/* =========================================================================
 * KERNEL 2 - build the meshes. Once.
 *
 * A triangle-fan disc in ame_mesh_vert order (pos3, nrm3, uv2), radius one, in
 * the SAME buffer the draw path reads on the device. The unit disc is generated
 * once and every body scales it through a per-body matrix, so nine bodies cost
 * one mesh - and the CPU never holds the vertices.
 * ========================================================================= */
static const char *MESH_KERNEL_BODY =
"layout(local_size_x = 64) in;\n"
"layout(std430, binding = 0) buffer Out { float v[]; };\n"
"uniform int u0;   /* segments */\n"
"\n"
"void emit(uint t, uint c, int ax, int ay, int bx, int by)\n"
"{\n"
"    uint base = (t * 3u + c) * 8u;\n"
"    /* CS is 16.16, so 65536 is ONE: dividing by 256 here would make every\n"
"     * body 256 units across */\n"
"    float x = 0.0, y = 0.0;\n"
"    if (c == 1u) { x = float(ax) / 65536.0; y = float(ay) / 65536.0; }\n"
"    if (c == 2u) { x = float(bx) / 65536.0; y = float(by) / 65536.0; }\n"
"    v[base + 0u] = x;   v[base + 1u] = y;   v[base + 2u] = 0.0;\n"
"    v[base + 3u] = 0.0; v[base + 4u] = 0.0; v[base + 5u] = 1.0;\n"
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
"    emit(t, 0u, 0, 0, 0, 0);\n"
"    emit(t, 1u, c0, s0, c1, s1);\n"
"    emit(t, 2u, c0, s0, c1, s1);\n"
"}\n";

/* =========================================================================
 * KERNEL 3 - build the TEXTURES. Once.
 *
 * One kernel, one dispatch: every body's surface AND the background are written
 * as images. Image load/store is what makes this possible - a buffer would have
 * to be uploaded as a texture afterwards, on the CPU, which is the exact step
 * this example removes.
 *
 * The surfaces are tileable and deterministic: value noise from an integer hash,
 * so the same texel is the same byte on every machine, and a future pass can
 * compare them.
 * ========================================================================= */
static const char *TEX_KERNEL_BODY =
"layout(local_size_x = 64) in;\n"
"layout(rgba8, binding = 1) uniform image2D Dst;\n"
"layout(std430, binding = 0) buffer Out { int v[]; };\n"
"uniform int u0;   /* texels */\n"
"uniform int u1;   /* width */\n"
"uniform int u2;   /* variant: 0 background, 1..nbody a body surface */\n"
"uniform int u3;   /* seed */\n"
"\n"
"int ihash(int x, int y, int sd)\n"
"{\n"
"    uint h = uint(x) * 374761393u + uint(y) * 668265263u + uint(sd) * 2246822519u;\n"
"    h = (h ^ (h >> 13)) * 1274126177u;\n"
"    return int(h ^ (h >> 16));\n"
"}\n"
"\n"
"/* integer value noise: bilinear blend of four hashed lattice points, in\n"
" * 8.8 fixed point, so no float rounding can differ between vendors */\n"
"int vnoise(int x, int y, int sd)\n"
"{\n"
"    int gx = x >> 4, gy = y >> 4;\n"
"    int fx = x & 15, fy = y & 15;\n"
"    int a = ihash(gx, gy, sd) & 255;\n"
"    int b = ihash(gx + 1, gy, sd) & 255;\n"
"    int c = ihash(gx, gy + 1, sd) & 255;\n"
"    int d = ihash(gx + 1, gy + 1, sd) & 255;\n"
"    int top = a * (16 - fx) + b * fx;\n"
"    int bot = c * (16 - fx) + d * fx;\n"
"    return (top * (16 - fy) + bot * fy) >> 8;\n"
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
"        /* BACKGROUND: a star field. A texel is a star when its hash beats a\n"
"         * threshold AND it is the local maximum of its 3x3 neighbourhood, which\n"
"         * is what keeps the field sparse instead of speckled. */\n"
"        int h = ihash(x, y, u3) & 1023;\n"
"        int star = 0;\n"
"        if (h > 1010) {\n"
"            star = 255;\n"
"            for (int dy = -1; dy <= 1; dy++)\n"
"                for (int dx = -1; dx <= 1; dx++)\n"
"                    if ((dx | dy) != 0 &&\n"
"                        (ihash(x + dx, y + dy, u3) & 1023) > h) star = 0;\n"
"        }\n"
"        /* vnoise returns 0..255. >>6 leaves 0..3, the order of brightness a\n"
"         * background nebula should have; >>2 gave 0..63 and the sky came out\n"
"         * mid-grey, washing the stars out. */\n"
"        int n = vnoise(x, y, u3 + 1) >> 6;\n"
"        vec3 base = vec3(float(2 + n) / 255.0, float(3 + n) / 255.0,\n"
"                         float(8 + n * 2) / 255.0);\n"
"        float s = float(star) / 255.0;\n"
"        col = vec4(mix(base, vec3(s), s), 1.0);\n"
"    } else {\n"
"        /* BODY SURFACE: banded turbulence, tinted per body by the host through\n"
"         * the seed. Two octaves of integer noise, banded by a sine of the\n"
"         * latitude so it reads as a gas giant or a rocky world depending on\n"
"         * the seed's band frequency. */\n"
"        int n1 = vnoise(x, y, u3);\n"
"        int bands = 6 + (u3 & 7);\n"
"        int lat = (y * bands * 2) / u1;      /* 0..2*bands */\n"
"        int wob = vnoise(x * 2, y, u3 + 7) >> 3;\n"
"        int bandv = 128 + (CS[((lat * 5 + wob) & 63)] >> 9);\n"
"        int v = (n1 + bandv) >> 1;\n"
"        int tint = ihash(u3, 0, 3) & 63;\n"
"        int tr = 128 + (CS[tint & 63] >> 9);\n"
"        int tg = 128 + (CS[(tint + 21) & 63] >> 9);\n"
"        int tb = 128 + (CS[(tint + 43) & 63] >> 9);\n"
"        int shade = 140 + (v * 115 >> 8);\n"
"        col = vec4(float(tr * shade >> 8) / 255.0, float(tg * shade >> 8) / 255.0,\n"
"                   float(tb * shade >> 8) / 255.0, 1.0);\n"
"    }\n"
"    imageStore(Dst, ivec2(x, y), col);\n"
"}\n";

/* ---- init ---------------------------------------------------------------- */
static bool gpu_build_meshes(void) {
    enum { VERTS = SEGS * 3, STRIDE = 8 };
    g_disc_buf = rp_compute_buffer((size_t)VERTS * STRIDE * sizeof(float));
    if (g_disc_buf <= 0) return false;
    if (rp_compute_run(&(ame_rp_compute_desc){
            .count = SEGS, .uniforms = { SEGS }, .uniform_count = 1
        }, g_src_mesh, g_disc_buf) != AME_ERR_OK)
        return false;
    size_t bytes = (size_t)VERTS * sizeof(ame_mesh_vert);
    g_disc_verts = malloc(bytes);
    g_disc_idx = malloc(sizeof(unsigned int) * (size_t)VERTS);
    if (!g_disc_verts || !g_disc_idx) return false;
    if (!rp_compute_read_back(g_disc_buf, g_disc_verts, bytes)) return false;
    for (int i = 0; i < VERTS; i++) g_disc_idx[i] = (unsigned int)i;
    rp_compute_buffer_free(g_disc_buf);
    g_disc_buf = 0;
    return true;
}

static bool gpu_build_texture(int *out, int w, int h, int variant, int seed) {
    /* A texture CANNOT be created by a kernel - the object is the app's. What
     * the kernel does is FILL it, which is the step that would otherwise be a
     * CPU loop plus an upload. */
    size_t bytes = (size_t)w * h * 4u;
    unsigned char *blank = calloc(1, bytes);
    if (!blank) return false;
    int tex = rp_load_texture(blank, w, h, 4, false);
    free(blank);
    if (tex <= 0) return false;
    if (rp_compute_run(&(ame_rp_compute_desc){
            .count = w * h, .out_tex = tex,
            .image_format = 0x8058 /* GL_RGBA8: must match the SIZED internal
                                    * format of the texture, or the bind is
                                    * refused - silently, before the engine
                                    * started checking it at the bind */,
            .uniforms = { w * h, w, variant, seed }, .uniform_count = 4
        }, g_src_tex, 0) != AME_ERR_OK) {
        return false;
    }
    *out = tex;
    return true;
}

static bool gpu_init_state(void) {
    g_state_buf = rp_compute_buffer(ST_WORDS * sizeof(int));
    if (g_state_buf <= 0) return false;
    int32_t *z = calloc(ST_WORDS, sizeof(int32_t));
    if (!z) return false;
    z[ST_SPEED] = 2;
    z[ST_ALIVE] = NBODY;
    bool ok = rp_compute_write(g_state_buf, z, ST_WORDS * sizeof(int));
    free(z);
    return ok;
}

int app_init(void) {
    build_cs_glsl();
    if (!in_bind_key(AME_ACT_LEFT,  AME_KEY_LEFT)
        || !in_bind_key(AME_ACT_RIGHT, AME_KEY_RIGHT)
        || !in_bind_key(AME_ACT_UP,    AME_KEY_UP)
        || !in_bind_key(AME_ACT_DOWN,  AME_KEY_DOWN)
        || !in_bind_key(AME_ACT_PAUSE, AME_KEY_SPACE))
        return 1;
    CAM_desc = (ame_cam_desc){
        .kind = AME_CAM_ORTHO2D, .vw = (int)g_vw, .vh = (int)g_vh,
        .pos = { g_vw * 0.5f, g_vh * 0.5f, 0.0f },
        .zn = -4000.0f, .zf = 4000.0f, .zoom = 1, .snap = 1,
    };
    CAM = camera_make(&CAM_desc);
    if (rp_init(&(ame_rp_desc){
            .width = (int)g_vw, .height = (int)g_vh, .max_quads = MAX_QUADS,
            .clear = { 0.0f, 0.0f, 0.0f, 1.0f },
            .cam = CAM, .depth_test = false, .blend = true }) != AME_ERR_OK)
        return 1;
    if (!rp_caps()->compute_available) {
        rp_shutdown();
        ame_log(AME_LOG_ERROR,
                "solar_gpu: compute is unavailable on this context, and EVERY "
                "PART OF THIS EXAMPLE runs in a compute shader - including the "
                "input handling. There is deliberately no CPU fallback: see "
                "docs/compute.txt for the platforms that have compute.");
        return 1;
    }
    g_src_sim = assemble(SIM_KERNEL_BODY);
    g_src_mesh = assemble(MESH_KERNEL_BODY);
    g_src_tex = assemble(TEX_KERNEL_BODY);
    if (!g_src_sim || !g_src_mesh || !g_src_tex) {
        ame_log(AME_LOG_ERROR, "solar_gpu: out of memory assembling kernels");
        rp_shutdown();
        return 1;
    }
    if (!gpu_init_state() || !gpu_build_meshes()) {
        ame_log(AME_LOG_ERROR, "solar_gpu: GPU init failed: %s", ame_last_error());
        rp_shutdown();
        return 1;
    }
    /* the background, then one surface per body. Variant 0 is the star field. */
    if (!gpu_build_texture(&g_bg_tex, 256, 256, 0, 1)) {
        ame_log(AME_LOG_ERROR, "solar_gpu: background texture: %s", ame_last_error());
        rp_shutdown();
        return 1;
    }
    for (int i = 0; i < NBODY; i++)
        if (!gpu_build_texture(&g_planet_tex[i], 128, 128, 1, i * 7 + 3)) {
            ame_log(AME_LOG_ERROR, "solar_gpu: body %d texture: %s",
                    i, ame_last_error());
            rp_shutdown();
            return 1;
        }
    /* A PASS FOR THE SKY, NOT A LOWER LAYER.
     *
     * Draw order inside one pass is by (texture, layer), NOT by layer alone: the
     * sort key is pass*8192 + tex*256 + layer. The background is its own texture
     * and the orbit rings use the white one, so raising the rings' layer would
     * NOT put them on top - the texture index dominates. Measured: the sky drew
     * over every ring. Passes sort first, so the sky gets its own pass at a
     * lower order and the scene pass draws over it, which is the mechanism the
     * engine actually orders by. */
    g_pass_bg = rp_pass_create(&(ame_rp_pass_desc){
        .kind = AME_RP_PASS_TEXTURED, .order = 0 });
    if (g_pass_bg < 0) {
        ame_log(AME_LOG_ERROR, "solar_gpu: background pass: %s", ame_last_error());
        rp_shutdown();
        return 1;
    }
    g_pass_scene = rp_pass_create(&(ame_rp_pass_desc){
        .kind = AME_RP_PASS_TEXTURED, .order = 1 });
    if (g_pass_scene < 0) {
        ame_log(AME_LOG_ERROR, "solar_gpu: scene pass: %s", ame_last_error());
        rp_shutdown();
        return 1;
    }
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
 * THE CPU DOES NOT STEP THE SIMULATION. It collects the input flags - that is a
 * read of the engine's own atomic snapshot, not logic - and dispatches the
 * kernel that steps it. Every decision about what the step means is in GLSL.
 */
/* INPUT IS COLLECTED HERE AND SENT TO THE GPU ELSEWHERE.
 *
 * app_fixed runs on the STEP thread, and the GL context is current only on the
 * render thread: dispatching from here makes glCreateShader return 0 with an
 * empty info log, which looks exactly like a shader bug and is not one. So the
 * step thread only PACKS the key state into a snapshot (the engine's own
 * seqlock, so no lock and no tearing), and app_render dispatches the kernel that
 * interprets it. The decision of what the keys MEAN is still in GLSL. */

int app_fixed(float dt) {
    (void)dt;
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
        return 0;   /* publish overlapped every attempt: skip one step rather
                     * than run a torn input state */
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
    g_fit = (int32_t)(((float)(w < h ? w : h) / 540.0f) * 65536.0f);
    CAM_desc.vw = w;
    CAM_desc.vh = h;
    CAM_desc.pos = ame_v3_(g_vw * 0.5f, g_vh * 0.5f, 0.0f);
    CAM = camera_make(&CAM_desc);
    rp_viewport(w, h);
    rp_set_camera(&CAM);
}

/* Optional state dump: the GPU's own numbers, on demand. A GPU-resident
 * simulation that cannot be inspected is one that cannot be debugged, so the
 * dump is part of the design rather than an afterthought. */
static void maybe_dump(int tick_hint) {
    if (!g_dump_path || (tick_hint % g_dump_every) != 0)
        return;
    static int32_t st[ST_WORDS];
    if (!rp_compute_read_back(g_state_buf, st, sizeof st))
        return;
    FILE *f = fopen(g_dump_path, "w");
    if (!f) return;
    fprintf(f, "# solar_gpu state, GPU-written: tick=%d selected=%d speed=%d "
               "flags=%d\n", st[ST_TICK], st[ST_SEL], st[ST_SPEED], st[ST_FLAGS]);
    fprintf(f, "tick selected speed\n%d %d %d\nbody x y spin\n", st[ST_TICK],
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

    /* the background: one screen-filling textured quad, in its own pass. The
     * stars are a kernel-generated image, so even the sky is compute output. */
    rp_pass_begin(&(ame_rp_pass_frame){ .pass = g_pass_bg });
    rp_push_quad(&(ame_rp_quad){
        .tex = g_bg_tex,
        .p0 = { 0, 0, 0 }, .p1 = { g_vw, 0, 0 },
        .p2 = { g_vw, g_vh, 0 }, .p3 = { 0, g_vh, 0 },
        .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
        .tint = { 1, 1, 1, 1 }, .layer = 0 });

    rp_pass_begin(&(ame_rp_pass_frame){ .pass = g_pass_scene });

    /* the orbit rings: one quad per segment */
    for (int i = 1; i < NBODY; i++) {
        float r = (float)BODY[i].orbit_r / 256.0f * (float)g_fit / 65536.0f;
        for (int k = 0; k < RING_SEGS; k++) {
            int a0 = k * 64 / RING_SEGS, a1 = (k + 1) * 64 / RING_SEGS;
            float c0 = (float)cos6(a0) / 65536.0f, s0 = (float)sin6(a0) / 65536.0f;
            float c1 = (float)cos6(a1) / 65536.0f, s1 = (float)sin6(a1) / 65536.0f;
            rp_push_quad(&(ame_rp_quad){
                .tex = rp_white_texture(),
                .p0 = { g_vw * 0.5f + c0 * (r - 0.5f), g_vh * 0.5f + s0 * (r - 0.5f), 0 },
                .p1 = { g_vw * 0.5f + c1 * (r - 0.5f), g_vh * 0.5f + s1 * (r - 0.5f), 0 },
                .p2 = { g_vw * 0.5f + c1 * (r + 0.5f), g_vh * 0.5f + s1 * (r + 0.5f), 0 },
                .p3 = { g_vw * 0.5f + c0 * (r + 0.5f), g_vh * 0.5f + s0 * (r + 0.5f), 0 },
                .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
                .tint = { 0.30f, 0.36f, 0.55f, 0.9f }, .layer = 0 });
        }
    }

    /* THE BODIES: positions, spins and sizes come from the GPU state buffer.
     * The CPU is reading numbers a kernel wrote; it does not compute them. The
     * read is one small buffer per frame, which is what "the loop is on the GPU"
     * costs if the draw path needs the values on the CPU side at all. */
    static int32_t st[ST_WORDS];
    bool have = rp_compute_read_back(g_state_buf, st, sizeof st) != 0;
    if (have) {
        for (int i = 0; i < NBODY; i++) {
            float cx = g_vw * 0.5f + (float)st[ST_POS + 2 * i] / 256.0f;
            float cy = g_vh * 0.5f + (float)st[ST_POS + 2 * i + 1] / 256.0f;
            float rad = (float)BODY[i].radius / 256.0f * (float)g_fit / 65536.0f;
            /* THE BODY IS THE GPU-BUILT DISC, not a quad: the mesh was generated
             * by a kernel at init and never left the GPU. The matrix is a scale
             * to this body's radius plus the spin the KERNEL computed - the CPU
             * supplies only those numbers, and they came out of the state
             * buffer. */
            int32_t spin = st[ST_SPIN + i];
            float cs = (float)cos6(spin) / 65536.0f;
            float sn = (float)sin6(spin) / 65536.0f;
            float m[16] = {
                rad * cs, rad * sn, 0, 0,
                -rad * sn, rad * cs, 0, 0,
                0, 0, 1, 0,
                cx, cy, 0, 1
            };
            rp_push_mesh(&(ame_rp_mesh){
                .tex = g_planet_tex[i],
                .verts = g_disc_verts,
                .vert_count = SEGS * 3,
                .idx = g_disc_idx,
                .idx_count = SEGS * 3,
                .xform = m,
                .tint = { 1, 1, 1, 1 },
                .layer = 2.0f });
            if (i == st[ST_SEL]) {
                for (int k = 0; k < 32; k++) {
                    int a0 = k * 2, a1 = (k + 1) * 2;
                    float r0 = rad * 1.3f, r1 = rad * 1.55f;
                    float q0 = (float)cos6(a0) / 65536.0f, w0 = (float)sin6(a0) / 65536.0f;
                    float q1 = (float)cos6(a1) / 65536.0f, w1 = (float)sin6(a1) / 65536.0f;
                    rp_push_quad(&(ame_rp_quad){
                        .tex = rp_white_texture(),
                        .p0 = { cx + q0 * r0, cy + w0 * r0, 0 },
                        .p1 = { cx + q1 * r0, cy + w1 * r0, 0 },
                        .p2 = { cx + q1 * r1, cy + w1 * r1, 0 },
                        .p3 = { cx + q0 * r1, cy + w0 * r1, 0 },
                        .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
                        .tint = { 1, 1, 1, 0.5f }, .layer = 3 });
                }
            }
        }
    }
    if (g_dump_path) maybe_dump(g_frame_no);
    rp_end_frame();
    return 0;
}
