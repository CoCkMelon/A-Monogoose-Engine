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
 * AND WHAT THE FIRST VERSION GOT WRONG, because it is the interesting part:
 * it pushed world-space quads whose edges sat exactly on the frame boundary,
 * and CI failed the full-frame case with gaps at the edges. Two assumptions
 * were doing the work and neither was the engine's to promise - where the ortho
 * camera maps the world, and which pixel owns a boundary edge. Every rect here
 * is now pushed in SCREEN space and outset past the frame, so both questions
 * disappear and what is left is only what the suite is about.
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

#define OUT 1.0f /* the frame-edge outset, see rect() */

/* A screen-space rect (px_y_down, top-left origin) - the same push the HUD
 * uses, converted through the camera exactly once, in the engine.
 *
 * WHY SCREEN SPACE AND NOT rp_push_quad: rp_push_quad takes world-space
 * corners, and a world-space rect that "looks like the whole frame" depends on
 * which way the ortho camera maps the world into the window - an assumption
 * this suite has no business making and no way to check on a driver-less
 * machine. It made exactly that assumption in the first version, and the
 * full-frame case failed on CI with gaps at the edges.
 *
 * WHY THE OUTSET: x=-1,w=W+2 puts the rect's edges outside the frame instead of
 * exactly on its boundary pixels. Where a quad's edge lands precisely on a
 * pixel boundary, which pixel gets it is the rasteriser's FILL RULE - not
 * something the engine promises. Every case here is about where the engine puts
 * geometry, so the geometry is placed where the answer does not depend on that
 * convention. */
static void rect(float x, float y, float w, float h,
                 float r, float g, float b, float a, int layer)
{
    rp_push_sprite_screen(&(ame_rp_sprite){
        .tex = rp_white_texture(),
        .x = x, .y = y, .w = w, .h = h,
        .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
        .tint = { r, g, b, a }, .layer = layer });
}

/* the whole frame, edges outside it */
static void rect_frame(float r, float g, float b, float a, int layer)
{
    rect(-OUT, -OUT, W + 2 * OUT, H + 2 * OUT, r, g, b, a, layer);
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
        /* A SKIP HERE IS A FALSE GREEN, and this suite is the one place it
         * matters most: it exists to be the GL coverage a run keeps when it
         * drops the `gl` class, so a run that cannot create a context has
         * covered NO engine-to-driver path at all - and an uninit-read sweep
         * that reports it as success is vacuous, which is the failure mode the
         * audio_backend skip note in this repo already calls out.
         *
         * Configure-time gating means we only get here when EGL headers and
         * library were present, so this is a machine with EGL but no surfaceless
         * display - rare, and a failure rather than a shrug.
         *
         * The opt-out is deliberate and spelled out: a developer box with no
         * software rasteriser should not be unable to run `ctest`, but accepting
         * zero coverage in CI has to be something someone typed. */
        if (getenv("AME_ALLOW_NO_EGL")) {
            printf("SKIP: no surfaceless EGL display (AME_ALLOW_NO_EGL=1)\n");
            return 0;
        }
        printf("FAIL: no surfaceless EGL display, so this suite asserted "
               "nothing - set AME_ALLOW_NO_EGL=1 to accept that on a machine "
               "with no software rasteriser\n");
        fflush(stdout);
        return 1;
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
        rect_frame(1, 1, 1, 1, 0);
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
        rect(-OUT, -OUT, W / 2 + OUT, H + 2 * OUT, 1, 0, 0, 1, 0);
        rect(W / 2, -OUT, W / 2 + OUT, H + 2 * OUT, 0, 0, 1, 1, 0);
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
        rect(-OUT, -OUT, W + 2 * OUT, H / 2 + OUT, 0, 1, 0, 1, 0);
        rp_end_frame();
        read_frame();
        int green = 0;
        for (int y = 0; y < H; y++) {
            /* COUNT SILENTLY. near_byte() prints "FAIL ... got 64, want 255"
             * whenever its predicate is false, and for the four clear-gray rows
             * false is the CORRECT answer - so calling it here made a green run
             * print four FAIL lines directly above "all 90 checks passed", exit
             * 0. The assertion was always right; the log was lying. A threshold
             * that also complains when it is not met is not a predicate, and
             * this suite exists to be trusted under valgrind where a stray FAIL
             * is the only thing anyone reads.
             *
             * Same tolerance as near_byte (one LSB for the byte store, one for
             * driver rounding); only the printing is gone. */
            if (abs((int)at(0, y)[1] - 255) <= 2)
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
        rect(-OUT, -OUT, W + 2 * OUT, H / 2 + OUT, 0, 1, 0, 1, 0);
        rp_end_frame();
        read_frame();
        memcpy(low, px, sizeof low);

        UT_ASSERT(make_fbo(W, H));
        rp_begin_frame();
        rect(-OUT, H / 2, W + 2 * OUT, H / 2 + OUT, 0, 1, 0, 1, 0);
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
        rect_frame(1, 1, 1, 1, 0);
        rect_frame(0, 0, 0, 0.5f, 1);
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
        rect_frame(1, 1, 0, 1, 1); /* yellow, layer 1 */
        rect_frame(0, 1, 1, 1, 0); /* cyan,   layer 0 */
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
        rect(-OUT, -OUT, W / 2 + OUT, H + 2 * OUT, 1, 0, 0, 1, 0);
        rect(W / 2, -OUT, W / 2 + OUT, H + 2 * OUT, 0, 0, 1, 1, 0);
        rect(-OUT, -OUT, W + 2 * OUT, H / 2 + OUT, 0, 1, 0, 0.5f, 2);
        rp_end_frame();
        read_frame();
        memcpy(first, px, sizeof first);
        h1 = ame_fnv1a(2166136261u, first, sizeof first);

        UT_ASSERT(make_fbo(W, H));
        rp_begin_frame();
        rect(-OUT, -OUT, W / 2 + OUT, H + 2 * OUT, 1, 0, 0, 1, 0);
        rect(W / 2, -OUT, W / 2 + OUT, H + 2 * OUT, 0, 0, 1, 1, 0);
        rect(-OUT, -OUT, W + 2 * OUT, H / 2 + OUT, 0, 1, 0, 0.5f, 2);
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
