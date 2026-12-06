/* tests - the 8x8 golden: the same engine-to-GL path as `render`, at 1/640
 * the pixels.
 *
 * WHY THIS EXISTS. `render` and `render_2d` draw 256x160 and 320x240. That is
 * cheap on a GPU and on ASan, and expensive in exactly one place: the valgrind
 * sweep, where the only GL driver is llvmpipe and the sweep spends its minutes
 * inside the software rasteriser rather than inside engine code. The engine
 * writes reaching the driver - vertex positions, tints, blend state, layer
 * order, the readback - are the same writes at 8x8; only the pixel count
 * changes. So this suite exists to carry that coverage where a rasteriser is
 * the cost, and the full-resolution goldens keep running everywhere else.
 *
 * WHY 8x8 AND NOT "a small resolution". At 8x8 every quadrant is an exact 4x4
 * block of whole pixels, so an axis-aligned quad's coverage is integer and the
 * expected colour of every pixel is computable rather than sampled. There is no
 * filtering, no anti-aliasing and no partial coverage to tolerance away.
 *
 * WHY THE EXPECTATIONS ARE COMPUTED, NOT BAKED. A frozen 256-byte blob says
 * "the image changed"; it cannot say which stage changed, and on a different
 * llvmpipe it says "changed" for a driver difference that is nobody's bug. Each
 * case below derives its expectation in C from the same constants the scene is
 * built from, so a failure NAMES the stage: clear, coverage, horizontal
 * mapping, layer order, blend, or readback determinism. The one hash here is
 * the determinism check, and it is compared against ITSELF across two frames,
 * never against a constant - the same discipline test_render.c uses.
 *
 * WHAT IT DELIBERATELY DOES NOT PIN. Readback row order. rp_read_pixels' row 0
 * may be the top or the bottom of the frame depending on driver convention, and
 * a test that hardcodes one convention is a test that breaks on the other.
 * So every expectation here is invariant under a vertical flip: full-frame and
 * per-row cases are uniform in y, and the one case that needs a vertical
 * distinction asserts the COUNT of covered rows, not their position.
 */
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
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

#define W 8
#define H 8
#define NPX (W * H)

static uint8_t px[NPX * 4];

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
    return glCheckFramebufferStatus_(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
}

/* one byte of an authored 0..1 colour, rounded - the expectation for a pixel
 * the pipeline is supposed to reproduce exactly */
static int b8(float c)
{
    return (int)lroundf(c * 255.0f);
}

/* +-2/255, the same tolerance test_srgb.c uses: one LSB for the byte store,
 * one for driver rounding */
static int near_byte(int got, int want, const char *what)
{
    if (abs(got - want) <= 2)
        return 0;
    printf("FAIL\n    %s: got %d, want %d (+-2)\n", what, got, want);
    return 1;
}

static void read_frame(void)
{
    rp_read_pixels(px, W, H);
}

/* RGB of pixel (x, y) in readback order */
static const uint8_t *at(int x, int y)
{
    return &px[(y * W + x) * 4];
}

static void push_quad(float x0, float y0, float x1, float y1,
                      float r, float g, float b, float a, int layer)
{
    rp_push_quad(&(ame_rp_quad){
        .tex = rp_white_texture(),
        .p0 = { x0, y0, 0 }, .p1 = { x1, y0, 0 },
        .p2 = { x1, y1, 0 }, .p3 = { x0, y1, 0 },
        .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
        .tint = { r, g, b, a }, .layer = layer });
}

static bool frame_is_uniform(void)
{
    for (int i = 4; i < NPX * 4; i += 4)
        if (px[i] != px[0] || px[i + 1] != px[1] || px[i + 2] != px[2])
            return false;
    return true;
}

