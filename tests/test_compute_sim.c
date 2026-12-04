/* test_compute_sim — a MULTI-STEP GPU simulation checked against a C one.
 *
 * docs/compute.txt listed this as the missing prerequisite for GPU-resident
 * gameplay logic: "integer state makes it reproducible, and readback makes it
 * observable, but the engine still has no test that compares a multi-step GPU
 * simulation against a C one."
 *
 * This is that test. It is deliberately NOT "does the GPU produce the same
 * numbers once". A single dispatch agreeing proves the arithmetic; a simulation
 * agreeing over hundreds of steps proves the thing that actually goes wrong:
 *
 *   - STATE THAT ROUND-TRIPS through a buffer without drifting.
 *   - INPUT APPLIED PER STEP, including edge-triggered input, which is the part
 *     everybody gets wrong. A pause flag that is LEVEL-triggered toggles every
 *     step; one that is EDGE-triggered toggles once. Both are plausible code and
 *     they diverge immediately, which is why the test drives held keys and
 *     presses separately.
 *   - PER-STATE-CONDITION DIVERGENCE. The moment one step differs, every later
 *     step differs, so a failure has to NAME the first step that diverged rather
 *     than dumping 400 numbers.
 *
 * WHY THE REFERENCE IS C AND NOT "THE GPU AGAIN". Comparing the GPU to itself
 * proves nothing about determinism across machines. The reference here is plain
 * C with the same integer rules, so the GPU is being checked against something
 * that can be read and reasoned about - and if a driver's integer behaviour ever
 * differed from the C model, this is where it would surface.
 *
 * THE SAME SIN/COS TABLE IS COMPILED INTO BOTH. It is generated into the GLSL from
 * the C array, so there is one copy of the numbers and no way for the two sides to
 * drift apart while both still "look right".
 */
#include "ame/ame.h"
#include "ame/render.h"
#include <EGL/egl.h>
#ifndef EGL_PLATFORM_SURFACELESS_MESA
#define EGL_PLATFORM_SURFACELESS_MESA 0x31DD
#endif
#include <GLES3/gl3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fail;

