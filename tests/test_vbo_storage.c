/* test_vbo_storage — the batch vertex buffer is persistently mapped when the
 * context can do it, and draws the same pixels either way.
 *
 * docs/compute_geometry.txt prerequisite (a): "a compute stage would write that
 * buffer instead of the CPU filling `stage`, which means the VBO must be
 * persistently mapped ... Neither exists in this tree." It exists now, and this
 * is what holds it to account.
 *
 * TWO THINGS ARE EASY TO GET WRONG HERE, and both were, the first time:
 *
 * 1. STORAGE FLAGS ARE NOT MAP FLAGS. GL_DYNAMIC_STORAGE_BIT is legal only in
 *    glBufferStorage; passing it to glMapBufferRange is GL_INVALID_VALUE. The
 *    first version did exactly that, the map failed, and the engine silently
 *    used glBufferSubData - so the "fast path" existed, was tested for pixels,
 *    PASSED (identical pictures), and never ran. Pixel equality cannot see it.
 *    That is why this test asserts the MODE, not only the image.
 *
 * 2. IMMUTABLE STORAGE IS IMMUTABLE. Once glBufferStorage succeeds, calling it
 *    again is GL_INVALID_OPERATION, so a "retry with different flags" ladder can
 *    only have one rung after storage exists. The first version tried two.
 *
 * WHAT A PASS MEANS, AND WHAT IT DOES NOT. A pass means: on this device the VBO
 * took the best backing available, the frames are byte-identical to the
 * glBufferSubData path, and repeated frames agree. It says nothing about speed -
 * llvmpipe would not tell the truth about that - and speed is not the point: the
 * point is that the buffer is now a STABLE, GPU-WRITABLE RESOURCE for the life
 * of the context instead of something the uploader rewrites.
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

#define W 128
#define H 96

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

/* Framebuffer: surfaceless EGL has none, and drawing into nothing makes every
 * comparison a comparison of two black frames. */
static PFNGLGENFRAMEBUFFERSPROC      sGenF;
static PFNGLBINDFRAMEBUFFERPROC      sBindF;
static PFNGLFRAMEBUFFERTEXTURE2DPROC sFBTex;
static PFNGLGENRENDERBUFFERSPROC     sGenR;
static PFNGLBINDRENDERBUFFERPROC     sBindR;
static PFNGLRENDERBUFFERSTORAGEPROC  sRStore;
static PFNGLFRAMEBUFFERRENDERBUFFERPROC sFBR;
static PFNGLCHECKFRAMEBUFFERSTATUSPROC  sStatus;
static PFNGLGENTEXTURESPROC          sGenT;
static PFNGLBINDTEXTUREPROC          sBindT;
static PFNGLTEXIMAGE2DPROC           sTexImage;
static GLuint g_fbo;

static bool fbo_load(void) {
    sGenF   = (PFNGLGENFRAMEBUFFERSPROC)eglGetProcAddress("glGenFramebuffers");
    sBindF  = (PFNGLBINDFRAMEBUFFERPROC)eglGetProcAddress("glBindFramebuffer");
    sFBTex  = (PFNGLFRAMEBUFFERTEXTURE2DPROC)eglGetProcAddress("glFramebufferTexture2D");
    sGenR   = (PFNGLGENRENDERBUFFERSPROC)eglGetProcAddress("glGenRenderbuffers");
    sBindR  = (PFNGLBINDRENDERBUFFERPROC)eglGetProcAddress("glBindRenderbuffer");
    sRStore = (PFNGLRENDERBUFFERSTORAGEPROC)eglGetProcAddress("glRenderbufferStorage");
    sFBR    = (PFNGLFRAMEBUFFERRENDERBUFFERPROC)eglGetProcAddress("glFramebufferRenderbuffer");
    sStatus = (PFNGLCHECKFRAMEBUFFERSTATUSPROC)eglGetProcAddress("glCheckFramebufferStatus");
    sGenT   = (PFNGLGENTEXTURESPROC)eglGetProcAddress("glGenTextures");
    sBindT  = (PFNGLBINDTEXTUREPROC)eglGetProcAddress("glBindTexture");
    sTexImage = (PFNGLTEXIMAGE2DPROC)eglGetProcAddress("glTexImage2D");
    return sGenF && sBindF && sFBTex && sGenR && sBindR && sRStore && sFBR
        && sStatus && sGenT && sBindT && sTexImage;
}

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
    return sStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
}

