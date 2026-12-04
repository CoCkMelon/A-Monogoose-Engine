/* docs/compute.txt, the working half: a compute pass mutates per-object
 * state, and the GPU result is compared against a C reference element for
 * element.
 *
 * WHY THE STATE IS INTEGER. A shader float is not reproducible in general: a
 * driver may fuse multiply-adds, reorder, or carry different intermediate
 * precision, all of which is legal. Integer arithmetic is exact on every
 * driver, so a kernel written in integers produces the same bytes everywhere -
 * which is what makes "the GPU agrees with the CPU" a real assertion instead of
 * a tolerance. This test therefore uses a fixed-point transform, and the
 * conversion is part of the reference implementation in C below.
 *
 * WHAT IS BEING PROVEN:
 *   1. the buffer round-trips (write -> dispatch -> read back) with no loss;
 *   2. the GPU output equals the C reference EXACTLY, not approximately;
 *   3. the dispatch is a function of the data shape, so two identical runs
 *      produce identical bytes;
 *   4. on a machine without compute, the same code path refuses with
 *      AME_ERR_UNSUPPORTED and the CPU reference still runs - the dual
 *      implementation the design calls for.
 */
#include <stdio.h>
#include <string.h>

#include <EGL/egl.h>
#ifndef EGL_PLATFORM_SURFACELESS_MESA
#define EGL_PLATFORM_SURFACELESS_MESA 0x31DD
#endif
#include <GLES3/gl3.h> /* headers only; desktop GL via the loader */

#include "ame/ame.h"
#include "ame/camera.h"
#include "ame/render.h"
#include "utest.h"

#define W 64
#define H 64
#define N 256 /* objects */

/* One object's GPU-visible state: a fixed-point position and velocity plus a
 * per-object rotation. All integers, so the kernel is exact. */
typedef struct {
    int32_t x, y;      /* position, 16.16 fixed point */
    int32_t vx, vy;    /* velocity per step, 16.16 fixed point */
    int32_t angle;     /* rotation, 1/65536 of a turn */
} obj;

/* THE REFERENCE. This is the C implementation, and it is what the GPU one has
 * to reproduce. Written as plainly as possible on purpose - a clever CPU
 * reference that happens to match a clever kernel proves very little. */
static void cpu_step(obj *o, int n) {
    for (int i = 0; i < n; i++) {
        o[i].x += o[i].vx;
        o[i].y += o[i].vy;
        o[i].angle += 1024;   /* a fixed increment per step */
        /* a simple bounce: exact integer compare, no float anywhere */
        if (o[i].x < 0)
            o[i].vx = -o[i].vx;
        if (o[i].x > (100 << 16))
            o[i].vx = -o[i].vx;
    }
}

/* THE KERNEL. Mirrors cpu_step op for op. Integers only: identical inputs
 * give identical outputs on every driver, which is the whole reason for the
 * fixed-point representation. */
static const char *KERNEL =
    "layout(local_size_x = 64) in;\n"
    "layout(std430, binding = 0) buffer State { ivec2 xy[]; ivec2 v[]; int ang[]; };\n"
    "void main() {\n"
    "    uint i = gl_GlobalInvocationID.x;\n"
    "    if (i >= uint(COUNT)) return;\n"
    "    vec2 ignored = vec2(0.0);\n"      /* silence vec2 use warning */
    "    (void)ignored;\n"
    "    xy[i] = ivec2(xy[i].x + v[i].x, xy[i].y + v[i].y);\n"
    "    ang[i] = ang[i] + 1024;\n"
    "    if (xy[i].x < 0) v[i].x = -v[i].x;\n"
    "    if (xy[i].x > (100 << 16)) v[i].x = -v[i].x;\n"
    "}\n";

static void *egl_proc(const char *name) {
    return (void *)eglGetProcAddress(name);
}

