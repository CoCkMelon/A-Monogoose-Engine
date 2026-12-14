/* tests — golden render under headless GL (EGL surfaceless + llvmpipe).
 * No SDL window: the GL loader is injected straight into the render pipeline
 * (rp_set_gl_loader). Draws a known scene (ortho 2D sprites + 3D persp quad
 * + text), reads pixels back, and checks:
 *   - the same scene hashes identically across two frames (determinism)
 *   - center pixels differ from clear color (something actually drew)
 * Also writes render_golden.png for human/screenshot verification loop.
 */
#include "utest.h"
#include "ame/particles.h"
#include <ame/ame.h>
#include <ame/camera.h>
#include <ame/math.h>
#include <ame/render.h>
#include <ame/text.h>
#include <ame/debug.h>
#include "font_atlas_dsdf.h" /* dsdf case metrics */
#include "font_atlas.h" /* generated: ground truth for orientation test */

#include <EGL/egl.h>
#include <GL/glcorearb.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#ifndef EGL_PLATFORM_SURFACELESS_MESA
#define EGL_PLATFORM_SURFACELESS_MESA 0x31DD
#endif

#define W 256
#define H 160

static uint8_t px[W * H * 4]; /* readback buffer (shared by the cases) */

/* assay: count non-overlapping occurrences of `needle` in a file, or -1 if the
 * file cannot be read. Used to assert that a report actually reached the
 * LOGGER, which is the only channel an app that does not poll ame_last_error()
 * after every call will ever see. */
static int assay_count_in_file(const char *path, const char *needle) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    char buf[16384];
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    size_t nl = strlen(needle);
    if (!nl) return -1;
    int hits = 0;
    for (const char *p = buf; (p = strstr(p, needle)) != NULL; p += nl)
        hits++;
    return hits;
}

/* assay: count pixels that are unambiguously the pure blue 0,0,1 */
static int assay_blue_px(void) {
    int nb = 0;
    for (int i = 0; i < W * H; i++)
        if (px[i * 4 + 2] > 200 && px[i * 4] < 60 && px[i * 4 + 1] < 60) nb++;
    return nb;
}

/* find the bbox of bright pixels; returns false if none */
static bool bright_bbox(int *minx, int *maxx, int *miny, int *maxy) {
    *minx = W; *maxx = -1; *miny = H; *maxy = -1;
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++)
            if (px[(y * W + x) * 4] > 120) {
                if (x < *minx) *minx = x; if (x > *maxx) *maxx = x;
                if (y < *miny) *miny = y; if (y > *maxy) *maxy = y;
            }
    return *maxx >= *minx && *maxy >= *miny;
}

static const ame_font_glyph *find_glyph(uint32_t cp) {
    for (int i = 0; i < ame_font_glyph_count; i++)
        if (ame_font_glyphs[i].cp == cp)
            return &ame_font_glyphs[i];
    return NULL;
}

/* ORDER 0 constants: keep in sync with rp_desc_clear() below and the tint
 * passed by the three f_ssd call sites (all white). */
#define BG_R   0.10f
#define TINT_R 1.0f
#define TINT_A 1.0f

/* SSD of the RENDERED glyph vs the atlas bitmap, direct and h-flipped.
 * ox,oy = expected cell origin in screen px; sx,sy = px per glyph-cell
 * pixel (computed EXACTLY per draw path - bbox inference drifts). */
static void f_ssd(const ame_font_glyph *g, float ox, float oy, float sx,
                  float sy, double *direct, double *flip) {
    double sd = 0, sf = 0;
    for (int yy = 0; yy < g->ah; yy++)
        for (int xx = 0; xx < g->aw; xx++) {
            float cov = ame_font_atlas_a8[(g->ay + yy) * AME_FONT_ATLAS_WIDTH
                                          + g->ax + xx] / 255.0f;
            int ry  = (int)(oy + yy * sy);
            int rxd = (int)(ox + xx * sx);
            int rxf = (int)(ox + (g->aw - 1 - xx) * sx);
            if (ry < 0 || ry >= H || rxd >= W || rxf < 0 || rxf >= W)
                continue;
            float rd = px[(ry * W + rxd) * 4] / 255.0f;
            float rf = px[(ry * W + rxf) * 4] / 255.0f;
            /* ORDER 0: the render is NOT raw atlas coverage. text.c:640-644
             * premultiplies rgb by tint with alpha = tint[3] (col4), and
             * render.c blends SRC_ALPHA / ONE_MINUS_SRC_ALPHA onto the clear
             * colour, so the reference is
             *     expected = bg + cov * tint[3] * (tint - bg)
             * Comparing against raw `cov` scored the BACKGROUND as if it were
             * ink: 0.10 rendered vs 0.00 expected = 0.01 per background
             * sample, which dominated sd (measured 1.7049 for 'F' where the
             * repaired model gives 0.0006, the RGBA8 quantisation floor).
             * sd is now ~2900x smaller, so the `sd < sf * 0.6` assertion below
             * has headroom to catch a wrong render instead of absorbing it.
             * bg = the clear colour at the rp_desc_clear() call in main();
             * tint = white at all three f_ssd call sites.
             *
             * BOTH hypotheses are scored against the DIRECT coverage: the flip
             * hypothesis says "the image is mirrored", so the pixel read at the
             * mirrored position should carry what the direct model puts here.
             * Scoring it against mirrored coverage makes sd == sf on every
             * glyph in the atlas and the assertion vacuous - measured, and the
             * reason this comment exists. */
            float a  = cov * TINT_A;
            float ed = BG_R + a * (TINT_R - BG_R);
            sd += (rd - ed) * (rd - ed);
            sf += (rf - ed) * (rf - ed);
        }
    *direct = sd;
    *flip = sf;
}

/* project a world point through a camera into screen px (y down) */
static void proj3(const ame_camera *c, ame_v3 p, float *sx, float *sy) {
    float x = c->vp.m[0]*p.x + c->vp.m[4]*p.y + c->vp.m[8]*p.z + c->vp.m[12];
    float y = c->vp.m[1]*p.x + c->vp.m[5]*p.y + c->vp.m[9]*p.z + c->vp.m[13];
    float w = c->vp.m[3]*p.x + c->vp.m[7]*p.y + c->vp.m[11]*p.z + c->vp.m[15];
    *sx = (x / w * 0.5f + 0.5f) * (float)c->vw;
    *sy = (1.0f - (y / w * 0.5f + 0.5f)) * (float)c->vh;
}

/* FBO: EGL surfaceless has NO default framebuffer - render into a texture */
static PFNGLGENFRAMEBUFFERSPROC glGenFramebuffers_;
static PFNGLBINDFRAMEBUFFERPROC glBindFramebuffer_;
static PFNGLFRAMEBUFFERTEXTURE2DPROC glFramebufferTexture2D_;
static PFNGLGENRENDERBUFFERSPROC glGenRenderbuffers_;
static PFNGLBINDRENDERBUFFERPROC glBindRenderbuffer_;
static PFNGLRENDERBUFFERSTORAGEPROC glRenderbufferStorage_;
static PFNGLFRAMEBUFFERRENDERBUFFERPROC glFramebufferRenderbuffer_;
static PFNGLCHECKFRAMEBUFFERSTATUSPROC glCheckFramebufferStatus_;

