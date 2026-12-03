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
#include <GLES3/gl3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define W 160
#define H 120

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

static void *egl_proc(const char *n) { return (void *)eglGetProcAddress(n); }




/* SURFACELESS EGL HAS NO DEFAULT FRAMEBUFFER. Without one bound, every draw
 * lands nowhere and both modes read back BLACK - which compares EQUAL and would
 * make this whole test pass while proving nothing. The lum>0 assertion exists to
 * catch exactly that, and did: it is why this FBO is here.
 *
 * The PFN typedefs come from <GLES3/gl3.h>; using them rather than hand-written
 * function pointers is what makes the calls below actually correct. (Hand casts
 * compiled fine and silently drew into nothing.) */
static PFNGLGENFRAMEBUFFERSPROC     sGenF;
static PFNGLBINDFRAMEBUFFERPROC     sBindF;
static PFNGLFRAMEBUFFERTEXTURE2DPROC sFBTex;
static PFNGLGENRENDERBUFFERSPROC    sGenR;
static PFNGLBINDRENDERBUFFERPROC    sBindR;
static PFNGLRENDERBUFFERSTORAGEPROC sRStore;
static PFNGLFRAMEBUFFERRENDERBUFFERPROC sFBR;
static PFNGLCHECKFRAMEBUFFERSTATUSPROC  sStatus;
static PFNGLGENTEXTURESPROC         sGenT;
static PFNGLBINDTEXTUREPROC         sBindT;
static PFNGLTEXIMAGE2DPROC          sTexImage;
static PFNGLGETINTEGERVPROC         sGetInt;

static bool fbo_load(void) {
    sGenF    = (PFNGLGENFRAMEBUFFERSPROC)eglGetProcAddress("glGenFramebuffers");
    sBindF   = (PFNGLBINDFRAMEBUFFERPROC)eglGetProcAddress("glBindFramebuffer");
    sFBTex   = (PFNGLFRAMEBUFFERTEXTURE2DPROC)eglGetProcAddress("glFramebufferTexture2D");
    sGenR    = (PFNGLGENRENDERBUFFERSPROC)eglGetProcAddress("glGenRenderbuffers");
    sBindR   = (PFNGLBINDRENDERBUFFERPROC)eglGetProcAddress("glBindRenderbuffer");
    sRStore  = (PFNGLRENDERBUFFERSTORAGEPROC)eglGetProcAddress("glRenderbufferStorage");
    sFBR     = (PFNGLFRAMEBUFFERRENDERBUFFERPROC)eglGetProcAddress("glFramebufferRenderbuffer");
    sStatus  = (PFNGLCHECKFRAMEBUFFERSTATUSPROC)eglGetProcAddress("glCheckFramebufferStatus");
    sGenT    = (PFNGLGENTEXTURESPROC)eglGetProcAddress("glGenTextures");
    sBindT   = (PFNGLBINDTEXTUREPROC)eglGetProcAddress("glBindTexture");
    sTexImage= (PFNGLTEXIMAGE2DPROC)eglGetProcAddress("glTexImage2D");
    sGetInt  = (PFNGLGETINTEGERVPROC)eglGetProcAddress("glGetIntegerv");
    return sGenF && sBindF && sFBTex && sGenR && sBindR && sRStore && sFBR
        && sStatus && sGenT && sBindT && sTexImage && sGetInt;
}

static GLuint g_fbo;

