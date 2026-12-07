/* tests - the naive sRGB pipeline's three conversion points (docs/color.txt).
 *
 * THE DEFECT. Blending sRGB-encoded numbers is wrong: a 50% black over
 * white alpha-blends to 0.5 STORED - mid gray 127 - while the physically
 * right blend mixes linear light and encodes: 0.5 linear encodes to
 * ~188. Every old blend mixed display numbers instead of light.
 *
 * WHAT THIS PINS (the contract, in the order the doc states it):
 *   A. the zero default is byte-identical: srgb off, 50% black over
 *      white -> ~127.5, the historical result, asserted so the pipeline
 *      can never silently change the no-flag path;
 *   B. the fix: same draws with srgb on -> srgb_encode(0.5) * 255;
 *   C. round trips: an opaque authored colour and a clear colour both
 *      read back as authored (decode -> encode is identity; clears pass
 *      through to the store as display values);
 *   D. linear multiply: a texture authored 0.502 times a tint authored
 *      0.25 encodes to srgb_encode(dec(0.502) * dec(0.25)) - NOT the
 *      sRGB-space product. The two answers land in disjoint bands
 *      (~27 vs ~32), so the test cannot pass on the wrong pipeline.
 *
 * The expected numbers are computed by this file's OWN C copy of the
 * transfer function (docs/color.txt's curve, IEC 61966-2-1) - an oracle,
 * not a re-run of the engine's C helper. Tolerance is +-2/255: one LSB
 * for the byte store, one for GPU rounding.
 */
#include <math.h>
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

static uint8_t px[W * H * 4];

static void *egl_proc(const char *name)
{
    return (void *)eglGetProcAddress(name);
}

/* a hand-made FBO (surfaceless EGL has no default framebuffer) */
static bool make_fbo(int w, int h)
{
    PFNGLGENFRAMEBUFFERSPROC glGenFramebuffers_ =
        (void *)eglGetProcAddress("glGenFramebuffers");
    PFNGLBINDFRAMEBUFFERPROC glBindFramebuffer_ =
        (void *)eglGetProcAddress("glBindFramebuffer");
    PFNGLFRAMEBUFFERTEXTURE2DPROC glFramebufferTexture2D_ =
        (void *)eglGetProcAddress("glFramebufferTexture2D");
    PFNGLCHECKFRAMEBUFFERSTATUSPROC glCheckFramebufferStatus_ =
        (void *)eglGetProcAddress("glCheckFramebufferStatus");
    PFNGLGENTEXTURESPROC glGenTextures_ =
        (void *)eglGetProcAddress("glGenTextures");
    PFNGLBINDTEXTUREPROC glBindTexture_ =
        (void *)eglGetProcAddress("glBindTexture");
    PFNGLTEXIMAGE2DPROC glTexImage2D_ =
        (void *)eglGetProcAddress("glTexImage2D");
    static GLuint fbo, color;
    if (!fbo) {
        glGenFramebuffers_(1, &fbo);
        glGenTextures_(1, &color);
        glBindTexture_(GL_TEXTURE_2D, color);
        glTexImage2D_(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA,
                      GL_UNSIGNED_BYTE, NULL);
        glBindFramebuffer_(GL_FRAMEBUFFER, fbo);
        glFramebufferTexture2D_(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                GL_TEXTURE_2D, color, 0);
    } else {
        glBindFramebuffer_(GL_FRAMEBUFFER, fbo);
    }
    return glCheckFramebufferStatus_(GL_FRAMEBUFFER)
           == GL_FRAMEBUFFER_COMPLETE;
}

/* THE ORACLE (docs/color.txt, IEC 61966-2-1) - independent of src/render.c */
static double enc1(double lin)
{
    return lin <= 0.0031308 ? lin * 12.92
                            : 1.055 * pow(lin, 1.0 / 2.4) - 0.055;
}
static double dec1(double c)
{
    return c <= 0.04045 ? c / 12.92
                        : pow((c + 0.055) / 1.055, 2.4);
}

static int near_byte(int got, double want, const char *what)
{
    if (fabs((double)got - want) <= 2.0)
        return 0;
    printf("FAIL\n    %s: got %d, want %.1f (+-2)\n", what, got, want);
    return 1;
}

/* the middle pixel of the readback (the quads cover the whole frame) */
static int mid(void)
{
    rp_read_pixels(px, W, H);
    return px[(H / 2 * W + W / 2) * 4];
}

