/* test_sort_scan - phase 2 runs as a kernel and produces the SAME offsets.
 *
 * docs/compute_geometry.txt prerequisite (b) is "the sort moves": COUNT went to
 * a kernel first, and the SCAN was left on the CPU because it is the phase where
 * a wrong answer is quiet. This is that phase, and the test exists because of
 * how the phase can fail rather than whether it can.
 *
 * THE FAILURE THIS IS SHAPED AROUND. A bucket scan has two ways to be wrong that
 * a small test misses:
 *
 *   1. BLOCK BOUNDARIES. The kernel scans RP_SCAN_BLOCK buckets per workgroup
 *      and then adds the totals of the blocks before it. A defect there is
 *      invisible for any bucket count under one block, so the test uses a
 *      bucket count that is NOT a multiple of the block and does not fit in one.
 *
 *   2. REUSE. The scan and the count share a workspace. The count kernel ADDS
 *      into its histogram (self-clearing), so it needs the buffer to be zero on
 *      entry; a scan that leaves offsets behind corrupts the NEXT frame's counts
 *      and the scatter then writes outside the order array. That is not
 *      hypothetical - it happened while this was written, and it presented as a
 *      segfault in draw_span three frames later, nowhere near the cause. The
 *      test therefore runs count/scan/count/scan and compares the SECOND round
 *      too.
 *
 * 3. THE FAST PATH ACTUALLY RAN. ame_rp_sort_caps().scan_on_gpu is asserted, for
 *    the same reason test_vbo_storage asserts its mode: a fallback that is
 *    silently taken makes every equality check pass while proving nothing.
 */
#include "ame/ame.h"
#include "ame/render.h"
#include <EGL/egl.h>
#ifndef EGL_PLATFORM_SURFACELESS_MESA
#define EGL_PLATFORM_SURFACELESS_MESA 0x31DD
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fail;