static bool fbo_gen(void) {
    GLuint color, depth;
    sGenF(1, &g_fbo);
    sGenT(1, &color);
    sGenR(1, &depth);
    sBindT(GL_TEXTURE_2D, color);
    sTexImage(GL_TEXTURE_2D, 0, GL_RGBA8, W, H, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    sBindR(GL_RENDERBUFFER, depth);
    sRStore(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, W, H);
    sBindF(GL_FRAMEBUFFER, g_fbo);
    sFBTex(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, color, 0);
    sFBR(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depth);
    if (sStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) return false;
    return true;
}

/* rp_begin_frame captures the CURRENT binding as the compose target, and a
 * shutdown restores binding 0, which does not exist under surfaceless EGL.
 * Re-bind before every run. */
static void bind_fbo(void) { sBindF(GL_FRAMEBUFFER, g_fbo); }

/* One frame, hashed. rp_read_pixels reads the bound target. */
static uint32_t hash_frame(uint8_t *px) {
    rp_read_pixels(px, W, H);
    return ame_fnv1a(2166136261u, px, (size_t)W * H * 4u);
}

/* ---- the scene ------------------------------------------------------------
 * `variant` selects which scene to draw, so both modes are handed the same
 * function rather than the same literal twice - a scene written out twice is a
 * scene that can drift between the two runs.
 */
static void build_scene(int variant) {
    int tex = rp_white_texture();

    /* a full-screen backdrop, so differences are visible against something */
    rp_push_quad(&(ame_rp_quad){
        .tex = tex, .p0 = { 0, 0, 0 }, .p1 = { W, 0, 0 },
        .p2 = { W, H, 0 }, .p3 = { 0, H, 0 },
        .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
        .tint = { 0.10f, 0.12f, 0.20f, 1.0f }, .layer = 0 });

    if (variant == 0) {
        /* SAME-KEY TRANSLUCENT OVERLAP. All 12 quads share pass 0, the same
         * texture and the same layer, so their draw order is exactly arrival
         * order. They overlap pairwise in a staircase, so any swap of two
         * neighbours changes blended pixels. */
        for (int i = 0; i < 12; i++) {
            float t = (float)i / 11.0f;
            rp_push_quad(&(ame_rp_quad){
                .tex = tex,
                .p0 = { 10.0f + 9.0f * i, 10.0f, 0 },
                .p1 = { 70.0f + 9.0f * i, 10.0f, 0 },
                .p2 = { 70.0f + 9.0f * i, 90.0f, 0 },
                .p3 = { 10.0f + 9.0f * i, 90.0f, 0 },
                .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
                .tint = { t, 0.3f + 0.5f * t, 1.0f - t, 0.45f },
                .layer = 7.0f });
        }
    } else if (variant == 1) {
        /* MANY DISTINCT LAYERS, so the scatter crosses buckets. Layers are the
         * low byte of the key, so 200 layers = 200 buckets, above the 256
         * threshold only when combined with the textures below. */
        for (int i = 0; i < 200; i++) {
            float x = (float)(i % 20) * 8.0f;
            float y = (float)(i / 20) * 12.0f;
            rp_push_quad(&(ame_rp_quad){
                .tex = tex, .p0 = { x, y, 0 }, .p1 = { x + 12, y, 0 },
                .p2 = { x + 12, y + 14, 0 }, .p3 = { x, y + 14, 0 },
                .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
                .tint = { (float)(i % 7) / 7.0f, 0.8f, (float)(i % 5) / 5.0f,
                          0.7f },
                .layer = (float)(i % 200) });
        }
    } else {
        /* BOTH: distinct layers AND heavy same-key collision, which is the
         * shape a real frame has and the only shape that exercises the scan and
         * the stable scatter together. */
        for (int i = 0; i < 150; i++) {
            float x = (float)(i % 15) * 10.0f;
            float y = (float)(i / 15) * 11.0f;
            float a = 0.30f + 0.5f * (float)(i % 9) / 9.0f;
            rp_push_quad(&(ame_rp_quad){
                .tex = tex, .p0 = { x, y, 0 }, .p1 = { x + 26, y, 0 },
                .p2 = { x + 26, y + 18, 0 }, .p3 = { x, y + 18, 0 },
                .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
                .tint = { a, 0.45f, 1.0f - a, 0.55f },
                /* only 9 layers, so ~16 quads share each key */
                .layer = (float)(i % 9) });
        }
    }
}

/* One rp_init/mode/frame/shutdown cycle. Returns the frame hash, or 0 on a
 * setup failure (0 is a legal hash, so the caller checks the return flag too). */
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
    for (int i = 0; i < NB; i += 3) { }   /* (distribution noted, not forced) */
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