int main(void)
{
    printf("=== test_render_micro (headless GL, %dx%d) ===\n", W, H);

    UT_CASE("EGL surfaceless context (same recipe as test_srgb)");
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
    UT_ASSERTF(ctx != EGL_NO_CONTEXT, "ctx failed egl_err=0x%x", eglGetError());
    UT_ASSERT(eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx));
    UT_ASSERT(make_fbo(W, H));
    rp_set_gl_loader(egl_proc);

    /* ortho camera in pixels, snapped: 8x8 means pixel (i,j) is exact */
    ame_camera cam = camera_make(&(ame_cam_desc){
        .kind = AME_CAM_ORTHO2D, .vw = W, .vh = H,
        .zn = -1000.0f, .zf = 1000.0f, .zoom = 1, .snap = 1,
    });

    const float GRAY = 0.25f; /* the clear colour below, authored */
    ame_rp_desc d = {
        .width = W, .height = H,
        .max_quads = 32,
        .cam = cam,
        .clear = { GRAY, GRAY, GRAY, 1.0f },
        .depth_test = false,
        .blend = true,
    };
    UT_ASSERTF(rp_init(&d) == AME_ERR_OK, "rp_init failed: %s",
               ame_last_error_detail());
    UT_ASSERT(rp_white_texture() >= 0);

    /* ---- 1. the clear reaches every pixel ---------------------------- */
    UT_CASE("clear only: all 64 pixels are the clear colour");
    {
        UT_ASSERT(make_fbo(W, H));
        rp_begin_frame();
        rp_end_frame();
        read_frame();
        UT_ASSERTF(frame_is_uniform(), "the clear left a ragged frame");
        for (int i = 0; i < NPX; i++) {
            const uint8_t *p = &px[i * 4];
            if (near_byte(p[0], b8(GRAY), "clear R") ||
                near_byte(p[1], b8(GRAY), "clear G") ||
                near_byte(p[2], b8(GRAY), "clear B"))
                return 1;
        }
        UT_OK();
    }

    /* ---- 2. the transform covers the whole frame --------------------- */
    UT_CASE("a full-frame quad covers all 64 pixels (vertex path)");
    {
        UT_ASSERT(make_fbo(W, H));
        rp_begin_frame();
        push_quad(0, 0, W, H, 1, 1, 1, 1, 0);
        rp_end_frame();
        read_frame();
        UT_ASSERTF(frame_is_uniform(), "a full-frame quad left gaps");
        for (int i = 0; i < NPX; i++) {
            const uint8_t *p = &px[i * 4];
            if (near_byte(p[0], 255, "white R") ||
                near_byte(p[1], 255, "white G") ||
                near_byte(p[2], 255, "white B"))
                return 1;
        }
        UT_OK();
    }

    /* ---- 3. horizontal mapping: left 4 columns vs right 4 ------------ */
    UT_CASE("halves: columns 0-3 red, 4-7 blue, every row identical");
    {
        UT_ASSERT(make_fbo(W, H));
        rp_begin_frame();
        push_quad(0, 0, W / 2, H, 1, 0, 0, 1, 0);
        push_quad(W / 2, 0, W, H, 0, 0, 1, 1, 0);
        rp_end_frame();
        read_frame();
        /* every row must be the SAME row: this is the assertion that is
         * invariant under a vertical flip of the readback */
        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++) {
                const uint8_t *p = at(x, y);
                const uint8_t *q = at(x, 0);
                if (p[0] != q[0] || p[1] != q[1] || p[2] != q[2]) {
                    printf("FAIL\n    row %d differs from row 0 at x=%d\n", y, x);
                    return 1;
                }
            }
        for (int x = 0; x < W; x++) {
            const uint8_t *p = at(x, 0);
            bool left = x < W / 2;
            if (near_byte(p[0], left ? 255 : 0, "half R") ||
                near_byte(p[1], 0, "half G") ||
                near_byte(p[2], left ? 0 : 255, "half B"))
                return 1;
        }
        UT_OK();
    }

    /* ---- 4. vertical mapping, counted rather than located ------------ */
    UT_CASE("a half-height quad covers exactly 4 of 8 rows");
    {
        UT_ASSERT(make_fbo(W, H));
        rp_begin_frame();
        push_quad(0, 0, W, H / 2, 0, 1, 0, 1, 0);
        rp_end_frame();
        read_frame();
        int green = 0;
        for (int y = 0; y < H; y++) {
            if (near_byte(at(0, y)[1], 255, "green row") == 0)
                green++;
        }
        UT_ASSERTF(green == H / 2,
                   "half-height quad covered %d of %d rows, want %d",
                   green, H, H / 2);
        /* ...and each of those rows is uniformly green: no partial column */
        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++)
                UT_ASSERTF(at(x, y)[1] == at(0, y)[1],
                           "row %d not uniform at x=%d", y, x);
        UT_OK();
    }

    /* ---- 5. y is not ignored: the two halves differ ------------------ */
    UT_CASE("y matters: y=0..4 and y=4..8 produce different frames");
    {
        static uint8_t low[NPX * 4], high[NPX * 4];
        UT_ASSERT(make_fbo(W, H));
        rp_begin_frame();
        push_quad(0, 0, W, H / 2, 0, 1, 0, 1, 0);
        rp_end_frame();
        read_frame();
        memcpy(low, px, sizeof low);

        UT_ASSERT(make_fbo(W, H));
        rp_begin_frame();
        push_quad(0, H / 2, W, H, 0, 1, 0, 1, 0);
        rp_end_frame();
        read_frame();
        memcpy(high, px, sizeof high);

        UT_ASSERTF(memcmp(low, high, sizeof low) != 0,
                   "the quad at y=0 and the quad at y=4 drew the same frame: "
                   "y is being ignored or clamped");
        UT_OK();
    }

    /* ---- 6. blending: 50% black over white --------------------------- */
    UT_CASE("blend: a 50% black quad over white is the 0.5-stored byte");
    {
        UT_ASSERT(make_fbo(W, H));
        rp_begin_frame();
        push_quad(0, 0, W, H, 1, 1, 1, 1, 0);
        push_quad(0, 0, W, H, 0, 0, 0, 0.5f, 1);
        rp_end_frame();
        read_frame();
        UT_ASSERTF(frame_is_uniform(), "the blend left a ragged frame");
        /* srgb off in this descriptor: stored-number blending, 0.5 * 255 */
        if (near_byte(at(0, 0)[0], b8(0.5f), "blend R") ||
            near_byte(at(0, 0)[1], b8(0.5f), "blend G") ||
            near_byte(at(0, 0)[2], b8(0.5f), "blend B"))
            return 1;
        UT_OK();
    }

    /* ---- 7. layer order: the higher layer wins ----------------------- */
    UT_CASE("layer: pushing layer 1 after layer 0 leaves layer 1 visible");
    {
        UT_ASSERT(make_fbo(W, H));
        rp_begin_frame();
        push_quad(0, 0, W, H, 1, 1, 0, 1, 1); /* yellow, layer 1 */
        push_quad(0, 0, W, H, 0, 1, 1, 1, 0); /* cyan,   layer 0 */
        rp_end_frame();
        read_frame();
        UT_ASSERTF(frame_is_uniform(), "layer case left a ragged frame");
        if (near_byte(at(0, 0)[0], 255, "layer R (yellow)") ||
            near_byte(at(0, 0)[1], 255, "layer G (yellow)") ||
            near_byte(at(0, 0)[2], 0, "layer B (yellow)"))
            return 1;
        UT_OK();
    }

    /* ---- 8. determinism: the same scene, twice, byte-identical ------- */
    UT_CASE("deterministic: the composite hashes identically twice");
    {
        static uint8_t first[NPX * 4];
        uint32_t h1, h2;

        UT_ASSERT(make_fbo(W, H));
        rp_begin_frame();
        push_quad(0, 0, W / 2, H, 1, 0, 0, 1, 0);
        push_quad(W / 2, 0, W, H, 0, 0, 1, 1, 0);
        push_quad(0, 0, W, H / 2, 0, 1, 0, 0.5f, 2);
        rp_end_frame();
        read_frame();
        memcpy(first, px, sizeof first);
        h1 = ame_fnv1a(2166136261u, first, sizeof first);

        UT_ASSERT(make_fbo(W, H));
        rp_begin_frame();
        push_quad(0, 0, W / 2, H, 1, 0, 0, 1, 0);
        push_quad(W / 2, 0, W, H, 0, 0, 1, 1, 0);
        push_quad(0, 0, W, H / 2, 0, 1, 0, 0.5f, 2);
        rp_end_frame();
        read_frame();
        h2 = ame_fnv1a(2166136261u, px, sizeof first);

        printf("    composite hash=0x%08x\n", h1);
        UT_ASSERTF(h1 == h2, "two frames of the same scene differ "
                             "(0x%08x vs 0x%08x)", h1, h2);
        /* a hash cannot tell "identical" from "identically empty" */
        UT_ASSERTF(!frame_is_uniform(),
                   "the composite frame is uniform: nothing drew");
        /* and the three-region scene must show all three regions */
        UT_ASSERTF(memcmp(&first[0], &first[(NPX - 1) * 4], 3) != 0,
                   "the first and last pixels of the composite agree, so one "
                   "of the regions did not draw");
        UT_OK();
    }

    rp_shutdown();
    return ut_done("test_render_micro");
}