static int run_frame(const ame_rp_sprite *s)
{
    /* rebind the test FBO EVERY frame: rp_shutdown/rp_init cycles leave
     * some other framebuffer bound, and rp_begin_frame captures whatever
     * is bound as the compose target - a stale binding would draw (and
     * read) the wrong surface */
    UT_ASSERT(make_fbo(W, H));
    rp_begin_frame();
    if (s)
        rp_push_sprite_screen(s);
    rp_end_frame();
    return mid();
}

int main(void)
{
    printf("=== test_srgb (headless GL) ===\n");

    UT_CASE("EGL surfaceless context (same recipe as test_render_2d)");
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
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
        EGL_ALPHA_SIZE, 8, EGL_NONE
    };
    EGLConfig cfg;
    EGLint n = 0;
    UT_ASSERTF(eglChooseConfig(dpy, cfgattr, &cfg, 1, &n) && n > 0,
               "no GL config (n=%d)", n);
    EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, NULL);
    UT_ASSERTF(ctx != EGL_NO_CONTEXT, "ctx failed egl_err=0x%x",
               eglGetError());
    UT_ASSERT(eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx));
    UT_ASSERT(make_fbo(W, H));
    rp_set_gl_loader(egl_proc);

    ame_camera cam = camera_make(&(ame_cam_desc){
        .kind = AME_CAM_ORTHO2D, .vw = W, .vh = H,
        .zn = -1000.0f, .zf = 1000.0f, .zoom = 1, .snap = 1,
    });

    /* a 1x1 texture authored at byte 128 (sRGB 0.502), nearest */
    static const uint8_t half_tex[4] = { 128, 128, 128, 255 };

    /* the black 50% overlay: white texture, tint (0,0,0,.5) */
    ame_rp_sprite black50 = {
        .tex = 0, .x = 0, .y = 0, .w = W, .h = H,
        .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
        .tint = { 0.0f, 0.0f, 0.0f, 0.5f }, .layer = 0
    };

    /* ============ THE PIPELINE OFF: the byte-identical default ======== */
    ame_rp_desc d = {
        .width = W, .height = H,
        .max_quads = 256,
        .cam = cam,
        .clear = { 1.0f, 1.0f, 1.0f, 1.0f }, /* authored white */
        .depth_test = false,
        .blend = true,
    };
    UT_ASSERTF(rp_init(&d) == AME_ERR_OK, "rp_init (srgb off) failed: %s",
               ame_last_error_detail());

    UT_CASE("off: 50% black over white is the historical 0.5 STORED");
    {
        int got = run_frame(&black50);
        if (near_byte(got, 0.5 * 255.0, "off blend"))
            return 1;
    }

    UT_CASE("off: texture x tint multiplies in sRGB space (pinned)");
    {
        int tex = rp_load_texture(half_tex, 1, 1, 4, true);
        UT_ASSERT(tex >= 0);
        ame_rp_sprite s = {
            .tex = tex, .x = 0, .y = 0, .w = W, .h = H,
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 64.0f / 255.0f, 64.0f / 255.0f, 64.0f / 255.0f, 1.0f },
            .layer = 0
        };
        int got = run_frame(&s);
        /* the OLD product: (128/255) * (64/255) stored */
        if (near_byte(got, (128.0 / 255.0) * (64.0 / 255.0) * 255.0,
                      "off multiply"))
            return 1;
    }
    rp_shutdown();

    /* ============ THE PIPELINE ON ===================================== */
    d.srgb = true;
    UT_ASSERTF(rp_init(&d) == AME_ERR_OK, "rp_init (srgb on) failed: %s",
               ame_last_error_detail());

    UT_CASE("on: 50% black over white blends in LINEAR light");
    {
        int got = run_frame(&black50);
        /* 0.5 linear -> sRGB; disjoint from the off band (~127) */
        if (near_byte(got, enc1(0.5) * 255.0, "linear blend"))
            return 1;
    }

    UT_CASE("on: an opaque authored colour round-trips");
    {
        ame_rp_sprite s = {
            .tex = 0, .x = 0, .y = 0, .w = W, .h = H,
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 0.4f, 0.4f, 0.4f, 1.0f }, .layer = 0
        };
        int got = run_frame(&s);
        /* decode -> encode is identity: reads back as authored */
        if (near_byte(got, 0.4 * 255.0, "opaque round trip"))
            return 1;
    }

    UT_CASE("on: a clear colour is a display value and passes through");
    {
        rp_begin_frame();
        rp_end_frame();
        int got = mid();
        /* clear was authored WHITE; swap to a gray and re-frame */
        (void)got;
        rp_frame_clear((float[4]){ 0.25f, 0.25f, 0.25f, 1.0f });
        UT_ASSERT(make_fbo(W, H));
        rp_begin_frame();
        rp_end_frame();
        if (near_byte(mid(), 0.25 * 255.0, "clear round trip"))
            return 1;
    }

    UT_CASE("on: an empty frame still composes, and the next frame still draws (#248 item 5)");
    {
        /* run_frame() rebinds the test FBO every frame, which is exactly
         * what HID this bug: the early return left S.scene_fbo bound past
         * rp_end_frame, so the next rp_begin_frame captured it as the
         * compose target and self-sampled forever. The pin needs frames
         * with NO rebind between them: paint black, then an EMPTY frame,
         * then white. The empty frame must deliver its clear to the window
         * fbo (with the early return it stays black) and the white frame
         * must still arrive. NOTE the one-frame rp_frame_clear rule (frame
         * state is re-set per frame by design): the clear is set before
         * EVERY frame here. */
        ame_rp_sprite blk = {
            .tex = 0, .x = 0, .y = 0, .w = W, .h = H,
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 0.0f, 0.0f, 0.0f, 1.0f }, .layer = 0
        };
        ame_rp_sprite wht = {
            .tex = 0, .x = 0, .y = 0, .w = W, .h = H,
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1.0f, 1.0f, 1.0f, 1.0f }, .layer = 0
        };
        UT_ASSERT(make_fbo(W, H));
        rp_frame_clear((float[4]){ 0.1f, 0.1f, 0.1f, 1.0f });
        rp_begin_frame();
        rp_push_sprite_screen(&blk);
        rp_end_frame();            /* window fbo now known black */
        rp_frame_clear((float[4]){ 0.25f, 0.25f, 0.25f, 1.0f });
        rp_begin_frame();          /* EMPTY: no pushes at all */
        rp_end_frame();            /* must still compose + unbind */
        UT_ASSERT(make_fbo(W, H)); /* rebind the window fbo to read it */
        if (near_byte(mid(), 0.25 * 255.0, "empty frame compose"))
            return 1;
        rp_frame_clear((float[4]){ 1.0f, 1.0f, 1.0f, 1.0f });
        rp_begin_frame();          /* NO rebind: captures whatever the
                                    * empty end_frame left bound */
        rp_push_sprite_screen(&wht);
        rp_end_frame();
        if (near_byte(mid(), 255.0, "frame after an empty frame"))
            return 1;
    }

    UT_CASE("on: compose into an sRGB present target encodes ONCE (#248 item 2)");
    {
        /* rp_render_target allocates GL_SRGB8_ALPHA8 under the pipeline and
         * the hardware encodes on write; post.frag used to encode too, so
         * the target (and the blit to the window) carried
         * srgb(srgb(linear)) - an authored 0.4 came back ~0.67. The window
         * path above ("opaque authored colour round-trips") is the same
         * shape through a GL_RGBA8 destination and pins the OTHER branch. */
        ame_rp_target_desc td = { .width = W, .height = H };
        int t = rp_render_target(&td);
        UT_ASSERT(t > 0);
        rp_present_target(t, 0);
        ame_rp_sprite s = {
            .tex = 0, .x = 0, .y = 0, .w = W, .h = H,
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 0.4f, 0.4f, 0.4f, 1.0f }, .layer = 0
        };
        int got = run_frame(&s);
        rp_present_target(0, 0);   /* back to the window */
        rp_free_render_target(t);
        if (near_byte(got, 0.4 * 255.0, "present target single encode"))
            return 1;
    }

    UT_CASE("on: texture x tint multiplies in LINEAR light");
    {
        int tex = rp_load_texture(half_tex, 1, 1, 4, true);
        UT_ASSERT(tex >= 0);
        ame_rp_sprite s = {
            .tex = tex, .x = 0, .y = 0, .w = W, .h = H,
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 64.0f / 255.0f, 64.0f / 255.0f, 64.0f / 255.0f, 1.0f },
            .layer = 0
        };
        int got = run_frame(&s);
        /* dec(128/255) * dec(64/255) re-encoded: ~27, NOT the sRGB
         * product ~32 (the off pin above) - disjoint bands */
        double want = enc1(dec1(128.0 / 255.0) * dec1(64.0 / 255.0)) * 255.0;
        if (near_byte(got, want, "linear multiply"))
            return 1;
    }

    rp_shutdown();
    return ut_done("test_srgb");
}