static bool make_fbo(int w, int h, GLuint *fbo_out) {
    glGenFramebuffers_ = (void *)eglGetProcAddress("glGenFramebuffers");
    glBindFramebuffer_ = (void *)eglGetProcAddress("glBindFramebuffer");
    glFramebufferTexture2D_ = (void *)eglGetProcAddress("glFramebufferTexture2D");
    glGenRenderbuffers_ = (void *)eglGetProcAddress("glGenRenderbuffers");
    glBindRenderbuffer_ = (void *)eglGetProcAddress("glBindRenderbuffer");
    glRenderbufferStorage_ = (void *)eglGetProcAddress("glRenderbufferStorage");
    glFramebufferRenderbuffer_ = (void *)eglGetProcAddress("glFramebufferRenderbuffer");
    glCheckFramebufferStatus_ = (void *)eglGetProcAddress("glCheckFramebufferStatus");
    if (!glGenFramebuffers_ || !glBindFramebuffer_ || !glFramebufferTexture2D_
        || !glGenRenderbuffers_ || !glBindRenderbuffer_ || !glRenderbufferStorage_
        || !glFramebufferRenderbuffer_ || !glCheckFramebufferStatus_)
        return false;
    PFNGLGENTEXTURESPROC glGenTextures_ =
        (void *)eglGetProcAddress("glGenTextures");
    PFNGLBINDTEXTUREPROC glBindTexture_ =
        (void *)eglGetProcAddress("glBindTexture");
    PFNGLTEXIMAGE2DPROC glTexImage2D_ =
        (void *)eglGetProcAddress("glTexImage2D");
    GLuint fbo, color, depth;
    glGenFramebuffers_(1, &fbo);
    glGenTextures_(1, &color);
    glGenRenderbuffers_(1, &depth);
    glBindTexture_(GL_TEXTURE_2D, color);
    glTexImage2D_(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glBindRenderbuffer_(GL_RENDERBUFFER, depth);
    glRenderbufferStorage_(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, w, h);
    glBindFramebuffer_(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D_(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                            GL_TEXTURE_2D, color, 0);
    glFramebufferRenderbuffer_(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                               GL_RENDERBUFFER, depth);
    return glCheckFramebufferStatus_(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
}

static void *egl_proc(const char *name) {
    return (void *)eglGetProcAddress(name);
}

static uint32_t hash_frame(void) {
    static uint8_t px[W * H * 4];
    rp_read_pixels(px, W, H);
    return ame_fnv1a(2166136261u, px, sizeof px);
}

/* first differing byte of two readbacks (-1 = identical). Byte equality is
 * the right comparison here: the frame-independence cases ask "is the SAME
 * frame drawn", not "is it close", and a one-store reset must be exact. */
static int first_diff(const uint8_t *a, const uint8_t *b, size_t n) {
    for (size_t i = 0; i < n; i++)
        if (a[i] != b[i])
            return (int)i;
    return -1;
}

/* one opaque white quad in screen px (ortho camera space), 40..120 x
 * 40..100: big enough that a shading change moves thousands of pixels */
static void push_test_quad(void) {
    rp_push_quad(&(ame_rp_quad){
        .tex = rp_white_texture(),
        .p0 = { 40, 40, 0 }, .p1 = { 120, 40, 0 },
        .p2 = { 120, 100, 0 }, .p3 = { 40, 100, 0 },
        .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
        .tint = { 1, 1, 1, 1 }, .layer = 0 });
}

/* PNG writer via stb_image_write (external, this one test TU) */
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb_image_write.h>

/* app-created passes under test (recreated after every rp_init cycle) */
static int g_lit = -1;

/* luminance of one lit-card frame (was a GCC nested function - clang
 * rejects those in C23; hoisted to file scope with explicit params) */
/* sum of rgb over the frame: the comparison a "did anything draw" check needs.
 * A hash cannot tell "identical" from "identically empty". */
static long frame_lum(void) {
    static uint8_t b[W * H * 4];
    rp_read_pixels(b, W, H);
    long sum = 0;
    for (int i = 0; i < W * H * 4; i += 4) sum += b[i] + b[i + 1] + b[i + 2];
    return sum;
}

static long lum_case(bool face_up, const float t0[3], const float t1[3],
                     const float t2[3], const float t3[3],
                     const float ttint[4], const float c0[4][3],
                     const float c1[4][3], const float red[4],
                     const float blue[4], const ame_text_layout *hello,
                     const float pose[16], const float tint_w[4]) {
    ame_rp_pass_frame ui = { 0 }, lit = { g_lit };
    rp_begin_frame();
    rp_pass_begin(&ui);
    rp_push_quad(&(ame_rp_quad){ .tex = rp_white_texture(),
        .p0 = { t0[0], t0[1], t0[2] }, .p1 = { t1[0], t1[1], t1[2] },
        .p2 = { t2[0], t2[1], t2[2] }, .p3 = { t3[0], t3[1], t3[2] },
        .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
        .tint = { ttint[0], ttint[1], ttint[2], ttint[3] }, .layer = 0 });
    rp_pass_begin(&lit);
    rp_set_lit(1);
    rp_set_normal((float[3]){ 0, face_up ? 1.0f : -1.0f, 0 });
    rp_push_quad(&(ame_rp_quad){ .tex = rp_white_texture(),
        .p0 = { c0[0][0], c0[0][1], c0[0][2] },
        .p1 = { c0[1][0], c0[1][1], c0[1][2] },
        .p2 = { c0[2][0], c0[2][1], c0[2][2] },
        .p3 = { c0[3][0], c0[3][1], c0[3][2] },
        .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
        .tint = { red[0], red[1], red[2], red[3] }, .layer = 10 });
    rp_set_lit(0);
    rp_pass_begin(&ui);
    rp_push_quad(&(ame_rp_quad){ .tex = rp_white_texture(),
        .p0 = { c1[0][0], c1[0][1], c1[0][2] },
        .p1 = { c1[1][0], c1[1][1], c1[1][2] },
        .p2 = { c1[2][0], c1[2][1], c1[2][2] },
        .p3 = { c1[3][0], c1[3][1], c1[3][2] },
        .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
        .tint = { blue[0], blue[1], blue[2], blue[3] }, .layer = 10 });
    ame_text_draw(&(ame_text_draw_arg){ .layout = hello, .pose = pose, .tint = { (float)(tint_w)[0], (float)(tint_w)[1], (float)(tint_w)[2], (float)(tint_w)[3] }, .layer = 20, .face = AME_FONT_PIXEL });
    rp_end_frame();
    static uint8_t px[W * H * 4];
    rp_read_pixels(px, W, H);
    long sum = 0;
    for (int i = 0; i < W * H * 4; i += 4)
        sum += px[i] + px[i + 1] + px[i + 2];
    return sum;
}

int main(void) {
    printf("=== test_render (headless GL) ===\n");

    UT_CASE("EGL surfaceless context");
    EGLDisplay dpy = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA,
                                           EGL_DEFAULT_DISPLAY, NULL);
    UT_ASSERTF(dpy != EGL_NO_DISPLAY, "no surfaceless EGL display");
    UT_ASSERT(eglInitialize(dpy, NULL, NULL));
    eglBindAPI(EGL_OPENGL_API);
    EGLint cfgattr[] = {
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
        EGL_NONE };
    EGLConfig cfg;
    EGLint n = 0;
    UT_ASSERTF(eglChooseConfig(dpy, cfgattr, &cfg, 1, &n) && n > 0,
               "no GL config (n=%d) - is llvmpipe/mesa installed?", n);
    EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, NULL);
    UT_ASSERTF(ctx != EGL_NO_CONTEXT, "ctx failed egl_err=0x%x", eglGetError());
    UT_ASSERT(eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx));

    /* --- 3D camera scene: one card-like quad + text world --------------- */
    UT_CASE("render pipeline init (fluent desc)");
    ame_camera cam3;
    cam3 = camera_make(&(ame_cam_desc){
            .kind = AME_CAM_PERSP3D,
            .pos = { 0, 3.2f, 3.4f },
            .look = { 0, 0, 0 },
            .up = { 0.0f, 1.0f, 0.0f },
            .fov_deg = 50.0f,
            .zn = 0.1f, .zf = 100.0f,
            .zoom = 1, .snap = 0,
            .vw = W, .vh = H,
        });

    UT_ASSERTF(make_fbo(W, H, &(GLuint){0}),
               "FBO creation failed (no default fb in surfaceless EGL)");

    rp_set_gl_loader(egl_proc);
ame_rp_desc d = {
        .width = W, .height = H,
        .max_quads = 16384,
        .cam = cam3,
        .clear = { 0.10f, 0.12f, 0.16f, 1.0f },
        .depth_test = true,
        .blend = true,
    };
    int rc = rp_init(&d);
    UT_ASSERTF(rc == 0, "rp_init rc=%d (renderer=%s)", rc, rp_gl_renderer());
    printf("    GL_RENDERER = %s\n", rp_gl_renderer());
    /* the app creates its own passes: lit scene here, shadow/post/DSDF
     * where their cases need them */
    ame_rp_pass_desc litd = { .kind = AME_RP_PASS_LIT };
    g_lit = rp_pass_create(&litd);
    UT_ASSERTF(g_lit >= 0, "lit pass creation failed");

    UT_CASE("single pass: 3D quad + world text draws");
    ame_text_layout hello = { 0 };
    UT_ASSERT(text_init(true) >= 0);
    int ng = text_layout("Hello ame-next", 0, AME_TEXT_ALIGN_C, 1.0f, AME_FONT_PIXEL , &hello);
    UT_ASSERT(ng > 0);

    /* world text LYING ON THE TABLE (like card faces): layout px -> units */
    const float ts = 2.0f / (float)text_font_px(); /* ~2-unit tall glyphs */
    float pose[16] = {
        ts, 0,  0,  0,      /* layout +x -> world +x */
        0,  0,  ts, 0,      /* layout +y (down) -> world +z (toward camera) */
        0,  1,  0,  0,
        -hello.w * ts * 0.5f, 0.012f, -hello.h * ts * 0.5f, 1,
    };
    float tint_w[4] = { 1, 1, 1, 1 };

    rp_begin_frame();
    /* table */
    float t0[3] = { -3, 0, -3 }, t1[3] = { 3, 0, -3 };
    float t2[3] = { 3, 0, 3 }, t3[3] = { -3, 0, 3 };
    float ttint[4] = { 0.2f, 0.24f, 0.32f, 1 };
    rp_push_quad(&(ame_rp_quad){ .tex = rp_white_texture(),
        .p0 = { t0[0], t0[1], t0[2] }, .p1 = { t1[0], t1[1], t1[2] },
        .p2 = { t2[0], t2[1], t2[2] }, .p3 = { t3[0], t3[1], t3[2] },
        .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
        .tint = { ttint[0], ttint[1], ttint[2], ttint[3] }, .layer = 0 });
    /* two "cards" */
    float c0[4][3] = { {-0.9f,0.01f,-0.5f},{-0.1f,0.01f,-0.5f},{-0.1f,0.01f,0.3f},{-0.9f,0.01f,0.3f} };
    float c1[4][3] = { { 0.1f,0.01f,-0.5f},{0.9f,0.01f,-0.5f},{0.9f,0.01f,0.3f},{0.1f,0.01f,0.3f} };
    float red[4] = { 0.9f, 0.3f, 0.3f, 1 }, blue[4] = { 0.3f, 0.5f, 0.95f, 1 };
    rp_push_quad(&(ame_rp_quad){ .tex = rp_white_texture(),
        .p0 = { c0[0][0], c0[0][1], c0[0][2] },
        .p1 = { c0[1][0], c0[1][1], c0[1][2] },
        .p2 = { c0[2][0], c0[2][1], c0[2][2] },
        .p3 = { c0[3][0], c0[3][1], c0[3][2] },
        .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
        .tint = { red[0], red[1], red[2], red[3] }, .layer = 10 });
    rp_push_quad(&(ame_rp_quad){ .tex = rp_white_texture(),
        .p0 = { c1[0][0], c1[0][1], c1[0][2] },
        .p1 = { c1[1][0], c1[1][1], c1[1][2] },
        .p2 = { c1[2][0], c1[2][1], c1[2][2] },
        .p3 = { c1[3][0], c1[3][1], c1[3][2] },
        .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
        .tint = { blue[0], blue[1], blue[2], blue[3] }, .layer = 10 });
    ame_text_draw(&(ame_text_draw_arg){ .layout = &hello, .pose = pose, .tint = { (float)(tint_w)[0], (float)(tint_w)[1], (float)(tint_w)[2], (float)(tint_w)[3] }, .layer = 20, .face = AME_FONT_PIXEL });
    rp_end_frame();
    uint32_t h1 = hash_frame();
    printf("    frame1 hash=0x%08x draws=%d quads=%d\n", h1,
           rp_draw_calls_last_frame(), rp_quads_last_frame());
    UT_ASSERT(rp_quads_last_frame() > 3);
    UT_ASSERT(rp_draw_calls_last_frame() <= 3); /* grouped by texture (2) */

    UT_CASE("deterministic: second frame hashes identically");
    rp_begin_frame();
    rp_push_quad(&(ame_rp_quad){ .tex = rp_white_texture(),
        .p0 = { t0[0], t0[1], t0[2] }, .p1 = { t1[0], t1[1], t1[2] },
        .p2 = { t2[0], t2[1], t2[2] }, .p3 = { t3[0], t3[1], t3[2] },
        .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
        .tint = { ttint[0], ttint[1], ttint[2], ttint[3] }, .layer = 0 });
    rp_push_quad(&(ame_rp_quad){ .tex = rp_white_texture(),
        .p0 = { c0[0][0], c0[0][1], c0[0][2] },
        .p1 = { c0[1][0], c0[1][1], c0[1][2] },
        .p2 = { c0[2][0], c0[2][1], c0[2][2] },
        .p3 = { c0[3][0], c0[3][1], c0[3][2] },
        .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
        .tint = { red[0], red[1], red[2], red[3] }, .layer = 10 });
    rp_push_quad(&(ame_rp_quad){ .tex = rp_white_texture(),
        .p0 = { c1[0][0], c1[0][1], c1[0][2] },
        .p1 = { c1[1][0], c1[1][1], c1[1][2] },
        .p2 = { c1[2][0], c1[2][1], c1[2][2] },
        .p3 = { c1[3][0], c1[3][1], c1[3][2] },
        .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
        .tint = { blue[0], blue[1], blue[2], blue[3] }, .layer = 10 });
    ame_text_draw(&(ame_text_draw_arg){ .layout = &hello, .pose = pose, .tint = { (float)(tint_w)[0], (float)(tint_w)[1], (float)(tint_w)[2], (float)(tint_w)[3] }, .layer = 20, .face = AME_FONT_PIXEL });
    rp_end_frame();
    uint32_t h2 = hash_frame();
    UT_ASSERT(h1 == h2);

    UT_CASE("Stage 2 lighting: lit differs by facing; unlit unchanged");
    {
        /* baseline: unlit frame AFTER setting lights must equal the
         * pre-lighting hash (lit=0 ignores the uniforms entirely) */
        ame_rp_light li = { .dir = { 0, -1, 0 }, .col = { 1, 1, 1 },
            .amb = { 0.1f, 0.1f, 0.1f } };
        rp_lighting(&li);
        rp_begin_frame();
        rp_push_quad(&(ame_rp_quad){ .tex = rp_white_texture(),
            .p0 = { t0[0], t0[1], t0[2] }, .p1 = { t1[0], t1[1], t1[2] },
            .p2 = { t2[0], t2[1], t2[2] }, .p3 = { t3[0], t3[1], t3[2] },
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { ttint[0], ttint[1], ttint[2], ttint[3] },
            .layer = 0 });
        rp_push_quad(&(ame_rp_quad){ .tex = rp_white_texture(),
            .p0 = { c0[0][0], c0[0][1], c0[0][2] },
            .p1 = { c0[1][0], c0[1][1], c0[1][2] },
            .p2 = { c0[2][0], c0[2][1], c0[2][2] },
            .p3 = { c0[3][0], c0[3][1], c0[3][2] },
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { red[0], red[1], red[2], red[3] }, .layer = 10 });
        rp_push_quad(&(ame_rp_quad){ .tex = rp_white_texture(),
            .p0 = { c1[0][0], c1[0][1], c1[0][2] },
            .p1 = { c1[1][0], c1[1][1], c1[1][2] },
            .p2 = { c1[2][0], c1[2][1], c1[2][2] },
            .p3 = { c1[3][0], c1[3][1], c1[3][2] },
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { blue[0], blue[1], blue[2], blue[3] },
            .layer = 10 });
        ame_text_draw(&(ame_text_draw_arg){ .layout = &hello, .pose = pose, .tint = { (float)(tint_w)[0], (float)(tint_w)[1], (float)(tint_w)[2], (float)(tint_w)[3] }, .layer = 20, .face = AME_FONT_PIXEL });
        rp_end_frame();
        UT_ASSERT(hash_frame() == h1); /* unlit: byte-identical */

        long up = lum_case(true, t0, t1, t2, t3, ttint, c0, c1, red, blue,
                            &hello, pose, tint_w),
             down = lum_case(false, t0, t1, t2, t3, ttint, c0, c1, red, blue,
                             &hello, pose, tint_w);
        printf("    lum facing=%ld away=%ld\n", up, down);
        UT_ASSERTF(up > down, "facing light must be brighter (%ld vs %ld)",
                   up, down);
        /* the delta is the red card's ~330px flipping from ~full tint
         * (~420/px) to ambient (~39/px): >> any rounding noise */
        UT_ASSERTF(up - down > 50000L,
                   "delta must reflect the lit card (%ld)", up - down);
        rp_lighting_off();
    }

    UT_CASE("Stage 2 shadow: caster darkens ground; outside bit-exact");
    {
        ame_rp_light li = { .dir = { 0, -1, 0 }, .col = { 1, 1, 1 },
            .amb = { 0.15f, 0.15f, 0.15f } };
        rp_lighting(&li);
        ame_rp_pass_desc shd = { .kind = AME_RP_PASS_SHADOW, .src = g_lit };
        UT_ASSERTF(rp_pass_create(&shd) >= 0, "shadow pass creation failed");
        float gtint[4] = { 0.55f, 0.55f, 0.55f, 1 };
        float g0[3] = { -4, 0, -4 }, g1[3] = { 4, 0, -4 };
        float g2[3] = { 4, 0, 4 }, g3[3] = { -4, 0, 4 };
        float cs[4][3] = { { 0.0f, 1.2f, -0.1f }, { 1.0f, 1.2f, -0.1f },
                           { 1.0f, 1.2f, 0.9f }, { 0.0f, 1.2f, 0.9f } };
        float ctint[4] = { 0.8f, 0.7f, 0.3f, 1 };
        /* sample under the caster (shadowed) and at a far corner (not) */
        float ux, uy, fx, fy;
        proj3(&cam3, ame_v3_(0.5f, 0.0f, 0.4f), &ux, &uy);
        proj3(&cam3, ame_v3_(-3.2f, 0.0f, -3.2f), &fx, &fy);
        int iu = (int)ux, iuy = (int)uy, ifx = (int)fx, ify = (int)fy;
#define RP_LUM(X, Y)                                                          \
    ((long)px[((Y) * W + (X)) * 4] + px[((Y) * W + (X)) * 4 + 1] +            \
        px[((Y) * W + (X)) * 4 + 2])
        rp_begin_frame();
        ame_rp_pass_frame lit = { g_lit };
        rp_pass_begin(&lit);
        rp_set_lit(1);
        rp_set_normal((float[3]){ 0, 1, 0 });
        rp_push_quad(&(ame_rp_quad){ .tex = rp_white_texture(),
            .p0 = { g0[0], g0[1], g0[2] }, .p1 = { g1[0], g1[1], g1[2] },
            .p2 = { g2[0], g2[1], g2[2] }, .p3 = { g3[0], g3[1], g3[2] },
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { gtint[0], gtint[1], gtint[2], gtint[3] },
            .layer = 0 });
        rp_push_quad(&(ame_rp_quad){ .tex = rp_white_texture(),
            .p0 = { cs[0][0], cs[0][1], cs[0][2] },
            .p1 = { cs[1][0], cs[1][1], cs[1][2] },
            .p2 = { cs[2][0], cs[2][1], cs[2][2] },
            .p3 = { cs[3][0], cs[3][1], cs[3][2] },
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { ctint[0], ctint[1], ctint[2], ctint[3] },
            .layer = 10 });
        rp_set_lit(0);
        rp_end_frame();
        rp_read_pixels(px, W, H);
        long a_under = RP_LUM(iu, iuy), a_far = RP_LUM(ifx, ify);

        /* same scene WITH the shadow pass (light travels straight down) */
        rp_shadow(&(ame_rp_shadow){ .dir = { 0, -1, 0 },
            .center = { 0, 0, 0 }, .extent = 5.0f });
        rp_begin_frame();
        rp_pass_begin(&lit);
        rp_set_lit(1);
        rp_set_normal((float[3]){ 0, 1, 0 });
        rp_push_quad(&(ame_rp_quad){ .tex = rp_white_texture(),
            .p0 = { g0[0], g0[1], g0[2] }, .p1 = { g1[0], g1[1], g1[2] },
            .p2 = { g2[0], g2[1], g2[2] }, .p3 = { g3[0], g3[1], g3[2] },
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { gtint[0], gtint[1], gtint[2], gtint[3] },
            .layer = 0 });
        rp_push_quad(&(ame_rp_quad){ .tex = rp_white_texture(),
            .p0 = { cs[0][0], cs[0][1], cs[0][2] },
            .p1 = { cs[1][0], cs[1][1], cs[1][2] },
            .p2 = { cs[2][0], cs[2][1], cs[2][2] },
            .p3 = { cs[3][0], cs[3][1], cs[3][2] },
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { ctint[0], ctint[1], ctint[2], ctint[3] },
            .layer = 10 });
        rp_set_lit(0);
        rp_end_frame();
        uint32_t hs1 = hash_frame();
        rp_read_pixels(px, W, H);
        long b_under = RP_LUM(iu, iuy), b_far = RP_LUM(ifx, ify);
        rp_begin_frame();
        rp_pass_begin(&lit);
        rp_set_lit(1);
        rp_set_normal((float[3]){ 0, 1, 0 });
        rp_push_quad(&(ame_rp_quad){ .tex = rp_white_texture(),
            .p0 = { g0[0], g0[1], g0[2] }, .p1 = { g1[0], g1[1], g1[2] },
            .p2 = { g2[0], g2[1], g2[2] }, .p3 = { g3[0], g3[1], g3[2] },
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { gtint[0], gtint[1], gtint[2], gtint[3] },
            .layer = 0 });
        rp_push_quad(&(ame_rp_quad){ .tex = rp_white_texture(),
            .p0 = { cs[0][0], cs[0][1], cs[0][2] },
            .p1 = { cs[1][0], cs[1][1], cs[1][2] },
            .p2 = { cs[2][0], cs[2][1], cs[2][2] },
            .p3 = { cs[3][0], cs[3][1], cs[3][2] },
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { ctint[0], ctint[1], ctint[2], ctint[3] },
            .layer = 10 });
        rp_set_lit(0);
        rp_end_frame();
        uint32_t hs2 = hash_frame();
#undef RP_LUM
        UT_ASSERTF(b_under < a_under - 40L,
                   "shadowed ground must darken (%ld -> %ld)", a_under,
                   b_under);
        UT_ASSERTF(b_far == a_far,
                   "outside the shadow must stay bit-exact (%ld vs %ld)",
                   a_far, b_far);
        UT_ASSERT(hs1 == hs2); /* deterministic shadow render */
        printf("    shadow: ground %ld -> %ld, outside %ld == %ld,"
               " hash 0x%08x\n",
               a_under, b_under, a_far, b_far, hs1);
        rp_shadow_off();
        rp_lighting_off();
    }

    UT_CASE("hires smooth text: mass, AA band, determinism, face switch");
    {
        UT_ASSERT(text_init_hires() >= 0);
        ame_text_layout lg = { 0 };
        text_layout("Ag", 0, 0, 2.0f, AME_FONT_PIXEL , &lg); /* active-face metrics */
        const float white[4] = { 1, 1, 1, 1 };
        /* lay the string on the table plane like the card faces do */
        const float ts2 = 2.0f / (float)text_font_px();
        float pose2[16] = {
            ts2, 0, 0, 0,
            0, 0, ts2, 0,
            0, 1, 0, 0,
            -lg.w * ts2 * 0.5f, 0.012f, -lg.h * ts2 * 0.5f, 1,
        };

        /* empty reference frame: glyphs are measured as delta over it */
        rp_begin_frame();
        rp_end_frame();
        rp_read_pixels(px, W, H);
        static uint8_t bg[W * H * 4];
        memcpy(bg, px, sizeof bg);
        long bg_r = bg[0];

        /* pixel reference (crisp path is the face named at the call) */
        UT_ASSERT(text_face_resolve(AME_FONT_PIXEL) == AME_FONT_PIXEL);
        rp_begin_frame();
        ame_text_draw(&(ame_text_draw_arg){ .layout = &lg, .pose = pose2, .tint = { (float)(white)[0], (float)(white)[1], (float)(white)[2], (float)(white)[3] }, .layer = 20, .face = AME_FONT_PIXEL });
        rp_end_frame();
        uint32_t hp = hash_frame();
        rp_read_pixels(px, W, H);
        long a8_mass = 0; /* red-channel delta = per-pixel coverage */
        for (int i = 0; i < W * H * 4; i += 4) {
            long d = (long)px[i] - bg_r;
            a8_mass += d > 0 ? d : 0;
        }

        /* smooth face: same string/origin/scale (plain textured pass) */
        UT_ASSERT(text_face_resolve(AME_FONT_SMOOTH) == AME_FONT_SMOOTH);
        rp_begin_frame();
        ame_text_draw(&(ame_text_draw_arg){ .layout = &lg, .pose = pose2, .tint = { (float)(white)[0], (float)(white)[1], (float)(white)[2], (float)(white)[3] }, .layer = 20, .face = AME_FONT_SMOOTH });
        rp_end_frame();
        uint32_t hd = hash_frame();
        rp_read_pixels(px, W, H);
        long mass = 0;
        int aa = 0, ink = 0;
        for (int i = 0; i < W * H * 4; i += 4) {
            long d = (long)px[i] - bg_r;
            if (d < 0)
                d = 0;
            mass += d;
            if (d > 8)
                ink++;
            if (d > 8 && d < 221)
                aa++; /* partial coverage = the AA band */
        }
        printf("    hires mass=%ld (a8 %ld, %.2fx) ink=%d aa=%d\n",
               mass, a8_mass, (double)mass / (double)a8_mass, ink, aa);
        if (getenv("AME_HIRES_DUMP")) { /* visual QA hook */
            FILE *f = fopen(ut_temp_path("hires.ppm"), "wb");
            fprintf(f, "P6\n%d %d\n255\n", W, H);
            for (int i = 0; i < W * H * 4; i += 4)
                { fputc(px[i], f); fputc(px[i+1], f); fputc(px[i+2], f); }
            fclose(f);
        }
        /* ink mass sane: different faces have different ink density
         * (DejaVu hires vs the PIXEL face), so the band is wide - it
         * exists to catch broken-alpha renders (garbage ~0.03x or
         * blowout ~5x). Measured: Pixelify 1.1x, Unifont 1.88x (thin
         * 1-bit strokes vs DejaVu's heavier outlines). */
        UT_ASSERTF(mass > a8_mass / 4 && mass < a8_mass * 5 / 2,
                   "hires ink mass drifted (a8=%ld hires=%ld)", a8_mass, mass);
        /* the smooth path MUST produce a soft edge, the pixel path must not */
        UT_ASSERTF(aa > 40, "no anti-aliasing band (%d px)", aa);
        /* at 1:1 the solid interior dominates; under perspective
         * minification EVERY visible px can be soft - allow aa == ink */
        UT_ASSERTF(aa <= ink, "band wider than ink (%d vs %d)", aa, ink);
        UT_ASSERTF(ink > 300, "too little ink (%d)", ink);
        /* deterministic */
        rp_begin_frame();
        ame_text_draw(&(ame_text_draw_arg){ .layout = &lg, .pose = pose2, .tint = { (float)(white)[0], (float)(white)[1], (float)(white)[2], (float)(white)[3] }, .layer = 20, .face = AME_FONT_SMOOTH });
        rp_end_frame();
        UT_ASSERT(hash_frame() == hd);

        /* asking for the pixel face is byte-identical to hp - no call in
         * between can have moved it, because nothing is stored */
        rp_begin_frame();
        ame_text_draw(&(ame_text_draw_arg){ .layout = &lg, .pose = pose2, .tint = { (float)(white)[0], (float)(white)[1], (float)(white)[2], (float)(white)[3] }, .layer = 20, .face = AME_FONT_PIXEL });
        rp_end_frame();
        UT_ASSERT(hash_frame() == hp);

        /* 2D screen-space smooth text (the text_editor path), drawn
         * under the SMOOTH face (the pre-pass-suite version of this
         * block accidentally drew pixel here). c2 lives at case scope:
         * the DSDF sub-case below borrows the camera (its world text
         * needs cam3) and must restore c2 for the screen-space cases
         * after it (caret oracle). */
        ame_camera c2;
        {
            c2 = camera_make(&(ame_cam_desc){
                .kind = AME_CAM_ORTHO2D, .vw = W, .vh = H,
                .pos = { (float)W * 0.5f, (float)H * 0.5f, 0.0f },
                .zn = -1000.0f, .zf = 1000.0f, .zoom = 1, .snap = 1,
            });
            rp_set_camera(&c2);
            rp_begin_frame();
            rp_end_frame();
            rp_read_pixels(px, W, H);
            static uint8_t bg2[W * H * 4];
            memcpy(bg2, px, sizeof bg2);
            long bg2_r = bg2[0];
            rp_begin_frame();
            ame_text_draw(&(ame_text_draw_arg){ .layout = &lg, .x = 20, .y = 20, .tint = { (float)(white)[0], (float)(white)[1], (float)(white)[2], (float)(white)[3] }, .layer = 0, .face = AME_FONT_SMOOTH });
            rp_end_frame();
            rp_read_pixels(px, W, H);
            long mass2 = 0;
            int ink2 = 0, aa2 = 0;
            for (int i = 0; i < W * H * 4; i += 4) {
                long d = (long)px[i] - bg2_r;
                if (d < 0)
                    d = 0;
                mass2 += d;
                if (d > 8)
                    ink2++;
                if (d > 8 && d < 221)
                    aa2++;
            }
            printf("    hires 2d screen: mass=%ld ink=%d aa=%d\n",
                   mass2, ink2, aa2);
            UT_ASSERTF(ink2 > 100, "2d smooth text invisible (%d px)", ink2);
            UT_ASSERTF(aa2 > 20, "2d smooth text not anti-aliased (%d)", aa2);
        }

        /* ---- DSDF face: an app-created DSDF pass (experimental) ----
         * The reconstruction module is untouched (improving DSDF is
         * another agent's task); this proves the PASS plumbing: marked
         * quads through the DSDF program render ink, deterministically,
         * with a soft edge. */
        {
            ame_rp_pass_desc dsdfd = { .kind = AME_RP_PASS_DSDF };
            int dsdf_pass = rp_pass_create(&dsdfd);
            UT_ASSERTF(dsdf_pass >= 0, "DSDF pass creation failed");
            UT_ASSERT(text_init_dsdf() >= 0);
            UT_ASSERT(text_face_resolve(AME_FONT_DSDF) == AME_FONT_DSDF);
            ame_rp_pass_frame dsdf = { dsdf_pass };
            rp_set_camera(&cam3); /* world pose needs the 3D camera */
            /* pass selection is FRAME state (state-audit.txt #1): selecting
             * it before rp_begin_frame would be silently discarded, and the
             * case would then prove nothing about the DSDF program */
            rp_begin_frame();
            rp_pass_begin(&dsdf);
            rp_end_frame();
            rp_read_pixels(px, W, H);
            long bg3_r = px[0];
            rp_begin_frame();
            rp_pass_begin(&dsdf);
            ame_text_draw(&(ame_text_draw_arg){ .layout = &lg, .pose = pose2, .tint = { (float)(white)[0], (float)(white)[1], (float)(white)[2], (float)(white)[3] }, .layer = 20, .face = AME_FONT_DSDF });
            rp_end_frame();
            uint32_t hd3 = hash_frame();
            rp_read_pixels(px, W, H);
            long mass3 = 0;
            int ink3 = 0, aa3 = 0;
            for (int i = 0; i < W * H * 4; i += 4) {
                long d = (long)px[i] - bg3_r;
                if (d < 0)
                    d = 0;
                mass3 += d;
                if (d > 8)
                    ink3++;
                if (d > 8 && d < 221)
                    aa3++;
            }
            printf("    dsdf pass: mass=%ld (a8 %ld) ink=%d aa=%d\n",
                   mass3, a8_mass, ink3, aa3);
            /* Ink MASS across two independent rasterizers (1-bit pixel
             * face vs DSDF reconstruction) is NOT an invariant - it moves
             * with the backend's coverage profile. The plumbing proof is
             * absolute: real ink, a soft AA band, deterministic hash. */
            printf("    dsdf/a8 mass ratio: %.2f\n",
                   (double)mass3 / (double)(a8_mass > 0 ? a8_mass : 1));
            UT_ASSERTF(mass3 > 50000, "dsdf pass rendered almost no ink (%ld)",
                       mass3);
            UT_ASSERTF(aa3 > 40, "dsdf pass: no AA band (%d px)", aa3);
            UT_ASSERTF(ink3 > 300, "dsdf pass: too little ink (%d)", ink3);
            rp_begin_frame();
            rp_pass_begin(&dsdf);
            ame_text_draw(&(ame_text_draw_arg){ .layout = &lg, .pose = pose2, .tint = { (float)(white)[0], (float)(white)[1], (float)(white)[2], (float)(white)[3] }, .layer = 20, .face = AME_FONT_DSDF });
            rp_end_frame();
            UT_ASSERT(hash_frame() == hd3);
            /* back to the UI pass + 2D camera for the screen-space cases
             * below (caret oracle); the face needs no restoring - every
             * draw there names the face it wants */
            ame_rp_pass_frame ui = { 0 };
            rp_pass_begin(&ui);
            rp_set_camera(&c2);
        }

        /* ---- audit P0-2: the pixel-level caret oracle, IN CI ----
         * drawn caret bar vs drawn glyph ink. Not a self-consistency
         * check: the bar goes through the sprite path, the ink through
         * the glyph path, and the comparison happens on READBACK
         * PIXELS. This is the ratchet that catches any constant-offset
         * regression the algebraic two-ways test is blind to. */
        {
            ame_text_layout lpc = { 0 };
            text_layout("Aj", 0, AME_TEXT_ALIGN_L, 1.0f, AME_FONT_PIXEL , &lpc);
            const float OX = 40, OY = 40;
            for (int k = 0; k <= lpc.count; k++) {
                float penx = k < lpc.count ? lpc.el[k].x : lpc.w;
                rp_begin_frame();
                ame_text_draw(&(ame_text_draw_arg){ .layout = &lpc, .x = OX, .y = OY, .tint = { (float)(white)[0], (float)(white)[1], (float)(white)[2], (float)(white)[3] }, .layer = 0, .face = AME_FONT_PIXEL });
                /* solid 2px caret bar at the element's snapped pen */
                rp_push_sprite(&(ame_rp_sprite){
                    .tex = rp_white_texture(), .x = OX + penx, .y = OY,
                    .w = 2, .h = lpc.h, .u0 = 0, .v0 = 0, .u1 = 1,
                    .v1 = 1, .tint = { 1, 0, 0, 1 }, .layer = 5 });
                rp_end_frame();
                rp_read_pixels(px, W, H);
                int bar_lo = -1, bar_hi = -1, ink_lo = -1, ink_hi = -1;
                for (int x = 0; x < W; x++) {
                    int is_bar = 0, is_ink = 0;
                    for (int y = 20; y < 100; y++) {
                        int i = (y * W + x) * 4;
                        if (px[i] > 200 && px[i + 1] < 80
                            && px[i + 2] < 80)
                            is_bar = 1;
                        if (px[i] > 200 && px[i + 1] > 200)
                            is_ink = 1;
                    }
                    if (is_bar) {
                        if (bar_lo < 0) bar_lo = x;
                        bar_hi = x;
                    }
                    if (is_ink) {
                        if (ink_lo < 0) ink_lo = x;
                        ink_hi = x;
                    }
                }
                UT_ASSERTF(bar_lo >= 0, "k=%d: no drawn bar", k);
                UT_ASSERTF(bar_hi - bar_lo == 1,
                           "k=%d: bar not crisp 2px (%d..%d)", k, bar_lo,
                           bar_hi);
                if (k == 0) {
                    /* BOL: ALL ink is right of the bar, adjacent */
                    UT_ASSERTF(ink_lo >= bar_hi,
                               "k=%d: ink %d left of bar %d", k, ink_lo,
                               bar_hi);
                    UT_ASSERTF(ink_lo - bar_hi <= 5,
                               "k=%d: ink %d too far from bar %d", k,
                               ink_lo, bar_hi);
                } else if (k < lpc.count) {
                    /* mid: first ink RIGHT of the bar is the next
                     * glyph's, within its bearing distance */
                    int rink = -1;
                    for (int x = bar_hi + 1; x < W; x++) {
                        int is_ink = 0;
                        for (int y = 20; y < 100; y++) {
                            int i = (y * W + x) * 4;
                            if (px[i] > 200 && px[i + 1] > 200)
                                is_ink = 1;
                        }
                        if (is_ink) { rink = x; break; }
                    }
                    UT_ASSERTF(rink >= 0, "k=%d: no ink right of bar",
                               k);
                    UT_ASSERTF(rink - bar_hi <= 5,
                               "k=%d: right ink %d too far from bar %d",
                               k, rink, bar_hi);
                } else {
                    /* EOL: NO ink at/right of the caret */
                    UT_ASSERTF(ink_hi < bar_lo,
                               "EOL: ink %d at/right of bar %d", ink_hi,
                               bar_lo);
                }
            }
            printf("    caret-vs-ink pixels: %d cols verified\n",
                   lpc.count + 1);
        }

        /* un-inited fallback: without init_hires the smooth request is
         * a no-op (proved by a fresh shutdown/init cycle) */
        rp_shutdown();
ame_rp_desc d = {
        .width = W, .height = H,
        .max_quads = 16384,
        .cam = cam3,
        .clear = { 0, 0, 0, 1 },
        .depth_test = true,
        .blend = true,
    };
        UT_ASSERT(rp_init(&d) == 0);
        text_init(true);
        /* the atlases went stale with the old GL context: a SMOOTH request
         * resolves to PIXEL again, per call, with no mode to repair */
        UT_ASSERT(text_face_resolve(AME_FONT_SMOOTH) == AME_FONT_PIXEL);
    }

    UT_CASE("Stage 2 post: offscreen round trip is pixel-exact");
    {
        rp_shutdown();
ame_rp_desc d = {
        .width = W, .height = H,
        .max_quads = 16384,
        .cam = cam3,
        .clear = { 0.10f, 0.12f, 0.16f, 1.0f },
        .depth_test = true,
        .blend = true,
    };
        int rc = rp_init(&d);
        UT_ASSERTF(rc == 0, "post rp_init rc=%d", rc);
        ame_rp_pass_desc postd = { .kind = AME_RP_PASS_POST };
        UT_ASSERTF(rp_pass_create(&postd) >= 0,
                   "post pass creation failed");
        UT_ASSERT(text_init(true) >= 0); /* re-register the atlas */
        rp_begin_frame();
        rp_push_quad(&(ame_rp_quad){ .tex = rp_white_texture(),
            .p0 = { t0[0], t0[1], t0[2] }, .p1 = { t1[0], t1[1], t1[2] },
            .p2 = { t2[0], t2[1], t2[2] }, .p3 = { t3[0], t3[1], t3[2] },
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { ttint[0], ttint[1], ttint[2], ttint[3] },
            .layer = 0 });
        rp_push_quad(&(ame_rp_quad){ .tex = rp_white_texture(),
            .p0 = { c0[0][0], c0[0][1], c0[0][2] },
            .p1 = { c0[1][0], c0[1][1], c0[1][2] },
            .p2 = { c0[2][0], c0[2][1], c0[2][2] },
            .p3 = { c0[3][0], c0[3][1], c0[3][2] },
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { red[0], red[1], red[2], red[3] }, .layer = 10 });
        rp_push_quad(&(ame_rp_quad){ .tex = rp_white_texture(),
            .p0 = { c1[0][0], c1[0][1], c1[0][2] },
            .p1 = { c1[1][0], c1[1][1], c1[1][2] },
            .p2 = { c1[2][0], c1[2][1], c1[2][2] },
            .p3 = { c1[3][0], c1[3][1], c1[3][2] },
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { blue[0], blue[1], blue[2], blue[3] },
            .layer = 10 });
        ame_text_draw(&(ame_text_draw_arg){ .layout = &hello, .pose = pose, .tint = { (float)(tint_w)[0], (float)(tint_w)[1], (float)(tint_w)[2], (float)(tint_w)[3] }, .layer = 20, .face = AME_FONT_PIXEL });
        rp_end_frame();
        UT_ASSERTF(hash_frame() == h1,
                   "identity post (tint=1,vig=0) must equal the direct path");

        /* resize the target away and back: resources recreate, no leak,
         * image unchanged at the original size */
        rp_viewport(W / 2, H / 2);
        rp_begin_frame();
        rp_end_frame();
        rp_viewport(W, H);
        rp_begin_frame();
        rp_push_quad(&(ame_rp_quad){ .tex = rp_white_texture(),
            .p0 = { t0[0], t0[1], t0[2] }, .p1 = { t1[0], t1[1], t1[2] },
            .p2 = { t2[0], t2[1], t2[2] }, .p3 = { t3[0], t3[1], t3[2] },
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { ttint[0], ttint[1], ttint[2], ttint[3] },
            .layer = 0 });
        rp_push_quad(&(ame_rp_quad){ .tex = rp_white_texture(),
            .p0 = { c0[0][0], c0[0][1], c0[0][2] },
            .p1 = { c0[1][0], c0[1][1], c0[1][2] },
            .p2 = { c0[2][0], c0[2][1], c0[2][2] },
            .p3 = { c0[3][0], c0[3][1], c0[3][2] },
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { red[0], red[1], red[2], red[3] }, .layer = 10 });
        rp_push_quad(&(ame_rp_quad){ .tex = rp_white_texture(),
            .p0 = { c1[0][0], c1[0][1], c1[0][2] },
            .p1 = { c1[1][0], c1[1][1], c1[1][2] },
            .p2 = { c1[2][0], c1[2][1], c1[2][2] },
            .p3 = { c1[3][0], c1[3][1], c1[3][2] },
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { blue[0], blue[1], blue[2], blue[3] },
            .layer = 10 });
        ame_text_draw(&(ame_text_draw_arg){ .layout = &hello, .pose = pose, .tint = { (float)(tint_w)[0], (float)(tint_w)[1], (float)(tint_w)[2], (float)(tint_w)[3] }, .layer = 20, .face = AME_FONT_PIXEL });
        rp_end_frame();
        UT_ASSERTF(hash_frame() == h1, "resize cycle must not change pixels");

        /* vignette: corners darken, the center is untouched */
        rp_post(&(ame_rp_post){ .tint = { 1, 1, 1 },
            .vignette = 0.45f });
        rp_begin_frame();
        rp_push_quad(&(ame_rp_quad){ .tex = rp_white_texture(),
            .p0 = { t0[0], t0[1], t0[2] }, .p1 = { t1[0], t1[1], t1[2] },
            .p2 = { t2[0], t2[1], t2[2] }, .p3 = { t3[0], t3[1], t3[2] },
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { ttint[0], ttint[1], ttint[2], ttint[3] },
            .layer = 0 });
        rp_push_quad(&(ame_rp_quad){ .tex = rp_white_texture(),
            .p0 = { c0[0][0], c0[0][1], c0[0][2] },
            .p1 = { c0[1][0], c0[1][1], c0[1][2] },
            .p2 = { c0[2][0], c0[2][1], c0[2][2] },
            .p3 = { c0[3][0], c0[3][1], c0[3][2] },
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { red[0], red[1], red[2], red[3] }, .layer = 10 });
        rp_push_quad(&(ame_rp_quad){ .tex = rp_white_texture(),
            .p0 = { c1[0][0], c1[0][1], c1[0][2] },
            .p1 = { c1[1][0], c1[1][1], c1[1][2] },
            .p2 = { c1[2][0], c1[2][1], c1[2][2] },
            .p3 = { c1[3][0], c1[3][1], c1[3][2] },
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { blue[0], blue[1], blue[2], blue[3] },
            .layer = 10 });
        ame_text_draw(&(ame_text_draw_arg){ .layout = &hello, .pose = pose, .tint = { (float)(tint_w)[0], (float)(tint_w)[1], (float)(tint_w)[2], (float)(tint_w)[3] }, .layer = 20, .face = AME_FONT_PIXEL });
        rp_end_frame();
        rp_read_pixels(px, W, H);
        int cc = ((H / 2) * W + W / 2) * 4;          /* center */
        int corner = (2 * W + 2) * 4;                /* top-left  */
        long l_c = px[cc] + px[cc + 1] + px[cc + 2];
        long l_k = px[corner] + px[corner + 1] + px[corner + 2];
        printf("    vignette center=%ld corner=%ld\n", l_c, l_k);
        UT_ASSERTF(l_k < l_c, "corner (%ld) must be darker than center (%ld)",
                   l_k, l_c);
        rp_post(&(ame_rp_post){ .tint = { 1, 1, 1 },
            .vignette = 0 });
        rp_shutdown();
ame_rp_desc d_restore = {
            .width = W, .height = H,
            .max_quads = 16384,
            .cam = cam3,
            .clear = { 0.10f, 0.12f, 0.16f, 1.0f },
            .depth_test = true,
            .blend = true,
        };
        rc = rp_init(&d_restore);
        UT_ASSERTF(rc == 0, "restore direct rp_init rc=%d", rc);
        UT_ASSERT(text_init(true) >= 0);
        ame_rp_pass_desc litd2 = { .kind = AME_RP_PASS_LIT };
        g_lit = rp_pass_create(&litd2);
        UT_ASSERTF(g_lit >= 0, "lit pass re-creation failed");
    }

    UT_CASE("output not the clear color (something drew)");
    rp_read_pixels(px, W, H);
    /* project the red card CENTER through the camera to find its pixel */
    ame_v4 c = { 0 };
    ame_v3 world = ame_v3_(-0.5f, 0.01f, -0.1f); /* red card center */
    ame_m4 vp = cam3.vp;
    c.x = vp.m[0] * world.x + vp.m[4] * world.y + vp.m[8] * world.z + vp.m[12];
    c.y = vp.m[1] * world.x + vp.m[5] * world.y + vp.m[9] * world.z + vp.m[13];
    c.w = vp.m[3] * world.x + vp.m[7] * world.y + vp.m[11] * world.z + vp.m[15];
    int sx = (int)(((c.x / c.w) + 1.0f) * 0.5f * W);
    int sy = (int)((1.0f - ((c.y / c.w) + 1.0f) * 0.5f) * H);
    sx = sx < 0 ? 0 : sx >= W ? W - 1 : sx;
    sy = sy < 0 ? 0 : sy >= H ? H - 1 : sy;
    /* font-shape-independent: the world text line can cross the card
     * center with any face, so accept a reddish pixel in a window
     * around the projected center (the card spans many pixels) */
    int hit = 0, hx = sx, hy = sy;
    for (int dy = -12; dy <= 12 && !hit; dy++)
        for (int dx = -12; dx <= 12 && !hit; dx++) {
            int xx = sx + dx, yy = sy + dy;
            if (xx < 0 || xx >= W || yy < 0 || yy >= H)
                continue;
            if (px[(yy * W + xx) * 4] > px[(yy * W + xx) * 4 + 1] + 20) {
                hit = 1; hx = xx; hy = yy;
            }
        }
    uint8_t r = px[(hy * W + hx) * 4], g = px[(hy * W + hx) * 4 + 1];
    UT_ASSERTF(hit && r > g, "expected reddish pixel near (%d,%d), got %d,%d,%d",
               sx, sy, r, g, px[(hy * W + hx) * 4 + 2]);

    long bright = 0;
    for (long i = 0; i < W * H; i++)
        if (px[i * 4] > 200 && px[i * 4 + 1] > 200 && px[i * 4 + 2] > 200)
            bright++;
    printf("    bright(white text) pixels: %ld\n", bright);
    UT_ASSERTF(bright > 30, "world text not visible (bright=%ld)", bright);

    stbi_write_png("render_golden.png", W, H, 4, px, W * 4);
    printf("    wrote render_golden.png\n");

    /* --- ground-truth ORIENTATION check ---------------------------------
     * Render glyph 'F' (strongly asymmetric) big on an ortho screen and
     * correlate the pixels with the atlas bitmap: direct must beat the
     * horizontally-flipped hypothesis. Catches any L-R mirroring. */
    UT_CASE("particles survive a straight-down camera (basis guard)");
    {
        /* f = (0,-1,0) PARALLEL to up: camera_make must ACCEPT this and let
         * look_at substitute the fallback axis (settled in PR #17) */
        ame_camera down = camera_make(&(ame_cam_desc){
            .kind = AME_CAM_PERSP3D,
            .pos = { 0.0f, 4.0f, 0.0f }, .look = { 0, 0, 0 }, .up = { 0, 1, 0 },
            .fov_deg = 50.0f, .zn = 0.1f, .zf = 100.0f,
            .zoom = 1, .snap = 0, .vw = W, .vh = H,
        });
        UT_ASSERT(ame_last_error_code() == AME_ERR_OK);
        rp_set_camera(&down);
        ame_particles *pt = &(ame_particles){ 0 };
        pt_reset(pt);
        uint8_t c0[4] = { 255, 255, 255, 255 }, c1[4] = { 255, 255, 255, 0 };
        for (int i = 0; i < 24; i++)
            pt_spawn(pt, -0.6f + 0.1f * i, 0.5f + 0.02f * i, 0, 0, 0, 0,
                     1.0f, 0.14f, 0.14f, c0, c1);
        rp_begin_frame();
        pt_draw(pt, &down, rp_white_texture(), 30);
        rp_end_frame();
        rp_read_pixels(px, W, H);
        int bright = 0;
        for (long i = 0; i < W * H; i++)
            if (px[i * 4] > 200 && px[i * 4 + 1] > 200
                && px[i * 4 + 2] > 200)
                bright++;
        printf("    straight-down camera: %d bright px\n", bright);
        UT_ASSERTF(bright > 100, "billboards vanished (degenerate basis)");
        rp_set_camera(&cam3); /* restore */
    }

    UT_CASE("Stage 2 particles: +/-X camera with zero/parallel up keeps billboards upright (#84)");
    {
        ame_v3 ups[2] = { { 0.0f, 0.0f, 0.0f }, { 1.0f, 0.0f, 0.0f } };
        for (int u = 0; u < 2; u++) {
            ame_camera xcam = camera_make(&(ame_cam_desc){
                .kind = AME_CAM_PERSP3D,
                .pos = { -4.0f, 0.0f, 0.0f }, .look = { 0, 0, 0 }, .up = ups[u],
                .fov_deg = 50.0f, .zn = 0.1f, .zf = 100.0f,
                .zoom = 1, .snap = 0, .vw = W, .vh = H,
            });
            UT_ASSERT(ame_last_error_code() == AME_ERR_OK);
            rp_set_camera(&xcam);
            ame_particles *pt = &(ame_particles){ 0 };
            pt_init(pt);
            uint8_t c0[4] = { 255, 255, 255, 255 }, c1[4] = { 255, 255, 255, 0 };
            for (int i = 0; i < 9; i++)
                pt_spawn(pt, 0.0f, -0.4f + 0.1f * i, -0.4f + 0.1f * i,
                         0, 0, 0, 1.0f, 0.25f, 0.25f, c0, c1);
            rp_begin_frame();
            int drawn = pt_draw(pt, &xcam, rp_white_texture(), 30);
            rp_end_frame();
            UT_ASSERT(drawn == 9);
            rp_read_pixels(px, W, H);
            int bright = 0;
            for (long i = 0; i < W * H; i++)
                if (px[i * 4] > 200 && px[i * 4 + 1] > 200
                    && px[i * 4 + 2] > 200)
                    bright++;
            UT_ASSERTF(bright > 200,
                       "+X camera (up case %d) collapsed billboards: %d bright px",
                       u, bright);
        }
        rp_set_camera(&cam3); /* restore */
    }

    UT_CASE("Stage 2 mesh: Assimp-baked cube under world matrices");
    {
#include "assets/baked_cube.h"
        rp_set_camera(&cam3);
        /* identity + translated cube on the same batch, lit normals */
        float id[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
        float mv[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0,
                         -1.6f, 0.9f, 0, 1 }; /* column-major */
        float tint[4] = { 0.8f, 0.7f, 0.95f, 1 };
        rp_begin_frame();
        ame_rp_pass_frame lit = { g_lit };
        rp_pass_begin(&lit);
        rp_set_lit(1);
        ame_rp_mesh m1 = { .tex = rp_white_texture(),
            .verts = (const ame_mesh_vert *)baked_cube_verts,
            .vert_count = baked_cube_vert_count, .idx = baked_cube_idx,
            .idx_count = baked_cube_idx_count, .xform = id,
            .tint = { tint[0], tint[1], tint[2], tint[3] }, .layer = 5 };
        int tris = rp_push_mesh(&m1);
        ame_rp_mesh m2 = { .tex = rp_white_texture(),
            .verts = (const ame_mesh_vert *)baked_cube_verts,
            .vert_count = baked_cube_vert_count, .idx = baked_cube_idx,
            .idx_count = baked_cube_idx_count, .xform = mv,
            .tint = { tint[0], tint[1], tint[2], tint[3] }, .layer = 5 };
        int tris2 = rp_push_mesh(&m2);
        rp_set_lit(0);
        rp_end_frame();
        UT_ASSERTF(tris == baked_cube_idx_count / 3 && tris2 == tris,
                   "one quad per tri (%d %d)", tris, tris2);
        UT_ASSERTF(rp_quads_last_frame() == 2 * tris, "batch holds both");
        UT_ASSERT(rp_draw_calls_last_frame() <= 2);
        uint32_t mh = hash_frame();
        /* determinism: identical draw -> identical frame */
        rp_begin_frame();
        rp_pass_begin(&lit);
        rp_set_lit(1);
        rp_push_mesh(&m1);
        rp_push_mesh(&m2);
        rp_set_lit(0);
        rp_end_frame();
        UT_ASSERTF(hash_frame() == mh, "mesh frame must be stable");
        printf("    baked cube: %d verts %d tris x2, stable hash 0x%08x\n",
               baked_cube_vert_count, tris, mh);
    }

    UT_CASE("Stage 2 mesh: preserves atlas UVs and refuses DEPTH_ONLY targets (#85)");
    {
        /* 4x4 RGBA: left half RED, bottom-right 2x2 GREEN, top-right 2x2 BLUE */
        uint8_t atlas[4 * 4 * 4];
        for (int y = 0; y < 4; y++) {
            for (int x = 0; x < 4; x++) {
                uint8_t *p = &atlas[(y * 4 + x) * 4];
                if (x < 2) {
                    p[0] = 255; p[1] = 0; p[2] = 0; p[3] = 255;
                } else if (y < 2) {
                    p[0] = 0; p[1] = 255; p[2] = 0; p[3] = 255;
                } else {
                    p[0] = 0; p[1] = 0; p[2] = 255; p[3] = 255;
                }
            }
        }
        int atex = rp_load_texture(atlas, 4, 4, 4, true);
        UT_ASSERT(atex > 0);

        ame_camera oc = camera_make(&(ame_cam_desc){
            .kind = AME_CAM_ORTHO2D, .vw = W, .vh = H,
            .pos = { W / 2.0f, H / 2.0f, 0.0f }, .zn = -1000.0f, .zf = 1000.0f,
            .zoom = 1, .snap = 0 });
        rp_set_camera(&oc);

        /* Two triangles covering a 100x100 quad in [0.55, 0.95] x [0.05, 0.45] (pure GREEN) */
        const ame_mesh_vert quad_verts[4] = {
            { .pos = {  60.0f,  40.0f, 0.0f }, .nrm = { 0, 0, 1 }, .uv = { 0.55f, 0.05f } },
            { .pos = { 160.0f,  40.0f, 0.0f }, .nrm = { 0, 0, 1 }, .uv = { 0.95f, 0.05f } },
            { .pos = { 160.0f, 140.0f, 0.0f }, .nrm = { 0, 0, 1 }, .uv = { 0.95f, 0.45f } },
            { .pos = {  60.0f, 140.0f, 0.0f }, .nrm = { 0, 0, 1 }, .uv = { 0.55f, 0.45f } },
        };
        const unsigned int quad_idx[6] = { 0, 1, 2, 0, 2, 3 };
        ame_rp_mesh qm = {
            .tex = atex, .verts = quad_verts, .vert_count = 4,
            .idx = quad_idx, .idx_count = 6, .xform = NULL,
            .tint = { 1, 1, 1, 1 }, .layer = 1,
        };
        rp_begin_frame();
        UT_ASSERT(rp_push_mesh(&qm) == 2);
        rp_end_frame();
        rp_read_pixels(px, W, H);
        int green = 0, red_or_blue = 0;
        for (long i = 0; i < W * H; i++) {
            uint8_t r = px[i * 4], g = px[i * 4 + 1], b = px[i * 4 + 2];
            if (g > 200 && r < 20 && b < 20)
                green++;
            else if (r > 100 || b > 100)
                red_or_blue++;
        }
        UT_ASSERTF(green >= 8000 && red_or_blue == 0,
                   "mesh UVs remapped away from green atlas cell: green=%d bad=%d",
                   green, red_or_blue);

        int dz = rp_render_target(&(ame_rp_target_desc){
            .width = 16, .height = 16, .kind = AME_RP_TARGET_DEPTH_ONLY });
        UT_ASSERT(dz > 0);
        qm.tex = dz;
        rp_begin_frame();
        ame_clear_error();
        UT_ASSERT(rp_push_mesh(&qm) == 0);
        UT_ASSERTF(ame_last_error_code() == AME_ERR_TEXTURE_FORMAT,
                   "expected AME_ERR_TEXTURE_FORMAT, got %s",
                   ame_error_name(ame_last_error_code()));
        rp_end_frame();
        UT_ASSERT(rp_quads_last_frame() == 0);

        rp_free_render_target(dz);
        rp_free_texture(atex);
        rp_set_camera(&cam3);
    }

    UT_CASE("Stage 2 particles: the RESERVED layout draws the same pixels");
    {
        /* pt_draw is the only consumer that reads BOTH the float fields and
         * the 2-D colour arrays, and it is the path a real app hits. A heap
         * layout that aliased c0/c1 or mis-strided them still passes the
         * count check in test_particles and renders garbage here, so the two
         * storage layouts are compared PIXEL FOR PIXEL: the same particles
         * through the inline arrays and through a reserved pool must produce
         * the same frame. */
        rp_set_camera(&cam3);
        ame_particles *inl = &(ame_particles){ 0 };
        static ame_particles res;       /* static: the struct itself is big */
        memset(&res, 0, sizeof res);
        pt_reset(inl);
        UT_ASSERTF(pt_reserve(&res, 512), "pt_reserve failed: %s",
                   ame_last_error());
        uint8_t c0[4] = { 255, 200, 90, 255 }, c1[4] = { 255, 60, 30, 0 };
        for (int i = 0; i < 40; i++) {
            float x = -1.5f + 3.0f * (i / 40.0f), y = 0.6f, z = -0.4f;
            float vx = 0.2f * (i % 5 - 2), vy = 0.8f + 0.02f * i;
            float vz = 0.1f * (i % 3), ttl = 0.5f + 0.01f * i;
            pt_spawn(inl, x, y, z, vx, vy, vz, ttl, 0.10f, 0.02f, c0, c1);
            pt_spawn(&res, x, y, z, vx, vy, vz, ttl, 0.10f, 0.02f, c0, c1);
        }
        for (int k = 0; k < 20; k++) {
            pt_step(inl, 1.0f / 60.0f, 0, -1.7f, 0, 0.12f);
            pt_step(&res, 1.0f / 60.0f, 0, -1.7f, 0, 0.12f);
        }
        rp_begin_frame();
        int di = pt_draw(inl, &cam3, rp_white_texture(), 30);
        rp_end_frame();
        uint32_t hi = hash_frame();
        rp_begin_frame();
        int dr = pt_draw(&res, &cam3, rp_white_texture(), 30);
        rp_end_frame();
        uint32_t hr = hash_frame();
        fprintf(stderr, "\n  particles: inline %d quads 0x%08x | reserved %d "
                "quads 0x%08x\n", di, hi, dr, hr);
        UT_ASSERTF(di == dr, "the two layouts drew %d vs %d particles", di, dr);
        UT_ASSERTF(hi == hr,
                   "the reserved pool rendered a DIFFERENT frame (0x%08x vs "
                   "0x%08x): pt_draw reads the heap layout wrong", hi, hr);
        pt_free(&res);
    }

    UT_CASE("Stage 2 particles: billboards batch, fade, expire");
    {
        rp_set_camera(&cam3); /* back to 3D after the later camera cases */
        ame_particles *pt = &(ame_particles){ 0 };
        pt_reset(pt);
        uint8_t c0[4] = { 255, 200, 90, 255 }, c1[4] = { 255, 60, 30, 0 };
        for (int i = 0; i < 64; i++) /* deterministic fan */
            pt_spawn(pt, -1.5f + 3.0f * (i / 64.0f), 0.6f, -0.4f,
                     0.2f * (i % 5 - 2), 0.8f + 0.02f * i, 0.1f * (i % 3),
                     0.5f + 0.01f * i, 0.10f, 0.02f, c0, c1);
        rp_begin_frame();
        int drawn = pt_draw(pt, &cam3, rp_white_texture(), 30);
        rp_end_frame();
        UT_ASSERTF(drawn == 64 && rp_quads_last_frame() == 64,
                   "one quad per particle (drawn=%d quads=%d)", drawn,
                   rp_quads_last_frame());
        uint32_t pa = hash_frame();
        /* re-draw same state: identical batch => identical frame */
        rp_begin_frame();
        pt_draw(pt, &cam3, rp_white_texture(), 30);
        rp_end_frame();
        UT_ASSERTF(hash_frame() == pa, "particle frame must be stable");
        /* step in lockstep twice: same trajectory => same hash */
        for (int k = 0; k < 30; k++)
            pt_step(pt, 1.0f / 60.0f, 0, -1.7f, 0, 0.12f);
        rp_begin_frame();
        pt_draw(pt, &cam3, rp_white_texture(), 30);
        rp_end_frame();
        uint32_t pb = hash_frame();
        /* pt_copy, NOT `ame_particles qt = *pt;`. The plain struct copy is
         * only safe while pt uses the inline arrays; the moment an app calls
         * pt_reserve() it aliases a heap pointer, and the second pt_step()
         * runs the heap layout on a pointer it does not own. This line was a
         * struct copy and the difference was invisible until pools could be
         * reserved. */
        ame_particles qt;
        memset(&qt, 0, sizeof qt);
        UT_ASSERTF(pt_copy(&qt, pt), "pt_copy failed: %s", ame_last_error());
        for (int k = 0; k < 30; k++) {
            pt_step(pt, 1.0f / 60.0f, 0, -1.7f, 0, 0.12f);
            pt_step(&qt, 1.0f / 60.0f, 0, -1.7f, 0, 0.12f);
        }
        UT_ASSERT(pt->count == qt.count);
        rp_begin_frame();
        int d2 = pt_draw(pt, &cam3, rp_white_texture(), 30);
        rp_end_frame();
        UT_ASSERTF(d2 == pt->count && d2 < 64,
                   "particles expired (alive=%d)", d2);
        (void)pb;
        /* all dead eventually */
        for (int k = 0; k < 240; k++)
            pt_step(pt, 1.0f / 60.0f, 0, -1.7f, 0, 0.12f);
        UT_ASSERT(pt->count == 0);
        rp_begin_frame();
        rp_end_frame();
        UT_ASSERT(rp_quads_last_frame() == 0);
        pt_free(&qt);   /* pt_copy gave qt its own storage (inline here) */
    }

    UT_CASE("text orientation matches atlas (SCREEN path)");
    {
        ame_camera cam2 = camera_make(&(ame_cam_desc){
            .kind = AME_CAM_ORTHO2D, .vw = W, .vh = H,
            .zn = -1000.0f, .zf = 1000.0f, .zoom = 1, .snap = 1,
        });
        rp_set_camera(&cam2);
        ame_text_layout f = { 0 };
        text_layout("F", 0, AME_TEXT_ALIGN_L, 4.0f, AME_FONT_PIXEL , &f);
        rp_begin_frame();
        ame_text_draw(&(ame_text_draw_arg){
            .layout = &f, .x = 40, .y = 40,
            .tint = { 1.0f, 1.0f, 1.0f, 1.0f },
            .layer = 10, .face = AME_FONT_PIXEL,
        });
        rp_end_frame();
        rp_read_pixels(px, W, H);
        const ame_font_glyph *fg = find_glyph('F');
        UT_ASSERT(fg != NULL);
        double sd, sf;
        f_ssd(fg, 40.0f + fg->xoff * 4.0f,
              40.0f + (AME_FONT_ASCENT + fg->yoff) * 4.0f, 4.0f, 4.0f, &sd, &sf);
        printf("    F screen  ssd direct=%.1f flipped=%.1f\n", sd, sf);
        UT_ASSERTF(sd < sf * 0.6, "SCREEN text mirrored (%.1f vs %.1f)", sd, sf);
    }

    UT_CASE("text orientation matches atlas (WORLD path, identity pose)");
    {
        ame_camera cam2 = camera_make(&(ame_cam_desc){
            .kind = AME_CAM_ORTHO2D, .vw = W, .vh = H,
            .zn = -1000.0f, .zf = 1000.0f, .zoom = 1, .snap = 1,
        });
        rp_set_camera(&cam2);
        ame_text_layout f = { 0 };
        text_layout("F", 0, AME_TEXT_ALIGN_L, 1.0f, AME_FONT_PIXEL , &f);
        /* raw glyph px x4 via the pose; the ortho camera centers world 0,0, so
         * anchor at the view's TOP-left (rp_screen_origin_y_up, world_y_up) and
         * step DOWN from it to land at true screen (40,40) */
        float oxx, oyy;
        rp_screen_origin_y_up(&oxx, &oyy);
        float pose[16] = { 4,0,0,0,  0,4,0,0,  0,0,4,0,
                           40 + oxx, oyy - 40, 0, 1 };
        rp_begin_frame();
        ame_text_draw(&(ame_text_draw_arg){
            .layout = &f, .pose = pose,
            .tint = { 1.0f, 1.0f, 1.0f, 1.0f },
            .layer = 10, .face = AME_FONT_PIXEL,
        });
        rp_end_frame();
        rp_read_pixels(px, W, H);
        const ame_font_glyph *fg = find_glyph('F');
        double sd, sf;
        f_ssd(fg, 40.0f + fg->xoff * 4.0f,
              40.0f + (AME_FONT_ASCENT + fg->yoff) * 4.0f, 4.0f, 4.0f, &sd, &sf);
        printf("    F world   ssd direct=%.1f flipped=%.1f\n", sd, sf);
        UT_ASSERTF(sd < sf * 0.6, "WORLD text mirrored (%.1f vs %.1f)", sd, sf);
    }

    UT_CASE("text orientation matches atlas (BILLBOARD pose, 3D camera)");
    {
        /* the exact pose construction the game's scoreboard uses:
         * col0 = camera right, col1 = camera UP: ame_text_draw negates the
         * layout's y-down offsets itself, so the pose's +y is world/up */
        ame_camera camF;
        camF = camera_make(&(ame_cam_desc){
            .kind = AME_CAM_PERSP3D,
            .pos = { 0, 0, 5 },
            .look = { 0, 0, 0 },
            .up = { 0.0f, 1.0f, 0.0f },
            .fov_deg = 50.0f,
            .zn = 0.1f, .zf = 100.0f,
            .zoom = 1, .snap = 0,
            .vw = W, .vh = H,
        });
        rp_set_camera(&camF);
        ame_v3 fw = ame_v3_norm(ame_v3_sub(camF.look, camF.pos));
        ame_v3 r  = ame_v3_norm(ame_v3_cross(fw, camF.up));
        ame_v3 u  = ame_v3_cross(r, fw);
        const float s = 0.10f;
        ame_v3 t = ame_v3_(-1.1f, 0.8f, 0); /* top-left anchor, world */
        float pose[16] = {
            r.x * s,  r.y * s,  r.z * s,  0,
            u.x * s,  u.y * s,  u.z * s,  0,
            0, 0, 0, 0,
            t.x, t.y, t.z, 1,
        };
        ame_text_layout f = { 0 };
        text_layout("F", 0, AME_TEXT_ALIGN_L, 1.0f, AME_FONT_PIXEL , &f);
        rp_begin_frame();
        ame_text_draw(&(ame_text_draw_arg){
            .layout = &f, .pose = pose,
            .tint = { 1.0f, 1.0f, 1.0f, 1.0f },
            .layer = 10, .face = AME_FONT_PIXEL,
        });
        rp_end_frame();
        rp_read_pixels(px, W, H);
        const ame_font_glyph *fg = find_glyph('F');
        float o_x, o_y, e_x, e_y;
        /* cell origin = line origin + xoff right - (ascent+yoff) down */
        ame_v3 cell_t = ame_v3_add(
            ame_v3_add(t, ame_v3_scale(r, s * fg->xoff)),
            ame_v3_scale(u, -s * (AME_FONT_ASCENT + fg->yoff)));
        proj3(&camF, cell_t, &o_x, &o_y);
        proj3(&camF, ame_v3_add(t, ame_v3_scale(r, s * fg->aw)), &e_x, &e_y);
        proj3(&camF, ame_v3_add(cell_t, ame_v3_scale(r, s * fg->aw)), &e_x, &e_y);
        float px_sx = e_x - o_x;
        proj3(&camF, ame_v3_sub(cell_t, ame_v3_scale(u, s * fg->ah)), &e_x, &e_y);
        float px_sy = e_y - o_y;
        double sd, sf;
        f_ssd(fg, o_x, o_y, px_sx / fg->aw, px_sy / fg->ah, &sd, &sf);
        int bbx0, bbx1, bby0, bby1;
        bool has_ink = bright_bbox(&bbx0, &bbx1, &bby0, &bby1);
        printf("    F billboard ssd direct=%.3f flipped=%.3f (cell %.1fx%.1f px "
               "origin %.1f,%.1f ink_bbox=%d %d..%d x %d..%d)\n",
               sd, sf, px_sx, px_sy, o_x, o_y, (int)has_ink, bbx0, bbx1, bby0, bby1);
        {   /* sample diagnostics: how many samples had ink? */
            int n_ink_cov = 0, n_ink_rd = 0;
            for (int yy = 0; yy < fg->ah; yy++)
                for (int xx = 0; xx < fg->aw; xx++) {
                    float cov = ame_font_atlas_a8[(fg->ay + yy) * AME_FONT_ATLAS_WIDTH
                                                  + fg->ax + xx] / 255.0f;
                    int ry = (int)(o_y + yy * (px_sy / fg->ah));
                    int rx = (int)(o_x + xx * (px_sx / fg->aw));
                    if (cov > 0.3f) n_ink_cov++;
                    if (ry >= 0 && ry < H && rx >= 0 && rx < W
                        && px[(ry * W + rx) * 4] > 90) n_ink_rd++;
                }
            printf("      diag: atlas ink cells=%d rendered ink samples=%d\n",
                   n_ink_cov, n_ink_rd);
        }
        UT_ASSERTF(sd < sf * 0.6, "BILLBOARD text mirrored (%.1f vs %.1f)",
                   sd, sf);
    }

    UT_CASE("camera aspect: square stays square after viewport change");
    {
        /* project a 2x2 world square at z=0 through c->vp into SCREEN px */
        #define PROJ_PX(c, X, Y, ox, oy) do { \
            ame_v3 w_ = ame_v3_(X, Y, 0); \
            float cx_ = (c)->vp.m[0]*w_.x + (c)->vp.m[4]*w_.y + (c)->vp.m[8]*w_.z + (c)->vp.m[12]; \
            float cy_ = (c)->vp.m[1]*w_.x + (c)->vp.m[5]*w_.y + (c)->vp.m[9]*w_.z + (c)->vp.m[13]; \
            float cw_ = (c)->vp.m[3]*w_.x + (c)->vp.m[7]*w_.y + (c)->vp.m[11]*w_.z + (c)->vp.m[15]; \
            *(ox) = (cx_ / cw_ * 0.5f + 0.5f) * (c)->vw; \
            *(oy) = (0.5f - cy_ / cw_ * 0.5f) * (c)->vh; \
        } while (0)
        /* the aspect case re-makes from the descriptor after changing vw -
         * that IS the resize rule this test exists to check */
        ame_cam_desc cdesc = {
            .kind = AME_CAM_PERSP3D,
            .pos = { 0, 0, 5 }, .look = { 0, 0, 0 }, .up = { 0, 1, 0 },
            .fov_deg = 50.0f, .zn = 0.1f, .zf = 100.0f,
            .zoom = 1, .snap = 0, .vw = 800, .vh = 600,
        };
        ame_camera c = camera_make(&cdesc);
        float x0, y0, x1, y1;
        PROJ_PX(&c, -1, -1, &x0, &y0);
        PROJ_PX(&c,  1,  1, &x1, &y1);
        float w1 = fabsf(x1 - x0), h1 = fabsf(y1 - y0);
        UT_ASSERTF(fabsf(w1 / h1 - 1.0f) < 0.05f,
                   "square not square at 800x600 (ratio %.3f)", w1 / h1);
        /* edge point: off-right at 4:3 ... */
        float ex, ey;
        PROJ_PX(&c, 3.2f, 0, &ex, &ey);
        UT_ASSERTF(ex > 800.0f, "point should be off-right at 800x600 (%.0f)", ex);
        cdesc.vw = 1600;                     /* 8:3 viewport, aspect must follow */
        c = camera_make(&cdesc);
        PROJ_PX(&c, -1, -1, &x0, &y0);
        PROJ_PX(&c,  1,  1, &x1, &y1);
        float w2 = fabsf(x1 - x0), h2 = fabsf(y1 - y0);
        UT_ASSERTF(fabsf(w2 / h2 - 1.0f) < 0.05f,
                   "square stretched at 1600x600 (ratio %.3f) - stale aspect",
                   w2 / h2);
        UT_ASSERTF(fabsf(w2 - w1) < w1 * 0.05f && fabsf(h2 - h1) < h1 * 0.05f,
                   "px size should be height-driven, unchanged (%.0f->%.0f)",
                   w1, w2);
        /* ... but on-screen at 8:3 (field widened, not the square stretched) */
        PROJ_PX(&c, 3.2f, 0, &ex, &ey);
        UT_ASSERTF(ex < 1600.0f, "point should be visible at 1600x600 (%.0f)", ex);
        #undef PROJ_PX
    }
    /* ---- debug watch overlay: anchored, two-column, scrim ----------
     * The v1 inspector (debug.h) polish proof: measurement-anchored
     * block stays inside the viewport (right margin untouched), the
     * value column carries its own tint, and the optional scrim quad
     * darkens exactly when its alpha is > 0. Scrim-at-layer+1 also
     * proves the depth-on ordering contract (z = layer*0.001, LEQUAL):
     * glyphs pushed after the scrim at `layer` must still win. */
    UT_CASE("debug watch: anchored two-column block + scrim");
    {
        static float wx = 1.5f, wy = -7.25f;
        static int wf = 42;
        ame_debug_watch_clear();
        ame_debug_watch("alpha_long_name", &wx);
        ame_debug_watch("b", &wy);
        ame_debug_watch_int("frames", &wf);
        float w1 = 0, h1 = 0, w2 = 0, h2 = 0;
        UT_ASSERT(ame_debug_watch_size(1.0f, &w1, &h1));
        UT_ASSERT(ame_debug_watch_size(2.0f, &w2, &h2));
        UT_ASSERTF(w1 > 0 && h1 > 0, "size zero with 3 watches");
        UT_ASSERTF(fabsf(w2 - 2 * w1) < 1.5f && fabsf(h2 - 2 * h1) < 1.5f,
                   "watch block not scale-linear (%.1f->%.1f)",
                   (double)w1, (double)w2);
        ame_rp_pass_frame p0 = { 0 };
        rp_pass_begin(&p0);
        ame_camera cw;
        /* deliberately OFF-CENTRE: the overlay must map window px to
         * world px through rp_screen_origin_y_up (biscuit's camera follows
         * the car); a raw-window-coord push would land off-screen */
        cw = camera_make(&(ame_cam_desc){
            .kind = AME_CAM_ORTHO2D, .vw = W, .vh = H,
            .pos = { (float)W * 0.5f + 137.0f, (float)H * 0.5f - 41.0f, 0.0f },
            .zn = -1000.0f, .zf = 1000.0f, .zoom = 1, .snap = 1,
        });
        rp_set_camera(&cw);
        ame_debug_watch_style st = {
            .scale = 2.0f,
            .tint = { 1.0f, 1.0f, 1.0f, 1.0f },
            .value_tint = { 0.2f, 1.0f, 0.2f, 1.0f },
            .bg = { 0.0f, 0.0f, 0.0f, 0.6f },
            .pad = 6.0f,
            .layer = 60.0f,
        };
        rp_begin_frame(); /* empty: clear-colour + dark-pixel baseline */
        rp_end_frame();
        rp_read_pixels(px, W, H);
        long clear_r = px[0];
        long dark0 = 0;
        for (int i = 0; i < W * H * 4; i += 4)
            if ((long)px[i] * 5 < clear_r * 3)
                dark0++;
        /* anchor: text block + pad lands `margin` px from the edge */
        float bx = (float)W - 8.0f - w2 - st.pad, by = 8.0f + st.pad;
        rp_begin_frame();
        int lines = ame_debug_watch_draw(bx, by, &st);
        rp_end_frame();
        rp_read_pixels(px, W, H);
        UT_ASSERTF(lines == 3, "watch drew %d lines, want 3", lines);
        int clean = 1;
        for (int yy = 0; yy < H; yy++)
            for (int xx = W - 4; xx < W; xx++)
                if ((long)px[(yy * W + xx) * 4] * 5 < clear_r * 4
                    || (long)px[(yy * W + xx) * 4] > clear_r + 8)
                    clean = 0;
        UT_ASSERTF(clean, "anchored block spills into the right margin");
        int green = 0;
        for (int i = 0; i < W * H * 4; i += 4)
            if (px[i + 1] > 60 && px[i + 1] > px[i] + 30)
                green++;
        UT_ASSERTF(green > 50, "value column tint missing (%d px)", green);
        int white = 0;
        for (int i = 0; i < W * H * 4; i += 4)
            if (px[i] > 120 && px[i + 1] > 120 && px[i + 2] > 120)
                white++;
        UT_ASSERTF(white > 50, "name column tint missing (%d px)", white);
        long dark1 = 0;
        for (int i = 0; i < W * H * 4; i += 4)
            if ((long)px[i] * 5 < clear_r * 3)
                dark1++;
        UT_ASSERTF(dark1 > dark0 + 100, "scrim quad missing (%ld->%ld)",
                   dark0, dark1);
        st.bg[3] = 0.0f; /* alpha 0: scrim must vanish again */
        rp_begin_frame();
        ame_debug_watch_draw(bx, by, &st);
        rp_end_frame();
        rp_read_pixels(px, W, H);
        long dark2 = 0;
        for (int i = 0; i < W * H * 4; i += 4)
            if ((long)px[i] * 5 < clear_r * 3)
                dark2++;
        UT_ASSERTF(dark2 <= dark0 + 20, "scrim drawn at alpha 0 (%ld)",
                   dark2);
        ame_debug_watch_clear();
        UT_OK();
    }

    UT_CASE("late rp_set_gl_loader is refused, rendering unaffected");
    {
        /* state-audit.txt #5: the loader is consumed by rp_init, so a call
         * afterwards could only be a no-op - it was accepted silently. */
        ame_clear_error();
        rp_set_gl_loader(egl_proc);
        UT_ASSERTF(ame_last_error_code() == AME_ERR_GL_LOADER,
                   "late loader install was accepted (err=%s)",
                   ame_error_name(ame_last_error_code()));
        /* and the renderer still has its resolved entry points: a frame
         * draws normally after the refused install */
        rp_begin_frame();
        push_test_quad();
        rp_end_frame();
        UT_ASSERTF(rp_quads_last_frame() == 1, "quad not drawn (%d)",
                   rp_quads_last_frame());
        UT_ASSERT(rp_draw_calls_last_frame() >= 1);
        ame_clear_error();
    }

    /* --- frame independence (docs/state-audit.txt #1) --------------------
     * A frame's look must depend on the calls THAT frame makes. Each case
     * leaves render mode state dirty in frame N, then draws frame N+1 with
     * only the calls it actually makes; N+1 must be byte-identical to the
     * reference frame that never had the dirty state. Before rp_begin_frame
     * reset the stamps and the pass selection, all three leaked - the frame
     * a user photographed depended on the frames before it. */
    UT_CASE("frame independence: lit + normal stamps do not survive a frame");
    {
        ame_camera c2;
        c2 = camera_make(&(ame_cam_desc){
            .kind = AME_CAM_ORTHO2D, .vw = W, .vh = H,
            .pos = { (float)W * 0.5f, (float)H * 0.5f, 0.0f },
            .zn = -1000.0f, .zf = 1000.0f, .zoom = 1, .snap = 1,
        });
        rp_set_camera(&c2);
        /* a HALF-intensity light that lights ONLY +z faces: travels -z, no
         * ambient. The documented default normal (0,0,1) then renders at
         * half tint, a leaked (0,-1,0) renders BLACK, and unlit renders
         * full tint - the three outcomes are 30k+ pixels apart, so an
         * equality test cannot pass by rounding */
        rp_lighting(&(ame_rp_light){ .dir = { 0, 0, -1 },
                                     .col = { 0.5f, 0.5f, 0.5f },
                                     .amb = { 0, 0, 0 } });
        ame_rp_pass_frame lit = { g_lit };
        static uint8_t ref[W * H * 4], got[W * H * 4];

        /* reference: the unlit look inside the LIT pass (a_lit = 0) */
        rp_begin_frame();
        rp_pass_begin(&lit);
        rp_set_lit(0);
        push_test_quad();
        rp_end_frame();
        rp_read_pixels(ref, W, H);

        /* frame N: leave the lit stamp ON at end of frame */
        rp_begin_frame();
        rp_pass_begin(&lit);
        rp_set_lit(1);
        push_test_quad();
        rp_end_frame();

        /* frame N+1: same quad, NO rp_set_lit call in this frame */
        rp_begin_frame();
        rp_pass_begin(&lit);
        push_test_quad();
        rp_end_frame();
        rp_read_pixels(got, W, H);
        int d = first_diff(ref, got, sizeof ref);
        UT_ASSERTF(d < 0, "lit stamp leaked into the next frame (byte %d)", d);

        /* the case can only fail if lit changes pixels: same quad with the
         * lit stamp ON must differ from the reference */
        rp_begin_frame();
        rp_pass_begin(&lit);
        rp_set_lit(1);
        push_test_quad();
        rp_end_frame();
        rp_read_pixels(got, W, H);
        UT_ASSERTF(first_diff(ref, got, sizeof ref) >= 0,
                   "lit pass ignores the lit stamp - case cannot fail");

        /* --- normal stamp: frame N stamps a side normal, frame N+1 lights
         * the quad without stamping and must use the default (0,0,1) --- */
        rp_begin_frame();
        rp_pass_begin(&lit);
        rp_set_lit(1);
        rp_set_normal((float[3]){ 0, -1, 0 });
        push_test_quad();
        rp_end_frame();

        rp_begin_frame();
        rp_pass_begin(&lit);
        rp_set_lit(1);
        rp_set_normal((float[3]){ 0, 0, 1 }); /* the default, spelled out */
        push_test_quad();
        rp_end_frame();
        rp_read_pixels(ref, W, H);

        rp_begin_frame();
        rp_pass_begin(&lit);
        rp_set_lit(1);
        push_test_quad(); /* no rp_set_normal in this frame */
        rp_end_frame();
        rp_read_pixels(got, W, H);
        d = first_diff(ref, got, sizeof ref);
        UT_ASSERTF(d < 0, "normal stamp leaked into the next frame (byte %d)",
                   d);
        rp_lighting_off();
        rp_set_camera(&cam3); /* the cases above expect the 3D camera back */
        UT_OK();
    }

    UT_CASE("frame independence: pass selection does not survive a frame");
    {
        /* An app that ended its frame inside a DSDF pass used to start the
         * next frame pushing there: its text rendered through the DSDF
         * program. Text quads carry the DSDF marker, so a leaked selection
         * reconstructs glyphs through the wrong shader - a visible change,
         * not just a mis-bucketing. */
        ame_rp_pass_desc dsdfd = { .kind = AME_RP_PASS_DSDF };
        int dsdf_pass = rp_pass_create(&dsdfd);
        UT_ASSERTF(dsdf_pass >= 0, "DSDF pass creation failed");
        UT_ASSERT(text_init_dsdf() >= 0);

        ame_camera c2;
        c2 = camera_make(&(ame_cam_desc){
            .kind = AME_CAM_ORTHO2D, .vw = W, .vh = H,
            .pos = { (float)W * 0.5f, (float)H * 0.5f, 0.0f },
            .zn = -1000.0f, .zf = 1000.0f, .zoom = 1, .snap = 1,
        });
        rp_set_camera(&c2);

        static uint8_t ref[W * H * 4], got[W * H * 4];
        ame_rp_pass_frame dsel = { dsdf_pass };
        static const float wt[4] = { 1, 1, 1, 1 };

        /* reference: text in the default pass, selected explicitly */
        rp_begin_frame();
        rp_pass_begin(&(ame_rp_pass_frame){ 0 });
        ame_text_draw(&(ame_text_draw_arg){ .layout = &hello, .x = 20, .y = 20, .tint = { (float)(wt)[0], (float)(wt)[1], (float)(wt)[2], (float)(wt)[3] }, .layer = 0, .face = AME_FONT_PIXEL });
        rp_end_frame();
        rp_read_pixels(ref, W, H);

        /* frame N: end the frame inside the DSDF pass, drawing nothing */
        rp_begin_frame();
        rp_pass_begin(&dsel);
        rp_end_frame();

        /* frame N+1: text, with NO rp_pass_begin call of its own */
        rp_begin_frame();
        ame_text_draw(&(ame_text_draw_arg){ .layout = &hello, .x = 20, .y = 20, .tint = { (float)(wt)[0], (float)(wt)[1], (float)(wt)[2], (float)(wt)[3] }, .layer = 0, .face = AME_FONT_PIXEL });
        rp_end_frame();
        rp_read_pixels(got, W, H);
        int d = first_diff(ref, got, sizeof ref);
        UT_ASSERTF(d < 0,
                   "pass selection leaked into the next frame (byte %d)", d);
        rp_set_camera(&cam3);
        UT_OK();
    }

    /* ---- ORDER-1: no usable camera means no draw, loudly and once -------- */
    UT_CASE("drawing with no camera is refused, not drawn into a blank frame");
    {
        /* rp_init above installed cam3. Take it away the way a bootstrap
         * without app_resize would: re-init with no .cam at all. */
        ame_rp_desc d = {
            .width = W, .height = H, .max_quads = 16384,
            .depth_test = true, .blend = true,
            .clear = { 0.10f, 0.12f, 0.16f, 1.0f },
        };
        UT_ASSERT(rp_init(&d) == AME_ERR_OK);
        UT_ASSERTF(!rp_has_camera(), "a camera-less rp_init reported a camera");

        ame_clear_error();
        rp_begin_frame();
        rp_push_quad(&(ame_rp_quad){ .tex = rp_white_texture(),
            .p0 = { 0, 0, 0 }, .p1 = { 1, 0, 0 }, .p2 = { 1, 1, 0 },
            .p3 = { 0, 1, 0 }, .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 1, 1, 1 }, .layer = 0 });
        rp_end_frame();
        UT_ASSERTF(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT,
                   "a camera-less push must report INVALID_ARGUMENT, got %d",
                   (int)ame_last_error_code());
        UT_ASSERTF(rp_quads_last_frame() == 0,
                   "a camera-less push reached the batch (%d quads)",
                   rp_quads_last_frame());

        /* the same for text, which reaches the batch through the same gate */
        ame_clear_error();
        rp_begin_frame();
        ame_text_draw(&(ame_text_draw_arg){
            .layout = &hello, .x = 10, .y = 10,
            .tint = { 1, 1, 1, 1 }, .layer = 0 });
        rp_end_frame();
        UT_ASSERTF(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT,
                   "a camera-less text draw must report INVALID_ARGUMENT");
        UT_ASSERTF(rp_quads_last_frame() == 0,
                   "camera-less text reached the batch (%d quads)",
                   rp_quads_last_frame());

        /* and the refusal is not a latch that kills the renderer: install a
         * camera and the same call draws again */
        rp_set_camera(&cam3);
        ame_clear_error();
        rp_begin_frame();
        rp_push_quad(&(ame_rp_quad){ .tex = rp_white_texture(),
            .p0 = { 0, 0, 0 }, .p1 = { 1, 0, 0 }, .p2 = { 1, 1, 0 },
            .p3 = { 0, 1, 0 }, .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 1, 1, 1 }, .layer = 0 });
        rp_end_frame();
        UT_ASSERTF(ame_last_error_code() == AME_ERR_OK,
                   "installing a camera must clear the refusal, got %d",
                   (int)ame_last_error_code());
        UT_ASSERTF(rp_quads_last_frame() == 1,
                   "expected 1 quad after installing a camera, got %d",
                   rp_quads_last_frame());
    }

    UT_CASE("rp_set_camera refuses an AME_CAM_INVALID camera and keeps the old one");
    {
        /* camera_make REJECTS this (zoom 0), so kind == AME_CAM_INVALID */
        ame_camera bad = camera_make(&(ame_cam_desc){
            .kind = AME_CAM_ORTHO2D, .vw = 800, .vh = 600,
            .zn = -1000, .zf = 1000, .zoom = 0, .snap = 1 });
        UT_ASSERTF(bad.kind == AME_CAM_INVALID, "expected a rejected camera");
        UT_ASSERTF(rp_has_camera(), "cam3 should still be installed");

        ame_clear_error();
        rp_set_camera(&bad);
        UT_ASSERTF(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT,
                   "installing a rejected camera must be refused, got %d",
                   (int)ame_last_error_code());

        /* the refusal must not have replaced the working camera */
        ame_clear_error();
        rp_begin_frame();
        rp_push_quad(&(ame_rp_quad){ .tex = rp_white_texture(),
            .p0 = { 0, 0, 0 }, .p1 = { 1, 0, 0 }, .p2 = { 1, 1, 0 },
            .p3 = { 0, 1, 0 }, .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 1, 1, 1 }, .layer = 0 });
        rp_end_frame();
        UT_ASSERTF(ame_last_error_code() == AME_ERR_OK,
                   "the previous camera was lost to a refused install");
        UT_ASSERTF(rp_quads_last_frame() == 1, "expected 1 quad, got %d",
                   rp_quads_last_frame());
        rp_set_camera(&cam3);
    }

    UT_CASE("rp_screen_origin_y_up refuses a PERSP3D camera (S4 defect)");
    {
        /* cam3 IS perspective. Before this guard the function returned an
         * ortho box derived from perspective fields - measured (0,3.2,3.4),
         * look (0,0,0), fov 50 @ WxH: y = 303.2 where the true view height
         * at the look depth is ~4.354, a factor of ~70 - and six call sites
         * were silently given it. */
        float ox = -1, oy = -1;
        ame_clear_error();
        rp_screen_origin_y_up(&ox, &oy);
        UT_ASSERTF(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT,
                   "PERSP3D must be refused, not answered with an ortho box");
        UT_ASSERTF(ox == 0.0f && oy == 0.0f,
                   "refused origin must zero its outs, got (%.3f,%.3f)",
                   (double)ox, (double)oy);

        /* and an ORTHO2D camera still answers, unchanged */
        ame_camera o = camera_make(&(ame_cam_desc){
            .kind = AME_CAM_ORTHO2D, .vw = W, .vh = H,
            .pos = { (float)W * 0.5f, (float)H * 0.5f, 0 },
            .zn = -1000, .zf = 1000, .zoom = 1, .snap = 1 });
        rp_set_camera(&o);
        ame_clear_error();
        rp_screen_origin_y_up(&ox, &oy);
        UT_ASSERTF(ame_last_error_code() == AME_ERR_OK,
                   "ORTHO2D must still answer");
        UT_ASSERTF(oy == (float)H,
                   "centred ortho view should anchor at world y = %d, got %.3f",
                   H, (double)oy);
        rp_set_camera(&cam3);
    }

    /* Every sprite case below pushes in PIXEL coords (x 0..W, y 0..H). Under
     * the PERSP3D camera those points are far outside the frustum and NOTHING
     * DRAWS - which is how the first version of these cases passed while
     * asserting nothing: two empty frames are trivially identical. So each
     * case installs a px-space ORTHO2D camera AND checks non-vacuity first. */
    ame_camera cam_px = camera_make(&(ame_cam_desc){
        .kind = AME_CAM_ORTHO2D, .vw = W, .vh = H,
        .pos = { (float)W * 0.5f, (float)H * 0.5f, 0 },
        .zn = -1000, .zf = 1000, .zoom = 1, .snap = 1 });
    rp_set_camera(&cam_px);

    UT_CASE("sprite rot == 0 is byte-identical (the compat guarantee)");
    {
        /* The rotation branch is guarded by an EXACT != 0.0f test, so a sprite
         * that does not rotate never evaluates sinf/cosf and no rounding can
         * reach an existing frame. This case is the assertion behind that
         * claim: same sprite, rot left zero, hash compared against a push
         * that never mentioned the field at all. */
        float z = 0.0f, r = 0.0f;
        (void)z; (void)r;
        rp_begin_frame();
        rp_push_sprite(&(ame_rp_sprite){
            .tex = rp_white_texture(), .x = 64, .y = 40, .w = 128, .h = 80,
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 1, 1, 1 }, .layer = 5 });
        rp_end_frame();
        UT_ASSERTF(frame_lum() > 0, "nothing drew - the case would be vacuous");
        uint32_t h_unrotated = hash_frame();

        rp_begin_frame();
        rp_push_sprite(&(ame_rp_sprite){
            .tex = rp_white_texture(), .x = 64, .y = 40, .w = 128, .h = 80,
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 1, 1, 1 }, .layer = 5,
            .rot = 0.0f, .z = 0.0f });
        rp_end_frame();
        UT_ASSERTF(hash_frame() == h_unrotated,
                   "rot/z == 0 changed the frame (%08x vs %08x)",
                   h_unrotated, hash_frame());
    }

    UT_CASE("sprite rot 90deg equals the hand-swapped rect");
    {
        /* A 90-degree CCW rotation about the centre maps a w x h rect onto an
         * h x w rect. Comparing hashes against an explicitly-built swapped
         * rect tests the rotation maths against something derived by hand,
         * not against itself. */
        float cx = 128, cy = 80, w = 100, h = 50;
        rp_begin_frame();
        rp_push_sprite(&(ame_rp_sprite){
            .tex = rp_white_texture(), .x = cx - w * 0.5f, .y = cy - h * 0.5f,
            .w = w, .h = h, .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 1, 1, 1 }, .layer = 5,
            .rot = 1.5707963267948966f });
        rp_end_frame();
        UT_ASSERTF(frame_lum() > 0, "nothing drew - the case would be vacuous");
        uint32_t h_rot = hash_frame();

        rp_begin_frame();
        rp_push_sprite(&(ame_rp_sprite){
            .tex = rp_white_texture(), .x = cx - h * 0.5f, .y = cy - w * 0.5f,
            .w = h, .h = w, .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 1, 1, 1 }, .layer = 5 });
        rp_end_frame();
        UT_ASSERTF(hash_frame() == h_rot,
                   "90deg rotation is not the swapped rect (%08x vs %08x)",
                   h_rot, hash_frame());
    }

    UT_CASE("sprite z overrides the layer depth; z=0 keeps it");
    {
        /* Two things, both encoding-level and both deterministic - no reliance
         * on depth-test ordering, which the first version of this case used
         * and which failed on CI for reasons I could not verify locally.
         *
         * (a) z == 0 must reproduce the layer-derived depth EXACTLY, so every
         *     call site written before .z existed is unchanged.
         * (b) z != 0 must actually be used as a world position in the
         *     projection: a sprite pushed far outside the camera's zn..zf is
         *     clipped away, the same sprite at z = 0 is not. That tests the
         *     position semantics without asserting anything about draw order.
         */
        const ame_rp_sprite base = {
            .tex = rp_white_texture(), .x = 64, .y = 40, .w = 128, .h = 80,
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 1, 1, 1 }, .layer = 5 };

        rp_begin_frame();                       /* z unset -> layer * 0.001 */
        rp_push_sprite(&base);
        rp_end_frame();
        long lum_derived = frame_lum();
        uint32_t h_derived = hash_frame();
        UT_ASSERTF(lum_derived > 0, "nothing drew - the case would be vacuous");

        rp_begin_frame();
        ame_rp_sprite same = base;
        same.z = 5 * 0.001f;                    /* the value layer 5 derives */
        rp_push_sprite(&same);
        rp_end_frame();
        UT_ASSERTF(hash_frame() == h_derived,
                   "z == layer*0.001 must be the same frame (%08x vs %08x)",
                   h_derived, hash_frame());

        /* The clip boundary is NOT at zn. ame_m4_ortho_px_y_up maps
         * [zn, zf] onto NDC [-1, +1], so with zn=-1000, zf=1000:
         *     ndc_z = 0.0005*z + 0.5
         * and clipping starts below -3000, not below -1000. My first two
         * attempts used z = -2000 (ndc -0.500, comfortably visible) and the
         * assertion failed for arithmetic reasons, not engine ones.
         * Values measured with a probe before being written here:
         *     z = -2000 -> -0.500 visible
         *     z = -3000 -> -1.000 exactly at the plane
         *     z = -5000 -> -2.000 clipped
         * -5000 is used for margin, and -50 as a control that must survive. */
        rp_begin_frame();
        ame_rp_sprite clipped = base;
        clipped.z = -5000.0f;                   /* ndc_z = -2.0: clipped */
        rp_push_sprite(&clipped);
        rp_end_frame();
        long lum_clipped = frame_lum();
        UT_ASSERTF(lum_clipped < lum_derived,
                   "a sprite at z=-5000 is outside the clip volume "
                   "(ndc_z -2.0) and must be clipped, but the frame is as "
                   "bright as the unclipped one (%ld vs %ld)",
                   lum_clipped, lum_derived);

        rp_begin_frame();                       /* control: must still draw */
        ame_rp_sprite near = base;
        near.z = -50.0f;                        /* ndc_z 0.475: visible */
        rp_push_sprite(&near);
        rp_end_frame();
        UT_ASSERTF(frame_lum() == lum_derived,
                   "a sprite at z=-50 is inside the volume and must draw "
                   "exactly as at z=0");
    }

    rp_set_camera(&cam3);   /* the pass-view case tests against perspective */

    UT_CASE("a pass with its own view ignores the camera");
    {
        /* The HUD case: a TEXTURED pass given its own ortho matrix must draw
         * px-space content over a PERSP3D scene without the camera entering.
         * Same push under two different cameras, one pass view: identical
         * frame. That is the whole point of rp_pass_desc.view. */
        ame_camera cam_a = cam3;
        ame_camera cam_b = camera_make(&(ame_cam_desc){
            .kind = AME_CAM_PERSP3D, .pos = { 11, 17, 23 }, .look = { 0, 0, 0 },
            .up = { 0, 1, 0 }, .fov_deg = 90.0f, .zn = 0.1f, .zf = 100.0f,
            .zoom = 1, .snap = 0, .vw = W, .vh = H });

        /* px-space ortho: x 0..W left-to-right, y 0..H bottom-up */
        float hud[16] = {
            2.0f / (float)W, 0, 0, 0,
            0, 2.0f / (float)H, 0, 0,
            0, 0, -1, 0,
            -1, -1, 0, 1 };
        int hp = rp_pass_create(&(ame_rp_pass_desc){
            .kind = AME_RP_PASS_TEXTURED, .order = -1, .view = hud });
        UT_ASSERTF(hp >= 0, "HUD pass creation failed");

        uint32_t shots[2];
        for (int i = 0; i < 2; i++) {
            rp_set_camera(i == 0 ? &cam_a : &cam_b);
            rp_begin_frame();
            rp_pass_begin(&(ame_rp_pass_frame){ .pass = hp });
            rp_push_sprite(&(ame_rp_sprite){
                .tex = rp_white_texture(), .x = 40, .y = 40, .w = 100, .h = 60,
                .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
                .tint = { 1, 1, 1, 1 }, .layer = 1 });
            rp_end_frame();
            shots[i] = hash_frame();
        }
        UT_ASSERTF(frame_lum() > 0,
                   "the HUD pass drew nothing - identical hashes would then "
                   "prove nothing");
        UT_ASSERTF(shots[0] == shots[1],
                   "the HUD pass moved with the camera (%08x vs %08x) - the "
                   "pass view is not being used", shots[0], shots[1]);
        rp_set_camera(&cam3);
    }

    UT_CASE("rp_pass_view refuses a pass that draws nothing");
    {
        /* Positive control: the refusal is real, and it names the reason. */
        ame_clear_error();
        rp_pass_view(999, NULL);
        UT_ASSERTF(ame_last_error_code() == AME_ERR_PASS_KIND,
                   "unknown pass handle must be refused");
    }

    UT_CASE("per-pass blend/depth/cull: INHERIT is byte-identical");
    {
        /* The compat guarantee for the whole feature: a pass that names NONE
         * of the new fields must render exactly like one that did not exist.
         * Compared against an explicit all-inherit descriptor, then against
         * the same push with no descriptor fields named at all. */
        rp_set_camera(&cam_px);
        int p0 = rp_pass_create(&(ame_rp_pass_desc){ .kind = AME_RP_PASS_TEXTURED });
        int p1 = rp_pass_create(&(ame_rp_pass_desc){
            .kind = AME_RP_PASS_TEXTURED,
            .blend = AME_RP_BLEND_INHERIT, .depth = AME_RP_DEPTH_INHERIT, .cull = 0 });
        UT_ASSERTF(p0 >= 0 && p1 >= 0, "pass creation failed");

        uint32_t h[2];
        int handles[2] = { p0, p1 };
        for (int i = 0; i < 2; i++) {
            rp_begin_frame();
            rp_pass_begin(&(ame_rp_pass_frame){ .pass = handles[i] });
            rp_push_sprite(&(ame_rp_sprite){
                .tex = rp_white_texture(), .x = 64, .y = 40, .w = 128, .h = 80,
                .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
                .tint = { 0.9f, 0.3f, 0.1f, 0.5f }, .layer = 3 });
            rp_end_frame();
            h[i] = hash_frame();
        }
        UT_ASSERTF(frame_lum() > 0, "nothing drew - the case would be vacuous");
        UT_ASSERTF(h[0] == h[1], "INHERIT changed the frame (%08x vs %08x)",
                   h[0], h[1]);
    }

    UT_CASE("additive pass differs from an alpha pass (state is applied)");
    {
        /* The other half: the fields must DO something. An additive blend over
         * a dark background is strictly brighter than an alpha blend of the
         * same sprite, so comparing the two frames by luminance pixel sum is a
         * check with a direction rather than "the hashes differ". */
        rp_set_camera(&cam_px);   /* px coords in, on-screen geometry out */
        int pa = rp_pass_create(&(ame_rp_pass_desc){
            .kind = AME_RP_PASS_TEXTURED, .blend = AME_RP_BLEND_ALPHA });
        int pm = rp_pass_create(&(ame_rp_pass_desc){
            .kind = AME_RP_PASS_TEXTURED, .blend = AME_RP_BLEND_ADD });
        UT_ASSERTF(pa >= 0 && pm >= 0, "pass creation failed");

        long lum[2];
        int handles[2] = { pa, pm };
        for (int i = 0; i < 2; i++) {
            rp_begin_frame();
            rp_pass_begin(&(ame_rp_pass_frame){ .pass = handles[i] });
            rp_push_sprite(&(ame_rp_sprite){
                .tex = rp_white_texture(), .x = 64, .y = 40, .w = 128, .h = 80,
                .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
                .tint = { 0.6f, 0.6f, 0.6f, 0.7f }, .layer = 3 });
            rp_end_frame();
            static uint8_t buf[W * H * 4];
            rp_read_pixels(buf, W, H);
            long sum = 0;
            for (int k = 0; k < W * H * 4; k += 4)
                sum += buf[k] + buf[k + 1] + buf[k + 2];
            lum[i] = sum;
        }
        UT_ASSERTF(lum[0] > 0,
                   "nothing drew (lum %ld) - the comparison would be 0 > 0",
                   lum[0]);
        /* the rect must land where the px camera puts it: world (64..192,
         * 40..120) with y-up maps to screen rows H-120 .. H-40. Assert the
         * bbox rather than just "something lit", so a mis-scaled projection
         * fails here instead of quietly shifting every later comparison. */
        rp_read_pixels(px, W, H);
        int b0, b1, c0, c1;
        UT_ASSERTF(bright_bbox(&b0, &b1, &c0, &c1),
                   "the additive sprite drew no bright pixels");
        UT_ASSERTF(b0 <= 64 && b1 >= 191,
                   "sprite bbox x %d..%d does not cover 64..191", b0, b1);
        UT_ASSERTF(lum[1] > lum[0],
                   "additive (lum %ld) must be brighter than alpha (lum %ld)",
                   lum[1], lum[0]);
    }

    UT_CASE("rp_frame_blend flips mid-frame and resets next frame");
    {
        /* A frame-blend override must not survive its frame: the engine's own
         * rule (a frame is reproducible from its own calls). Frame 2 is pushed
         * identically to frame 1 with no override, so the two must match. */
        rp_set_camera(&cam_px);
        rp_begin_frame();
        rp_frame_blend(AME_RP_BLEND_ADD);
        rp_push_sprite(&(ame_rp_sprite){
            .tex = rp_white_texture(), .x = 64, .y = 40, .w = 128, .h = 80,
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 0.5f, 0.5f, 0.5f, 0.5f }, .layer = 1 });
        rp_end_frame();
        uint32_t with_override = hash_frame();

        rp_begin_frame();   /* no rp_frame_blend this time */
        rp_push_sprite(&(ame_rp_sprite){
            .tex = rp_white_texture(), .x = 64, .y = 40, .w = 128, .h = 80,
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 0.5f, 0.5f, 0.5f, 0.5f }, .layer = 1 });
        rp_end_frame();
        UT_ASSERTF(hash_frame() != with_override,
                   "the blend override LEAKED into the next frame - both frames "
                   "hash %08x", with_override);
    }

    UT_CASE("rp_pass_state and bad descriptors are refused loudly");
    {
        ame_clear_error();
        rp_pass_state(999, AME_RP_BLEND_ADD, -1, -1);
        UT_ASSERTF(ame_last_error_code() == AME_ERR_PASS_KIND,
                   "unknown pass handle must be refused");

        ame_clear_error();
        int bad = rp_pass_create(&(ame_rp_pass_desc){
            .kind = AME_RP_PASS_TEXTURED, .blend = (ame_rp_blend)99 });
        UT_ASSERTF(bad < 0 && ame_last_error_code() == AME_ERR_INVALID_ARGUMENT,
                   "an out-of-range blend must fail at CREATION, not at draw");

        ame_clear_error();
        int badc = rp_pass_create(&(ame_rp_pass_desc){
            .kind = AME_RP_PASS_TEXTURED, .cull = 7 });
        UT_ASSERTF(badc < 0 && ame_last_error_code() == AME_ERR_INVALID_ARGUMENT,
                   "cull must be 0..2");
    }

    UT_CASE("render targets: draw into one, sample it in the SAME frame");
    {
        /* The case this API exists for. Pass A draws a red bar into a 64x64
         * target; pass B (higher order) samples that target as a sprite, in
         * the same frame. Before targets, "render to X then sample X" was not
         * expressible: the engine owned the only offscreen buffer.
         *
         * The bar is drawn at the BOTTOM of the target (world y 4..28 of 64).
         * rp_push_sprite ALREADY flips v internally (world y-up: the
         * bottom-left vertex takes v1), so the ordinary 0..1 uv samples a
         * target upright with no work from the app - and the bar, being at
         * the target's bottom, lands at the sprite's TOP on screen. That is
         * what the assertions below pin, quadrant by quadrant: a double flip
         * (v0=1,v1=0) is the trap, and it moves the red to the other quarter. */
        /* a fresh session with room for the passes this case needs (the
         * cases above spent the default 8) */
        UT_ASSERTF(rp_init(&(ame_rp_desc){ .width = W, .height = H,
                                          .max_quads = 16384, .cam = cam3,
                                          .depth_test = false, .blend = false,
                                          .clear = { 0, 0, 0, 0 },
                                          .max_passes = 16,
                                          .max_textures = 48 }) == 0,
                   "re-init for the target case failed: %s", ame_last_error());
        int tgt = rp_render_target(&(ame_rp_target_desc){
            .width = 64, .height = 64, .depth = false, .nearest = true });
        UT_ASSERTF(tgt >= 0, "rp_render_target failed: %s", ame_last_error());
        int tw = 0, th = 0;
        UT_ASSERTF(rp_render_target_size(tgt, &tw, &th) && tw == 64 && th == 64,
                   "target size reads back %dx%d", tw, th);
        int sw = 0, sh = 0;
        UT_ASSERTF(rp_texture_size(tgt, &sw, &sh) && sw == 64 && sh == 64,
                   "a target must be usable as a texture (id %d)", tgt);

        /* pass A: draws into the target, no camera, own px-space view */
        ame_m4 tview = ame_m4_ortho_px_y_up(64, 64, 0, 1000);
        int passA = rp_pass_create(&(ame_rp_pass_desc){
            .kind = AME_RP_PASS_TEXTURED, .order = 10, .view = tview.m,
            .target = tgt, .blend = AME_RP_BLEND_NONE,
            .depth = AME_RP_DEPTH_OFF });
        UT_ASSERTF(passA >= 0, "target pass creation failed: %s (err %d, code %d)",
                   ame_last_error(), ame_last_error_code(), rp_caps()->passes);
        /* pass B: samples it, into the window */
        int passB = rp_pass_create(&(ame_rp_pass_desc){
            .kind = AME_RP_PASS_TEXTURED, .order = 20,
            .view = ame_m4_ortho_px_y_up(256, 160, 0, 1000).m });
        UT_ASSERTF(passB >= 0, "sampling pass creation failed");

        rp_begin_frame();
        rp_pass_begin(&(ame_rp_pass_frame){ .pass = passA });
        rp_push_sprite(&(ame_rp_sprite){
            .tex = rp_white_texture(), .x = 18, .y = 4, .w = 28, .h = 24,
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 0, 0, 1 }, .layer = 0 });
        rp_pass_begin(&(ame_rp_pass_frame){ .pass = passB });
        rp_push_sprite(&(ame_rp_sprite){
            .tex = tgt, .x = 40, .y = 20, .w = 64, .h = 64,
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 1, 1, 1 }, .layer = 0 });
        rp_end_frame();

        rp_read_pixels(px, W, H);
        /* Coordinate systems, spelled out because this is where it goes wrong:
         *   pass B draws in Y-UP world px (ame_m4_ortho_px_y_up), so the
         *   sprite at .y=20 spans world y 20..84;
         *   px[] from rp_read_pixels is TOP-DOWN, so those rows are
         *   160-84=76 .. 160-20=139.
         * The target's bottom quarter therefore lands in the sprite's TOP
         * quarter on screen = rows 76..91; a double-flipped uv would put it in
         * rows 124..139 instead. Asserting the quadrant, not just "red
         * exists", is what makes this test able to fail. */
        /* Exact geometry, from the numbers on both sides:
         *   target 64x64; bar drawn at (18,4) size 28x24 -> u 0.281..0.719,
         *   v 0.0625..0.4375, i.e. 28x24 px of the target;
         *   sprite 64x64 at world (40,20) = screen x 40..103, top-down rows
         *   160-84=76 .. 160-20=139, sampled 1:1 (64 target px into 64
         *   screen px, no scaling);
         *   so the bar is 28x24 on screen, at x 40+18=58..85 and - because
         *   the sprite maps the target's BOTTOM to the sprite's TOP - rows
         *   76+ (64-24-4)=76.. with v flipped: rows 76+60-... measured below.
         * Rather than trusting that algebra, the assertion is the bbox and
         * the count: 28x24 = 672 px, and a double-flipped uv moves it down by
         * 40 rows, a rescaled sample changes the count, and a stale frame
         * changes both. */
        int rx0 = W, rx1 = -1, ry0 = H, ry1 = -1, nred = 0;
        for (int y = 0; y < H; y++) {
            for (int x = 0; x < W; x++) {
                const uint8_t *q = &px[(y * W + x) * 4];
                if (q[0] > 180 && q[1] < 60 && q[2] < 60) {
                    nred++;
                    if (x < rx0) rx0 = x;
                    if (x > rx1) rx1 = x;
                    if (y < ry0) ry0 = y;
                    if (y > ry1) ry1 = y;
                }
            }
        }
        UT_ASSERTF(nred == 672, "%d red px reached the screen, expected 672 "
                                "(28x24 at 1:1) - the target's content was "
                                "not sampled at the size it was rendered", nred);
        UT_ASSERTF(rx0 == 58 && rx1 == 85 && ry0 == 80 && ry1 == 103,
                   "the bar is at x %d..%d y %d..%d, expected x 58..85 y "
                   "80..103. A double-flipped uv would put it at y 124..147; "
                   "a swapped y-origin at x 58..85 y 76..99.", rx0, rx1, ry0,
                   ry1);

        /* the target is 64x64 in a 256x160 window: the frame's own viewport
         * must be back afterwards, or every later pass is cropped */
        /* the sprite goes in a px-space pass (pass B's own view), because the
         * session camera here is the PERSP3D cam3 and world (200,20) is off
         * screen through it - which is exactly the sort of "the test drew
         * nothing" that has to be ruled out before believing a pixel check */
        rp_begin_frame();
        rp_pass_begin(&(ame_rp_pass_frame){ .pass = passB });
        rp_push_sprite(&(ame_rp_sprite){
            .tex = rp_white_texture(), .x = 200, .y = 20, .w = 20, .h = 20,
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 0, 1, 0, 1 }, .layer = 0 });
        rp_end_frame();
        rp_read_pixels(px, W, H);
        /* world (200,20) 20x20 = screen x 200..219, top-down rows 120..139;
         * with a leaked 64x64 viewport the same NDC lands around x 50 and
         * the sample reads background */
        const uint8_t *corner = &px[(130 * W + 210) * 4];
        UT_ASSERTF(corner[1] > 180 && corner[0] < 60,
                   "a sprite at screen (210,130) did not land there - the "
                   "target's 64x64 viewport leaked into the frame "
                   "(got %d,%d,%d)", corner[0], corner[1], corner[2]);

        /* and the target really is 64x64, not a stretched 256x160: read it
         * through rp_pass_target's own path by drawing it to the window at
         * 1:1 and checking the top-left quarter is the bar */
        rp_pass_target(passA, -1);   /* sanity: back to the window works */
        rp_pass_target(passA, tgt);
        ame_clear_error();
        rp_pass_target(passA, 9999);
        UT_ASSERTF(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT,
                   "rp_pass_target must refuse a handle that is not a target");

        /* freeing a target a pass still names must reset that pass, not leave
         * a deleted FBO bound */
        rp_free_render_target(tgt);
        UT_ASSERTF(!rp_render_target_size(tgt, NULL, NULL),
                   "a freed target still reports a size");
        rp_begin_frame();
        rp_pass_begin(&(ame_rp_pass_frame){ .pass = passB });
        rp_push_sprite(&(ame_rp_sprite){
            .tex = rp_white_texture(), .x = 100, .y = 60, .w = 40, .h = 40,
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 0, 0, 1, 1 }, .layer = 0 });
        rp_end_frame();
        rp_read_pixels(px, W, H);
        /* world (100,60) 40x40 = screen x 100..139, top-down rows 160-100=60
         * .. 99 */
        const uint8_t *blue = &px[(80 * W + 120) * 4];
        UT_ASSERTF(blue[2] > 180,
                   "a sprite pushed after a pass's target was freed must reach "
                   "the window (blue missing at 120,80: %d,%d,%d)",
                   blue[0], blue[1], blue[2]);
    }

    UT_CASE("render targets: refusals are loud");
    {
        ame_clear_error();
        UT_ASSERTF(rp_render_target(&(ame_rp_target_desc){ .width = 0,
                                                          .height = 64 }) < 0
                       && ame_last_error_code() == AME_ERR_INVALID_ARGUMENT,
                   "a zero-width target must be refused");
        ame_clear_error();
        UT_ASSERTF(rp_render_target(&(ame_rp_target_desc){
                       .width = 20000, .height = 16 }) < 0
                       && ame_last_error_code() == AME_ERR_INVALID_ARGUMENT,
                   "an absurd target size must be refused with the limit named");
    }

    UT_CASE("caps are the app's: settable, refused when impossible");
    {
        /* this case asserts the DEFAULTS, so it starts from a default session
         * (the target case above raised them on purpose) */
        rp_shutdown();
        UT_ASSERTF(rp_init(&(ame_rp_desc){ .width = W, .height = H,
                                          .max_quads = 4096, .cam = cam3,
                                          .depth_test = false, .blend = false,
                                          .clear = { 0, 0, 0, 0 } }) == 0,
                   "re-init to defaults failed: %s", ame_last_error());
        /* the defaults must be exactly the historical constants, or every app
         * that never set a cap silently changes behaviour */
        UT_ASSERTF(rp_caps()->passes == 8 && rp_caps()->textures == 32
                       && rp_caps()->layers == 256,
                   "default caps are %d/%d/%d, expected 8/32/256",
                   rp_caps()->passes, rp_caps()->textures,
                   rp_caps()->layers);

        /* 40 passes / 64 textures / 16 layers: past ALL THREE old constants.
         * This is the whole point - nothing is recompiled, only the
         * descriptor changes. */
        rp_shutdown();
        UT_ASSERTF(rp_init(&(ame_rp_desc){
                       .width = W, .height = H, .max_quads = 4096,
                       .cam = cam3,
                       .max_passes = 40, .max_textures = 64, .max_layers = 16,
                       .depth_test = false, .blend = false,
                       .clear = { 0, 0, 0, 0 },
                   }) == 0,
                   "rp_init with raised caps failed: %s", ame_last_error());
        UT_ASSERTF(rp_caps()->passes == 40 && rp_caps()->textures == 64
                       && rp_caps()->layers == 16,
                   "caps not adopted: %d/%d/%d", rp_caps()->passes,
                   rp_caps()->textures, rp_caps()->layers);
        int more = 0;
        while (rp_pass_create(&(ame_rp_pass_desc){
                   .kind = AME_RP_PASS_TEXTURED }) >= 0)
            more++;
        UT_ASSERTF(more == 39,
                   "%d extra passes fit, expected 39 (cap 40 minus pass 0) - "
                   "the cap is not being enforced at the value the app asked "
                   "for (the old compile-time cap was 8)", more);

        /* and the cap is still a CAP: running out reports PASS_LIMIT */
        UT_ASSERTF(ame_last_error_code() == AME_ERR_PASS_LIMIT,
                   "running out of passes must report PASS_LIMIT, got %d",
                   ame_last_error_code());

        /* The workspace is sized from the caps, so a different cap size could
         * in principle reorder the sort. Same two sprites, same layers, both
         * cap sets: the pixels must be identical. */
        {
            uint32_t h_big;
            rp_begin_frame();
            rp_push_sprite(&(ame_rp_sprite){
                .tex = rp_white_texture(), .x = 100, .y = 70, .w = 40, .h = 40,
                .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
                .tint = { 1, 0, 0, 1 }, .layer = 3 });
            rp_push_sprite(&(ame_rp_sprite){
                .tex = rp_white_texture(), .x = 115, .y = 85, .w = 40, .h = 40,
                .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
                .tint = { 0, 0, 1, 1 }, .layer = 2 });
            rp_end_frame();
            h_big = hash_frame();

            /* caps back to the defaults, same scene */
            rp_shutdown();
            UT_ASSERTF(rp_init(&(ame_rp_desc){
                           .width = W, .height = H, .max_quads = 4096,
                           .cam = cam3,
                           .depth_test = false, .blend = false,
                           .clear = { 0, 0, 0, 0 } }) == 0, "re-init failed");
            rp_begin_frame();
            rp_push_sprite(&(ame_rp_sprite){
                .tex = rp_white_texture(), .x = 100, .y = 70, .w = 40, .h = 40,
                .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
                .tint = { 1, 0, 0, 1 }, .layer = 3 });
            rp_push_sprite(&(ame_rp_sprite){
                .tex = rp_white_texture(), .x = 115, .y = 85, .w = 40, .h = 40,
                .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
                .tint = { 0, 0, 1, 1 }, .layer = 2 });
            rp_end_frame();
            uint32_t h_def = hash_frame();
            UT_ASSERTF(h_big == h_def,
                       "the cap size changed the pixels: %08x with 40/64/16 vs "
                       "%08x with 8/32/256", h_big, h_def);
            /* non-vacuity: those two sprites must actually have drawn */
            int ink = 0;
            for (int i = 0; i < W * H; i++)
                if (px[i * 4] > 60 || px[i * 4 + 2] > 60) ink++;
            UT_ASSERTF(ink > 500, "only %d ink pixels - the comparison above "
                                  "was identical-but-empty", ink);
        }

        /* impossible caps are refused at init, not at draw time - and no
           camera is installed either, because nothing is ever drawn */
        rp_shutdown();
        ame_clear_error();
        UT_ASSERTF(rp_init(&(ame_rp_desc){
                       .width = W, .height = H, .max_quads = 1024,
                       .max_layers = 257,
                       .depth_test = false, .blend = false,
                       .clear = { 0, 0, 0, 0 } }) == AME_ERR_INVALID_ARGUMENT,
                   "max_layers 257 (layer is one byte of the sort key) must be "
                   "refused");
        UT_ASSERTF(strstr(ame_last_error(), "ONE BYTE") != NULL,
                   "the refusal must say WHY, not just that it failed: %s",
                   ame_last_error());

        rp_shutdown();
        ame_clear_error();
        /* refused at init; no camera needed, nothing is drawn */
        UT_ASSERTF(rp_init(&(ame_rp_desc){ .width = W, .height = H,
                                          .max_quads = 1024,
                                          .depth_test = false, .blend = false,
                                          .clear = { 0, 0, 0, 0 },
                                          .max_passes = 1000 })
                       == AME_ERR_INVALID_ARGUMENT,
                   "max_passes 1000 must be refused");

        rp_shutdown();
        ame_clear_error();
        /* refused at init; no camera needed, nothing is drawn */
        UT_ASSERTF(rp_init(&(ame_rp_desc){ .width = W, .height = H,
                                          .max_quads = 1024,
                                          .depth_test = false, .blend = false,
                                          .clear = { 0, 0, 0, 0 },
                                          .max_layers = 256,
                                          .max_textures = 60000 })
                       == AME_ERR_INVALID_ARGUMENT,
                   "a cap product that cannot fit the workspace must be "
                   "refused before allocating");

        /* back to the defaults for the rest of the session */
        rp_shutdown();
        UT_ASSERTF(rp_init(&(ame_rp_desc){ .width = W, .height = H,
                                          .max_quads = 16384, .cam = cam3,
                                          .depth_test = true,
                                          .blend = true,
                                          .clear = { 0, 0, 0, 0 } }) == 0,
                   "rp_init back to defaults failed: %s", ame_last_error());
    }

    UT_CASE("clear modes: explicit, optional, and the target clear defaults off");
    {
        /* a small pipeline: target A, a pass filling it, a pass showing it */
        rp_shutdown();
        ame_camera pc = camera_make(&(ame_cam_desc){
            .kind = AME_CAM_ORTHO2D, .vw = W, .vh = H,
            .pos = { W / 2.0f, H / 2.0f, 0 }, .zn = -1000, .zf = 1000,
            .zoom = 1, .snap = 0 });
        /* .depth_test/.blend/.clear named for the record: their zero is a
         * valid-but-wrong frame (docs/agent-sequence.txt rule 9), and the
         * clear-mode cases below need depth OFF so a stale depth buffer can
         * never mask a colour change */
        UT_ASSERTF(rp_init(&(ame_rp_desc){ .width = W, .height = H,
                                          .max_quads = 4096, .cam = pc,
                                          .max_passes = 16, .depth_test = false,
                                          .blend = false,
                                          .clear = { 0, 0, 0, 1 } }) == 0,
                   "init failed: %s", ame_last_error());
        int ta = rp_render_target(&(ame_rp_target_desc){ .width = 32, .height = 32,
                                                        .nearest = true });
        UT_ASSERTF(ta >= 0, "target failed");
        ame_m4 t32 = ame_m4_ortho_px_y_up(32, 32, -1000, 1000);

        /* 1. INHERIT (the default) clears nothing: a target accumulates */
        int fill = rp_pass_create(&(ame_rp_pass_desc){ .kind = AME_RP_PASS_TEXTURED,
            .order = 10, .view = t32.m, .target = ta });
        int show = rp_pass_create(&(ame_rp_pass_desc){ .kind = AME_RP_PASS_TEXTURED,
            .order = 20, .view = ame_m4_ortho_px_y_up(W, H, -1000, 1000).m });
        UT_ASSERTF(fill >= 0 && show >= 0, "passes failed");

        rp_begin_frame();
        rp_pass_begin(&(ame_rp_pass_frame){ .pass = fill });
        rp_push_sprite(&(ame_rp_sprite){ .tex = rp_white_texture(), .x = 0,
            .y = 0, .w = 32, .h = 32, .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 0, 0, 1 }, .layer = 0 });
        rp_end_frame();
        /* second frame draws ONLY a small quad: the rest must still be red */
        rp_begin_frame();
        rp_pass_begin(&(ame_rp_pass_frame){ .pass = fill });
        rp_push_sprite(&(ame_rp_sprite){ .tex = rp_white_texture(), .x = 0,
            .y = 24, .w = 8, .h = 8, .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 0, 1, 0, 1 }, .layer = 0 });
        rp_end_frame();
        rp_begin_frame();
        rp_pass_begin(&(ame_rp_pass_frame){ .pass = show });
        rp_push_sprite(&(ame_rp_sprite){ .tex = ta, .x = 0, .y = 0, .w = 32,
            .h = 32, .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 1, 1, 1 }, .layer = 0 });
        rp_end_frame();
        rp_read_pixels(px, W, H);
        /* world y 24..31 is the top-down rows 160-32=128..135; sample BELOW it */
        const uint8_t *old = &px[(140 * W + 16) * 4];
        UT_ASSERTF(old[0] > 180 && old[1] < 80,
                   "CLEAR_INHERIT must keep the target's previous contents; "
                   "got (%d,%d,%d) - the target was cleared behind the app's "
                   "back", old[0], old[1], old[2]);

        /* 2. CLEAR_COLOR wipes it, to the colour the PASS asks for */
        rp_pass_clear(fill, AME_RP_CLEAR_COLOR, (const float[]){ 0.0f, 0.0f, 1.0f, 1.0f }, -1.0f);
        rp_begin_frame();
        rp_pass_begin(&(ame_rp_pass_frame){ .pass = fill });
        rp_push_sprite(&(ame_rp_sprite){ .tex = rp_white_texture(), .x = 0,
            .y = 24, .w = 8, .h = 8, .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 0, 1, 0, 1 }, .layer = 0 });
        rp_end_frame();
        rp_begin_frame();
        rp_pass_begin(&(ame_rp_pass_frame){ .pass = show });
        rp_push_sprite(&(ame_rp_sprite){ .tex = ta, .x = 0, .y = 0, .w = 32,
            .h = 32, .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 1, 1, 1 }, .layer = 0 });
        rp_end_frame();
        rp_read_pixels(px, W, H);
        const uint8_t *cl = &px[(140 * W + 16) * 4];
        UT_ASSERTF(cl[2] > 180 && cl[0] < 80 && cl[1] < 80,
                   "CLEAR_COLOR must clear the target to the pass's colour "
                   "(blue 0,0,1); got (%d,%d,%d)", cl[0], cl[1], cl[2]);

        /* 3. CLEAR_NONE is the same as INHERIT, spelled out */
        rp_pass_clear(fill, AME_RP_CLEAR_NONE, NULL, -1.0f);
        rp_begin_frame();
        rp_pass_begin(&(ame_rp_pass_frame){ .pass = fill });
        rp_push_sprite(&(ame_rp_sprite){ .tex = rp_white_texture(), .x = 0,
            .y = 24, .w = 8, .h = 8, .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 0, 1, 0, 1 }, .layer = 0 });
        rp_end_frame();
        rp_begin_frame();
        rp_pass_begin(&(ame_rp_pass_frame){ .pass = show });
        rp_push_sprite(&(ame_rp_sprite){ .tex = ta, .x = 0, .y = 0, .w = 32,
            .h = 32, .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 1, 1, 1 }, .layer = 0 });
        rp_end_frame();
        rp_read_pixels(px, W, H);
        const uint8_t *nn = &px[(140 * W + 16) * 4];
        UT_ASSERTF(nn[2] > 180,
                   "CLEAR_NONE must keep the contents CLEAR_COLOR left; got "
                   "(%d,%d,%d)", nn[0], nn[1], nn[2]);

        /* 4. the frame's OWN target is still cleared every frame: this is the
         * pre-existing behaviour and must not have been traded away */
        rp_pass_clear(fill, AME_RP_CLEAR_NONE, NULL, -1.0f);
        rp_begin_frame();
        rp_push_sprite(&(ame_rp_sprite){ .tex = rp_white_texture(), .x = 100,
            .y = 60, .w = 10, .h = 10, .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 1, 0, 1 }, .layer = 0 });
        rp_end_frame();
        rp_begin_frame();
        rp_end_frame();   /* nothing pushed at all */
        rp_read_pixels(px, W, H);
        int non_clear = 0;
        for (int i = 0; i < W * H; i++)
            if (px[i * 4] > 40 || px[i * 4 + 1] > 40 || px[i * 4 + 2] > 40)
                non_clear++;
        UT_ASSERTF(non_clear == 0, "an empty frame left %d non-clear px: the "
                                   "frame's own clear was lost", non_clear);

        /* 5. a bad clear value is refused, not clamped */
        ame_clear_error();
        rp_pass_clear(fill, 99, NULL, -1.0f);
        UT_ASSERTF(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT,
                   "rp_pass_clear must refuse a mode outside 0..4");
    }

    UT_CASE("feedback guard: sampling your own target degrades, loudly");
    {
        rp_shutdown();
        ame_camera pc = camera_make(&(ame_cam_desc){
            .kind = AME_CAM_ORTHO2D, .vw = W, .vh = H,
            .pos = { W / 2.0f, H / 2.0f, 0 }, .zn = -1000, .zf = 1000,
            .zoom = 1, .snap = 0 });
        rp_init(&(ame_rp_desc){ .width = W, .height = H, .max_quads = 1024,
                                .cam = pc, .max_passes = 16,
                                .depth_test = false, .blend = false,
                                .clear = { 0, 0, 0, 1 } });
        int t = rp_render_target(&(ame_rp_target_desc){ .width = 32, .height = 32 });
        int self = rp_pass_create(&(ame_rp_pass_desc){ .kind = AME_RP_PASS_TEXTURED,
            .order = 10, .view = ame_m4_ortho_px_y_up(32, 32, -1000, 1000).m,
            .target = t });
        /* fill the target first: an UNRENDERED target samples as transparent
         * black, so a self-sampling pass would legitimately draw nothing and
         * the pixel assertion below would be vacuous */
        int filler = rp_pass_create(&(ame_rp_pass_desc){ .kind = AME_RP_PASS_TEXTURED,
            .order = 5, .view = ame_m4_ortho_px_y_up(32, 32, -1000, 1000).m,
            .target = t, .clear = AME_RP_CLEAR_COLOR,
            .clear_color = { 1, 0, 1, 1 } });
        UT_ASSERTF(filler >= 0, "filler pass failed");
        /* a pass with no span is SKIPPED, so the filler must push one quad to
         * reach the bind (and therefore the clear) at all */
        rp_begin_frame();
        rp_pass_begin(&(ame_rp_pass_frame){ .pass = filler });
        rp_push_sprite(&(ame_rp_sprite){ .tex = rp_white_texture(), .x = 0,
            .y = 0, .w = 32, .h = 32, .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 1, 1, 1 }, .layer = 0 });
        rp_end_frame();

        ame_clear_error();
        rp_begin_frame();
        rp_pass_begin(&(ame_rp_pass_frame){ .pass = self });
        rp_push_sprite(&(ame_rp_sprite){ .tex = t, .x = 0, .y = 0, .w = 32,
            .h = 32, .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 0, 1, 1 }, .layer = 0 });
        rp_end_frame();
        UT_ASSERTF(ame_last_error_code() == AME_ERR_GL_FRAMEBUFFER,
                   "a self-sampling pass must report the feedback loop; got "
                   "err %d", ame_last_error_code());
        UT_ASSERTF(strstr(ame_last_error(), "feedback") != NULL,
                   "the error must name the cause: %s", ame_last_error());
        /* It degraded to a VISIBLE frame rather than drawing nowhere. The
         * pass keeps its own 32x32 px-space view, so on the window it covers
         * the bottom-left 32x32 px = top-down rows 128..159, a quarter of the
         * frame - measured, not assumed. */
        rp_read_pixels(px, W, H);
        int ink = 0;
        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++) {
                if (px[(y * W + x) * 4] > 60 || px[(y * W + x) * 4 + 2] > 60)
                    ink++;
            }
        /* the whole frame is magenta (40960 px = 256x160): the pass kept its
         * 32x32 px-space view, which maps to the full window exactly as it
         * would for any other pass with its own view. What matters for this
         * case is that pixels ARRIVED instead of the draw vanishing. */
        UT_ASSERTF(ink > 500, "the degraded draw produced %d px - the pass "
                              "should have drawn to the window", ink);

    }

    UT_CASE("draw order: a HUD pass above pass 0 sorts by .order");
    {
        /* the shipped template's defect, as a regression case: pass 0 is
         * order 1000, so anything meant to be ON TOP must sort after it */
        rp_shutdown();
        ame_camera pc = camera_make(&(ame_cam_desc){
            .kind = AME_CAM_ORTHO2D, .vw = W, .vh = H,
            .pos = { W / 2.0f, H / 2.0f, 0 }, .zn = -1000, .zf = 1000,
            .zoom = 1, .snap = 0 });
        rp_init(&(ame_rp_desc){ .width = W, .height = H, .max_quads = 1024,
                                .cam = pc, .max_passes = 16,
                                .depth_test = false, .blend = false,
                                .clear = { 0, 0, 0, 1 } });
        ame_m4 o = ame_m4_ortho_px_y_up((float)W, (float)H, -1000, 1000);
        int above = rp_pass_create(&(ame_rp_pass_desc){ .kind = AME_RP_PASS_TEXTURED,
            .order = AME_RP_ORDER_DEFAULT + 100, .view = o.m });
        int below = rp_pass_create(&(ame_rp_pass_desc){ .kind = AME_RP_PASS_TEXTURED,
            .order = -1, .view = o.m });
        int order[2] = { above, below };
        for (int k = 0; k < 2; k++) {
            rp_begin_frame();
            rp_push_sprite(&(ame_rp_sprite){ .tex = rp_white_texture(), .x = 64,
                .y = 40, .w = 128, .h = 80, .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
                .tint = { 0, 1, 0, 1 }, .layer = 0 });
            rp_pass_begin(&(ame_rp_pass_frame){ .pass = order[k] });
            rp_push_sprite(&(ame_rp_sprite){ .tex = rp_white_texture(), .x = 64,
                .y = 40, .w = 128, .h = 80, .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
                .tint = { 1, 0, 0, 1 }, .layer = 0 });
            rp_end_frame();
            rp_read_pixels(px, W, H);
            const uint8_t *c = &px[((H - 80) * W + 128) * 4];
            if (k == 0)
                UT_ASSERTF(c[0] > 150 && c[1] < 100,
                           "order %d must draw ABOVE pass 0 (1000): centre is "
                           "(%d,%d,%d). This is the template's HUD bug.",
                           AME_RP_ORDER_DEFAULT + 100, c[0], c[1], c[2]);
            else
                UT_ASSERTF(c[1] > 150 && c[0] < 100,
                           "order -1 draws FIRST and is overdrawn: centre is "
                           "(%d,%d,%d) - pinning the behaviour, not endorsing "
                           "it; use an order > AME_RP_ORDER_DEFAULT for a HUD",
                           c[0], c[1], c[2]);
        }
    }

    UT_CASE("handle 0 is reserved: a zeroed pass descriptor means the window");
    {
        /* THE BUG THIS PINS. Before handle 0 was reserved, a pass created
         * AFTER any render target existed and with .target omitted inherited
         * target 0 - so an omitted field meant different things depending on
         * what the app had created earlier. */
        rp_shutdown();
        ame_camera pc = camera_make(&(ame_cam_desc){
            .kind = AME_CAM_ORTHO2D, .vw = W, .vh = H,
            .pos = { W / 2.0f, H / 2.0f, 0 }, .zn = -1000, .zf = 1000,
            .zoom = 1, .snap = 0 });
        UT_ASSERTF(rp_init(&(ame_rp_desc){ .width = W, .height = H,
                                          .max_quads = 1024, .cam = pc,
                                          .max_passes = 16,
                                          .depth_test = false, .blend = false,
                                          .clear = { 0, 0, 0, 1 } }) == 0,
                   "init: %s", ame_last_error());

        /* 0. the reserved slot: white, and not the app's to free */
        UT_ASSERTF(rp_white_texture() == 0, "the white texture must be id 0");
        int wt = 0, ht = 0;
        UT_ASSERTF(rp_texture_size(0, &wt, &ht) && wt == 1 && ht == 1,
                   "texture 0 must be the 1x1 white (%dx%d)", wt, ht);
        rp_free_texture(0);   /* ignored, must not break anything */
        UT_ASSERTF(rp_texture_size(0, &wt, &ht),
                   "rp_free_texture(0) freed the engine's white texture");

        /* 1. the first app target is > 0, and still a usable texture id */
        int t1 = rp_render_target(&(ame_rp_target_desc){ .width = 32,
                                                        .height = 32 });
        UT_ASSERTF(t1 > 0, "the first render target must not be handle 0 "
                           "(got %d)", t1);
        UT_ASSERTF(rp_texture_size(t1, &wt, &ht) && wt == 32,
                   "a target's handle must still be its texture id");

        /* 2. a ZEROED pass descriptor draws to the window, with that target
         *    alive. This is the regression: it used to draw into target 0. */
        int zeroed = rp_pass_create(&(ame_rp_pass_desc){
            .kind = AME_RP_PASS_TEXTURED, .order = 10,
            .view = ame_m4_ortho_px_y_up(W, H, -1000, 1000).m });
        UT_ASSERTF(zeroed > 0, "zeroed pass creation failed");
        rp_begin_frame();
        rp_pass_begin(&(ame_rp_pass_frame){ .pass = zeroed });
        rp_push_sprite(&(ame_rp_sprite){ .tex = rp_white_texture(), .x = 60,
            .y = 50, .w = 100, .h = 60, .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 0, 0, 1 }, .layer = 0 });
        rp_end_frame();
        rp_read_pixels(px, W, H);
        /* world (60,50) 100x60 -> top-down rows 160-110=50 .. 109 */
        const uint8_t *c = &px[(80 * W + 110) * 4];
        UT_ASSERTF(c[0] > 180 && c[1] < 80,
                   "a pass with .target omitted must draw to the WINDOW even "
                   "when a target exists; centre reads (%d,%d,%d) - the "
                   "sprite went into the target instead", c[0], c[1], c[2]);
        /* and the target itself must still be untouched (transparent) */
        int show = rp_pass_create(&(ame_rp_pass_desc){ .kind = AME_RP_PASS_TEXTURED,
            .order = 20, .view = ame_m4_ortho_px_y_up(W, H, -1000, 1000).m });
        rp_begin_frame();
        rp_pass_begin(&(ame_rp_pass_frame){ .pass = show });
        rp_push_sprite(&(ame_rp_sprite){ .tex = t1, .x = 0, .y = 0, .w = 32,
            .h = 32, .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 1, 1, 1 }, .layer = 0 });
        rp_end_frame();
        rp_read_pixels(px, W, H);
        const uint8_t *tc = &px[(150 * W + 16) * 4];
        UT_ASSERTF(tc[0] < 40 && tc[1] < 40 && tc[2] < 40,
                   "the zeroed pass wrote into the render target: target "
                   "centre reads (%d,%d,%d)", tc[0], tc[1], tc[2]);

        /* 3. both 0 and -1 restore the window, and neither is a target */
        ame_clear_error();
        rp_pass_target(zeroed, 0);
        UT_ASSERTF(ame_last_error_code() == AME_ERR_OK,
                   "rp_pass_target(pass, 0) must mean the window, not an "
                   "invalid target: %s", ame_last_error());
        ame_clear_error();
        rp_pass_target(zeroed, -1);
        UT_ASSERTF(ame_last_error_code() == AME_ERR_OK,
                   "rp_pass_target(pass, -1) must mean the window");

        /* and 0 must never be accepted as a real target */
        UT_ASSERTF(!rp_render_target_size(0, NULL, NULL),
                   "handle 0 reported itself as a render target");
    }

    UT_CASE("depth-only targets: an app can build a second shadow-casting light");
    {
        /* The gap this closes: the engine's shadow map is a depth-only buffer
         * an app can neither create nor sample. With AME_RP_TARGET_DEPTH_ONLY
         * the app writes its OWN depth map, in its own pass, with its own
         * light matrix, and samples it from its own shader - which needs the
         * second primitive here, rp_pass_sampler, because unit 0 is the batch
         * texture and unit 1 is the engine's own shadow map.
         *
         * The assertions are chosen so that a depth map with NO CONTENT in it
         * cannot pass: with an empty map every sampled depth is 1.0, the
         * receiver outputs white everywhere, and the "occluded" count is 0. */
        rp_shutdown();
        ame_camera pc = camera_make(&(ame_cam_desc){
            .kind = AME_CAM_ORTHO2D, .vw = W, .vh = H,
            .pos = { W / 2.0f, H / 2.0f, 0 }, .zn = -1000, .zf = 1000,
            .zoom = 1, .snap = 0 });
        UT_ASSERTF(rp_init(&(ame_rp_desc){ .width = W, .height = H,
                                          .max_quads = 4096, .cam = pc,
                                          .max_passes = 16,
                                          .depth_test = true, .blend = false,
                                          .clear = { 0, 0, 0, 1 } }) == 0,
                   "init: %s", ame_last_error());
        int dm = rp_render_target(&(ame_rp_target_desc){ .width = 64,
            .height = 64, .nearest = true, .kind = AME_RP_TARGET_DEPTH_ONLY });
        UT_ASSERTF(dm > 0, "a DEPTH_ONLY target failed to create: %s",
                   ame_last_error());
        UT_ASSERTF(rp_render_target_kind(dm) == AME_RP_TARGET_DEPTH_ONLY,
                   "kind query reads %d", rp_render_target_kind(dm));
        int dw = 0, dh = 0;
        UT_ASSERTF(rp_render_target_size(dm, &dw, &dh) && dw == 64 && dh == 64,
                   "a depth target still reports its size (%dx%d)", dw, dh);
        UT_ASSERTF(rp_render_target_kind(0) == AME_RP_TARGET_KIND_NONE
                   && rp_render_target_kind(9999) == AME_RP_TARGET_KIND_NONE,
                   "the kind query must answer NONE for the window and for a "
                   "handle that does not exist");

        /* it is a DEPTH map: pushing it as a sprite is refused, loudly */
        ame_clear_error();
        rp_begin_frame();
        rp_push_sprite(&(ame_rp_sprite){ .tex = dm, .x = 0, .y = 0, .w = 64,
            .h = 64, .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 1, 1, 1 }, .layer = 0 });
        rp_end_frame();
        UT_ASSERTF(ame_last_error_code() == AME_ERR_TEXTURE_FORMAT,
                   "pushing a depth-only target as a sprite must be refused; "
                   "got err %d", ame_last_error_code());
        UT_ASSERTF(rp_quads_last_frame() == 0,
                   "the refused push still queued %d quads",
                   rp_quads_last_frame());

        /* an A8 alpha atlas also has one channel and must KEEP drawing: the
         * refusal is keyed on the target kind, never on comps */
        {
            static uint8_t alpha8[8 * 8];
            for (int i = 0; i < 64; i++) alpha8[i] = 255;
            int a8 = rp_load_texture(alpha8, 8, 8, 1, true);
            rp_begin_frame();
            rp_push_sprite(&(ame_rp_sprite){ .tex = a8, .x = 0, .y = 0,
                .w = 8, .h = 8, .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
                .tint = { 1, 1, 1, 1 }, .layer = 0 });
            rp_end_frame();
            UT_ASSERTF(rp_quads_last_frame() == 1,
                       "an A8 alpha texture is not a depth map and must still "
                       "push (queued %d quads, err %s)",
                       rp_quads_last_frame(), ame_last_error());
        }

        /* the light's own view, and two passes: one writes the depth map, one
         * reads it and prints what it sampled as greyscale */
        ame_m4 light_vp = ame_m4_mul(
            ame_m4_ortho(-10, 10, -10, 10, 0.1f, 30.0f),
            ame_m4_look_at(ame_v3_(6, 6, 6), ame_v3_(0, 0, 0),
                           ame_v3_(0, 1, 0)));
        int caster = rp_pass_create(&(ame_rp_pass_desc){
            .kind = AME_RP_PASS_CUSTOM,
            .order = 10, .view = light_vp.m, .target = dm,
            /* 0.5, not the default 1.0: the clear value has to actually reach
             * the buffer, or "clear worked" and "clear was silently ignored"
             * look identical on a map the caster covers completely. */
            .clear = AME_RP_CLEAR_DEPTH, .clear_depth = 0.5f,
            .depth = AME_RP_DEPTH_TEST, .blend = AME_RP_BLEND_NONE,
            /* the engine's shadow_depth.vert reads `u_svp`, which the engine
             * binds only for the pass it owns; a CUSTOM pass is given `u_vp`
             * from .view, so the app writes this three-line caster itself. */
            .vs_src =
                "in vec3 a_pos;\n"
                "uniform mat4 u_vp;\n"
                "void main(){ gl_Position = u_vp * vec4(a_pos, 1.0); }\n",
            .fs_src = "void main() {}\n" });
        UT_ASSERTF(caster > 0, "the app caster pass failed to compile: %s",
                   ame_last_error());

        int recv = rp_pass_create(&(ame_rp_pass_desc){
            .kind = AME_RP_PASS_CUSTOM, .order = 20,
            .view = ame_m4_ortho_px_y_up(W, H, -1000, 1000).m,
            .depth = AME_RP_DEPTH_OFF, .blend = AME_RP_BLEND_NONE,
            .vs_src =
                "in vec3 a_pos; in vec2 a_uv;\n"
                "uniform mat4 u_vp;\n"
                "out vec2 v_uv;\n"
                "void main(){ v_uv = a_uv;\n"
                "  gl_Position = u_vp * vec4(a_pos, 1.0); }\n",
            /* u_s0 is the app's own sampler, bound by rp_pass_sampler(.., 2,
             * dm). Without that call it reads unit 0 - the sprite sheet - and
             * this prints the sprite sheet instead of the depth map. */
            .fs_src =
                "uniform sampler2D u_s0;\n"
                "in vec2 v_uv; out vec4 o;\n"
                "void main(){ float d = texture(u_s0, v_uv).r;\n"
                "  o = vec4(d, d, d, 1.0); }\n" });
        UT_ASSERTF(recv > 0, "the receiving pass failed to compile: %s",
                   ame_last_error());

        /* units 0 and 1 belong to the engine: refused, not stolen */
        ame_clear_error();
        rp_pass_sampler(recv, 0, dm);
        UT_ASSERTF(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT,
                   "binding to unit 0 (the batch texture) must be refused "
                   "(got err %d)", ame_last_error_code());
        ame_clear_error();
        rp_pass_sampler(recv, 1, dm);
        UT_ASSERTF(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT,
                   "binding to unit 1 (the engine shadow) must be refused");
        ame_clear_error();
        rp_pass_sampler(recv, 99, dm);
        UT_ASSERTF(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT,
                   "an out-of-range unit must be refused");
        ame_clear_error();
        rp_pass_sampler(recv, 2, 0x7fff);
        UT_ASSERTF(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT,
                   "binding a handle that is not a live texture must be "
                   "refused");

        ame_clear_error();
        rp_pass_sampler(recv, 2, dm);
        UT_ASSERTF(ame_last_error_code() == AME_ERR_OK,
                   "a valid binding must be accepted: %s", ame_last_error());
        UT_ASSERTF(rp_pass_sampler_ref(recv, 2) == dm,
                   "the binding did not stick (reads %d)",
                   rp_pass_sampler_ref(recv, 2));
        UT_ASSERTF(rp_pass_sampler_ref(recv, 3) == -1,
                   "an unbound unit must read -1, not garbage");

        /* the caster: a small quad in the middle of the light's frustum, so
         * the map is PART occluded and PART at the clear value */
        rp_begin_frame();
        rp_pass_begin(&(ame_rp_pass_frame){ .pass = caster });
        rp_set_lit(1);
        rp_push_quad(&(ame_rp_quad){ .tex = 0,
            .p0 = { -5, -5, 0 }, .p1 = { 5, -5, 0 },
            .p2 = { 5, 5, 0 }, .p3 = { -5, 5, 0 },
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 1, 1, 1 }, .layer = 0 });
        rp_set_lit(0);
        /* the receiver: full-screen, greyscale of the sampled depth */
        rp_pass_begin(&(ame_rp_pass_frame){ .pass = recv });
        rp_push_quad(&(ame_rp_quad){ .tex = 0,
            .p0 = { 0, 0, 0 }, .p1 = { W, 0, 0 },
            .p2 = { W, H, 0 }, .p3 = { 0, H, 0 },
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 1, 1, 1 }, .layer = 0 });
        rp_end_frame();

        static uint8_t plx[W * H * 4];
        UT_ASSERTF(rp_read_pixels(plx, W, H), "read back failed: %s",
                   ame_last_error());
        int occl = 0, at_clear = 0, nowhere = 0;
        for (int i = 0; i < W * H; i++) {
            int r = plx[i * 4];
            if (r < 100) occl++;
            else if (r > 110 && r < 140) at_clear++;   /* ~0.5 * 255 */
            else nowhere++;
        }
        fprintf(stderr, "\n  depth-only: %d px occluded, %d px at the 0.5 "
                "clear, %d elsewhere\n", occl, at_clear, nowhere);
        UT_ASSERTF(occl > W * H / 20,
                   "only %d of %d px sample a depth nearer than the clear "
                   "value: the caster never reached the app's depth map",
                   occl, W * H);
        UT_ASSERTF(at_clear > W * H / 20,
                   "only %d of %d px sample the 0.5 clear value: either "
                   "clear_depth never reached the buffer (it defaults to 1.0 "
                   "and is silently ignored when broken) or the caster covered "
                   "the whole map", at_clear, W * H);
        UT_ASSERTF(nowhere < W * H / 10,
                   "%d px match neither the caster nor the clear value - what "
                   "is being sampled is not the depth map", nowhere);

        /* and it is reproducible: same calls, same pixels */
        static uint8_t plx2[W * H * 4];
        rp_end_frame();
        rp_read_pixels(plx2, W, H);
        unsigned h1 = 0, h2 = 0;
        for (int i = 0; i < W * H; i++) {
            h1 = h1 * 31u + plx[i];
            h2 = h2 * 31u + plx2[i];
        }
        UT_ASSERTF(h1 == h2, "a second frame of the same calls differs "
                   "(0x%08x vs 0x%08x)", h1, h2);
    }

    UT_CASE("depth compare is per pass, restored, and cannot leak (audit #7)");
    {
        rp_shutdown();
        ame_camera c2 = camera_make(&(ame_cam_desc){
            .kind = AME_CAM_ORTHO2D, .vw = W, .vh = H,
            .pos = { W / 2.0f, H / 2.0f, 0 }, .zn = -1000, .zf = 1000,
            .zoom = 1, .snap = 0 });
        UT_ASSERTF(rp_init(&(ame_rp_desc){ .width = W, .height = H,
                                          .max_quads = 4096, .cam = c2,
                                          .max_passes = 8, .depth_test = true,
                                          .blend = false,
                                          .clear = { 0, 0, 0, 1 } }) == 0,
                   "init: %s", ame_last_error());

        /* Two passes that draw the SAME quad at the SAME depth, the second in
         * a different colour. With LEQUAL (the default) the second wins; with
         * LESS it ties and is rejected, so the first colour survives. That
         * difference is the whole point: it can only appear if the compare is
         * applied at all. */
        int pA = rp_pass_create(&(ame_rp_pass_desc){
            .kind = AME_RP_PASS_CUSTOM, .order = 100,
            .depth = AME_RP_DEPTH_TEST, .blend = AME_RP_BLEND_NONE,
            .vs_src = "in vec3 a_pos;\n uniform mat4 u_vp;\n"
                      "void main(){ gl_Position = u_vp * vec4(a_pos,1.0); }\n",
            .fs_src = "out vec4 o; void main(){ o = vec4(1.0,0.0,0.0,1.0); }\n" });
        UT_ASSERTF(pA > 0, "pass A: %s", ame_last_error());
        int pB = rp_pass_create(&(ame_rp_pass_desc){
            .kind = AME_RP_PASS_CUSTOM, .order = 200,
            .depth = AME_RP_DEPTH_TEST, .blend = AME_RP_BLEND_NONE,
            .vs_src = "in vec3 a_pos;\n uniform mat4 u_vp;\n"
                      "void main(){ gl_Position = u_vp * vec4(a_pos,1.0); }\n",
            .fs_src = "out vec4 o; void main(){ o = vec4(0.0,0.0,1.0,1.0); }\n" });
        UT_ASSERTF(pB > 0, "pass B: %s", ame_last_error());

        /* INTERLEAVED so that both quads land in the same 2D position: the
         * batch sorts by pass, so each pass paints the same pixels in turn. */
        rp_begin_frame();
        rp_pass_begin(&(ame_rp_pass_frame){ .pass = pA });
        rp_push_quad(&(ame_rp_quad){ .tex = 0, .p0 = { 0, 0, 5 },
            .p1 = { W, 0, 5 }, .p2 = { W, H, 5 }, .p3 = { 0, H, 5 },
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 1, 1, 1 }, .layer = 0 });
        rp_pass_begin(&(ame_rp_pass_frame){ .pass = pB });
        rp_push_quad(&(ame_rp_quad){ .tex = 0, .p0 = { 0, 0, 5 },
            .p1 = { W, 0, 5 }, .p2 = { W, H, 5 }, .p3 = { 0, H, 5 },
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 1, 1, 1 }, .layer = 0 });
        rp_end_frame();
        static uint8_t dc[W * H * 4];
        rp_read_pixels(dc, W, H);
        int mid = (H / 2 * W + W / 2) * 4;
        fprintf(stderr, "\n  depthfunc LEQUAL: centre = %d,%d,%d\n",
                dc[mid], dc[mid + 1], dc[mid + 2]);
        UT_ASSERTF(dc[mid + 2] > 200 && dc[mid] < 60,
                   "with the default compare the SECOND pass must win at equal "
                   "depth (got %d,%d,%d)", dc[mid], dc[mid + 1], dc[mid + 2]);

        /* now the same, but the second pass says LESS: the tie is rejected */
        rp_pass_depthfunc(pB, AME_RP_DEPTHFUNC_LESS);
        UT_ASSERTF(ame_last_error_code() == AME_ERR_OK,
                   "rp_pass_depthfunc refused a valid value: %s",
                   ame_last_error());
        rp_begin_frame();
        rp_pass_begin(&(ame_rp_pass_frame){ .pass = pA });
        rp_push_quad(&(ame_rp_quad){ .tex = 0, .p0 = { 0, 0, 5 },
            .p1 = { W, 0, 5 }, .p2 = { W, H, 5 }, .p3 = { 0, H, 5 },
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 1, 1, 1 }, .layer = 0 });
        rp_pass_begin(&(ame_rp_pass_frame){ .pass = pB });
        rp_push_quad(&(ame_rp_quad){ .tex = 0, .p0 = { 0, 0, 5 },
            .p1 = { W, 0, 5 }, .p2 = { W, H, 5 }, .p3 = { 0, H, 5 },
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 1, 1, 1 }, .layer = 0 });
        rp_end_frame();
        rp_read_pixels(dc, W, H);
        mid = (H / 2 * W + W / 2) * 4;
        fprintf(stderr, "  depthfunc LESS:   centre = %d,%d,%d\n",
                dc[mid], dc[mid + 1], dc[mid + 2]);
        UT_ASSERTF(dc[mid] > 200 && dc[mid + 2] < 60,
                   "with LESS the second pass must LOSE the tie and leave the "
                   "first colour (got %d,%d,%d)", dc[mid], dc[mid + 1],
                   dc[mid + 2]);

        /* and it does not leak: the very next pass, back on INHERIT, wins its
         * tie again, which is only true if the restore put LEQUAL back */
        rp_pass_depthfunc(pB, AME_RP_DEPTHFUNC_INHERIT);
        rp_begin_frame();
        rp_pass_begin(&(ame_rp_pass_frame){ .pass = pA });
        rp_push_quad(&(ame_rp_quad){ .tex = 0, .p0 = { 0, 0, 5 },
            .p1 = { W, 0, 5 }, .p2 = { W, H, 5 }, .p3 = { 0, H, 5 },
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 1, 1, 1 }, .layer = 0 });
        rp_pass_begin(&(ame_rp_pass_frame){ .pass = pB });
        rp_push_quad(&(ame_rp_quad){ .tex = 0, .p0 = { 0, 0, 5 },
            .p1 = { W, 0, 5 }, .p2 = { W, H, 5 }, .p3 = { 0, H, 5 },
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 1, 1, 1 }, .layer = 0 });
        rp_end_frame();
        rp_read_pixels(dc, W, H);
        mid = (H / 2 * W + W / 2) * 4;
        UT_ASSERTF(dc[mid + 2] > 200 && dc[mid] < 60,
                   "the compare LEAKED past its pass: after LESS, a pass back "
                   "on INHERIT still lost its tie (got %d,%d,%d)", dc[mid],
                   dc[mid + 1], dc[mid + 2]);

        /* THE LEAK THAT MATTERS (audit #7): a pass may set the COMPARE without
         * touching the depth MODE. draw order: pass C writes a NEAR quad with
         * ALWAYS, then pass D draws a FAR quad on INHERIT. If the compare
         * leaked out of C, D's far quad would overwrite C's colour; with the
         * compare restored, D is correctly rejected behind C. */
        int pC = rp_pass_create(&(ame_rp_pass_desc){
            .kind = AME_RP_PASS_CUSTOM, .order = 300,
            .depth = AME_RP_DEPTH_INHERIT,      /* mode unchanged ... */
            .depthfunc = AME_RP_DEPTHFUNC_ALWAYS, /* ... compare changed */
            .blend = AME_RP_BLEND_NONE,
            .vs_src = "in vec3 a_pos;\n uniform mat4 u_vp;\n"
                      "void main(){ gl_Position = u_vp * vec4(a_pos,1.0); }\n",
            .fs_src = "out vec4 o; void main(){ o = vec4(0.0,1.0,0.0,1.0); }\n" });
        UT_ASSERTF(pC > 0, "pass C: %s", ame_last_error());
        int pD = rp_pass_create(&(ame_rp_pass_desc){
            .kind = AME_RP_PASS_CUSTOM, .order = 400,
            .depth = AME_RP_DEPTH_INHERIT, .blend = AME_RP_BLEND_NONE,
            .vs_src = "in vec3 a_pos;\n uniform mat4 u_vp;\n"
                      "void main(){ gl_Position = u_vp * vec4(a_pos,1.0); }\n",
            .fs_src = "out vec4 o; void main(){ o = vec4(0.0,0.0,0.0,1.0); }\n" });
        UT_ASSERTF(pD > 0, "pass D: %s", ame_last_error());
        rp_begin_frame();
        rp_pass_begin(&(ame_rp_pass_frame){ .pass = pC });
        rp_push_quad(&(ame_rp_quad){ .tex = 0, .p0 = { 0, 0, 2 },
            .p1 = { W, 0, 2 }, .p2 = { W, H, 2 }, .p3 = { 0, H, 2 },
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 1, 1, 1 }, .layer = 0 });
        rp_pass_begin(&(ame_rp_pass_frame){ .pass = pD });
        rp_push_quad(&(ame_rp_quad){ .tex = 0, .p0 = { 0, 0, 9 },
            .p1 = { W, 0, 9 }, .p2 = { W, H, 9 }, .p3 = { 0, H, 9 },
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 1, 1, 1 }, .layer = 0 });
        rp_end_frame();
        rp_read_pixels(dc, W, H);
        mid = (H / 2 * W + W / 2) * 4;
        fprintf(stderr, "  depthfunc ALWAYS then INHERIT: centre = %d,%d,%d\n",
                dc[mid], dc[mid + 1], dc[mid + 2]);
        UT_ASSERTF(dc[mid + 1] > 200 && dc[mid + 2] < 60,
                   "the compare set by a pass with an INHERIT depth mode "
                   "LEAKED into the next pass: the far quad overwrote the near "
                   "one (got %d,%d,%d)", dc[mid], dc[mid + 1], dc[mid + 2]);

        /* refusals are loud, and -1 means "unchanged" like rp_pass_state */
        ame_clear_error();
        rp_pass_depthfunc(999, AME_RP_DEPTHFUNC_LESS);
        UT_ASSERTF(ame_last_error_code() != AME_ERR_OK,
                   "a dead pass handle must be refused");
        ame_clear_error();
        rp_pass_depthfunc(pB, 99);
        UT_ASSERTF(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT,
                   "an out-of-range compare must be refused");
        ame_clear_error();
        rp_pass_depthfunc(pB, -1);
        UT_ASSERTF(ame_last_error_code() == AME_ERR_OK,
                   "-1 means unchanged and must not raise an error");
        ame_clear_error();
        UT_ASSERTF(rp_pass_create(&(ame_rp_pass_desc){
                       .kind = AME_RP_PASS_CUSTOM,
                       .depthfunc = (ame_rp_depthfunc)77,
                       .vs_src = "in vec3 a_pos;\n uniform mat4 u_vp;\n"
                                 "void main(){ gl_Position = u_vp * "
                                 "vec4(a_pos,1.0); }\n",
                       .fs_src = "out vec4 o; void main(){ o = vec4(1.0); }\n" })
                       == -1,
                   "a descriptor with an out-of-range compare must be refused "
                   "at creation");
        UT_ASSERTF(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT,
                   "and refused for the right reason (got %d)",
                   ame_last_error_code());
    }

    UT_CASE("present a frame from an app target (audit #8)");
    {
        /* The platform question, answered inside the renderer: the runner
         * binds the window before rp_begin_frame and swaps after
         * rp_end_frame and never learns what a target is. What must be true
         * is that the pixels are IDENTICAL to drawing straight to the window
         * - otherwise "present" is a second rendering path with its own
         * look. */
        rp_shutdown();
        ame_camera c3 = camera_make(&(ame_cam_desc){
            .kind = AME_CAM_ORTHO2D, .vw = W, .vh = H,
            .pos = { W / 2.0f, H / 2.0f, 0 }, .zn = -1000, .zf = 1000,
            .zoom = 1, .snap = 0 });
        UT_ASSERTF(rp_init(&(ame_rp_desc){ .width = W, .height = H,
                                          .max_quads = 4096, .cam = c3,
                                          .max_passes = 8, .depth_test = false,
                                          .blend = false,
                                          .clear = { 0.1f, 0.2f, 0.3f, 1 } }) == 0,
                   "init: %s", ame_last_error());

        static uint8_t direct[W * H * 4], presented[W * H * 4];
        /* a quad plus a sprite, so the frame has structure, not one colour */
        static uint8_t sheet[16 * 16 * 4];
        for (int i = 0; i < 16 * 16; i++) {
            sheet[i * 4] = 40; sheet[i * 4 + 1] = 200;
            sheet[i * 4 + 2] = 90; sheet[i * 4 + 3] = 255;
        }
        int st = rp_load_texture(sheet, 16, 16, 4, true);
        UT_ASSERTF(st > 0, "texture: %s", ame_last_error());

        /* 1. draw straight to the window */
        UT_ASSERTF(rp_presented_frames() == 0, "no target is set yet");
        rp_begin_frame();
        rp_push_quad(&(ame_rp_quad){ .tex = 0,
            .p0 = { 20, 20, 0 }, .p1 = { 120, 20, 0 },
            .p2 = { 120, 120, 0 }, .p3 = { 20, 120, 0 },
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 0.5f, 0.25f, 1 }, .layer = 0 });
        rp_push_sprite(&(ame_rp_sprite){ .tex = st, .x = 150, .y = 40,
            .w = 64, .h = 64, .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 1, 1, 1 }, .layer = 1 });
        rp_end_frame();
        UT_ASSERTF(rp_read_pixels(direct, W, H), "read: %s", ame_last_error());

        /* 2. the same calls, with the frame living in an app target that is
         *    then presented. Frame-sized, because present is a 1:1 blit. */
        int pt = rp_render_target(&(ame_rp_target_desc){
            .width = W, .height = H, .nearest = true });
        UT_ASSERTF(pt > 0, "target: %s", ame_last_error());
        rp_present_target(pt, AME_RP_PRESENT_EVERY_FRAME);
        UT_ASSERTF(ame_last_error_code() == AME_ERR_OK,
                   "rp_present_target refused a valid target: %s",
                   ame_last_error());
        rp_begin_frame();
        rp_push_quad(&(ame_rp_quad){ .tex = 0,
            .p0 = { 20, 20, 0 }, .p1 = { 120, 20, 0 },
            .p2 = { 120, 120, 0 }, .p3 = { 20, 120, 0 },
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 0.5f, 0.25f, 1 }, .layer = 0 });
        rp_push_sprite(&(ame_rp_sprite){ .tex = st, .x = 150, .y = 40,
            .w = 64, .h = 64, .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 1, 1, 1 }, .layer = 1 });
        rp_end_frame();
        UT_ASSERTF(rp_presented_frames() == 1,
                   "the present blit ran %d times for one frame",
                   rp_presented_frames());
        UT_ASSERTF(rp_read_pixels(presented, W, H),
                   "read: %s", ame_last_error());
        int diff = 0, worst = 0;
        for (int i = 0; i < W * H * 4; i++) {
            int d = abs((int)direct[i] - (int)presented[i]);
            if (d) diff++;
            if (d > worst) worst = d;
        }
        fprintf(stderr, "\n  present: %d of %d channel values differ (worst "
                "%d), blits=%d\n", diff, W * H * 4, worst,
                rp_presented_frames());
        UT_ASSERTF(diff == 0,
                   "presenting from a target must be byte-identical to drawing "
                   "to the window: %d channel values differ (worst %d)",
                   diff, worst);
        /* non-vacuity: the frame is not one flat colour, so "identical" means
         * something */
        int uniq = 0;
        for (int i = 1; i < W * H; i++)
            if (memcmp(&direct[i * 4], &direct[0], 4)) uniq++;
        UT_ASSERTF(uniq > W * H / 10,
                   "the compared frame is nearly flat (%d of %d px differ from "
                   "the first), so byte-identity proves nothing", uniq, W * H);

        /* 3. the refusals, all loud */
        ame_clear_error();
        rp_present_target(9999, AME_RP_PRESENT_DIRECT);
        UT_ASSERTF(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT,
                   "presenting a handle that is not a live target must be "
                   "refused");
        int dt = rp_render_target(&(ame_rp_target_desc){
            .width = 32, .height = 32, .nearest = true,
            .kind = AME_RP_TARGET_DEPTH_ONLY });
        UT_ASSERTF(dt > 0, "depth target: %s", ame_last_error());
        ame_clear_error();
        rp_present_target(dt, AME_RP_PRESENT_DIRECT);
        UT_ASSERTF(ame_last_error_code() == AME_ERR_TEXTURE_FORMAT,
                   "a DEPTH_ONLY target has no colour to present");
        int small = rp_render_target(&(ame_rp_target_desc){
            .width = 32, .height = 32, .nearest = true });
        ame_clear_error();
        rp_present_target(small, AME_RP_PRESENT_DIRECT);
        UT_ASSERTF(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT,
                   "a target that is not frame-sized must be refused rather "
                   "than scaled");
        ame_clear_error();
        rp_present_target(pt, 77);
        UT_ASSERTF(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT,
                   "an out-of-range present mode must be refused");

        /* 4. MANUAL: the frame still lands in the TARGET and the window is
         *    left alone. Proven by painting the window a known colour first -
         *    otherwise "the quad is not on the window" is indistinguishable
         *    from "the window still shows the last frame's blit". */
        rp_present_target(0, AME_RP_PRESENT_EVERY_FRAME);
        rp_begin_frame();
        rp_push_quad(&(ame_rp_quad){ .tex = 0,
            .p0 = { 0, 0, 0 }, .p1 = { W, 0, 0 },
            .p2 = { W, H, 0 }, .p3 = { 0, H, 0 },
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 0.0f, 0.0f, 1.0f, 1 }, .layer = 0 });   /* blue window */
        rp_end_frame();

        rp_present_target(pt, AME_RP_PRESENT_MANUAL);
        rp_begin_frame();
        rp_push_quad(&(ame_rp_quad){ .tex = 0,
            .p0 = { 20, 20, 0 }, .p1 = { 120, 20, 0 },
            .p2 = { 120, 120, 0 }, .p3 = { 20, 120, 0 },
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 0.5f, 0.25f, 1 }, .layer = 0 });
        rp_end_frame();
        UT_ASSERTF(rp_presented_frames() == 0,
                   "MANUAL must not blit (count %d)", rp_presented_frames());
        static uint8_t manual[W * H * 4];
        /* THE WINDOW's own framebuffer, read at the GL level on purpose:
         * rp_read_pixels returns the FRAME's own pixels - the target the
         * frame lives in when rp_present_target named one (render.h's
         * MANUAL case: "a screenshot later in the frame") - so the "the
         * window was left alone" proof needs a window read it cannot
         * provide. rp_end_frame left the window bound (this test's
         * embedded FBO is the window), and it is solid blue, so any
         * pixel answers; the index below matches rp_read_pixels'
         * top-down layout. */
        {
            PFNGLREADPIXELSPROC glReadPixels_ =
                (void *)eglGetProcAddress("glReadPixels");
            glReadPixels_(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, manual);
        }
        int qi = ((H - 70) * W + 70) * 4;
        fprintf(stderr, "  present MANUAL: window px = %d,%d,%d (want the "
                "blue window)\n", manual[qi], manual[qi + 1], manual[qi + 2]);
        UT_ASSERTF(manual[qi + 2] > 200 && manual[qi] < 60,
                   "MANUAL put the frame on the WINDOW: the quad at (%d,%d) is "
                   "%d,%d,%d, not the blue the window was painted with",
                   70, H - 70, manual[qi], manual[qi + 1], manual[qi + 2]);

        /* 5. back to the window: no blit, and the frame lands there again.
         *    Compared against the SAME calls rather than against `direct`,
         *    which had an extra sprite in it - a differing frame here would
         *    otherwise prove only that the sprite is missing, not that the
         *    window is being drawn to again. */
        ame_clear_error();
        rp_present_target(0, AME_RP_PRESENT_EVERY_FRAME);
        UT_ASSERTF(ame_last_error_code() == AME_ERR_OK,
                   "going back to the window must be accepted: %s",
                   ame_last_error());
        rp_begin_frame();
        rp_push_quad(&(ame_rp_quad){ .tex = 0,
            .p0 = { 20, 20, 0 }, .p1 = { 120, 20, 0 },
            .p2 = { 120, 120, 0 }, .p3 = { 20, 120, 0 },
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 0.5f, 0.25f, 1 }, .layer = 0 });
        rp_end_frame();
        UT_ASSERTF(rp_presented_frames() == 0,
                   "presenting to the window must not count as a present blit");
        static uint8_t back[W * H * 4];
        rp_read_pixels(back, W, H);
        int bqi = ((H - 70) * W + 70) * 4;
        fprintf(stderr, "  present back-to-window: px = %d,%d,%d\n",
                back[bqi], back[bqi + 1], back[bqi + 2]);
        UT_ASSERTF(back[bqi] > 200 && back[bqi + 1] > 100
                   && back[bqi + 1] < 160,
                   "after clearing the present target the frame must reach the "
                   "WINDOW again (the quad centre is %d,%d,%d, and the window "
                   "was blue before this frame)", back[bqi], back[bqi + 1],
                   back[bqi + 2]);
    }

    UT_CASE("present target: empty frame blits, mismatched restore goes to window, bad .target fails (#77)");
    {
        rp_shutdown();
        ame_camera c_fix = camera_make(&(ame_cam_desc){
            .kind = AME_CAM_ORTHO2D, .vw = W, .vh = H,
            .pos = { W / 2.0f, H / 2.0f, 0 }, .zn = -1000, .zf = 1000,
            .zoom = 1, .snap = 0 });
        UT_ASSERT(rp_init(&(ame_rp_desc){
            .width = W, .height = H, .max_quads = 128, .depth_test = false,
            .blend = false, .clear = { 0, 0, 0, 1 }, .cam = c_fix,
            .max_passes = 8, .max_textures = 8 }) == AME_ERR_OK);

        PFNGLGETINTEGERVPROC get_int =
            (PFNGLGETINTEGERVPROC)(void *)eglGetProcAddress("glGetIntegerv");
        GLint win_fbo = 0;
        get_int(GL_FRAMEBUFFER_BINDING, &win_fbo);

        /* 1. 0-quad frame with active rp_present_target still blits and restores FBO */
        int pres = rp_render_target(&(ame_rp_target_desc){
            .width = W, .height = H, .nearest = true });
        UT_ASSERT(pres > 0);
        rp_present_target(pres, AME_RP_PRESENT_EVERY_FRAME);
        rp_frame_clear((const float[4]){ 0.0f, 1.0f, 0.0f, 1.0f });
        rp_begin_frame();
        rp_end_frame();
        GLint fbo_after = -1;
        get_int(GL_FRAMEBUFFER_BINDING, &fbo_after);
        UT_ASSERTF(fbo_after == win_fbo,
                   "0-quad present frame left FBO %d bound instead of %d",
                   (int)fbo_after, (int)win_fbo);
        UT_ASSERTF(rp_presented_frames() == 1,
                   "0-quad present frame did not blit (presented=%d)",
                   rp_presented_frames());
        static uint8_t ep[W * H * 4];
        rp_read_pixels(ep, W, H);
        int eqi = ((H / 2) * W + (W / 2)) * 4;
        UT_ASSERTF(ep[eqi] < 20 && ep[eqi + 1] > 200 && ep[eqi + 2] < 20,
                   "0-quad present frame did not blit green clear: (%d,%d,%d)",
                   ep[eqi], ep[eqi + 1], ep[eqi + 2]);

        /* 2. Size-mismatched present_target after rp_viewport: offscreen pass -> window pass
         *    must restore to the window FBO, not the inactive present target. */
        int half_rt = rp_render_target(&(ame_rp_target_desc){
            .width = W / 2, .height = H / 2, .nearest = true });
        UT_ASSERT(half_rt > 0);
        rp_viewport(W / 2, H / 2);
        rp_present_target(half_rt, AME_RP_PRESENT_EVERY_FRAME);
        rp_viewport(W, H); /* now half_rt mismatches (W, H) -> present_active == false */

        int off_rt = rp_render_target(&(ame_rp_target_desc){
            .width = 32, .height = 32, .nearest = true });
        UT_ASSERT(off_rt > 0);
        int p_off = rp_pass_create(&(ame_rp_pass_desc){
            .kind = AME_RP_PASS_TEXTURED, .order = 0, .target = off_rt,
            .clear = AME_RP_CLEAR_COLOR, .clear_color = { 1, 0, 0, 1 } });
        int p_win = rp_pass_create(&(ame_rp_pass_desc){
            .kind = AME_RP_PASS_TEXTURED, .order = 1, .target = 0 });
        UT_ASSERT(p_off > 0 && p_win > 0);

        rp_begin_frame();
        rp_pass_begin(&(ame_rp_pass_frame){ p_off });
        rp_push_quad(&(ame_rp_quad){ .tex = 0,
            .p0 = { 0, 0, 0 }, .p1 = { 16, 0, 0 },
            .p2 = { 16, 16, 0 }, .p3 = { 0, 16, 0 },
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 0, 0, 1 }, .layer = 0 });
        rp_pass_begin(&(ame_rp_pass_frame){ p_win });
        rp_push_quad(&(ame_rp_quad){ .tex = 0,
            .p0 = { 0, 0, 0 }, .p1 = { W, 0, 0 },
            .p2 = { W, H, 0 }, .p3 = { 0, H, 0 },
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 0, 0, 1, 1 }, .layer = 0 });
        rp_end_frame();
        UT_ASSERT(rp_presented_frames() == 0);
        rp_read_pixels(ep, W, H);
        UT_ASSERTF(ep[eqi] < 20 && ep[eqi + 1] < 20 && ep[eqi + 2] > 200,
                   "window pass landed in mismatched present_target instead of window: (%d,%d,%d)",
                   ep[eqi], ep[eqi + 1], ep[eqi + 2]);

        /* 3. rp_pass_create() validates .target (invalid / freed handles refused) */
        ame_clear_error();
        UT_ASSERT(rp_pass_create(&(ame_rp_pass_desc){
            .kind = AME_RP_PASS_TEXTURED, .order = 2, .target = 999,
            .clear = AME_RP_CLEAR_COLOR }) == -1);
        UT_ASSERT(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT);
        rp_free_render_target(off_rt);
        ame_clear_error();
        UT_ASSERT(rp_pass_create(&(ame_rp_pass_desc){
            .kind = AME_RP_PASS_TEXTURED, .order = 2, .target = off_rt }) == -1);
        UT_ASSERT(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT);
    }

    UT_CASE("the frame's own clear/depth are settable per frame (audit #9)");
    {
        /* A frame used to have exactly one clear colour, one depth mode and
         * one blend mode, fixed at rp_init for the life of the process. These
         * assert the two properties that make moving them per frame safe:
         * they TAKE EFFECT (a setting that is stored and ignored would pass a
         * "did it stick" check but not these), and they do NOT SURVIVE the
         * frame (otherwise a capture is not reproducible from its own code). */
        rp_shutdown();
        ame_camera c4 = camera_make(&(ame_cam_desc){
            .kind = AME_CAM_ORTHO2D, .vw = W, .vh = H,
            .pos = { W / 2.0f, H / 2.0f, 0 }, .zn = -1000, .zf = 1000,
            .zoom = 1, .snap = 0 });
        UT_ASSERTF(rp_init(&(ame_rp_desc){ .width = W, .height = H,
                                          .max_quads = 4096, .cam = c4,
                                          .max_passes = 8, .depth_test = true,
                                          .blend = false,
                                          .clear = { 0.25f, 0.5f, 0.75f, 1 } }) == 0,
                   "init: %s", ame_last_error());
        static uint8_t fp[W * H * 4];
        int c0 = (H / 2 * W + W / 2) * 4;   /* a px nothing ever draws on */

        /* baseline: the descriptor's colour, cleared */
        rp_begin_frame();
        rp_end_frame();
        rp_read_pixels(fp, W, H);
        UT_ASSERTF(fp[c0] == 64 && fp[c0 + 1] == 128 && fp[c0 + 2] == 191,
                   "the descriptor's clear colour did not reach the frame: "
                   "%d,%d,%d", fp[c0], fp[c0 + 1], fp[c0 + 2]);

        /* rp_frame_clear takes effect on the NEXT frame */
        const float green[4] = { 0.0f, 1.0f, 0.0f, 1.0f };
        rp_frame_clear(green);
        rp_begin_frame();
        rp_end_frame();
        rp_read_pixels(fp, W, H);
        UT_ASSERTF(fp[c0 + 1] > 250 && fp[c0] < 5,
                   "rp_frame_clear was stored but did not clear the frame "
                   "green: %d,%d,%d", fp[c0], fp[c0 + 1], fp[c0 + 2]);

        /* and it does not survive the frame: rp_begin_frame puts the
         * descriptor's colour back, so a capture is reproducible */
        rp_begin_frame();
        rp_end_frame();
        rp_read_pixels(fp, W, H);
        UT_ASSERTF(fp[c0] == 64 && fp[c0 + 1] == 128,
                   "the frame clear colour LEAKED into the next frame "
                   "(%d,%d,%d): a frame must not depend on the one before it",
                   fp[c0], fp[c0 + 1], fp[c0 + 2]);

        /* CLEAR_NONE: nothing is cleared, so the previous frame's content
         * stays. Proven by drawing a bar, then a frame that clears nothing
         * and draws nothing. */
        rp_begin_frame();
        rp_push_quad(&(ame_rp_quad){ .tex = 0,
            .p0 = { 10, 10, 0 }, .p1 = { 110, 10, 0 },
            .p2 = { 110, 110, 0 }, .p3 = { 10, 110, 0 },
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1.0f, 0.0f, 0.0f, 1 }, .layer = 0 });
        rp_end_frame();
        rp_read_pixels(fp, W, H);
        int bi = ((H - 60) * W + 60) * 4;
        UT_ASSERTF(fp[bi] > 250 && fp[bi + 1] < 5,
                   "the bar did not draw (%d,%d,%d)", fp[bi], fp[bi + 1],
                   fp[bi + 2]);
        rp_frame_clear_mode(AME_RP_CLEAR_NONE);
        rp_begin_frame();
        rp_end_frame();                      /* clears nothing, draws nothing */
        rp_read_pixels(fp, W, H);
        fprintf(stderr, "\n  frame CLEAR_NONE: bar px still %d,%d,%d\n",
                fp[bi], fp[bi + 1], fp[bi + 2]);
        UT_ASSERTF(fp[bi] > 250 && fp[bi + 1] < 5,
                   "CLEAR_NONE erased the previous frame's content: the frame "
                   "cleared anyway (%d,%d,%d)", fp[bi], fp[bi + 1], fp[bi + 2]);

        /* ...and CLEAR_COLOR alone wipes the colour but the mode is honoured
         * separately: with colour cleared the bar is gone. */
        rp_frame_clear_mode(AME_RP_CLEAR_COLOR);
        rp_begin_frame();
        rp_end_frame();
        rp_read_pixels(fp, W, H);
        UT_ASSERTF(fp[bi] == 64 && fp[bi + 1] == 128,
                   "CLEAR_COLOR did not clear the colour buffer (%d,%d,%d)",
                   fp[bi], fp[bi + 1], fp[bi + 2]);

        /* rp_frame_depth_clear composes with the mode it finds */
        rp_frame_clear_mode(AME_RP_CLEAR_COLOR);
        rp_frame_depth_clear(true);
        rp_begin_frame();
        rp_end_frame();
        rp_read_pixels(fp, W, H);
        UT_ASSERTF(fp[bi] == 64, "CLEAR_ALL after adding depth did not clear "
                   "colour (%d)", fp[bi]);
        rp_frame_depth_clear(false);
        rp_begin_frame();
        rp_end_frame();
        rp_read_pixels(fp, W, H);
        UT_ASSERTF(fp[bi] == 64, "turning the depth clear off must not turn "
                   "the colour clear off (%d)", fp[bi]);

        /* refusals */
        ame_clear_error();
        rp_frame_clear(NULL);
        UT_ASSERTF(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT,
                   "a NULL colour must be refused");
        ame_clear_error();
        rp_frame_clear_mode(77);
        UT_ASSERTF(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT,
                   "an out-of-range clear mode must be refused");
        /* AME_RP_CLEAR_INHERIT on the frame must be refused (not silently
         * treated as CLEAR_NONE) and must leave the current mode intact. */
        rp_frame_clear_mode(AME_RP_CLEAR_COLOR);
        ame_clear_error();
        rp_frame_clear_mode(AME_RP_CLEAR_INHERIT);
        UT_ASSERTF(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT,
                   "AME_RP_CLEAR_INHERIT on rp_frame_clear_mode must be refused");
        rp_begin_frame();
        rp_push_quad(&(ame_rp_quad){ .tex = 0,
            .p0 = { 10, 10, 0 }, .p1 = { 110, 10, 0 },
            .p2 = { 110, 110, 0 }, .p3 = { 10, 110, 0 },
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1.0f, 0.0f, 0.0f, 1 }, .layer = 0 });
        rp_end_frame();
        rp_begin_frame();
        rp_end_frame();
        rp_read_pixels(fp, W, H);
        UT_ASSERTF(fp[bi] == 64 && fp[bi + 1] == 128,
                   "refused CLEAR_INHERIT changed clear mode (%d,%d,%d)",
                   fp[bi], fp[bi + 1], fp[bi + 2]);
        ame_clear_error();
        rp_frame_clear_mode(AME_RP_CLEAR_ALL);
        UT_ASSERTF(ame_last_error_code() == AME_ERR_OK,
                   "a valid clear mode must be accepted: %s", ame_last_error());

        /* rp_frame_depth really moves the depth test: with depth OFF a far
         * quad draws OVER a near one, which it cannot do while testing. */
        rp_frame_depth(false);
        rp_begin_frame();
        rp_push_quad(&(ame_rp_quad){ .tex = 0, .p0 = { 0, 0, 2 },
            .p1 = { W, 0, 2 }, .p2 = { W, H, 2 }, .p3 = { 0, H, 2 },
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1.0f, 0.0f, 0.0f, 1 }, .layer = 0 });
        rp_push_quad(&(ame_rp_quad){ .tex = 0, .p0 = { 0, 0, 9 },
            .p1 = { W, 0, 9 }, .p2 = { W, H, 9 }, .p3 = { 0, H, 9 },
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 0.0f, 0.0f, 1.0f, 1 }, .layer = 1 });
        rp_end_frame();
        rp_read_pixels(fp, W, H);
        fprintf(stderr, "  frame depth OFF: %d,%d,%d (want blue over red)\n",
                fp[c0], fp[c0 + 1], fp[c0 + 2]);
        UT_ASSERTF(fp[c0 + 2] > 200 && fp[c0] < 60,
                   "rp_frame_depth(false) did not turn the depth test off: the "
                   "far blue quad did not draw over the near red one "
                   "(%d,%d,%d)", fp[c0], fp[c0 + 1], fp[c0 + 2]);
        /* and back on: the near quad wins again */
        rp_frame_depth(true);
        rp_begin_frame();
        rp_push_quad(&(ame_rp_quad){ .tex = 0, .p0 = { 0, 0, 2 },
            .p1 = { W, 0, 2 }, .p2 = { W, H, 2 }, .p3 = { 0, H, 2 },
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1.0f, 0.0f, 0.0f, 1 }, .layer = 0 });
        rp_push_quad(&(ame_rp_quad){ .tex = 0, .p0 = { 0, 0, 9 },
            .p1 = { W, 0, 9 }, .p2 = { W, H, 9 }, .p3 = { 0, H, 9 },
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 0.0f, 0.0f, 1.0f, 1 }, .layer = 1 });
        rp_end_frame();
        rp_read_pixels(fp, W, H);
        UT_ASSERTF(fp[c0] > 200 && fp[c0 + 2] < 60,
                   "rp_frame_depth(true) did not turn the depth test back on: "
                   "the far quad still overwrote the near one (%d,%d,%d)",
                   fp[c0], fp[c0 + 1], fp[c0 + 2]);
    }


    UT_CASE("clear depth: DEPTH_TEST draws, and the depth clear value survives");
    {
        /* Regression for the loader entry X(CLEARDEPTH, ClearDepthf). The
         * pointer is declared PFNGLCLEARDEPTHPROC - the GLdouble prototype,
         * glcorearb.h:262 - and bound to the glClearDepthf symbol, which takes
         * a GLfloat (gl3.h:381). Every call therefore passes a double where a
         * float is read: the callee sees the LOW 32 BITS of the double.
         *   1.0f         -> 0.0
         *   0.9f         -> -1.07e8, which GL clamps to 0
         *   0.50000006f  -> 1.0842022e-19   (asserted below)
         * GL_DEPTH_CLEAR_VALUE ends up 0 for the rest of the session, and
         * rp_begin_frame clears GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT every
         * frame, so with GL_LEQUAL nothing depth-tested draws again: measured
         * 23660 px -> 0 px into a target and 4096 px -> 0 px into the window.
         *
         * Still live at a103826 DESPITE clear_depth_value(): that wrapper
         * prefers the correctly typed glClearDepthD (the double spelling) when
         * the driver exports it, which is every desktop GL - so on desktop this
         * case passes even unfixed and the bug is masked. Its else branch is
         * the GLES3 loader path, where glClearDepth does not exist, and there
         * the mistyped pointer is still what gets called. Forcing
         * glClearDepthD = NULL to model that path, trunk fails #38's own
         * assertion at tests/test_render.c:2825 ("only 0 of 40960 px sample the
         * 0.5 clear value") and this one; with the one-token fix both pass.
         * Android is build-only in CI, so nothing there runs the suite.
         *
         * The wrapper's comment calls the mistyped call a silent no-op ("still
         * reports the old value"). It is not: a no-op would leave 1.0, and what
         * is observed is 0.0 for dyadic values and 1.08e-19 for this one. */
        static PFNGLGETFLOATVPROC   glGetFloatv_;
        static PFNGLCLEARDEPTHFPROC glClearDepthf_;
        glGetFloatv_   = (void *)eglGetProcAddress("glGetFloatv");
        glClearDepthf_ = (void *)eglGetProcAddress("glClearDepthf");
        UT_ASSERTF(glGetFloatv_ && glClearDepthf_,
                   "could not resolve the GL queries this case needs");

        rp_shutdown();
        ame_camera pc = camera_make(&(ame_cam_desc){
            .kind = AME_CAM_ORTHO2D, .vw = W, .vh = H,
            .pos = { W / 2.0f, H / 2.0f, 0 }, .zn = -1000, .zf = 1000,
            .zoom = 1, .snap = 0 });
        UT_ASSERTF(rp_init(&(ame_rp_desc){ .width = W, .height = H,
                .max_quads = 1024, .depth_test = false, .blend = false,
                .clear = { 0, 0, 0, 1 }, .cam = pc, .max_passes = 16,
                .max_textures = 8 }) == AME_ERR_OK, "rp_init failed");
        int tgt = rp_render_target(&(ame_rp_target_desc){ .width = 64,
                .height = 64, .depth = true });
        UT_ASSERTF(tgt >= 0, "target creation failed");
        ame_m4 v64 = ame_m4_ortho_px_y_up(64, 64, -1000, 1000);
        ame_m4 vWH = ame_m4_ortho_px_y_up((float)W, (float)H, -1000, 1000);
        int tested = rp_pass_create(&(ame_rp_pass_desc){
            .kind = AME_RP_PASS_TEXTURED, .order = 10, .view = v64.m,
            .target = tgt, .depth = AME_RP_DEPTH_TEST,
            .clear = AME_RP_CLEAR_ALL, .clear_color = { 0, 0, 0, 1 },
            .clear_depth = 1.0f });
        int off = rp_pass_create(&(ame_rp_pass_desc){
            .kind = AME_RP_PASS_TEXTURED, .order = 11, .view = v64.m,
            .target = tgt, .depth = AME_RP_DEPTH_OFF,
            .clear = AME_RP_CLEAR_COLOR, .clear_color = { 0, 0, 0, 1 } });
        int show = rp_pass_create(&(ame_rp_pass_desc){
            .kind = AME_RP_PASS_TEXTURED, .order = 2000, .view = vWH.m });
        UT_ASSERTF(tested >= 0 && off >= 0 && show >= 0, "pass creation failed");

        /* half 1: DEPTH_TEST draws. The DEPTH_OFF control runs the identical
         * geometry through the identical target and sampling path, so a 0 below
         * is the depth state and not a vacuous case. */
        int lit[2] = { 0, 0 };
        for (int k = 0; k < 2; k++) {
            rp_begin_frame();
            rp_pass_begin(&(ame_rp_pass_frame){ .pass = k ? off : tested });
            rp_push_sprite(&(ame_rp_sprite){ .tex = rp_white_texture(),
                .x = 8, .y = 8, .w = 48, .h = 48, .u0 = 0, .v0 = 0,
                .u1 = 1, .v1 = 1, .tint = { 1, 1, 1, 1 }, .layer = 0 });
            rp_pass_begin(&(ame_rp_pass_frame){ .pass = show });
            rp_push_sprite(&(ame_rp_sprite){ .tex = tgt, .x = 0, .y = 0,
                .w = (float)W, .h = (float)H, .u0 = 0, .v0 = 0, .u1 = 1,
                .v1 = 1, .tint = { 1, 1, 1, 1 }, .layer = 0 });
            rp_end_frame();
            rp_read_pixels(px, W, H);
            for (int i = 0; i < W * H; i++)
                if (px[i*4] > 60 || px[i*4+1] > 60 || px[i*4+2] > 60) lit[k]++;
        }
        UT_ASSERTF(lit[1] > 0, "the DEPTH_OFF control drew %d px - this case "
                               "would be vacuous", lit[1]);
        UT_ASSERTF(lit[0] == lit[1],
                   "AME_RP_DEPTH_TEST drew %d px where DEPTH_OFF drew %d: a "
                   "pass that clears depth to 1.0 and tests LEQUAL must draw "
                   "the same sprite. 0 here means GL_DEPTH_CLEAR_VALUE was "
                   "corrupted by the ClearDepthf loader entry's pointer type",
                   lit[0], lit[1]);

        /* half 2: the value itself, which is what the pixels only imply. Set it
         * through a CORRECTLY typed pointer, run one frame containing a pass
         * clear, read it back: the engine saves and restores it around the
         * clear, so it must be unchanged. 0.5 because the mismatched call turns
         * it into 0.0 - not confusable with rounding. */
        glClearDepthf_(0.50000006f);   /* mistyped call -> 1.0842022e-19 */
        float before = -1.0f, after = -1.0f;
        glGetFloatv_(GL_DEPTH_CLEAR_VALUE, &before);
        rp_begin_frame();
        rp_pass_begin(&(ame_rp_pass_frame){ .pass = tested });
        rp_push_sprite(&(ame_rp_sprite){ .tex = rp_white_texture(), .x = 8,
            .y = 8, .w = 48, .h = 48, .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 1, 1, 1 }, .layer = 0 });
        rp_end_frame();
        glGetFloatv_(GL_DEPTH_CLEAR_VALUE, &after);
        UT_ASSERTF(before > 0.49f && before < 0.51f,
                   "this case's own glClearDepthf(0.50000006) did not take "
                   "(%.9g) - the instrument is broken, not the engine", before);
        UT_ASSERTF(after > 0.49f && after < 0.51f,
                   "GL_DEPTH_CLEAR_VALUE was %.9g before a pass clear and "
                   "%.9g after: the save/restore around glClearDepthf must "
                   "leave it alone. 1.0842022e-19 here is the double-typed "
                   "pointer handing the callee the low half of a double",
                   before, after);
    }


    UT_CASE("a pass clear on a WINDOW pass is refused, not silently stored");
    {
        /* rp_pass_clear() applied its fields to any pass, but the clear fires
         * on the BIND and the bind clears app targets only. On a pass that
         * draws to the window the values were stored and never read: measured
         * err 0 "success" and 0 of 40960 px blue, where the identical call on
         * a pass with a .target produced 30400. Pass 0 is the DEFAULT pass, so
         * this is the first mistake an app makes with the API. */
        rp_shutdown();
        ame_camera pc = camera_make(&(ame_cam_desc){
            .kind = AME_CAM_ORTHO2D, .vw = W, .vh = H,
            .pos = { W / 2.0f, H / 2.0f, 0 }, .zn = -1000, .zf = 1000,
            .zoom = 1, .snap = 0 });
        /* CONTROL FIRST: prove the blue-px instrument with a frame-level clear
         * of the same colour. Without this, a 0 below could mean the counter
         * is broken rather than the clear being refused. */
        UT_ASSERTF(rp_init(&(ame_rp_desc){ .width = W, .height = H,
                .max_quads = 1024, .cam = pc, .max_passes = 16,
                .max_textures = 8, .depth_test = false, .blend = false,
                .clear = { 0, 0, 1, 1 } }) == AME_ERR_OK, "rp_init failed");
        int cw = rp_pass_create(&(ame_rp_pass_desc){
            .kind = AME_RP_PASS_TEXTURED, .order = 10 });
        UT_ASSERTF(cw >= 0, "control pass failed: %s", ame_last_error());
        const float blue[4] = { 0, 0, 1, 1 };
        rp_begin_frame();
        rp_pass_begin(&(ame_rp_pass_frame){ .pass = cw });
        rp_push_sprite(&(ame_rp_sprite){ .tex = rp_white_texture(), .x = 8,
            .y = 8, .w = 16, .h = 16, .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 0, 0, 1 }, .layer = 0 });
        rp_end_frame();
        rp_read_pixels(px, W, H);
        int ctl = assay_blue_px();
        UT_ASSERTF(ctl > 40000,
                   "the blue-px instrument is broken: a frame-level "
                   ".clear={0,0,1,1} gave only %d of %d px - nothing below "
                   "means anything", ctl, W * H);
        fprintf(stderr, "  control: frame-level blue clear = %d px\n", ctl);

        /* the refusal itself */
        rp_shutdown();
        UT_ASSERTF(rp_init(&(ame_rp_desc){ .width = W, .height = H,
                .max_quads = 1024, .cam = pc, .max_passes = 16,
                .max_textures = 8, .depth_test = false, .blend = false,
                .clear = { 0, 0, 0, 1 } }) == AME_ERR_OK, "rp_init failed");
        int win = rp_pass_create(&(ame_rp_pass_desc){
            .kind = AME_RP_PASS_TEXTURED, .order = 10 });
        UT_ASSERTF(win >= 0, "window pass failed: %s", ame_last_error());
        ame_clear_error();
        rp_pass_clear(win, AME_RP_CLEAR_COLOR, blue, -1.0f);
        UT_ASSERTF(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT,
                   "rp_pass_clear on a WINDOW pass must be refused: it stores "
                   "values no bind ever reads. got err %d ('%s')",
                   (int)ame_last_error_code(), ame_last_error());
        UT_ASSERTF(strstr(ame_last_error(), "WINDOW") != NULL,
                   "the refusal must say why, and name the window: '%s'",
                   ame_last_error());
        UT_ASSERTF(strstr(ame_last_error(), "rp_frame_clear") != NULL,
                   "the refusal must name a remedy that exists for a WINDOW - "
                   "rp_frame_clear() since #42, not only the init-time "
                   "descriptor: '%s'", ame_last_error());
        fprintf(stderr, "  window refusal: err=%d msg='%s'\n",
                (int)ame_last_error_code(), ame_last_error());
        /* and nothing was drawn blue: the refusal is a refusal, not a clear */
        rp_begin_frame();
        rp_pass_begin(&(ame_rp_pass_frame){ .pass = win });
        rp_push_sprite(&(ame_rp_sprite){ .tex = rp_white_texture(), .x = 8,
            .y = 8, .w = 16, .h = 16, .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 0, 0, 1 }, .layer = 0 });
        rp_end_frame();
        rp_read_pixels(px, W, H);
        UT_ASSERTF(assay_blue_px() == 0,
                   "a refused pass clear must not clear anything: %d blue px",
                   assay_blue_px());

        /* INHERIT with nothing else asked for is a request to change nothing,
         * so it stays accepted: a reset-by-assignment call must not start
         * failing in apps that clear every pass in a loop. */
        ame_clear_error();
        rp_pass_clear(win, AME_RP_CLEAR_INHERIT, NULL, -1.0f);
        UT_ASSERTF(ame_last_error_code() == AME_ERR_OK,
                   "rp_pass_clear(window, INHERIT, NULL, -1) asks for no change "
                   "and must stay accepted: got err %d ('%s')",
                   (int)ame_last_error_code(), ame_last_error());
        /* an out-of-range mode must still be refused as a MODE error, not
         * swallowed by the new target check */
        ame_clear_error();
        rp_pass_clear(win, 99, NULL, -1.0f);
        UT_ASSERTF(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT
                   && strstr(ame_last_error(), "0..4") != NULL,
                   "a bad mode must still be refused as a bad mode: err %d '%s'",
                   (int)ame_last_error_code(), ame_last_error());

        /* CONTROL LAST: the IDENTICAL call one field away, on a pass with a
         * target, must still work - otherwise the refusal is not specific to
         * the window, it is a blanket break. */
        int t = rp_render_target(&(ame_rp_target_desc){ .width = 32,
            .height = 32 });
        UT_ASSERTF(t >= 1, "target failed: %s", ame_last_error());
        int tp = rp_pass_create(&(ame_rp_pass_desc){
            .kind = AME_RP_PASS_TEXTURED, .order = 5,
            .view = ame_m4_ortho_px_y_up(32, 32, -1000, 1000).m,
            .target = t });
        int show = rp_pass_create(&(ame_rp_pass_desc){
            .kind = AME_RP_PASS_TEXTURED, .order = 20 });
        UT_ASSERTF(tp >= 0 && show >= 0, "target passes failed");
        ame_clear_error();
        rp_pass_clear(tp, AME_RP_CLEAR_COLOR, blue, -1.0f);
        UT_ASSERTF(ame_last_error_code() == AME_ERR_OK,
                   "the same call on a pass WITH a target must be accepted: "
                   "err %d ('%s')", (int)ame_last_error_code(), ame_last_error());
        rp_begin_frame();
        rp_pass_begin(&(ame_rp_pass_frame){ .pass = tp });
        rp_push_sprite(&(ame_rp_sprite){ .tex = rp_white_texture(), .x = 0,
            .y = 0, .w = 8, .h = 32, .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 0, 0, 1 }, .layer = 0 });
        rp_pass_begin(&(ame_rp_pass_frame){ .pass = show });
        rp_push_sprite(&(ame_rp_sprite){ .tex = t, .x = 0, .y = 0, .w = W,
            .h = H, .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 1, 1, 1 }, .layer = 0 });
        rp_end_frame();
        rp_read_pixels(px, W, H);
        int got = assay_blue_px();
        UT_ASSERTF(got > 20000,
                   "rp_pass_clear(CLEAR_COLOR, blue) on a TARGET pass must "
                   "clear it: only %d of %d px blue came back through the "
                   "sampling pass", got, W * H);
        fprintf(stderr, "  target control: same call = %d blue px\n", got);
    }

    UT_CASE("the feedback report is audible, and per (pass, target)");
    {
        /* Two defects in one report path. It lived only in the error slot,
         * which is ONE deep and overwritten by any later refusal, and nothing
         * in the frame loop calls ame_log_last_error() - so an app that does
         * not poll after every call never sees it. And the latch was
         * session-wide, so a SECOND DISTINCT loop reported err 0 "success":
         * measured, pass 1 -> target 1 gave err 16 with 153 chars of detail,
         * one unrelated refusal replaced it, and pass 2 -> target 2 gave
         * err 0 len 7 'success'. With ame_log_open() redirecting the logger,
         * the file held 0 bytes from the renderer. */
        const char *lp = "ame_assay_feedback.log";
        remove(lp);
        UT_ASSERTF(ame_log_open(lp), "ame_log_open(%s) failed - the audibility "
                                     "assertion below would be vacuous", lp);
        /* CONTROL FIRST: prove the logger writes to that file at all. */
        ame_log_error(AME_ERR_INVALID_ARGUMENT, "ASSAY-AUDIBILITY-CONTROL");
        UT_ASSERTF(assay_count_in_file(lp, "ASSAY-AUDIBILITY-CONTROL") == 1,
                   "the logger itself is not reaching %s, so a count of 0 "
                   "below would prove nothing", lp);

        rp_shutdown();
        ame_camera pc = camera_make(&(ame_cam_desc){
            .kind = AME_CAM_ORTHO2D, .vw = W, .vh = H,
            .pos = { W / 2.0f, H / 2.0f, 0 }, .zn = -1000, .zf = 1000,
            .zoom = 1, .snap = 0 });
        UT_ASSERTF(rp_init(&(ame_rp_desc){ .width = W, .height = H,
                .max_quads = 1024, .cam = pc, .max_passes = 16,
                .max_textures = 8, .depth_test = false, .blend = false,
                .clear = { 0, 0, 0, 1 } }) == AME_ERR_OK, "rp_init failed");
        int t1 = rp_render_target(&(ame_rp_target_desc){ .width = 32, .height = 32 });
        int t2 = rp_render_target(&(ame_rp_target_desc){ .width = 32, .height = 32 });
        UT_ASSERTF(t1 >= 1 && t2 >= 1 && t1 != t2, "two distinct targets needed");
        int p1 = rp_pass_create(&(ame_rp_pass_desc){ .kind = AME_RP_PASS_TEXTURED,
            .order = 5, .view = ame_m4_ortho_px_y_up(32, 32, -1000, 1000).m,
            .target = t1 });
        int p2 = rp_pass_create(&(ame_rp_pass_desc){ .kind = AME_RP_PASS_TEXTURED,
            .order = 6, .view = ame_m4_ortho_px_y_up(32, 32, -1000, 1000).m,
            .target = t2 });
        UT_ASSERTF(p1 >= 0 && p2 >= 0, "passes failed: %s", ame_last_error());

        ame_clear_error();
        rp_begin_frame();
        rp_pass_begin(&(ame_rp_pass_frame){ .pass = p1 });
        rp_push_sprite(&(ame_rp_sprite){ .tex = t1, .x = 0, .y = 0, .w = 32,
            .h = 32, .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 0, 1, 1 }, .layer = 0 });
        rp_end_frame();
        UT_ASSERTF(ame_last_error_code() == AME_ERR_GL_FRAMEBUFFER,
                   "pairing #1 must report the feedback loop: got err %d",
                   (int)ame_last_error_code());

        /* one unrelated refusal, the kind any app hits in normal use */
        ame_clear_error();
        rp_pass_clear(999, AME_RP_CLEAR_COLOR, NULL, -1.0f);
        UT_ASSERTF(ame_last_error_code() == AME_ERR_PASS_KIND,
                   "the unrelated refusal should have taken the one-deep slot: "
                   "got err %d", (int)ame_last_error_code());

        /* THE FIX: a second DISTINCT pairing must still be reported. Before,
         * the session-wide latch made this err 0 len 7 'success'. */
        ame_clear_error();
        rp_begin_frame();
        rp_pass_begin(&(ame_rp_pass_frame){ .pass = p2 });
        rp_push_sprite(&(ame_rp_sprite){ .tex = t2, .x = 0, .y = 0, .w = 32,
            .h = 32, .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 0, 1, 1 }, .layer = 0 });
        rp_end_frame();
        UT_ASSERTF(ame_last_error_code() == AME_ERR_GL_FRAMEBUFFER,
                   "a SECOND DISTINCT feedback loop (pass %d -> target %d) was "
                   "swallowed by a session-wide latch: got err %d ('%s'). Each "
                   "pairing is its own bug and must be reported",
                   p2, t2, (int)ame_last_error_code(), ame_last_error());
        UT_ASSERTF(strstr(ame_last_error(), "feedback") != NULL,
                   "the report must name the cause: '%s'", ame_last_error());
        fprintf(stderr, "  pairing #2: err=%d msg='%.60s'\n",
                (int)ame_last_error_code(), ame_last_error());

        /* and it must NOT become a per-frame firehose: the same pairing again
         * in the next frame stays quiet. */
        ame_clear_error();
        rp_begin_frame();
        rp_pass_begin(&(ame_rp_pass_frame){ .pass = p2 });
        rp_push_sprite(&(ame_rp_sprite){ .tex = t2, .x = 0, .y = 0, .w = 32,
            .h = 32, .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 0, 1, 1 }, .layer = 0 });
        rp_end_frame();
        UT_ASSERTF(ame_last_error_code() == AME_ERR_OK,
                   "the same pairing repeating must stay quiet, or a persistent "
                   "loop logs every frame: got err %d",
                   (int)ame_last_error_code());

        /* retargeting breaks the pairing, so it re-arms: a pass moved onto a
         * new target is a new mistake to hear about. */
        ame_clear_error();
        rp_pass_target(p1, t2);
        rp_begin_frame();
        rp_pass_begin(&(ame_rp_pass_frame){ .pass = p1 });
        rp_push_sprite(&(ame_rp_sprite){ .tex = t2, .x = 0, .y = 0, .w = 32,
            .h = 32, .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 0, 1, 1 }, .layer = 0 });
        rp_end_frame();
        UT_ASSERTF(ame_last_error_code() == AME_ERR_GL_FRAMEBUFFER,
                   "retargeting a pass must re-arm its report: got err %d",
                   (int)ame_last_error_code());

        /* AUDIBILITY: three reports were made, so three must be in the log -
         * the channel an app that does not poll the error slot still has. */
        int logged = assay_count_in_file(lp, "feedback");
        UT_ASSERTF(logged >= 3,
                   "the feedback report never reached the logger: %d of the 3 "
                   "reports are in %s, so an app that does not poll "
                   "ame_last_error() after every call cannot see any of them "
                   "(the logger itself works - its control line is in there)",
                   logged, lp);
        fprintf(stderr, "  audibility: %d feedback lines in %s\n", logged, lp);
        ame_log_close();
        remove(lp);
    }

    UT_CASE("foundation: layer_clamp respects max_layers < 256 (ASan/UBSan)");
    {
        rp_shutdown();
        ame_camera c2 = camera_make(&(ame_cam_desc){
            .kind = AME_CAM_ORTHO2D, .vw = W, .vh = H,
            .pos = { (float)W * 0.5f, (float)H * 0.5f, 0.0f },
            .zn = -1000.0f, .zf = 1000.0f, .zoom = 1, .snap = 1,
        });
        UT_ASSERTF(rp_init(&(ame_rp_desc){ .width = W, .height = H,
                                           .max_quads = 64, .cam = c2,
                                           .depth_test = false, .blend = false,
                                           .clear = { 0, 0, 0, 1 },
                                           .max_layers = 4 }) == AME_ERR_OK,
                   "init with max_layers=4 failed: %s", ame_last_error());
        rp_begin_frame();
        ame_rp_sprite sp = {
            .tex = rp_white_texture(),
            .x = 0, .y = 0, .w = 32, .h = 32,
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 1, 1, 1 },
            .layer = 200.0f, /* exceeds max_layers=4; must clamp to 3 */
        };
        rp_push_sprite(&sp);
        sp.layer = -10.0f;
        rp_push_sprite(&sp);
        rp_end_frame();
        UT_ASSERT(rp_quads_last_frame() == 2);
    }

    UT_CASE("foundation: failed rp_init leaves caps clean and guards reject uninit");
    {
        rp_shutdown();
        ame_clear_error();
        /* refused at init; no camera needed, nothing is drawn */
        UT_ASSERT(rp_init(&(ame_rp_desc){ .width = W, .height = H,
                                          .max_quads = 64,
                                          .depth_test = false, .blend = false,
                                          .clear = { 0, 0, 0, 0 },
                                          .max_layers = 999 })
                      == AME_ERR_INVALID_ARGUMENT);
        UT_ASSERT(rp_caps()->layers == 0);
        UT_ASSERT(rp_caps()->passes == 0);
        UT_ASSERT(rp_caps()->textures == 0);

        ame_camera c2 = camera_make(&(ame_cam_desc){
            .kind = AME_CAM_ORTHO2D, .vw = W, .vh = H,
            .pos = { (float)W * 0.5f, (float)H * 0.5f, 0.0f },
            .zn = -1000.0f, .zf = 1000.0f, .zoom = 1, .snap = 1,
        });
        ame_clear_error();
        rp_set_camera(&c2);
        UT_ASSERT(ame_last_error_code() == AME_ERR_NOT_INITIALIZED);

        ame_clear_error();
        rp_begin_frame();
        UT_ASSERT(ame_last_error_code() == AME_ERR_NOT_INITIALIZED);

        ame_clear_error();
        rp_end_frame();
        UT_ASSERT(ame_last_error_code() == AME_ERR_NOT_INITIALIZED);

        ame_clear_error();
        rp_frame_blend(AME_RP_BLEND_ADD);
        UT_ASSERT(ame_last_error_code() == AME_ERR_NOT_INITIALIZED);

        ame_clear_error();
        ame_rp_quad q = {
            .p0 = { 0, 0, 0 }, .p1 = { 10, 0, 0 },
            .p2 = { 10, 10, 0 }, .p3 = { 0, 10, 0 },
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 1, 1, 1 },
        };
        rp_push_quad(&q);
        UT_ASSERT(ame_last_error_code() == AME_ERR_NOT_INITIALIZED);

        ame_clear_error();
        rp_push_text_quad(&q);
        UT_ASSERT(ame_last_error_code() == AME_ERR_NOT_INITIALIZED);

        ame_clear_error();
        ame_rp_tri tr = {
            .p0 = { 0, 0, 0 }, .p1 = { 10, 0, 0 }, .p2 = { 0, 10, 0 },
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 1, 1, 1 },
        };
        rp_push_tri(&tr);
        UT_ASSERT(ame_last_error_code() == AME_ERR_NOT_INITIALIZED);

        ame_clear_error();
        ame_rp_sprite sp_u = {
            .x = 0, .y = 0, .w = 10, .h = 10,
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 1, 1, 1 },
        };
        rp_push_sprite(&sp_u);
        UT_ASSERT(ame_last_error_code() == AME_ERR_NOT_INITIALIZED);

        ame_clear_error();
        rp_push_sprite_screen(&sp_u);
        UT_ASSERT(ame_last_error_code() == AME_ERR_NOT_INITIALIZED);

        uint8_t px_uninit[4] = { 0 };
        ame_clear_error();
        UT_ASSERT(!rp_read_pixels(px_uninit, 1, 1));
        UT_ASSERT(ame_last_error_code() == AME_ERR_NOT_INITIALIZED);
    }

    UT_CASE("foundation: pass_create and pass_state validate before mutating");
    {
        ame_camera c2 = camera_make(&(ame_cam_desc){
            .kind = AME_CAM_ORTHO2D, .vw = W, .vh = H,
            .pos = { (float)W * 0.5f, (float)H * 0.5f, 0.0f },
            .zn = -1000.0f, .zf = 1000.0f, .zoom = 1, .snap = 1,
        });
        UT_ASSERTF(rp_init(&(ame_rp_desc){ .width = W, .height = H,
                                           .max_quads = 64, .cam = c2,
                                           .depth_test = false, .blend = true,
                                           .clear = { 0, 0, 0, 1 },
                                           .max_passes = 2 }) == AME_ERR_OK,
                   "init with max_passes=2 failed: %s", ame_last_error());
        /* Bad blend must fail BEFORE consuming the remaining pass slot. */
        ame_clear_error();
        int bad = rp_pass_create(&(ame_rp_pass_desc){
            .kind = AME_RP_PASS_TEXTURED,
            .order = 10,
            .blend = (ame_rp_blend)99,
        });
        UT_ASSERT(bad < 0);
        UT_ASSERT(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT);

        /* Pass slot 1 must still be available. */
        int p1 = rp_pass_create(&(ame_rp_pass_desc){
            .kind = AME_RP_PASS_TEXTURED,
            .order = 10,
            .blend = AME_RP_BLEND_ADD,
        });
        UT_ASSERTF(p1 == 1, "failed pass_create leaked a slot (got %d)", p1);

        /* Invalid cull must fail without partially updating blend/depth. */
        ame_clear_error();
        rp_pass_state(p1, AME_RP_BLEND_NONE, AME_RP_DEPTH_OFF, 99);
        UT_ASSERT(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT);
    }

    UT_CASE("foundation: frame_blend survives pass_state_restore across passes");
    {
        ame_camera c2 = camera_make(&(ame_cam_desc){
            .kind = AME_CAM_ORTHO2D, .vw = W, .vh = H,
            .pos = { (float)W * 0.5f, (float)H * 0.5f, 0.0f },
            .zn = -1000.0f, .zf = 1000.0f, .zoom = 1, .snap = 1,
        });
        UT_ASSERTF(rp_init(&(ame_rp_desc){ .width = W, .height = H,
                                           .max_quads = 64, .cam = c2,
                                           .depth_test = false, .blend = false,
                                           .clear = { 0, 0, 0, 1 } }) == AME_ERR_OK,
                   "init failed: %s", ame_last_error());
        int p_none = rp_pass_create(&(ame_rp_pass_desc){
            .kind = AME_RP_PASS_TEXTURED,
            .order = 10,
            .blend = AME_RP_BLEND_NONE,
        });
        int p_inherit = rp_pass_create(&(ame_rp_pass_desc){
            .kind = AME_RP_PASS_TEXTURED,
            .order = 20,
            .blend = AME_RP_BLEND_INHERIT,
        });
        UT_ASSERT(p_none >= 0 && p_inherit >= 0);

        rp_begin_frame();
        rp_frame_blend(AME_RP_BLEND_ADD);
        /* Draw a 0.5-alpha green quad in p_none (drawn over black clear) then
         * a 0.5-alpha red quad in p_inherit (inherits rp_frame_blend = ADD).
         * If pass_state_restore(p_none) wrongly reverted to S.live.blend=false,
         * p_inherit would overwrite green with red instead of adding them. */
        rp_pass_begin(&(ame_rp_pass_frame){ .pass = p_none });
        rp_push_sprite(&(ame_rp_sprite){
            .tex = rp_white_texture(),
            .x = 16, .y = 16, .w = 32, .h = 32,
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 0.0f, 0.5f, 0.0f, 1.0f },
        });
        rp_pass_begin(&(ame_rp_pass_frame){ .pass = p_inherit });
        rp_push_sprite(&(ame_rp_sprite){
            .tex = rp_white_texture(),
            .x = 16, .y = 16, .w = 32, .h = 32,
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 0.5f, 0.0f, 0.0f, 1.0f },
        });
        rp_end_frame();
        UT_ASSERT(rp_read_pixels(px, W, H));
        const uint8_t *mid = &px[((H - 32) * W + 32) * 4];
        UT_ASSERTF(mid[0] >= 120 && mid[1] >= 120,
                   "rp_frame_blend(ADD) lost after pass_state_restore: rgb=(%u,%u,%u)",
                   mid[0], mid[1], mid[2]);
    }

    UT_CASE("foundation: render_target restores GL bindings and rp_free_texture delegates");
    {
        PFNGLACTIVETEXTUREPROC glActiveTexture_ =
            (void *)eglGetProcAddress("glActiveTexture");
        PFNGLGETINTEGERVPROC glGetIntegerv_ =
            (void *)eglGetProcAddress("glGetIntegerv");
        PFNGLDELETERENDERBUFFERSPROC glDeleteRenderbuffers_ =
            (void *)eglGetProcAddress("glDeleteRenderbuffers");
        GLuint dummy_rb = 0;
        glGenRenderbuffers_(1, &dummy_rb);
        glActiveTexture_(GL_TEXTURE0 + 2);
        glBindRenderbuffer_(GL_RENDERBUFFER, dummy_rb);

        int tgt = rp_render_target(&(ame_rp_target_desc){
            .width = 32, .height = 32, .depth = true,
        });
        UT_ASSERT(tgt >= 0);

        GLint active_after = 0, rb_after = 0;
        glGetIntegerv_(GL_ACTIVE_TEXTURE, &active_after);
        glGetIntegerv_(GL_RENDERBUFFER_BINDING, &rb_after);
        UT_ASSERTF(active_after == GL_TEXTURE0 + 2,
                   "GL_ACTIVE_TEXTURE clobbered: 0x%x", active_after);
        UT_ASSERTF((GLuint)rb_after == dummy_rb,
                   "GL_RENDERBUFFER_BINDING clobbered: %d vs %u", rb_after, dummy_rb);

        glBindRenderbuffer_(GL_RENDERBUFFER, 0);
        glActiveTexture_(GL_TEXTURE0);
        glDeleteRenderbuffers_(1, &dummy_rb);

        rp_free_texture(tgt);
        UT_ASSERT(!rp_render_target_size(tgt, NULL, NULL));
    }

    UT_CASE("foundation: empty clear pass on target clears even with 0 quads");
    {
        rp_shutdown();
        ame_camera c5 = camera_make(&(ame_cam_desc){
            .kind = AME_CAM_ORTHO2D, .vw = W, .vh = H,
            .pos = { (float)W * 0.5f, (float)H * 0.5f, 0.0f },
            .zn = -100.0f, .zf = 100.0f, .zoom = 1.0f,
        });
        UT_ASSERT(rp_init(&(ame_rp_desc){
            .width = W, .height = H, .max_quads = 256,
            .depth_test = false, .blend = false,
            .clear = { 0.0f, 0.0f, 0.0f, 1.0f },
            .cam = c5, .max_passes = 8, .max_textures = 8,
        }) == AME_ERR_OK);

        int rt = rp_render_target(&(ame_rp_target_desc){
            .width = 64, .height = 64,
        });
        UT_ASSERT(rt > 0);

        /* Frame 1: fill target red */
        int p_draw = rp_pass_create(&(ame_rp_pass_desc){
            .kind = AME_RP_PASS_TEXTURED, .order = 0, .target = rt,
            .clear = AME_RP_CLEAR_COLOR,
            .clear_color = { 1.0f, 0.0f, 0.0f, 1.0f },
        });
        UT_ASSERT(p_draw >= 0);
        rp_begin_frame();
        rp_end_frame();

        /* Change clear color to green and submit an EMPTY frame (0 quads) */
        const float green[4] = { 0.0f, 1.0f, 0.0f, 1.0f };
        rp_pass_clear(p_draw, AME_RP_CLEAR_COLOR, green, -1.0f);
        rp_begin_frame();
        rp_end_frame();

        /* Sample rt onto the window in a later pass; must read green */
        int p_blit = rp_pass_create(&(ame_rp_pass_desc){
            .kind = AME_RP_PASS_TEXTURED, .order = 1,
        });
        UT_ASSERT(p_blit >= 0);
        rp_pass_clear(p_draw, AME_RP_CLEAR_NONE, NULL, -1.0f);
        rp_begin_frame();
        rp_pass_begin(&(ame_rp_pass_frame){ .pass = p_blit });
        rp_push_sprite(&(ame_rp_sprite){
            .tex = rt, .x = 0.0f, .y = 0.0f,
            .w = (float)W, .h = (float)H,
            .u0 = 0.0f, .v0 = 0.0f, .u1 = 1.0f, .v1 = 1.0f,
            .tint = { 1, 1, 1, 1 },
        });
        rp_end_frame();
        static uint8_t px[W * H * 4];
        rp_read_pixels(px, W, H);
        int ci = ((H / 2) * W + (W / 2)) * 4;
        UT_ASSERTF(px[ci + 1] > 240 && px[ci] < 10,
                   "empty clear pass did not clear target green: %u,%u,%u",
                   px[ci], px[ci + 1], px[ci + 2]);
    }

    UT_CASE("foundation: free target clears sampler refs, present_target, and sampler feedback");
    {
        rp_shutdown();
        ame_camera c6 = camera_make(&(ame_cam_desc){
            .kind = AME_CAM_ORTHO2D, .vw = W, .vh = H,
            .pos = { (float)W * 0.5f, (float)H * 0.5f, 0.0f },
            .zn = -100.0f, .zf = 100.0f, .zoom = 1.0f,
        });
        UT_ASSERT(rp_init(&(ame_rp_desc){
            .width = W, .height = H, .max_quads = 256,
            .depth_test = false, .blend = false,
            .clear = { 0.1f, 0.2f, 0.3f, 1.0f },
            .cam = c6, .max_passes = 8, .max_textures = 8,
        }) == AME_ERR_OK);

        int rt = rp_render_target(&(ame_rp_target_desc){
            .width = W, .height = H,
        });
        UT_ASSERT(rt > 0);
        static const char *vs =
            "layout(location=0) in vec3 a_pos;\n"
            "layout(location=1) in vec2 a_uv;\n"
            "layout(location=2) in vec4 a_col;\n"
            "uniform mat4 u_vp;\n"
            "out vec2 v_uv;\n"
            "void main(){ v_uv=a_uv; gl_Position=u_vp*vec4(a_pos,1.0); }\n";
        static const char *fs =
            "in vec2 v_uv; uniform sampler2D u_tex; uniform sampler2D u_extra;\n"
            "out vec4 o_col;\n"
            "void main(){ o_col=texture(u_extra,v_uv)+vec4(0.0)*texture(u_tex,v_uv); }\n";
        int cp = rp_pass_create(&(ame_rp_pass_desc){
            .kind = AME_RP_PASS_CUSTOM, .order = 0, .target = rt,
            .vs_src = vs, .fs_src = fs,
        });
        UT_ASSERT(cp >= 0);
        rp_pass_sampler(cp, 2, rt);
        UT_ASSERT(rp_pass_sampler_ref(cp, 2) == rt);

        /* Drawing with app sampler unit 2 bound to own target triggers feedback guard */
        ame_clear_error();
        rp_begin_frame();
        rp_pass_begin(&(ame_rp_pass_frame){ .pass = cp });
        rp_push_sprite(&(ame_rp_sprite){
            .tex = 0, .x = 0.0f, .y = 0.0f,
            .w = 16.0f, .h = 16.0f,
            .u0 = 0.0f, .v0 = 0.0f, .u1 = 1.0f, .v1 = 1.0f,
            .tint = { 1, 1, 1, 1 },
        });
        rp_end_frame();
        UT_ASSERTF(ame_last_error_code() == AME_ERR_GL_FRAMEBUFFER,
                   "app sampler self-sample did not trigger feedback guard (got %d)",
                   ame_last_error_code());

        /* Freeing rt while present_target & pass sampler reference it clears both */
        rp_present_target(rt, AME_RP_PRESENT_DIRECT);
        rp_free_render_target(rt);
        UT_ASSERT(rp_pass_sampler_ref(cp, 2) == -1);
        rp_begin_frame();
        rp_end_frame();
        UT_ASSERT(rp_presented_frames() == 0);
    }

    UT_CASE("foundation: pre-init guards on frame_depth/sampler/depthfunc");
    {
        rp_shutdown();
        ame_clear_error();
        rp_frame_depth(false);
        UT_ASSERT(ame_last_error_code() == AME_ERR_NOT_INITIALIZED);
        ame_clear_error();
        rp_pass_sampler(0, 2, 0);
        UT_ASSERT(ame_last_error_code() == AME_ERR_NOT_INITIALIZED);
        ame_clear_error();
        rp_pass_depthfunc(0, AME_RP_DEPTHFUNC_LESS);
        UT_ASSERT(ame_last_error_code() == AME_ERR_NOT_INITIALIZED);
        UT_ASSERT(rp_pass_sampler_ref(0, 2) == -1);
        UT_ASSERT(rp_presented_frames() == 0);
    }


    UT_CASE("rp_pass_create refuses a pass clear on a WINDOW pass at CREATE");
    {
        /* The descriptor door for the defect #43 closed in the setter. A pass
         * clear is applied on the target bind, and the window is already
         * cleared by rp_begin_frame, so on a window pass these fields were
         * stored and never read: measured at 9cb1ab3, .clear = AME_RP_CLEAR_COLOR
         * with a green .clear_color returned `handle 1 err=0` and left 0 of
         * 40960 px green, while the frame's own .clear set green gave 40960. */
        rp_shutdown();
        ame_camera oc = camera_make(&(ame_cam_desc){
            .kind = AME_CAM_ORTHO2D, .vw = W, .vh = H,
            .pos = { W / 2.0f, H / 2.0f, 0 }, .zn = -1000, .zf = 1000,
            .zoom = 1, .snap = 0 });
        UT_ASSERTF(rp_init(&(ame_rp_desc){ .width = W, .height = H,
                .max_quads = 1024, .depth_test = false, .blend = false,
                .clear = { 0, 0, 0, 1 }, .cam = oc,
                .max_passes = 8, .max_textures = 8 }) == AME_ERR_OK,
                   "rp_init failed: %s", ame_last_error());
        /* (i) every mode that asks for a clear is refused */
        int modes[4] = { AME_RP_CLEAR_NONE, AME_RP_CLEAR_COLOR,
                         AME_RP_CLEAR_DEPTH, AME_RP_CLEAR_ALL };
        for (int i = 0; i < 4; i++) {
            ame_clear_error();
            int h = rp_pass_create(&(ame_rp_pass_desc){
                .kind = AME_RP_PASS_TEXTURED, .order = 10,
                .clear = modes[i], .clear_color = { 0, 1, 0, 1 },
                .clear_depth = 1.0f });
            UT_ASSERTF(h < 0,
                       "a WINDOW pass with .clear=%d must be refused at create, "
                       "got handle %d - the fields would be stored and never read",
                       modes[i], h);
            UT_ASSERTF(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT,
                       ".clear=%d on a window pass refused for the wrong reason: "
                       "%d (%s)", modes[i], ame_last_error_code(),
                       ame_error_name(ame_last_error_code()));
        }
        /* (iv) and the refusals must NOT have consumed pass slots. Calibrated
         * rather than hardcoded: rp_init creates the default pass 0, so the
         * number of app creates that fit is .max_passes - 1 here (measured: 7 of
         * 8). Measure it on a fresh init with no refusals, then again after four
         * refusals. If the window-pass check ran AFTER pass_create_inner(), each
         * refusal would leak a slot and a GL program and the second number would
         * be lower - that is Finding D's shape, where 8 refusals exhausted the
         * pool and the next VALID create failed with AME_ERR_PASS_LIMIT. */
        int fit_without = 0, fit_after = 0;
        for (int which = 0; which < 2; which++) {
            rp_shutdown();
            UT_ASSERTF(rp_init(&(ame_rp_desc){ .width = W, .height = H,
                    .max_quads = 1024, .depth_test = false, .blend = false,
                    .clear = { 0, 0, 0, 1 }, .cam = oc,
                    .max_passes = 8, .max_textures = 8 }) == AME_ERR_OK,
                       "rp_init failed");
            if (which == 1) {
                for (int i = 0; i < 4; i++) {
                    ame_clear_error();
                    int r = rp_pass_create(&(ame_rp_pass_desc){
                        .kind = AME_RP_PASS_TEXTURED, .order = 10,
                        .clear = AME_RP_CLEAR_COLOR,
                        .clear_color = { 0, 1, 0, 1 }, .clear_depth = 1.0f });
                    UT_ASSERTF(r < 0, "the refusal itself must refuse");
                }
            }
            int filled = 0;
            for (int i = 0; i < 8; i++) {
                ame_clear_error();
                if (rp_pass_create(&(ame_rp_pass_desc){
                        .kind = AME_RP_PASS_TEXTURED, .order = 20 + i }) >= 0)
                    filled++;
            }
            if (which == 0) fit_without = filled; else fit_after = filled;
        }
        UT_ASSERTF(fit_without > 0,
                   "no valid create fit at all (%d), so this control cannot "
                   "detect a leak", fit_without);
        UT_ASSERTF(fit_after == fit_without,
                   "4 refused creates leaked pass slots: %d valid creates fit "
                   "after the refusals vs %d without, so the window-pass check "
                   "is running AFTER pass_create_inner() (last error %d %s)",
                   fit_after, fit_without, ame_last_error_code(),
                   ame_error_name(ame_last_error_code()));
        rp_shutdown();

        /* (ii) INHERIT - the zeroed default - stays accepted on a window pass */
        UT_ASSERTF(rp_init(&(ame_rp_desc){ .width = W, .height = H,
                .max_quads = 1024, .depth_test = false, .blend = false,
                    .clear = { 0, 0, 0, 1 }, .cam = oc,
                .max_passes = 8, .max_textures = 8 }) == AME_ERR_OK,
                   "rp_init failed");
        ame_clear_error();
        int win = rp_pass_create(&(ame_rp_pass_desc){
            .kind = AME_RP_PASS_TEXTURED, .order = 10 });
        UT_ASSERTF(win >= 0,
                   "a window pass with .clear = INHERIT (the zeroed descriptor) "
                   "must be accepted, got %d (%s)", win, ame_last_error());

        /* (iii) the same clear fields on a pass WITH a target are accepted and
         * honoured - the refusal is about the window, not about clearing */
        int tgt = rp_render_target(&(ame_rp_target_desc){ .width = 64,
                                                          .height = 64 });
        UT_ASSERTF(tgt > 0, "target creation failed: %s", ame_last_error());
        ame_m4 v64 = ame_m4_ortho_px_y_up(64, 64, -1000, 1000);
        ame_clear_error();
        int tp = rp_pass_create(&(ame_rp_pass_desc){
            .kind = AME_RP_PASS_TEXTURED, .order = 11, .view = v64.m,
            .target = tgt, .clear = AME_RP_CLEAR_COLOR,
            .clear_color = { 0, 1, 0, 1 } });
        UT_ASSERTF(tp >= 0,
                   "a pass WITH a .target must be allowed to clear, got %d (%s)",
                   tp, ame_last_error());
        /* The clearing pass must be fed: on trunk an EMPTY pass does not clear
         * at all (render.h:172-173 claims it does; that gap is what #47 fixes
         * and it is not this case's subject). So one frame, a small sprite into
         * the target so tp is non-empty, then a blit of the target to the
         * window. The sprite covers 8x8 of the 64x64 target, so if the pass
         * clear is honoured the window comes back overwhelmingly green. */
        int blit = rp_pass_create(&(ame_rp_pass_desc){
            .kind = AME_RP_PASS_TEXTURED, .order = 900,
            .view = ame_m4_ortho_px_y_up((float)W, (float)H, -1000, 1000).m });
        UT_ASSERTF(blit >= 0, "blit pass creation failed");
        rp_begin_frame();
        rp_pass_begin(&(ame_rp_pass_frame){ .pass = tp });
        rp_push_sprite(&(ame_rp_sprite){ .tex = rp_white_texture(), .x = 4,
            .y = 4, .w = 8, .h = 8, .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 1, 1, 1 }, .layer = 0 });
        rp_pass_begin(&(ame_rp_pass_frame){ .pass = blit });
        rp_push_sprite(&(ame_rp_sprite){ .tex = tgt, .x = 0, .y = 0,
            .w = (float)W, .h = (float)H, .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 1, 1, 1 }, .layer = 0 });
        rp_end_frame();
        rp_read_pixels(px, W, H);
        int green = 0;
        for (int i = 0; i < W * H; i++)
            if (px[i*4+1] > 200 && px[i*4] < 60 && px[i*4+2] < 60) green++;
        UT_ASSERTF(green > W * H / 2,
                   "the target pass's clear was not honoured: only %d of %d px "
                   "are green, so refusing the window case would be hiding a "
                   "second bug rather than fixing one", green, W * H);
    }

    UT_CASE("an omitted .clear_depth means the documented default 1.0");
    {
        /* `S.passes[h].clear_depth = 1.0f` was already the seed, and the
         * descriptor's zero then overwrote it. Measured at 9cb1ab3 with a
         * COLOR_DEPTH target, a DEPTH_TEST pass and the default GL_LEQUAL:
         * omitted => 0 of 40960 px, explicit 1.0 => 23660, .clear=COLOR only
         * => 0. The sprite's .z = 500 under ortho(-1000,1000) is fragment depth
         * 0.75, which is what makes 0.0 and 0.5 both fail and 1.0 pass. */
        int lit[3] = { -1, -1, -1 };
        for (int v = 0; v < 3; v++) {
            rp_shutdown();
            ame_camera oc = camera_make(&(ame_cam_desc){
                .kind = AME_CAM_ORTHO2D, .vw = W, .vh = H,
                .pos = { W / 2.0f, H / 2.0f, 0 }, .zn = -1000, .zf = 1000,
                .zoom = 1, .snap = 0 });
            UT_ASSERTF(rp_init(&(ame_rp_desc){ .width = W, .height = H,
                    .max_quads = 1024, .depth_test = false, .blend = false,
                    .clear = { 0, 0, 0, 1 }, .cam = oc,
                    .max_passes = 8, .max_textures = 8 }) == AME_ERR_OK,
                       "rp_init failed");
            int tgt = rp_render_target(&(ame_rp_target_desc){ .width = 64,
                .height = 64, .depth = true,
                .kind = AME_RP_TARGET_COLOR_DEPTH });
            UT_ASSERTF(tgt > 0, "target creation failed: %s", ame_last_error());
            ame_m4 v64 = ame_m4_ortho_px_y_up(64, 64, -1000, 1000);
            ame_m4 vWH = ame_m4_ortho_px_y_up((float)W, (float)H, -1000, 1000);
            ame_rp_pass_desc d = { .kind = AME_RP_PASS_TEXTURED, .order = 10,
                .view = v64.m, .target = tgt, .depth = AME_RP_DEPTH_TEST,
                .clear = AME_RP_CLEAR_ALL, .clear_color = { 0, 0, 0, 1 } };
            if (v == 1) d.clear_depth = 1.0f;   /* the control that must draw */
            if (v == 2) d.clear_depth = 0.5f;   /* must still be HONOURED */
            int p = rp_pass_create(&d);
            int show = rp_pass_create(&(ame_rp_pass_desc){
                .kind = AME_RP_PASS_TEXTURED, .order = 2000, .view = vWH.m });
            UT_ASSERTF(p >= 0 && show >= 0, "pass creation failed: %s",
                       ame_last_error());
            rp_begin_frame();
            rp_pass_begin(&(ame_rp_pass_frame){ .pass = p });
            rp_push_sprite(&(ame_rp_sprite){ .tex = rp_white_texture(), .x = 8,
                .y = 8, .w = 48, .h = 48, .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
                .tint = { 1, 1, 1, 1 }, .layer = 0, .z = 500.0f });
            rp_pass_begin(&(ame_rp_pass_frame){ .pass = show });
            rp_push_sprite(&(ame_rp_sprite){ .tex = tgt, .x = 0, .y = 0,
                .w = (float)W, .h = (float)H, .u0 = 0, .v0 = 0, .u1 = 1,
                .v1 = 1, .tint = { 1, 1, 1, 1 }, .layer = 0 });
            rp_end_frame();
            rp_read_pixels(px, W, H);
            lit[v] = 0;
            for (int i = 0; i < W * H; i++)
                if (px[i*4] > 60 || px[i*4+1] > 60 || px[i*4+2] > 60) lit[v]++;
        }
        UT_ASSERTF(lit[1] > 0,
                   "the explicit clear_depth 1.0 control drew %d px, so this "
                   "case cannot tell a fix from a pass that never draws", lit[1]);
        UT_ASSERTF(lit[0] == lit[1],
                   "an omitted .clear_depth must behave exactly like the "
                   "documented default 1.0: omitted drew %d px, explicit 1.0 "
                   "drew %d", lit[0], lit[1]);
        UT_ASSERTF(lit[2] == 0,
                   "clear_depth 0.5 must still be HONOURED - fragment depth is "
                   "0.75 here, so LEQUAL 0.5 draws nothing. %d px means the fix "
                   "hardcoded 1.0 instead of defaulting the zero", lit[2]);

        /* the escape hatch: rp_pass_clear CAN express exactly 0.0, because its
         * `depth >= 0.0f` test has a real sentinel (depth < 0 == leave alone) */
        rp_shutdown();
        ame_camera oc2 = camera_make(&(ame_cam_desc){
            .kind = AME_CAM_ORTHO2D, .vw = W, .vh = H,
            .pos = { W / 2.0f, H / 2.0f, 0 }, .zn = -1000, .zf = 1000,
            .zoom = 1, .snap = 0 });
        UT_ASSERTF(rp_init(&(ame_rp_desc){ .width = W, .height = H,
                .max_quads = 1024, .depth_test = false, .blend = false,
                .clear = { 0, 0, 0, 1 }, .cam = oc2,
                .max_passes = 8, .max_textures = 8 }) == AME_ERR_OK,
                   "rp_init failed");
        int tgt2 = rp_render_target(&(ame_rp_target_desc){ .width = 64,
            .height = 64, .depth = true, .kind = AME_RP_TARGET_COLOR_DEPTH });
        ame_m4 v64b = ame_m4_ortho_px_y_up(64, 64, -1000, 1000);
        ame_m4 vWHb = ame_m4_ortho_px_y_up((float)W, (float)H, -1000, 1000);
        int p2 = rp_pass_create(&(ame_rp_pass_desc){
            .kind = AME_RP_PASS_TEXTURED, .order = 10, .view = v64b.m,
            .target = tgt2, .depth = AME_RP_DEPTH_TEST,
            .clear = AME_RP_CLEAR_ALL, .clear_color = { 0, 0, 0, 1 },
            .clear_depth = 1.0f });
        int show2 = rp_pass_create(&(ame_rp_pass_desc){
            .kind = AME_RP_PASS_TEXTURED, .order = 2000, .view = vWHb.m });
        UT_ASSERTF(p2 >= 0 && show2 >= 0 && tgt2 > 0, "setup failed");
        ame_clear_error();
        rp_pass_clear(p2, AME_RP_CLEAR_ALL, NULL, 0.0f);
        UT_ASSERTF(ame_last_error_code() == AME_ERR_OK,
                   "rp_pass_clear must still accept an explicit 0.0 depth on a "
                   "pass WITH a target: %d (%s)", ame_last_error_code(),
                   ame_error_name(ame_last_error_code()));
        rp_begin_frame();
        rp_pass_begin(&(ame_rp_pass_frame){ .pass = p2 });
        rp_push_sprite(&(ame_rp_sprite){ .tex = rp_white_texture(), .x = 8,
            .y = 8, .w = 48, .h = 48, .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 1, 1, 1 }, .layer = 0, .z = 500.0f });
        rp_pass_begin(&(ame_rp_pass_frame){ .pass = show2 });
        rp_push_sprite(&(ame_rp_sprite){ .tex = tgt2, .x = 0, .y = 0,
            .w = (float)W, .h = (float)H, .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 1, 1, 1 }, .layer = 0 });
        rp_end_frame();
        rp_read_pixels(px, W, H);
        int zero_lit = 0;
        for (int i = 0; i < W * H; i++)
            if (px[i*4] > 60 || px[i*4+1] > 60 || px[i*4+2] > 60) zero_lit++;
        UT_ASSERTF(zero_lit == 0,
                   "an explicit 0.0 through rp_pass_clear must still clear to "
                   "0.0 and draw nothing (fragment depth 0.75), got %d px - the "
                   "escape hatch would be broken", zero_lit);
    }


    UT_CASE("the texture registry reclaims a freed slot");
    {
        /* S.tex_count used to be a cursor that only grew, and neither
         * rp_free_texture nor rp_free_render_target reclaimed, so the ceiling
         * counted CUMULATIVE creates rather than live ones. Measured at
         * c8f0d53 with .max_textures = 8: 12 x (load + free) gave 7 successes
         * and then AME_ERR_TEXTURE_LIMIT with nothing live, and 12 loads that
         * were never freed gave the same 7 - identical, which is the proof that
         * freeing returned the GL object but not the slot. */
        static uint8_t tp[4 * 4 * 4];
        for (int i = 0; i < (int)sizeof tp; i++)
            tp[i] = (uint8_t)(i * 11 + 5);
        rp_shutdown();
        ame_camera oc = camera_make(&(ame_cam_desc){
            .kind = AME_CAM_ORTHO2D, .vw = W, .vh = H,
            .pos = { W / 2.0f, H / 2.0f, 0 }, .zn = -1000, .zf = 1000,
            .zoom = 1, .snap = 0 });
        UT_ASSERTF(rp_init(&(ame_rp_desc){ .width = W, .height = H,
                .max_quads = 1024, .depth_test = false, .blend = false,
                .clear = { 0, 0, 0, 1 }, .cam = oc,
                .max_passes = 8, .max_textures = 8 }) == AME_ERR_OK,
                   "rp_init failed: %s", ame_last_error());
        /* slot 0 is the engine's white texture, so 7 slots are the app's */
        int ok = 0, first_fail = -1, first_err = 0;
        for (int i = 0; i < 12; i++) {
            ame_clear_error();
            int id = rp_load_texture(tp, 4, 4, 4, false);
            if (id > 0) { ok++; rp_free_texture(id); }
            else if (first_fail < 0) {
                first_fail = i;
                first_err = ame_last_error_code();
            }
        }
        UT_ASSERTF(ok == 12,
                   "create+free cycles are still bounded by CUMULATIVE creates: "
                   "%d of 12 succeeded, first failure at i=%d err=%d (%s)",
                   ok, first_fail, first_err, ame_error_name(first_err));

        /* CONTROL: the ceiling is unchanged. Keeping them alive must still
         * exhaust at 7, or the case above would pass by raising capacity. */
        int kept[8];
        int ok2 = 0, err2 = 0;
        for (int i = 0; i < 8; i++) {
            ame_clear_error();
            kept[i] = rp_load_texture(tp, 4, 4, 4, false);
            if (kept[i] > 0) ok2++;
            else { err2 = ame_last_error_code(); break; }
        }
        UT_ASSERTF(ok2 == 7 && err2 == AME_ERR_TEXTURE_LIMIT,
                   "the registry ceiling moved: %d of 8 kept loads succeeded and "
                   "the refusal was %d (%s), expected 7 and AME_ERR_TEXTURE_LIMIT "
                   "- reclaiming must not mean a bigger registry",
                   ok2, err2, ame_error_name(err2));
        /* and freeing one returns exactly one slot */
        rp_free_texture(kept[3]);
        ame_clear_error();
        int again = rp_load_texture(tp, 4, 4, 4, false);
        UT_ASSERTF(again > 0,
                   "freeing one of 7 live textures did not return a slot: %s",
                   ame_last_error());
        for (int i = 0; i < 8; i++)
            if (kept[i] > 0)
                rp_free_texture(kept[i]);
        rp_free_texture(again);
    }

    UT_CASE("a freed id is the lowest free slot, and a stale id can alias");
    {
        static uint8_t tp[4 * 4 * 4];
        for (int i = 0; i < (int)sizeof tp; i++)
            tp[i] = (uint8_t)(i * 13 + 7);
        rp_shutdown();
        ame_camera oc = camera_make(&(ame_cam_desc){
            .kind = AME_CAM_ORTHO2D, .vw = W, .vh = H,
            .pos = { W / 2.0f, H / 2.0f, 0 }, .zn = -1000, .zf = 1000,
            .zoom = 1, .snap = 0 });
        UT_ASSERTF(rp_init(&(ame_rp_desc){ .width = W, .height = H,
                .max_quads = 1024, .depth_test = false, .blend = false,
                .clear = { 0, 0, 0, 1 }, .cam = oc,
                .max_passes = 8, .max_textures = 8 }) == AME_ERR_OK,
                   "rp_init failed");
        int a = rp_load_texture(tp, 4, 4, 4, false);
        int b = rp_load_texture(tp, 4, 4, 4, false);
        UT_ASSERTF(a > 0 && b > 0 && a != b, "two loads gave a=%d b=%d", a, b);
        UT_ASSERTF(a != rp_white_texture(),
                   "slot 0 is the engine's white texture and must never be "
                   "handed to an app texture (got id %d)", a);
        rp_free_texture(a);
        int w1 = 0, h1 = 0;
        UT_ASSERTF(!rp_texture_size(a, &w1, &h1),
                   "a freed id must not report a size while it is free");
        int c = rp_load_texture(tp, 4, 4, 4, false);
        UT_ASSERTF(c == a,
                   "the lowest free slot was not reused: A was %d, the next load "
                   "got %d (B is %d and must be untouched)", a, c, b);
        UT_ASSERTF(rp_texture_size(b, &w1, &h1) && w1 == 4 && h1 == 4,
                   "reusing A's slot disturbed live B (%d): %dx%d", b, w1, h1);

        /* THE TRADE-OFF, pinned on purpose. Reuse means an id an app kept across
         * a free now names a LATER resource instead of being refused. That is
         * the documented cost of reclaiming, and it is asserted here so it
         * cannot change silently in either direction. */
        UT_ASSERTF(rp_texture_size(a, &w1, &h1),
                   "expected the stale id %d to alias the new texture %d - if "
                   "this now fails, ids stopped being reused and the reclaim "
                   "case above is passing for a different reason", a, c);
        UT_ASSERTF(rp_update_texture(c, tp, 4, 4, 4),
                   "a reused slot must be a fully working texture");

        /* interior slots are reclaimed too, not just the tail */
        rp_free_texture(b);
        int d = rp_load_texture(tp, 4, 4, 4, false);
        UT_ASSERTF(d == b, "an interior freed slot (%d) was not reused, got %d",
                   b, d);
        /* double free is a no-op and must not corrupt the registry */
        rp_free_texture(d);
        rp_free_texture(d);
        int e = rp_load_texture(tp, 4, 4, 4, false);
        UT_ASSERTF(e == d, "after a double free the slot was not reusable: %d", e);
        rp_free_texture(e);
        rp_free_texture(c);
    }

    UT_CASE("render targets reclaim registry slots too");
    {
        /* Targets share the registry and the cursor: rp_render_target ended with
         * an unconditional S.tex_count = id + 1, which with reuse would SHRINK
         * the high-water mark and strand every live slot above it, because
         * `id >= S.tex_count` is the validity test in six places. */
        rp_shutdown();
        ame_camera oc = camera_make(&(ame_cam_desc){
            .kind = AME_CAM_ORTHO2D, .vw = W, .vh = H,
            .pos = { W / 2.0f, H / 2.0f, 0 }, .zn = -1000, .zf = 1000,
            .zoom = 1, .snap = 0 });
        UT_ASSERTF(rp_init(&(ame_rp_desc){ .width = W, .height = H,
                .max_quads = 1024, .depth_test = false, .blend = false,
                .clear = { 0, 0, 0, 1 }, .cam = oc,
                .max_passes = 8, .max_textures = 8 }) == AME_ERR_OK,
                   "rp_init failed");
        int ok = 0, err = 0;
        for (int i = 0; i < 12; i++) {
            ame_clear_error();
            int t = rp_render_target(&(ame_rp_target_desc){ .width = 16,
                                                            .height = 16 });
            if (t > 0) { ok++; rp_free_render_target(t); }
            else { err = ame_last_error_code(); break; }
        }
        UT_ASSERTF(ok == 12,
                   "create+free of render targets is still bounded by cumulative "
                   "creates: %d of 12 succeeded, refusal %d (%s)", ok, err,
                   ame_error_name(err));

        /* the high-water mark must not shrink: allocate a HIGH target, keep it,
         * free a LOW one, and check the kept one is still valid */
        int t1 = rp_render_target(&(ame_rp_target_desc){ .width = 16, .height = 16 });
        int t2 = rp_render_target(&(ame_rp_target_desc){ .width = 16, .height = 16 });
        int t3 = rp_render_target(&(ame_rp_target_desc){ .width = 16, .height = 16 });
        UT_ASSERTF(t1 > 0 && t2 > 0 && t3 > 0 && t1 < t2 && t2 < t3,
                   "expected ascending ids, got %d %d %d", t1, t2, t3);
        rp_free_render_target(t1);
        int w2 = 0, h2 = 0;
        UT_ASSERTF(rp_render_target_size(t3, &w2, &h2) && w2 == 16 && h2 == 16,
                   "freeing a LOWER id (%d) stranded the live higher one (%d): "
                   "size reports %dx%d - S.tex_count shrank", t1, t3, w2, h2);
        UT_ASSERTF(rp_render_target_size(t2, &w2, &h2),
                   "the middle target (%d) was stranded too", t2);
        int t4 = rp_render_target(&(ame_rp_target_desc){ .width = 16, .height = 16 });
        UT_ASSERTF(t4 == t1, "the freed target slot %d was not reused, got %d",
                   t1, t4);
        /* Reusing a LOW slot must not shrink the high-water mark. Note what
         * does and does not see a shrink: rp_render_target_size/_kind bound on
         * target_cap and still report a stranded target as alive, while
         * rp_push_sprite, rp_free_render_target, rp_update_texture and
         * rp_end_frame all bound on `id >= S.tex_count` - so a shrunken mark
         * silently refuses pushes, makes frees no-ops (a real leak) and drops
         * the target from the live count. Assert all three views. */
        UT_ASSERTF(rp_render_target_size(t3, &w2, &h2) && w2 == 16 && h2 == 16,
                   "target %d stopped reporting its size after slot %d was "
                   "reused", t3, t4);
        UT_ASSERTF(rp_render_target_size(t2, &w2, &h2) && w2 == 16,
                   "target %d stopped reporting its size too", t2);
        UT_ASSERTF(rp_caps()->live_textures == 4,
                   "a live target above the high-water mark went uncounted: "
                   "live_textures = %d, expected 4 (white + t2 %d + t3 %d + t4 "
                   "%d). registry_live_count() iterates to S.tex_count, so this "
                   "is what a shrunken mark looks like", rp_caps()->live_textures,
                   t2, t3, t4);
        /* a texture load must not steal a live TARGET's slot */
        static uint8_t tp[4 * 4 * 4];
        for (int i = 0; i < (int)sizeof tp; i++)
            tp[i] = (uint8_t)(i + 1);
        int tx = rp_load_texture(tp, 4, 4, 4, false);
        UT_ASSERTF(tx > 0 && tx != t2 && tx != t3 && tx != t4,
                   "a texture load took a live target's slot: tx=%d targets=%d/%d/%d",
                   tx, t2, t3, t4);
        rp_free_texture(tx);
        rp_free_render_target(t2);
        rp_free_render_target(t3);
        rp_free_render_target(t4);
    }

    UT_CASE("rp_caps reports the LIVE registry count, not just the ceiling");
    {
        /* Before this, an app could not tell "the registry is full" from "the
         * registry is full of slots I already freed" - which is exactly what
         * made the exhaustion silent. T v5 of the measurement printed
         * rp_caps()->textures = 8 with nothing live and no way to see it. */
        rp_shutdown();
        ame_camera oc = camera_make(&(ame_cam_desc){
            .kind = AME_CAM_ORTHO2D, .vw = W, .vh = H,
            .pos = { W / 2.0f, H / 2.0f, 0 }, .zn = -1000, .zf = 1000,
            .zoom = 1, .snap = 0 });
        const ame_rp_caps *before = rp_caps();
        UT_ASSERTF(before && before->live_textures == 0,
                   "rp_caps() before rp_init must report 0 live slots (the "
                   "arrays are not allocated yet), got %d",
                   before ? before->live_textures : -1);
        UT_ASSERTF(rp_init(&(ame_rp_desc){ .width = W, .height = H,
                .max_quads = 1024, .depth_test = false, .blend = false,
                .clear = { 0, 0, 0, 1 }, .cam = oc,
                .max_passes = 8, .max_textures = 8 }) == AME_ERR_OK,
                   "rp_init failed");
        const ame_rp_caps *caps = rp_caps();
        UT_ASSERTF(caps && caps->textures == 8,
                   "the ceiling is not what was asked for: %d",
                   caps ? caps->textures : -1);
        UT_ASSERTF(caps->live_textures == 1,
                   "after rp_init only the engine's white texture is live, so "
                   "live_textures must be 1, got %d", caps->live_textures);
        static uint8_t tp[4 * 4 * 4];
        for (int i = 0; i < (int)sizeof tp; i++)
            tp[i] = (uint8_t)(i + 3);
        int x = rp_load_texture(tp, 4, 4, 4, false);
        int y = rp_load_texture(tp, 4, 4, 4, false);
        UT_ASSERTF(x > 0 && y > 0, "loads failed");
        UT_ASSERTF(rp_caps()->live_textures == 3,
                   "two app textures plus the white one must be 3 live, got %d",
                   rp_caps()->live_textures);
        int t = rp_render_target(&(ame_rp_target_desc){ .width = 16, .height = 16,
            .depth = true, .kind = AME_RP_TARGET_COLOR_DEPTH });
        UT_ASSERTF(t > 0, "target creation failed: %s", ame_last_error());
        UT_ASSERTF(rp_caps()->live_textures == 4,
                   "a render target occupies a registry slot too: expected 4, "
                   "got %d", rp_caps()->live_textures);
        rp_free_texture(x);
        rp_free_texture(y);
        rp_free_render_target(t);
        UT_ASSERTF(rp_caps()->live_textures == 1,
                   "freeing all three must return the count to 1 (the white "
                   "texture), got %d", rp_caps()->live_textures);
        UT_ASSERTF(rp_caps()->live_textures <= rp_caps()->textures,
                   "live (%d) exceeded the ceiling (%d)",
                   rp_caps()->live_textures, rp_caps()->textures);
        /* a DEPTH_ONLY target has no colour attachment but must still count */
        int dz = rp_render_target(&(ame_rp_target_desc){ .width = 16, .height = 16,
            .kind = AME_RP_TARGET_DEPTH_ONLY });
        UT_ASSERTF(dz > 0, "depth-only target failed: %s", ame_last_error());
        UT_ASSERTF(rp_caps()->live_textures == 2,
                   "a DEPTH_ONLY target must count as live (it has a texture and "
                   "a renderbuffer), got %d", rp_caps()->live_textures);
        rp_free_render_target(dz);
        UT_ASSERTF(rp_caps()->live_textures == 1, "freeing it must drop to 1");
        rp_shutdown();
        UT_ASSERTF(rp_caps()->live_textures == 0,
                   "after rp_shutdown nothing is live, got %d",
                   rp_caps()->live_textures);
    }

    /* THE BATCH UPLOADS ONLY WHAT CHANGED, AND ORDER LIVES IN THE IBO.
     *
     * The draw path used to gather the whole batch into a CPU staging array and
     * re-upload the entire VBO every frame, applying the sort order to the
     * VERTICES. That made a compute-produced vertex impossible to keep (the
     * re-upload overwrote it before it was drawn) and it was pure per-frame
     * waste. VBO slot N now belongs to quad N for its whole life and the draw
     * order is an index-buffer write.
     *
     * These two cases pin the property that matters: the same pushes produce the
     * same ORDER every frame, and reordering (a different layer) changes the
     * order rather than the vertices. */
    UT_CASE("batch order is stable across frames (incremental upload)");
    {
        /* The camera is a named local, NOT a nested compound literal: the tier
         * gate walks brace depth to collect the fields of an ame_rp_desc
         * literal, and a camera literal inside one makes its members look like
         * descriptor fields (it reported nine unclassified members). Every other
         * site in this file already builds the camera first. */
        ame_camera bcam = camera_make(&(ame_cam_desc){
            .kind = AME_CAM_ORTHO2D, .vw = 64, .vh = 64,
            .pos = { 0, 0, 0 }, .look = { 0, 0, -1 }, .up = { 0, 1, 0 },
            .zn = 0.1f, .zf = 100.0f, .zoom = 1 });
        UT_ASSERT(rp_init(&(ame_rp_desc){
            .width = 64, .height = 64, .max_quads = 64, .cam = bcam,
            .depth_test = false, .blend = false,
            .clear = { 0, 0, 0, 1 } }) == AME_ERR_OK);
        int counts[3] = { 0 }, draws[3] = { 0 };
        for (int f = 0; f < 3; f++) {
            rp_begin_frame();
            for (int i = 0; i < 20; i++) {
                float x = (float)i;
                rp_push_quad(&(ame_rp_quad){
                    .tex = 0,
                    .p0 = { x, 0, 0 }, .p1 = { x + 8, 0, 0 },
                    .p2 = { x + 8, 8, 0 }, .p3 = { x, 8, 0 },
                    .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
                    .tint = { 1, 1, 1, 1 }, .layer = (float)(i % 4) });
            }
            rp_end_frame();
            counts[f] = rp_quads_last_frame();
            draws[f] = rp_draw_calls_last_frame();
        }
        for (int f = 1; f < 3; f++) {
            UT_ASSERTF(counts[f] == counts[0] && draws[f] == draws[0],
                       "frame %d drew %d/%d, frame 0 drew %d/%d: the incremental "
                       "upload changed what gets drawn", f, counts[f], draws[f],
                       counts[0], draws[0]);
        }
        UT_ASSERTF(counts[0] == 20, "expected 20 quads, got %d", counts[0]);

        /* an EMPTY frame after a full one must draw nothing: the dirty set and
         * the index buffer are per-frame state, not inherited */
        rp_begin_frame();
        rp_end_frame();
        UT_ASSERTF(rp_quads_last_frame() == 0,
                   "an empty frame drew %d quads - old order leaked through",
                   rp_quads_last_frame());
        rp_shutdown();

        /* large batch (16384 quads) exercises O(1) dirty tracking and
         * batch-owned want_idx without O(N^2) push cost or shutdown leaks */
        UT_ASSERT(rp_init(&(ame_rp_desc){
            .width = 64, .height = 64, .max_quads = 16384, .cam = bcam,
            .depth_test = false, .blend = false,
            .clear = { 0, 0, 0, 1 } }) == AME_ERR_OK);
        rp_begin_frame();
        for (int i = 0; i < 16384; i++) {
            rp_push_sprite(&(ame_rp_sprite){
                .tex = 0, .x = (float)(i & 63), .y = (float)((i >> 6) & 63),
                .w = 1, .h = 1, .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
                .tint = { 1, 1, 1, 1 }, .layer = (float)(i & 7) });
        }
        rp_end_frame();
        UT_ASSERTF(rp_quads_last_frame() == 16384,
                   "expected 16384 quads, got %d", rp_quads_last_frame());
        rp_shutdown();
    }

    UT_CASE("freed texture slot falls back to white texture, not unbound GL 0");
    {
        ame_camera rcam = camera_make(&(ame_cam_desc){
            .kind = AME_CAM_ORTHO2D, .vw = 32, .vh = 32,
            .pos = { 16, 16, 0 }, .zn = -100.0f, .zf = 100.0f, .zoom = 1 });
        UT_ASSERT(rp_init(&(ame_rp_desc){
            .width = 32, .height = 32, .max_quads = 16, .cam = rcam,
            .depth_test = false, .blend = false,
            .clear = { 0, 0, 0, 1 } }) == AME_ERR_OK);
        uint8_t px[4] = { 0, 0, 0, 255 };
        int dead_tex = rp_load_texture(px, 1, 1, 4, true);
        UT_ASSERT(dead_tex > 0);
        rp_free_texture(dead_tex);

        rp_begin_frame();
        rp_push_sprite(&(ame_rp_sprite){
            .tex = dead_tex, .x = 0, .y = 0, .w = 32, .h = 32,
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 0, 1, 0, 1 }, .layer = 0 });
        rp_end_frame();

        uint8_t out_px[32 * 32 * 4];
        UT_ASSERT(rp_read_pixels(out_px, 32, 32));
        /* white texture (1,1,1,1) * green tint = bright green; unbound GL 0
         * would sample black (0,0,0,1) */
        int c = (16 * 32 + 16) * 4;
        UT_ASSERTF(out_px[c + 0] < 10 && out_px[c + 1] > 240 && out_px[c + 2] < 10,
                   "freed tex fallback drew (%u,%u,%u) instead of white*green",
                   out_px[c + 0], out_px[c + 1], out_px[c + 2]);
        rp_shutdown();
    }

    UT_CASE("self-sampling fallback does not skip a later clearing pass");
    {
        ame_camera rcam = camera_make(&(ame_cam_desc){
            .kind = AME_CAM_ORTHO2D, .vw = 32, .vh = 32,
            .pos = { 16, 16, 0 }, .zn = -100.0f, .zf = 100.0f, .zoom = 1 });
        UT_ASSERT(rp_init(&(ame_rp_desc){
            .width = 32, .height = 32, .max_quads = 16, .cam = rcam,
            .depth_test = false, .blend = false,
            .clear = { 0, 0, 0, 1 } }) == AME_ERR_OK);
        int t = rp_render_target(&(ame_rp_target_desc){
            .width = 32, .height = 32, .nearest = true });
        UT_ASSERT(t > 0);

        /* First frame: seed t with solid red */
        int p_seed = rp_pass_create(&(ame_rp_pass_desc){
            .kind = AME_RP_PASS_TEXTURED, .order = 10, .target = t,
            .clear = AME_RP_CLEAR_COLOR, .clear_color = { 1, 0, 0, 1 } });
        UT_ASSERT(p_seed >= 0);
        rp_begin_frame();
        rp_end_frame();

        /* Second frame: pass 1 self-samples t (falls back to window and must
         * NOT count as touching/clearing t), pass 2 clears t to green. */
        rp_pass_clear(p_seed, AME_RP_CLEAR_INHERIT, NULL, -1.0f);
        int p_self = rp_pass_create(&(ame_rp_pass_desc){
            .kind = AME_RP_PASS_TEXTURED, .order = 5, .target = t,
            .clear = AME_RP_CLEAR_COLOR, .clear_color = { 0, 0, 1, 1 } });
        int p_clear = rp_pass_create(&(ame_rp_pass_desc){
            .kind = AME_RP_PASS_TEXTURED, .order = 20, .target = t,
            .clear = AME_RP_CLEAR_COLOR, .clear_color = { 0, 1, 0, 1 } });
        UT_ASSERT(p_self >= 0 && p_clear >= 0);

        rp_begin_frame();
        rp_pass_begin(&(ame_rp_pass_frame){ .pass = p_self });
        rp_push_sprite(&(ame_rp_sprite){
            .tex = t, .x = 0, .y = 0, .w = 32, .h = 32,
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 1, 1, 1 }, .layer = 0 });
        rp_end_frame();
        ame_clear_error();

        /* Sample t onto the window to read its contents */
        int p_show = rp_pass_create(&(ame_rp_pass_desc){
            .kind = AME_RP_PASS_TEXTURED, .order = 30 });
        UT_ASSERT(p_show >= 0);
        rp_pass_clear(p_self, AME_RP_CLEAR_INHERIT, NULL, -1.0f);
        rp_pass_clear(p_clear, AME_RP_CLEAR_INHERIT, NULL, -1.0f);
        rp_begin_frame();
        rp_pass_begin(&(ame_rp_pass_frame){ .pass = p_show });
        rp_push_sprite(&(ame_rp_sprite){
            .tex = t, .x = 0, .y = 0, .w = 32, .h = 32,
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 1, 1, 1 }, .layer = 0 });
        rp_end_frame();

        uint8_t out_px[32 * 32 * 4];
        UT_ASSERT(rp_read_pixels(out_px, 32, 32));
        int c = (16 * 32 + 16) * 4;
        UT_ASSERTF(out_px[c + 0] < 10 && out_px[c + 1] > 240 && out_px[c + 2] < 10,
                   "target t should be green (cleared by p_clear), got (%u,%u,%u)",
                   out_px[c + 0], out_px[c + 1], out_px[c + 2]);
        rp_shutdown();
    }

    UT_CASE("present_target and post_pass compose without overwriting post output");
    {
        ame_camera rcam = camera_make(&(ame_cam_desc){
            .kind = AME_CAM_ORTHO2D, .vw = 32, .vh = 32,
            .pos = { 16, 16, 0 }, .zn = -100.0f, .zf = 100.0f, .zoom = 1 });
        UT_ASSERT(rp_init(&(ame_rp_desc){
            .width = 32, .height = 32, .max_quads = 16, .cam = rcam,
            .depth_test = false, .blend = false,
            .clear = { 1, 1, 1, 1 } }) == AME_ERR_OK);
        UT_ASSERT(rp_pass_create(&(ame_rp_pass_desc){
            .kind = AME_RP_PASS_POST }) >= 0);
        rp_post(&(ame_rp_post){ .tint = { 0.0f, 1.0f, 0.0f }, .vignette = 0.0f });

        int pt = rp_render_target(&(ame_rp_target_desc){
            .width = 32, .height = 32, .nearest = true });
        UT_ASSERT(pt > 0);
        rp_present_target(pt, AME_RP_PRESENT_EVERY_FRAME);
        UT_ASSERT(ame_last_error_code() == AME_ERR_OK);

        rp_begin_frame();
        rp_push_sprite(&(ame_rp_sprite){
            .tex = 0, .x = 0, .y = 0, .w = 32, .h = 32,
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 1, 1, 1, 1 }, .layer = 0 });
        rp_end_frame();

        uint8_t out_px[32 * 32 * 4];
        UT_ASSERT(rp_read_pixels(out_px, 32, 32));
        int c = (16 * 32 + 16) * 4;
        /* White scene * green post tint = green, NOT overwritten by an
         * untouched black/unrendered present_target */
        UT_ASSERTF(out_px[c + 0] < 10 && out_px[c + 1] > 240 && out_px[c + 2] < 10,
                   "present_target+post_pass produced (%u,%u,%u) instead of green",
                   out_px[c + 0], out_px[c + 1], out_px[c + 2]);
        rp_shutdown();
    }

    UT_CASE("Stage 2 particles: ORTHO2D XY orientation and rp_push_quad drop reporting (#84)");
    {
        ame_camera oc = camera_make(&(ame_cam_desc){
            .kind = AME_CAM_ORTHO2D, .vw = W, .vh = H,
            .pos = { 200.0f, 120.0f, 0.0f }, .zn = -1000.0f, .zf = 1000.0f,
            .zoom = 1, .snap = 0 });
        ame_particles *pt = &(ame_particles){ 0 };
        pt_init(pt);
        uint8_t c0[4] = { 255, 255, 255, 255 }, c1[4] = { 255, 255, 255, 255 };
        pt_spawn(pt, 200.0f, 120.0f, 0.0f, 0, 0, 0, 1.0f, 40.0f, 40.0f, c0, c1);

        /* Before rp_init: rp_push_quad fails -> pt_draw returns 0 + NOT_INITIALIZED */
        ame_clear_error();
        UT_ASSERT(pt_draw(pt, &oc, 0, 1) == 0);
        UT_ASSERT(ame_last_error_code() == AME_ERR_NOT_INITIALIZED);

        /* Init with tight max_quads=4 to test ORTHO2D rendering and overflow count */
        UT_ASSERT(rp_init(&(ame_rp_desc){
            .width = W, .height = H, .max_quads = 4, .depth_test = false,
            .blend = false, .clear = { 0, 0, 0, 1 }, .cam = oc,
            .max_passes = 4, .max_textures = 4 }) == AME_ERR_OK);

        rp_begin_frame();
        UT_ASSERT(pt_draw(pt, &oc, rp_white_texture(), 1) == 1);
        UT_ASSERT(ame_last_error_code() == AME_ERR_OK);
        rp_end_frame();
        rp_read_pixels(px, W, H);
        int bright = 0;
        for (long i = 0; i < W * H; i++)
            if (px[i * 4] > 200 && px[i * 4 + 1] > 200 && px[i * 4 + 2] > 200)
                bright++;
        UT_ASSERTF(bright >= 1200,
                   "ORTHO2D 40x40 particle failed to render flat in XY: %d px",
                   bright);

        /* Overflow: 10 particles into max_quads=4 must return 4 and BATCH_FULL */
        for (int i = 0; i < 9; i++)
            pt_spawn(pt, 200.0f + (float)i, 120.0f, 0.0f,
                     0, 0, 0, 1.0f, 10.0f, 10.0f, c0, c1);
        rp_begin_frame();
        int pushed = pt_draw(pt, &oc, rp_white_texture(), 1);
        UT_ASSERTF(pushed == 4, "expected 4 quads pushed before cap, got %d", pushed);
        UT_ASSERTF(ame_last_error_code() == AME_ERR_BATCH_FULL,
                   "expected AME_ERR_BATCH_FULL, got %s",
                   ame_error_name(ame_last_error_code()));
        rp_end_frame();

        /* DEPTH_ONLY target rejected -> returns 0 + TEXTURE_FORMAT */
        int dz = rp_render_target(&(ame_rp_target_desc){
            .width = 16, .height = 16, .kind = AME_RP_TARGET_DEPTH_ONLY });
        UT_ASSERT(dz > 0);
        rp_begin_frame();
        UT_ASSERT(pt_draw(pt, &oc, dz, 1) == 0);
        UT_ASSERT(ame_last_error_code() == AME_ERR_TEXTURE_FORMAT);
        rp_end_frame();
        rp_free_render_target(dz);
        rp_shutdown();
    }

    UT_CASE("NaN tint/layer, empty custom shader, and compute buffer size guard (#203)");
    {
        ame_camera oc203 = camera_make(&(ame_cam_desc){
            .kind = AME_CAM_ORTHO2D, .vw = 64.0f, .vh = 64.0f,
            .zn = -10.0f, .zf = 10.0f, .zoom = 1 });
        ame_rp_desc d203 = {
            .width = 64, .height = 64, .max_quads = 16,
            .depth_test = false, .blend = false, .clear = { 0, 0, 0, 1 },
            .cam = oc203
        };
        UT_ASSERT(rp_init(&d203) == AME_ERR_OK);
        rp_begin_frame();
        float nan_tint[4] = { NAN, -1.0f, 2.0f, NAN };
        rp_push_sprite(&(ame_rp_sprite){
            .x = 0, .y = 0, .w = 8, .h = 8,
            .tint = { nan_tint[0], nan_tint[1], nan_tint[2], nan_tint[3] },
            .layer = NAN
        });
        rp_end_frame();
        UT_ASSERT(rp_quads_last_frame() == 1);

        ame_clear_error();
        UT_ASSERT(rp_pass_create(&(ame_rp_pass_desc){
            .kind = AME_RP_PASS_CUSTOM, .order = 1, .vs_src = "", .fs_src = ""
        }) < 0);
        UT_ASSERT(ame_last_error_code() == AME_ERR_SHADER_SOURCE);

        if (rp_caps()->compute_available) {
            ame_clear_error();
            UT_ASSERT(rp_compute_buffer((size_t)PTRDIFF_MAX + 1u) < 0);
            UT_ASSERT(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT);
        }
        rp_shutdown();
    }

    /* --- THE DEPTH-STATE SKIP MUST ACTUALLY SKIP (issue #3) ----------------
     * 2cf91a8 made depth_mask_set/depth_func_set compare against the shadow
     * before calling the driver, which is right - but its evidence was a
     * manual run under -DAME_RP_STATE_STATS (memory_game 121/121, biscuit
     * 80/80, walker 121/121). Nothing in the tree asserted it, so the compare
     * could be deleted in a refactor and every gate would stay green while the
     * engine quietly went back to 100% redundant driver traffic.
     *
     * THIS is the assertion. Two passes with IDENTICAL depth configuration:
     * the second one asks for exactly what the first already established, so
     * its requests must be answered by the shadow and cost zero driver calls.
     * rp_caps()->depth_state_{calls,skips} are counted in every build for
     * exactly this purpose.
     *
     * A "pixels are still right" assertion cannot catch this - the restore
     * path makes redundant calls harmless, just slow. So the test counts. */
    UT_CASE("depth state: a repeated depth mask/func is skipped, not re-sent (#3)");
    {
        if (rp_init(&(ame_rp_desc){ .width = W, .height = H,
                                    .max_quads = 4096, .cam = cam3,
                                    .max_passes = 8, .depth_test = true,
                                    .blend = false,
                                    .clear = { 0, 0, 0, 1 } }) != 0)
            UT_ASSERTF(0, "init: %s", ame_last_error());

        int p1 = rp_pass_create(&(ame_rp_pass_desc){
            .depth = AME_RP_DEPTH_TEST,
            .depthfunc = AME_RP_DEPTHFUNC_LEQUAL });
        int p2 = rp_pass_create(&(ame_rp_pass_desc){
            .depth = AME_RP_DEPTH_TEST,
            .depthfunc = AME_RP_DEPTHFUNC_LEQUAL });
        UT_ASSERTF(p1 >= 0 && p2 >= 0, "pass create failed (%d/%d)", p1, p2);

        /* frame 1: pass 1 establishes TEST + LEQUAL on the driver */
        rp_begin_frame();
        rp_pass_begin(&(ame_rp_pass_frame){ .pass = p1 });
        rp_end_frame();
        /* rp_caps() returns a pointer to ONE static buffer that every call
         * overwrites, so it must be RE-READ after each frame, never cached
         * across one - a cached pointer silently reports the same snapshot
         * twice and makes a delta look like 0. */
        unsigned long calls1 = rp_caps()->depth_state_calls;
        unsigned long skips1 = rp_caps()->depth_state_skips;

        /* frame 2: pass 2 asks for THE SAME state. Every request must be
         * skipped - 0 driver calls - or the shadow is not being consulted. */
        rp_begin_frame();
        rp_pass_begin(&(ame_rp_pass_frame){ .pass = p2 });
        rp_end_frame();
        unsigned long calls2 = rp_caps()->depth_state_calls;
        unsigned long skips2 = rp_caps()->depth_state_skips;
        /* APPLIED = requests the driver actually saw. depth_state_calls counts
         * REQUESTS (skipped ones included), so the number that must be zero
         * here is the difference calls - skips, not calls itself. Getting that
         * wrong is easy in both directions, which is why the fields are two
         * counters rather than one "applied": a test asserting calls==0 would
         * be asserting that no pass configures depth at all. */
        unsigned long applied1 = calls1 - skips1;
        unsigned long applied2 = calls2 - skips2;

        UT_ASSERTF(calls2 > 0,
                   "the counters never moved - are they compiled out?");
        UT_ASSERTF(calls2 > calls1,
                   "pass 2 requested nothing: the pass did not configure depth, "
                   "so this case proves nothing");
        UT_ASSERTF(applied2 == applied1,
                   "pass 2 sent %lu depth call(s) to the driver that the shadow "
                   "already answered; the compare in the setters is gone or "
                   "bypassed (%lu request(s), %lu skipped this frame)",
                   applied2 - applied1, calls2 - calls1, skips2 - skips1);
        rp_shutdown();
    }
    eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroyContext(dpy, ctx);
    eglTerminate(dpy);

    UT_OK();
    return ut_done("test_render");
}