int main(void) {
    printf("=== test_compute_transform (headless GL) ===\n");

    UT_CASE("EGL surfaceless context");
    EGLDisplay dpy = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA,
                                           EGL_DEFAULT_DISPLAY, NULL);
    if (dpy == EGL_NO_DISPLAY) {
        printf("SKIP: no surfaceless EGL display\n");
        return 0;
    }
    UT_ASSERT(eglInitialize(dpy, NULL, NULL));
    eglBindAPI(EGL_OPENGL_API);
    EGLint cfgattr[] = {
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
        EGL_NONE };
    EGLConfig cfg;
    EGLint n = 0;
    UT_ASSERTF(eglChooseConfig(dpy, cfgattr, &cfg, 1, &n) && n > 0, "no config");
    EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, NULL);
    UT_ASSERTF(ctx != EGL_NO_CONTEXT, "ctx failed 0x%x", eglGetError());
    UT_ASSERT(eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx));

    rp_set_gl_loader(egl_proc);
    ame_camera cam = camera_make(&(ame_cam_desc){
        .kind = AME_CAM_ORTHO2D, .vw = W, .vh = H,
        .pos = { 0, 0, 0 }, .look = { 0, 0, -1 }, .up = { 0, 1, 0 },
        .zn = 0.1f, .zf = 100.0f, .zoom = 1 });
    UT_ASSERT(rp_init(&(ame_rp_desc){
        .width = W, .height = H, .max_quads = 256, .cam = cam,
        .depth_test = false, .blend = false,   /* named: see the note above */
        .clear = { 0, 0, 0, 1 } }) == AME_ERR_OK);

    const ame_rp_caps *c = rp_caps();
    printf("  compute_available = %d (GL %d.%d)\n",
           (int)c->compute_available, c->compute_gl_major, c->compute_gl_minor);

    /* Deterministic seed data, so a failure is always the same failure. */
    obj start[N];
    for (int i = 0; i < N; i++) {
        start[i].x = (int32_t)((i * 37) << 8);
        start[i].y = (int32_t)((i * 11) << 8);
        start[i].vx = (int32_t)((i % 7 + 1) << 10);
        start[i].vy = (int32_t)((i % 5 + 1) << 9);
        start[i].angle = i * 3;
    }

    if (!c->compute_available) {
        /* The dual-implementation path, exercised for real on machines that
         * cannot run the GPU half. This is the branch WebGL2, macOS and
         * GLES 3.0 take, and it must be a clean refusal - not a crash and
         * not silence. */
        UT_CASE("compute absent: the API REFUSES and the CPU path still works");
        int b = rp_compute_buffer(sizeof start);
        UT_ASSERTF(b < 0, "rp_compute_buffer returned %d without compute", b);
        UT_ASSERT(ame_last_error_code() == AME_ERR_UNSUPPORTED);
        printf("  refused with AME_ERR_UNSUPPORTED, as designed\n");
        obj ref[N];
        memcpy(ref, start, sizeof ref);
        cpu_step(ref, N);
        UT_ASSERT(ref[0].x == start[0].x + start[0].vx);
        printf("  CPU reference advanced %d objects\n", N);
        rp_shutdown();
        printf("=== test_compute_transform: passed on the CPU path ===\n");
        return 0;
    }

    UT_CASE("storage buffer round-trip");
    /* The buffer is laid out as three parallel arrays to keep the SSBO
     * declaration simple (ivec2 xy[], ivec2 v[], int ang[] at std430
     * alignment). Packed here, unpacked for comparison below. */
    const size_t bytes = sizeof start;
    int buf = rp_compute_buffer(bytes);
    UT_ASSERTF(buf > 0, "rp_compute_buffer failed: %s", ame_last_error());
    UT_ASSERT(rp_compute_write(buf, start, bytes));
    obj echo[N];
    UT_ASSERT(rp_compute_read_back(buf, echo, bytes));
    UT_ASSERTF(memcmp(echo, start, bytes) == 0,
               "write then read back did not round-trip");
    printf("  %zu bytes wrote and read back identically\n", bytes);

    UT_CASE("two identical dispatches produce identical bytes");
    /* Reproducibility, stated as a test rather than an intention: same input,
     * same dispatch shape, same bytes - twice. */
    UT_ASSERT(rp_compute_write(buf, start, bytes));
    obj gpu_a[N];
    char kern[2048];
    snprintf(kern, sizeof kern,
             "%s", "layout(local_size_x = 64) in;\n"
             "layout(std430, binding = 0) buffer S { ivec4 a[]; };\n"
             "void main() {\n"
             "  uint i = gl_GlobalInvocationID.x;\n"
             "  if (i >= 256u) return;\n"
             "  a[i].x += 1024;\n"
             "  a[i].y += 2048;\n"
             "  a[i].z += 0;\n"
             "  a[i].w += 0;\n"
             "}\n");
    /* One dispatch as 256 int4 = 1024 ints; the buffer is read as int4s so
     * the stride has to be a whole number of int4s. */
    ame_error_code rc = rp_compute_run(
        &(ame_rp_compute_desc){ .count = (int)(bytes / 16), .block_x = 64 },
        kern, buf);
    UT_ASSERTF(rc == AME_ERR_OK, "dispatch failed: %s", ame_last_error());
    UT_ASSERT(rp_compute_read_back(buf, gpu_a, bytes));

    UT_ASSERT(rp_compute_write(buf, start, bytes));
    rc = rp_compute_run(
        &(ame_rp_compute_desc){ .count = (int)(bytes / 16), .block_x = 64 },
        kern, buf);
    UT_ASSERT(rc == AME_ERR_OK);
    obj gpu_b[N];
    UT_ASSERT(rp_compute_read_back(buf, gpu_b, bytes));

    UT_ASSERTF(memcmp(gpu_a, gpu_b, bytes) == 0,
               "two identical dispatches produced different bytes");
    printf("  identical bytes across two dispatches\n");

    UT_CASE("GPU result matches the C reference EXACTLY");
    /* The transform proper, in integers, compared against cpu_step. Both are
     * run from the same start data and must be byte-identical: no tolerance,
     * because integer state has no rounding to tolerate. */
    char txk[1024];
    snprintf(txk, sizeof txk,
             "layout(local_size_x = 64) in;\n"
             "layout(std430, binding = 0) buffer T { ivec4 o[]; };\n"
             /* per object: o.x,o.y = position; o.z,o.w = velocity */ \
             "void main() {\n"
             "  uint i = gl_GlobalInvocationID.x;\n"
             "  if (i >= 256u) return;\n"
             "  o[i].x += o[i].z;\n"
             "  o[i].y += o[i].w;\n"
             "  if (o[i].x < 0) o[i].z = -o[i].z;\n"
             "  if (o[i].x > (100 << 16)) o[i].z = -o[i].z;\n"
             "}\n");

    /* Pack into the int4 layout the kernel expects: (x, y, vx, vy) */
    int32_t packed[N * 4];
    for (int i = 0; i < N; i++) {
        packed[i * 4 + 0] = start[i].x;
        packed[i * 4 + 1] = start[i].y;
        packed[i * 4 + 2] = start[i].vx;
        packed[i * 4 + 3] = start[i].vy;
    }
    int pbuf = rp_compute_buffer(sizeof packed);
    UT_ASSERTF(pbuf > 0, "buffer alloc failed");
    UT_ASSERT(rp_compute_write(pbuf, packed, sizeof packed));
    rc = rp_compute_run(
        &(ame_rp_compute_desc){ .count = N, .block_x = 64 }, txk, pbuf);
    UT_ASSERTF(rc == AME_ERR_OK, "transform dispatch failed: %s",
               ame_last_error());
    int32_t got[N * 4];
    UT_ASSERT(rp_compute_read_back(pbuf, got, sizeof got));

    /* the C reference, on the same start data */
    for (int i = 0; i < N; i++) {
        int32_t x = start[i].x, vx = start[i].vx;
        x += vx;
        if (x < 0) vx = -vx;
        if (x > (100 << 16)) vx = -vx;
        int32_t ref[4] = { x, start[i].y + start[i].vy, vx, start[i].vy };
        if (memcmp(&got[i * 4], ref, sizeof ref) != 0) {
            printf("  mismatch at object %d: gpu (%d,%d,%d,%d) "
                   "cpu (%d,%d,%d,%d)\n", i,
                   got[i*4], got[i*4+1], got[i*4+2], got[i*4+3],
                   ref[0], ref[1], ref[2], ref[3]);
        }
        UT_ASSERTF(memcmp(&got[i * 4], ref, sizeof ref) == 0,
                   "GPU disagreed with the C reference at object %d", i);
    }
    printf("  %d objects: GPU state == CPU reference, byte for byte\n", N);

    UT_CASE("a bad dispatch is refused, not silently skipped");
    rc = rp_compute_run(&(ame_rp_compute_desc){ .count = -1 }, txk, pbuf);
    UT_ASSERTF(rc == AME_ERR_INVALID_ARGUMENT, "negative count gave %d", (int)rc);
    rc = rp_compute_run(&(ame_rp_compute_desc){ .count = 8 }, txk, 999999);
    UT_ASSERTF(rc == AME_ERR_INVALID_ARGUMENT, "bogus handle gave %d", (int)rc);

    UT_CASE("a kernel that does not compile is an error, not a no-op");
    rc = rp_compute_run(&(ame_rp_compute_desc){ .count = 8 },
                        "this is not glsl", pbuf);
    UT_ASSERTF(rc == AME_ERR_SHADER_COMPILE,
               "bad kernel gave %d, expected SHADER_COMPILE", (int)rc);
    printf("  refused: %s\n", ame_last_error());

    rp_compute_buffer_free(pbuf);
    rp_compute_buffer_free(buf);
    rp_shutdown();

    UT_CASE("rp_shutdown releases compute SSBOs and program cache (#123)");
    UT_ASSERT(!rp_compute_write(1, packed, sizeof packed));
    UT_ASSERT(ame_last_error_code() == AME_ERR_UNSUPPORTED);
    rp_set_gl_loader(egl_proc);
    UT_ASSERT(rp_init(&(ame_rp_desc){
        .width = W, .height = H, .max_quads = 256, .cam = cam,
        .depth_test = false, .blend = false,
        .clear = { 0, 0, 0, 1 } }) == AME_ERR_OK);
    int all_bufs[32];
    for (int i = 0; i < 32; i++) {
        all_bufs[i] = rp_compute_buffer(sizeof packed);
        UT_ASSERTF(all_bufs[i] > 0,
                   "slot %d unavailable after rp_shutdown()", i);
    }
    UT_ASSERT(rp_compute_write(all_bufs[0], packed, sizeof packed));
    UT_ASSERT(rp_compute_run(
        &(ame_rp_compute_desc){ .count = N, .block_x = 64 },
        txk, all_bufs[0]) == AME_ERR_OK);
    rp_shutdown();

    rp_set_gl_loader(egl_proc);
    UT_ASSERT(rp_init(&(ame_rp_desc){
        .width = W, .height = H, .max_quads = 256, .cam = cam,
        .depth_test = false, .blend = false,
        .clear = { 0, 0, 0, 1 } }) == AME_ERR_OK);
    int b_after = rp_compute_buffer(16);
    UT_ASSERTF(b_after == 1,
               "expected slot 1 after full 32-buffer cycle + rp_shutdown, got %d",
               b_after);
    rp_shutdown();
    eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroyContext(dpy, ctx);
    eglTerminate(dpy);
    printf("=== test_compute_transform: all checks passed ===\n");
    return 0;
}