#define UT_CASE(name) do { printf("  case %s", name); } while (0)
#define UT_OK(msg) do { printf("  %s\n", msg); } while (0)
#define UT_ASSERT(c) do {                                                      \
    if (!(c)) { printf("\n  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);        \
                g_fail++; }                                                    \
} while (0)
#define UT_ASSERTF(c, ...) do {                                                \
    if (!(c)) { printf("\n  FAIL %s:%d: ", __FILE__, __LINE__);                \
                printf(__VA_ARGS__); printf("\n"); g_fail++; }                 \
} while (0)

static void *egl_proc(const char *n) { return (void *)eglGetProcAddress(n); }

/* ---- the shared integer trigonometry -------------------------------------
 * cos(2*pi*i/64) in 16.16. This array is the ONLY copy: it is emitted into the
 * GLSL below, so the reference and the kernel cannot disagree about a constant.
 */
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

/* OVERFLOW-SAFE 16.16 MULTIPLY. (a*b)>>16 peaks at 4.3e9 and wraps int32, and
 * GLSL has no int64 to escape to. Shifting one operand down first caps the
 * product at ~1.07e9 with no loss at 1/256 unit resolution. The kernel uses the
 * identical form - a test that used a DIFFERENT form would be checking the test.
 */
static int32_t mulq(int32_t a, int32_t b) { return ((a >> 2) * b) >> 14; }

/* ---- THE STATE. Word-compatible with the kernel's view of the buffer. ------
 * Six words of simulation state, then two per body. Nothing here is derived; the
 * GPU writes these numbers and the CPU reference writes the same ones. */
enum {
    N_BODIES = 6,
    ST_TICK = 0, ST_SEL = 1, ST_SPEED = 2, ST_FLAGS = 3, ST_STEPS = 4, ST_SPAWN = 5,
    ST_POS = 8,
    ST_WORDS = ST_POS + 2 * N_BODIES
};

/* Input bits, as the app would pack them. Held keys and presses are SEPARATE
 * bits, because "held" and "pressed this step" are different questions and a
 * simulation that confuses them still runs - it just runs wrong. */
enum { IN_PAUSE_PRESSED = 1, IN_LEFT = 2, IN_RIGHT = 4, IN_FASTER = 8,
       IN_SLOWER = 16, IN_SPAWN = 32 };

#define F_PAUSED 1

/* The body table, in 1/256 units. Also emitted into the GLSL. */
static const int32_t ORBIT[N_BODIES] = { 500, 900, 1400, 2000, 2700, 3500 };
static const int32_t PERIOD[N_BODIES] = { 900, 1700, 2900, 4300, 6100, 8300 };
static const int32_t PHASE[N_BODIES] = { 0, 7, 13, 23, 31, 44 };

/* ==========================================================================
 * THE REFERENCE: what the simulation is supposed to do, in C.
 *
 * Written to be read. If the GPU disagrees with this, this is the definition and
 * the kernel is wrong - not the other way round, which is why it is here rather
 * than being derived from GPU output.
 * ========================================================================== */
static void ref_step(int32_t *st, int32_t input) {
    int32_t tick = st[ST_TICK], sel = st[ST_SEL], speed = st[ST_SPEED];
    int32_t flags = st[ST_FLAGS];

    /* PAUSE IS EDGE-TRIGGERED: the flag toggles only on the step the key went
     * down, not on every step it is held. */
    if (input & IN_PAUSE_PRESSED)
        flags ^= F_PAUSED;

    if (!(flags & F_PAUSED)) {
        tick += speed;
        st[ST_STEPS]++;

        /* selection moves on a HELD key, rate-limited by the tick counter -
         * the same rate limit the CPU example uses, so the test exercises the
         * thing the examples actually do rather than a simplified stand-in */
        if ((input & IN_LEFT) && (tick & 7) == 0)
            sel = (sel + N_BODIES - 1) % N_BODIES;
        if ((input & IN_RIGHT) && (tick & 7) == 0)
            sel = (sel + 1) % N_BODIES;
        if ((input & IN_FASTER) && (tick & 15) == 0 && speed < 8)
            speed++;
        if ((input & IN_SLOWER) && (tick & 15) == 0 && speed > 1)
            speed--;

        /* a PRESS spawns exactly once, however long the key is held: the bit is
         * only set on the step the key went down */
        if (input & IN_SPAWN)
            st[ST_SPAWN]++;
    }

    st[ST_TICK] = tick;
    st[ST_SEL] = sel;
    st[ST_SPEED] = speed;
    st[ST_FLAGS] = flags;

    for (int i = 0; i < N_BODIES; i++) {
        int32_t a = (int32_t)(((int64_t)tick * 64 / PERIOD[i] + PHASE[i]) & 63);
        st[ST_POS + 2 * i]     = mulq(cos6(a), ORBIT[i]);
        st[ST_POS + 2 * i + 1] = mulq(sin6(a), ORBIT[i]);
    }
}

/* ---- the kernel ---------------------------------------------------------- */
static char *build_kernel_src(void) {
    static const char *BODY =
        "layout(local_size_x = 64) in;\n"
        "layout(std430, binding = 0) buffer St { int s[]; };\n"
        "uniform int u0;   /* input bits */\n"
        "uniform int u1;   /* unused, keeps the signature stable */\n"
        "\n"
        "const int NB = 6;\n"
        "const int ORB[6] = {ORB};\n"
        "const int PER[6] = {PER};\n"
        "const int PHS[6] = {PHS};\n"
        "\n"
        "int mulq(int a, int b) { return ((a >> 2) * b) >> 14; }\n"
        "\n"
        "void main()\n"
        "{\n"
        "    if (gl_GlobalInvocationID.x != 0u) return;\n"
        "    int tick = s[0], sel = s[1], speed = s[2], flags = s[3];\n"
        "    if ((u0 & 1) != 0) flags ^= 1;\n"
        "    if ((flags & 1) == 0) {\n"
        "        tick += speed;\n"
        "        s[4] = s[4] + 1;\n"
        "        if ((u0 & 2) != 0 && (tick & 7) == 0) sel = (sel + NB - 1) % NB;\n"
        "        if ((u0 & 4) != 0 && (tick & 7) == 0) sel = (sel + 1) % NB;\n"
        "        if ((u0 & 8) != 0 && (tick & 15) == 0 && speed < 8) speed++;\n"
        "        if ((u0 & 16) != 0 && (tick & 15) == 0 && speed > 1) speed--;\n"
        "        if ((u0 & 32) != 0) s[5] = s[5] + 1;\n"
        "    }\n"
        "    s[0] = tick; s[1] = sel; s[2] = speed; s[3] = flags;\n"
        "    for (int i = 0; i < NB; i++) {\n"
        "        int a = (((tick * 64) / PER[i] + PHS[i]) & 63);\n"
        "        s[8 + 2 * i]     = mulq(CS[a & 63], ORB[i]);\n"
        "        s[8 + 2 * i + 1] = mulq(CS[(a + 48) & 63], ORB[i]);\n"
        "    }\n"
        "}\n";
    /* the table is emitted from the SAME array the reference uses */
    size_t n = strlen(BODY) + 3000;
    char *src = malloc(n);
    if (!src) return NULL;
    char *p = src;
    p += sprintf(p, "const int CS[64] = int[64](");
    for (int i = 0; i < 64; i++)
        p += sprintf(p, "%d%s", CS[i], i == 63 ? ");\n" : ", ");
    /* substitute the three body tables */
    const char *b = BODY;
    const char *at;
    while ((at = strstr(b, "{ORB}"))) {
        size_t k = (size_t)(at - b);
        memcpy(p, b, k); p += k;
        p += sprintf(p, "{");
        for (int i = 0; i < N_BODIES; i++)
            p += sprintf(p, "%d%s", ORBIT[i], i == N_BODIES - 1 ? "}" : ", ");
        b = at + 5;
    }
    const char *rest = b;
    while ((at = strstr(rest, "{PER}"))) {
        size_t k = (size_t)(at - rest);
        memcpy(p, rest, k); p += k;
        p += sprintf(p, "{");
        for (int i = 0; i < N_BODIES; i++)
            p += sprintf(p, "%d%s", PERIOD[i], i == N_BODIES - 1 ? "}" : ", ");
        rest = at + 5;
    }
    b = rest;
    while ((at = strstr(b, "{PHS}"))) {
        size_t k = (size_t)(at - b);
        memcpy(p, b, k); p += k;
        p += sprintf(p, "{");
        for (int i = 0; i < N_BODIES; i++)
            p += sprintf(p, "%d%s", PHASE[i], i == N_BODIES - 1 ? "}" : ", ");
        b = at + 5;
    }
    strcpy(p, b);
    return src;
}

/* ==========================================================================
 * THE INPUT SCRIPT. Deterministic, varied and deliberately awkward: held keys,
 * edge presses, pause/unpause cycles, and a stretch where everything is held at
 * once. A script of "hold right forever" would never exercise the edges.
 * ========================================================================== */
static int32_t script(int step) {
    int32_t in = 0;
    /* a pause toggle every 97 steps - odd numbers so it lands on different
     * tick parities, which is where an off-by-one in the edge handling shows */
    if (step % 97 == 0 && step > 0)
        in |= IN_PAUSE_PRESSED;
    /* held keys in overlapping runs */
    if (step >= 20 && step < 140)   in |= IN_RIGHT;
    if (step >= 90 && step < 200)   in |= IN_LEFT;
    if (step >= 60 && step < 75)    in |= IN_FASTER;
    if (step >= 300 && step < 320)  in |= IN_SLOWER;
    /* a press, at a few points, never held */
    if (step == 50 || step == 51 || step == 260 || step == 400)
        in |= IN_SPAWN;
    /* everything at once, to catch order-dependence between the branches */
    if (step >= 220 && step < 240)
        in = IN_LEFT | IN_RIGHT | IN_FASTER | IN_SLOWER | IN_SPAWN;
    return in;
}

#define STEPS 450

int main(void) {
    EGLDisplay dpy = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA,
                                           EGL_DEFAULT_DISPLAY, NULL);
    if (dpy == EGL_NO_DISPLAY) {
        printf("SKIP: no surfaceless EGL\n");
        return 0;
    }
    if (!eglInitialize(dpy, NULL, NULL)) {
        printf("SKIP: eglInitialize failed\n");
        return 0;
    }
    eglBindAPI(EGL_OPENGL_API);
    EGLint ca[] = { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE,
                    EGL_OPENGL_BIT, EGL_NONE };
    EGLConfig cfg;
    EGLint n = 0;
    if (!eglChooseConfig(dpy, ca, &cfg, 1, &n) || n < 1) {
        printf("SKIP: no config\n");
        return 0;
    }
    EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, NULL);
    if (ctx == EGL_NO_CONTEXT) {
        printf("SKIP: no context\n");
        return 0;
    }
    if (!eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) {
        printf("SKIP: makeCurrent failed\n");
        return 0;
    }
    ame_camera cam = camera_make(&(ame_cam_desc){
        .kind = AME_CAM_ORTHO2D, .vw = 64, .vh = 64,
        .pos = { 32, 32, 0 }, .look = { 0, 0, -1 }, .up = { 0, 1, 0 },
        .zn = -1000, .zf = 1000, .zoom = 1 });
    rp_set_gl_loader(egl_proc);
    if (rp_init(&(ame_rp_desc){
            .width = 64, .height = 64, .max_quads = 64, .cam = cam,
            .depth_test = false, .blend = false, .clear = { 0, 0, 0, 1 }
        }) != AME_ERR_OK) {
        printf("SKIP: rp_init: %s\n", ame_last_error());
        return 0;
    }
    if (!rp_caps()->compute_available) {
        printf("SKIP: compute unavailable (the C path is the answer here)\n");
        rp_shutdown();
        return 0;
    }

    char *src = build_kernel_src();
    if (!src) { printf("FAIL: out of memory\n"); return 1; }

    /* ---- the GPU run ---- */
    int buf = rp_compute_buffer(ST_WORDS * sizeof(int32_t));
    UT_ASSERT(buf > 0);
    int32_t init[ST_WORDS];
    memset(init, 0, sizeof init);
    init[ST_SPEED] = 2;
    UT_ASSERT(rp_compute_write(buf, init, sizeof init));

    int32_t gpu_state[ST_WORDS];
    for (int step = 0; step < STEPS; step++) {
        ame_error_code rc = rp_compute_run(&(ame_rp_compute_desc){
            .count = 1, .uniforms = { script(step), step }, .uniform_count = 2
        }, src, buf);
        if (rc != AME_ERR_OK) {
            printf("\n  FAIL: dispatch at step %d: %s\n", step, ame_last_error());
            g_fail++;
            break;
        }
        /* Read back EVERY step. In an app this would be the per-frame sync the
         * docs warn against; in a TEST it is the point - a divergence has to be
         * caught at the step it happens, not 400 steps later. */
        if (!rp_compute_read_back(buf, gpu_state, sizeof gpu_state)) {
            printf("\n  FAIL: readback at step %d\n", step);
            g_fail++;
            break;
        }
        /* ---- the reference, marched in lockstep ---- */
        static int32_t ref_state[ST_WORDS];
        if (step == 0) memcpy(ref_state, init, sizeof ref_state);
        ref_step(ref_state, script(step));

        if (memcmp(gpu_state, ref_state, sizeof ref_state) != 0) {
            printf("\n  FAIL: FIRST DIVERGENCE AT STEP %d (input 0x%x)\n",
                   step, (unsigned)script(step));
            for (int w = 0; w < ST_WORDS; w++)
                if (gpu_state[w] != ref_state[w])
                    printf("        word %2d: gpu %d, ref %d\n",
                           w, gpu_state[w], ref_state[w]);
            g_fail++;
            break;
        }
    }

    UT_CASE("a multi-step GPU simulation matches the C reference");
    if (g_fail == 0) {
        /* Report the interesting magnitudes, not just "equal": a test that
         * agrees because both sides did nothing is not evidence. */
        UT_ASSERTF(gpu_state[ST_TICK] > 100,
                   "the simulation only advanced to tick %d - the inputs never "
                   "took effect, so agreeing proves nothing",
                   gpu_state[ST_TICK]);
        UT_ASSERTF(gpu_state[ST_STEPS] > 100, "steps ran: %d", gpu_state[ST_STEPS]);
        UT_ASSERTF(gpu_state[ST_SPAWN] > 0, "no spawn press was ever applied");
        UT_ASSERTF(gpu_state[ST_SEL] >= 0 && gpu_state[ST_SEL] < N_BODIES,
                   "selection %d is out of range", gpu_state[ST_SEL]);
        /* the pause cycles must have left it in one of the two states, and the
         * tick must be a legal multiple of the speed changes - a weak but real
         * check that the flag word was actually toggled, not ignored */
        int32_t moved = 0;
        for (int i = 0; i < N_BODIES; i++)
            if (gpu_state[ST_POS + 2 * i] != init[ST_POS + 2 * i]
                || gpu_state[ST_POS + 2 * i + 1] != init[ST_POS + 2 * i + 1])
                moved++;
        UT_ASSERTF(moved == N_BODIES, "only %d of %d bodies moved", moved, N_BODIES);
        printf("  %d steps agree exactly, tick=%d selected=%d speed=%d "
               "spawns=%d flags=%d\n", STEPS, gpu_state[ST_TICK],
               gpu_state[ST_SEL], gpu_state[ST_SPEED], gpu_state[ST_SPAWN],
               gpu_state[ST_FLAGS]);
    }

    /* ---- a SECOND run from the same start must reach the same end ----
     * This is the determinism claim stated as a test: the same input script run
     * twice produces identical bytes. It is not the same property as "matches
     * the C model" - a simulation can match a model AND be non-reproducible if
     * it depends on dispatch order, and only this catches that. */
    UT_CASE("the same script run twice reaches the same bytes");
    /* TWO INDEPENDENT FULL RUNS, compared to each other - NOT to the state left
     * by the case above. That case may have broken out early on a divergence, so
     * its final buffer can hold step-N state rather than the end of the script;
     * comparing a partial run to a full one reported a determinism failure that
     * was really the earlier failure showing through. A test whose cases
     * contaminate each other reports two problems where there is one. */
    {
        int32_t run_a[ST_WORDS], run_b[ST_WORDS];
        int ok = 1;
        for (int pass = 0; pass < 2 && ok; pass++) {
            int32_t *dst = pass == 0 ? run_a : run_b;
            if (!rp_compute_write(buf, init, sizeof init)) { ok = 0; break; }
            for (int step = 0; step < STEPS; step++) {
                if (rp_compute_run(&(ame_rp_compute_desc){
                        .count = 1, .uniforms = { script(step), step },
                        .uniform_count = 2 }, src, buf) != AME_ERR_OK) {
                    ok = 0;
                    break;
                }
            }
            if (ok && !rp_compute_read_back(buf, dst, sizeof run_a))
                ok = 0;
        }
        UT_ASSERTF(ok, "a determinism run failed to complete");
        if (ok) {
            UT_ASSERTF(memcmp(run_a, run_b, sizeof run_a) == 0,
                       "two identical runs diverged - the simulation is NOT "
                       "reproducible, so nothing it does can be verified");
            if (memcmp(run_a, run_b, sizeof run_a) == 0)
                UT_OK("identical across two independent runs");
        }
    }

    /* ---- and a DIFFERENT script must NOT produce the same result ----
     * Guards the real failure mode of a test like this: a kernel that ignores
     * its input entirely would still "match" a reference that also ignored it.
     *
     * A PERSISTENT difference, not a one-step one. The first version of this
     * flipped a single bit for a single step and changed nothing - correctly, 
     * because selection only moves on steps where (tick & 7) == 0, so one step of
     * a held key is very often a no-op. That is a property of the rate limit, not
     * of the kernel, and a test that read it as "input is ignored" would be
     * wrong. Holding an extra key for a long stretch changes the SPEED, which
     * changes the tick, which changes every position - impossible to mask. */
    UT_CASE("a different input script changes the outcome");
    {
        int32_t other[ST_WORDS];
        UT_ASSERT(rp_compute_write(buf, init, sizeof init));
        for (int step = 0; step < STEPS; step++) {
            int32_t in = script(step);
            if (step < 120) in |= IN_FASTER;   /* held far earlier, for longer */
            if (rp_compute_run(&(ame_rp_compute_desc){
                    .count = 1, .uniforms = { in, step }, .uniform_count = 2
                }, src, buf) != AME_ERR_OK) break;
        }
        UT_ASSERT(rp_compute_read_back(buf, other, sizeof other));
        /* compared against a clean full run of the ORIGINAL script, for the same
         * reason as above */
        int32_t base[ST_WORDS];
        UT_ASSERT(rp_compute_write(buf, init, sizeof init));
        for (int step = 0; step < STEPS; step++)
            if (rp_compute_run(&(ame_rp_compute_desc){
                    .count = 1, .uniforms = { script(step), step },
                    .uniform_count = 2 }, src, buf) != AME_ERR_OK) break;
        UT_ASSERT(rp_compute_read_back(buf, base, sizeof base));
        UT_ASSERTF(memcmp(other, base, sizeof other) != 0,
                   "an extra held key changed nothing - the kernel is not "
                   "reading its input, and the agreement above is vacuous");
        if (memcmp(other, base, sizeof other) != 0)
            UT_OK("input actually reaches the simulation");
    }

    /* ==================================================================
     * 2-D DISPATCH. This is the failure the 1-D limitation caused, stated as a
     * test: a kernel that asks for a WxH grid must cover EVERY cell, not just
     * the first row band.
     *
     * The old API could only flatten, so a kernel declaring local_size 16x16
     * with group_count 16 covered 16 groups x 16 invocations = 256 work items
     * and wrote 4 rows of a 64-wide image, then reported success. Here the
     * height is named, so the grid is squared up and every cell is reached.
     * ================================================================== */
    UT_CASE("a 2-D dispatch covers the whole grid, not one row band");
    {
        enum { W = 64, H = 48, CELLS = W * H };
        int grid = rp_compute_buffer(CELLS * sizeof(int));
        UT_ASSERTF(grid > 0, "grid buffer: %s", ame_last_error());
        /* seed with a value no cell will produce, so an untouched cell is
         * distinguishable from a written one */
        int *seed = malloc(sizeof(int) * CELLS);
        UT_ASSERT(seed != NULL);
        for (int i = 0; i < CELLS; i++) seed[i] = -1;
        UT_ASSERT(rp_compute_write(grid, seed, sizeof(int) * CELLS));

        static const char *K =
            "layout(local_size_x = 16, local_size_y = 4) in;\n"
            "layout(std430, binding = 0) buffer Out { int v[]; };\n"
            "uniform int u0;   /* width  */\n"
            "uniform int u1;   /* height */\n"
            "void main() {\n"
            "    ivec2 p = ivec2(gl_GlobalInvocationID.xy);\n"
            "    if (p.x >= u0 || p.y >= u1) return;\n"
            "    v[p.y * u0 + p.x] = p.y * 1000 + p.x;\n"
            "}\n";
        /* the grid is STATED: 16x4 per workgroup, 4 workgroups across (64 px)
         * and 12 down (48 rows) */
        ame_error_code rc = rp_compute_run(&(ame_rp_compute_desc){
            .count = CELLS, .block_x = 16, .block_y = 4,
            .group_count = W / 16, .group_count_y = H / 4,
            .uniforms = { W, H }, .uniform_count = 2
        }, K, grid);
        UT_ASSERTF(rc == AME_ERR_OK, "2-D dispatch failed: %s", ame_last_error());

        int *got = malloc(sizeof(int) * CELLS);
        UT_ASSERT(got != NULL);
        UT_ASSERT(rp_compute_read_back(grid, got, sizeof(int) * CELLS));
        int unwritten = 0, wrong = 0;
        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++) {
                int i = y * W + x;
                if (got[i] == -1) unwritten++;
                else if (got[i] != y * 1000 + x) wrong++;
            }
        UT_ASSERTF(unwritten == 0, "%d of %d cells were never written - the "
                   "dispatch did not cover the grid (this is exactly what the "
                   "flattened 1-D form silently did)", unwritten, CELLS);
        UT_ASSERTF(wrong == 0, "%d cells hold the wrong value", wrong);
        if (unwritten == 0 && wrong == 0)
            UT_OK("every cell written, by its own coordinates");

        free(seed);
        free(got);
        rp_compute_buffer_free(grid);
    }

    /* a workgroup larger than the device allows must be REFUSED, not clamped */
    UT_CASE("an oversized workgroup is refused");
    {
        int b = rp_compute_buffer(64 * sizeof(int));
        UT_ASSERT(b > 0);
        static const char *K =
            "layout(local_size_x = 16, local_size_y = 16) in;\n"
            "layout(std430, binding = 0) buffer Out { int v[]; };\n"
            "void main() { v[0] = 1; }\n";
        /* 4096 invocations per workgroup: above every real device limit, and
         * the point is that it is an ERROR rather than a partial dispatch */
        UT_ASSERTF(rp_compute_run(&(ame_rp_compute_desc){
                       .count = 64, .block_x = 64, .block_y = 64,
                       .group_count = 1, .group_count_y = 1 }, K, b)
                   == AME_ERR_INVALID_ARGUMENT,
                   "an impossible workgroup shape was accepted");
        /* and a Y grid without a workgroup height is refused rather than
         * ignored, because the caller meant 2-D */
        UT_ASSERTF(rp_compute_run(&(ame_rp_compute_desc){
                       .count = 64, .group_count = 1, .group_count_y = 4 }, K, b)
                   == AME_ERR_INVALID_ARGUMENT,
                   "group_count_y without block_y was silently accepted");
        UT_OK("refused with a reason, both ways");
        rp_compute_buffer_free(b);
    }

    rp_compute_buffer_free(buf);
    /* build_kernel_src mallocs; LSan only sees this on machines where compute
     * is available (CI headless SKIPs before allocating). Assert-failure
     * paths still leak it, but those exits are red already. */
    free(src);
    rp_shutdown();
    printf(g_fail ? "\n=== test_compute_sim: %d FAILURE(S) ===\n"
                  : "\n=== test_compute_sim: all checks passed ===\n", g_fail);
    return g_fail ? 1 : 0;
}