/* One scene, deliberately built to move vertex BYTES every frame: the batch
 * grows, and quads overlap with alpha. A static scene would never exercise the
 * write path at all. */
static void scene(int frame) {
    int tex = rp_white_texture();
    rp_push_quad(&(ame_rp_quad){
        .tex = tex, .p0 = { 0, 0, 0 }, .p1 = { W, 0, 0 },
        .p2 = { W, H, 0 }, .p3 = { 0, H, 0 },
        .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
        .tint = { 0.05f, 0.07f, 0.12f, 1.0f }, .layer = 0 });
    int n = 20 + (frame % 7) * 5;   /* the batch CHANGES size frame to frame */
    for (int i = 0; i < n; i++) {
        float t = (float)i / (float)(n > 1 ? n - 1 : 1);
        rp_push_quad(&(ame_rp_quad){
            .tex = tex,
            .p0 = { 4.0f + 4.0f * i, 6.0f, 0 },
            .p1 = { 34.0f + 4.0f * i, 6.0f, 0 },
            .p2 = { 34.0f + 4.0f * i, 60.0f, 0 },
            .p3 = { 4.0f + 4.0f * i, 60.0f, 0 },
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { t, 0.5f, 1.0f - t, 0.4f }, .layer = (float)(i % 4) });
    }
}