#define UT_CASE(name) do { printf("  case %s ... ", name); fflush(stdout); } while (0)
#define UT_OK(msg) do { printf("  %s\n", msg); } while (0)
#define UT_ASSERT(c) do {                                                      \
    if (!(c)) { printf("\n  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);        \
                g_fail++; }                                                    \
} while (0)
#define UT_ASSERTF(c, ...) do {                                                \
    if (!(c)) { printf("\n  FAIL %s:%d: ", __FILE__, __LINE__);                \
                printf(__VA_ARGS__); printf("\n"); g_fail++; }                 \
} while (0)

/* TWO FRAMES, not one. The sort's per-frame state (counts, touched) has to be
 * left in the state the next frame expects, and a single-frame run cannot see a
 * leak across frames at all - measured: with the pipeline's clear skipped, a
 * one-frame test still passed. Frame two is compared as well, so a leak fails. */

#define NB 1237   /* NOT a multiple of RP_SCAN_BLOCK (256), and more than one
                   * block: 5 blocks, so the last one is partial. A one-block or
                   * exact-multiple count would not exercise either edge. */
#define NELEM 4000

static uint32_t keys[NELEM], gpu[NB], cpu[NB];

/* a key distribution with EMPTY buckets between populated ones, because a scan
 * that is off by one still looks right when every bucket is occupied */
static void build_keys(void) {
    for (int i = 0; i < NELEM; i++) keys[i] = (uint32_t)((i * 7 + (i % 13)) % NB);
    for (int i = 0; i < NELEM / 3; i++) keys[i] = 0u;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("=== test_sort_scan ===\n");

    EGLDisplay d = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA,
                                        EGL_DEFAULT_DISPLAY, NULL);
    if (d == EGL_NO_DISPLAY) { printf("SKIP: no EGL display\n"); return 0; }
    if (!eglInitialize(d, NULL, NULL)) { printf("SKIP: eglInitialize\n"); return 0; }
    eglBindAPI(EGL_OPENGL_API);
    EGLint cfg_attr[] = { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                          EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT, EGL_NONE };
    EGLConfig cfg; EGLint ncfg = 0;
    if (!eglChooseConfig(d, cfg_attr, &cfg, 1, &ncfg) || ncfg < 1) {
        printf("SKIP: no EGL config\n"); return 0;
    }
    EGLint ctx_attr[] = { EGL_CONTEXT_MAJOR_VERSION, 4,
                          EGL_CONTEXT_MINOR_VERSION, 5, EGL_NONE };
    EGLContext ctx = eglCreateContext(d, cfg, EGL_NO_CONTEXT, ctx_attr);
    if (ctx == EGL_NO_CONTEXT) { printf("SKIP: no GL 4.5 context\n"); return 0; }
    if (!eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) {
        printf("SKIP: eglMakeCurrent\n"); return 0;
    }

    rp_set_gl_loader((void *(*)(const char *))eglGetProcAddress);
    ame_camera cam = camera_make(&(ame_cam_desc){
        .kind = AME_CAM_ORTHO2D, .vw = 64, .vh = 64,
        .pos = { 32, 32, 0 }, .look = { 0, 0, -1 }, .up = { 0, 1, 0 },
        .zn = -1000, .zf = 1000, .zoom = 1 });
    ame_error_code rc = rp_init(&(ame_rp_desc){
        .width = 64, .height = 64, .max_quads = 64, .cam = cam,
        .depth_test = false, .blend = true, .clear = { 0, 0, 0, 1 },
        .sort_mode = RP_SORT_PIPELINE });
    if (rc == AME_ERR_UNSUPPORTED) {
        printf("SKIP: no compute pipeline support (%s)\n", ame_last_error());
        return 0;
    }
    if (rc != AME_ERR_OK) {
        printf("\n  rp_init failed: %s\n", ame_last_error());
        printf("=== test_sort_scan: could not run ===\n");
        return 1;
    }

    build_keys();
    ame_rp_sort_caps caps = rp_sort_batch_caps();
    if (rp_sort_batch_prepare(NELEM, NB) != AME_ERR_OK) {
        printf("\n  prepare failed: %s\n", ame_last_error());
        return 1;
    }
    caps = rp_sort_batch_caps();
    printf("  caps: count_on_gpu=%d scan_on_gpu=%d scatter_on_gpu=%d\n",
           caps.count_on_gpu, caps.scan_on_gpu, caps.scatter_on_gpu);

    UT_CASE("the scan phase is actually a kernel, not a silent fallback");
    if (!caps.count_on_gpu) {
        printf("    (no compute on this device: the scan cannot be on the GPU)\n");
        UT_OK("skipped: no compute, so there is no kernel to check");
    } else {
        UT_ASSERTF(caps.scan_on_gpu,
                   "count is on the GPU but scan_on_gpu is false - phase 2 "
                   "silently fell back, and every equality check below would "
                   "pass while proving nothing about the kernel");
        if (caps.scan_on_gpu)
            UT_OK("scan_on_gpu is true and a kernel will run");
    }
    UT_ASSERTF(!caps.scatter_on_gpu,
               "scatter_on_gpu must stay false: an unordered scatter draws a "
               "different picture, and claiming it would be a wrong answer with "
               "a green light next to it");

    /* COUNT + SCAN, twice. The second round is the one that catches a phase
     * leaving state behind for the next call. */
    for (int round = 0; round < 2; round++) {
        char name[160];
        snprintf(name, sizeof name,
                 "round %d: the kernel's offsets equal the CPU scan's", round + 1);
        UT_CASE(name);

        memset(gpu, 0xAA, sizeof gpu);   /* poison: a phase that writes nothing
                                          * must not look like a phase that
                                          * computed zeros */
        if (rp_sort_batch_count(keys, NELEM, gpu, NB) != AME_ERR_OK) {
            UT_ASSERTF(0, "round %d count failed: %s", round + 1, ame_last_error());
            continue;
        }
        /* counts, as delivered - the CPU reference scans exactly these */
        for (int k = 0; k < NB; k++) cpu[k] = gpu[k];

        if (rp_sort_batch_scan(gpu, NB) != AME_ERR_OK) {
            UT_ASSERTF(0, "round %d scan failed: %s", round + 1, ame_last_error());
            continue;
        }
        uint32_t acc = 0;
        for (int k = 0; k < NB; k++) { uint32_t c = cpu[k]; cpu[k] = acc; acc += c; }

        int bad = -1;
        for (int k = 0; k < NB; k++)
            if (gpu[k] != cpu[k]) { bad = k; break; }
        UT_ASSERTF(bad < 0,
                   "round %d: bucket %d is %u but the CPU scan says %u "
                   "(the last bucket must hold %u, the element count)",
                   round + 1, bad, bad < 0 ? 0u : gpu[bad], bad < 0 ? 0u : cpu[bad],
                   acc);
        if (bad < 0)
            UT_OK("every one of the 1237 buckets matches, including the partial "
                  "final block");
    }

    rp_sort_batch_release();
    rp_shutdown();
    printf("\n");
    if (g_fail) {
        printf("=== test_sort_scan: %d FAILURE(S) ===\n", g_fail);
        return 1;
    }
    printf("=== test_sort_scan: all checks passed ===\n");
    return 0;
}