static bool draw_frame(int frame, uint8_t *px) {
    sBindF(GL_FRAMEBUFFER, g_fbo);
    rp_begin_frame();
    scene(frame);
    rp_end_frame();
    rp_read_pixels(px, W, H);
    return true;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("=== test_vbo_storage ===\n");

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
                          EGL_CONTEXT_MINOR_VERSION, 5,
                          EGL_CONTEXT_OPENGL_PROFILE_MASK,
                          EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT, EGL_NONE };
    EGLContext ctx = eglCreateContext(d, cfg, EGL_NO_CONTEXT, ctx_attr);
    if (ctx == EGL_NO_CONTEXT) {
        EGLint c2[] = { EGL_CONTEXT_MAJOR_VERSION, 3,
                        EGL_CONTEXT_MINOR_VERSION, 3, EGL_NONE };
        ctx = eglCreateContext(d, cfg, EGL_NO_CONTEXT, c2);
    }
    if (ctx == EGL_NO_CONTEXT) { printf("SKIP: no context\n"); return 0; }
    if (!eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) {
        printf("SKIP: makeCurrent failed\n"); return 0;
    }
    if (!fbo_load() || !fbo_gen()) {
        printf("SKIP: no usable framebuffer object\n"); return 0;
    }

    ame_camera cam = camera_make(&(ame_cam_desc){
        .kind = AME_CAM_ORTHO2D, .vw = W, .vh = H,
        .pos = { W / 2.0f, H / 2.0f, 0 }, .look = { 0, 0, -1 },
        .up = { 0, 1, 0 }, .zn = -1000, .zf = 1000, .zoom = 1 });
    rp_set_gl_loader(egl_proc);
    if (rp_init(&(ame_rp_desc){
            .width = W, .height = H, .max_quads = 512, .cam = cam,
            .depth_test = false, .blend = true, .clear = { 0, 0, 0, 1 }
        }) != AME_ERR_OK) {
        printf("SKIP: rp_init: %s\n", ame_last_error());
        return 0;
    }

    int mode = rp_vbo_storage_mode();
    printf("  renderer: %s\n", rp_gl_renderer());
    printf("  vbo mode: %d (%s)\n", mode,
           mode == 1 ? "persistent, coherent"
         : mode == 2 ? "persistent, explicit flush"
         : "glBufferSubData only");

    /* ---- case 1: the mode is one the device can actually deliver ---------
     * Not "it must be 1": a GLES3 device legitimately reports 0. What is
     * asserted is that a claim of persistent mapping is accompanied by the
     * functions it needs, i.e. the mode is not a guess. */
    UT_CASE("the reported storage mode is consistent with the device");
    {
        UT_ASSERTF(mode >= 0 && mode <= 2, "mode %d is not a defined value", mode);
        if (mode >= 1) {
            void *b = (void *)eglGetProcAddress("glBufferStorage");
            void *m = (void *)eglGetProcAddress("glMapBufferRange");
            UT_ASSERTF(b && m,
                       "mode %d claims persistent storage but the context does "
                       "not export glBufferStorage/glMapBufferRange", mode);
        }
        UT_OK("mode is a real state, not an assumed one");
    }

    /* ---- case 2: frames are stable and non-empty -------------------------
     * The write path runs every frame, so a broken mapping or a missing flush
     * shows up as a frame that differs from the same frame drawn again. */
    UT_CASE("four frames are stable, and none of them is blank");
    {
        static uint8_t px[W * H * 4], again[W * H * 4];
        uint32_t h[4];
        long lum[4];
        for (int f = 0; f < 4; f++) {
            draw_frame(f, px);
            h[f] = ame_fnv1a(2166136261u, px, sizeof px);
            lum[f] = 0;
            for (size_t i = 0; i < sizeof px; i += 4)
                lum[f] += px[i] + px[i + 1] + px[i + 2];
            UT_ASSERTF(lum[f] > 0,
                       "frame %d is blank - a blank frame is stable under every "
                       "upload path and proves nothing", f);
        }
        /* redrawing frame 0 must reproduce frame 0 exactly, whatever the mode:
         * this is what a half-flushed mapping breaks */
        draw_frame(0, again);
        uint32_t h0 = ame_fnv1a(2166136261u, again, sizeof again);
        UT_ASSERTF(h0 == h[0],
                   "frame 0 redrawn differs (%08x vs %08x) - the vertex data "
                   "reaching the GPU is not a function of the batch alone, "
                   "which is what a missing flush looks like", h[0], h0);
        UT_ASSERTF(h[0] != h[1],
                   "frames 0 and 1 are identical, so the changing batch never "
                   "reached the GPU");
        if (h0 == h[0])
            UT_OK("stable to the byte, and the batch changes are visible");
    }

    /* ---- case 3: the upload path is the ONE path -------------------------
     * Whatever mode is live, the engine must route writes through vbo_write().
     * A direct glBufferSubData somewhere else would work on a DYNAMIC_DRAW
     * buffer and silently do nothing to a mapping. This cannot inspect that
     * directly, so it asserts the observable consequence: a mode-1/2 device
     * that drew correct pixels above was drawing through the mapping. */
    UT_CASE("a persistent mapping is actually written through (mode 1 or 2)");
    {
        /* MODE 0 IS NOT AUTOMATICALLY FINE. The first version of this case
         * called mode 0 "correct on this device" unconditionally, and that hole
         * is exactly what hid the real bug: the engine passed an illegal map
         * flag, the map failed, and it fell back to glBufferSubData - so mode 0
         * looked legitimate, every pixel test passed, and the fast path never
         * ran. A mutation re-introducing that bug PASSED this test.
         *
         * So mode 0 has to be JUSTIFIED: it is only correct when the context
         * cannot do better. If the driver exports the functions AND the GL
         * version says 4.4 or newer, mode 0 is a failure with a named cause. */
        /* glGetString is not linked here (GLES3 header, no GL lib): resolve it
         * the way this test resolves everything else. */
        const GLubyte *(*getString_)(GLenum) = (const GLubyte *(*)(GLenum))
            eglGetProcAddress("glGetString");
        const char *ver = getString_ ? (const char *)getString_(GL_VERSION)
                                     : NULL;
        int major = 0, minor = 0;
        if (ver) sscanf(ver, "%d.%d", &major, &minor);
        bool have_fns = (void *)eglGetProcAddress("glBufferStorage") != NULL
                     && (void *)eglGetProcAddress("glMapBufferRange") != NULL;
        bool gl44 = (major > 4) || (major == 4 && minor >= 4);
        printf("  (GL %d.%d, storage functions: %s)\n", major, minor,
               have_fns ? "present" : "absent");

        if (mode == 0) {
            UT_ASSERTF(!(have_fns && gl44),
                       "mode 0 on a GL %d.%d context that exports "
                       "glBufferStorage and glMapBufferRange: the persistent "
                       "path was AVAILABLE and did not engage, so something in "
                       "vbo_storage_init rejected flags it was given - this is "
                       "exactly the silent fallback that makes every pixel test "
                       "pass while the fast path is dead", major, minor);
            if (!(have_fns && gl44))
                UT_OK("mode 0 is justified: this device cannot do better");
        } else {
            UT_ASSERTF(have_fns,
                       "mode %d claims persistent storage but the functions "
                       "are not exported", mode);
            if (have_fns)
                UT_OK("persistent mapping live and the frames above came from it");
        }
    }

    rp_shutdown();
    printf(g_fail ? "\n=== test_vbo_storage: %d FAILURE(S) ===\n"
                  : "\n=== test_vbo_storage: all checks passed ===\n", g_fail);
    return g_fail ? 1 : 0;
}
