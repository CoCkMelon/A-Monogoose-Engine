/* tests — the shadow term must scale with the surface's albedo
 * (issue #208 section 10).
 *
 * WHY THIS FILE EXISTS. The LIT pass subtracts the shadowed DIRECT
 * diffuse term from the shaded colour:
 *
 *     shaders/lit.frag
 *         vec4 c = texture(u_tex, v_uv) * v_col;
 *         ...
 *         c.rgb = c.rgb - v_diff * (1.0 - sh) * u_shadow_amt;
 *
 * `v_diff` is the direct diffuse term WITHOUT the texture, but `c` was
 * built WITH the texture. So the amount removed from a shaded fragment
 * did not depend on that fragment's albedo: a dark textured surface was
 * darkened by exactly as much as a white one.
 *
 * With the numbers this test uses (texture rgb 0.6, ground tint 0.55,
 * ambient 0.5, directional 1.0, normal straight up, light straight
 * down):
 *
 *     lit colour   = 0.6 * 0.55 * (0.5 + 1.0)      = 0.495
 *     v_diff       = 0.55 * 1.0                    = 0.55
 *     shadowed, before the fix = 0.495 - 0.55      = -0.055  -> BLACK
 *     shadowed, after  the fix = 0.495 - 0.6*0.55  =  0.165  -> the
 *                                       albedo-scaled ambient, which is
 *                                       what a surface in shadow should
 *                                       show.
 *
 * So before the fix a shadowed textured surface was crushed to pure
 * black - its ambient AND its point lighting wiped out - and the only
 * reason nobody noticed is that the existing shadow case
 * (tests/test_render.c) uses rp_white_texture(), where texture rgb is
 * (1,1,1) and the omission happens to cancel.
 *
 * The fix is bit-identical for a white texture (t.rgb == 1), which is
 * what keeps every existing golden render unchanged; this test asserts
 * that too, by measuring the white case as a control.
 */
#include "utest.h"

#include <ame/ame.h>
#include <ame/camera.h>
#include <ame/math.h>
#include <ame/render.h>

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

/* the scene's numbers - the arithmetic above is these constants */
#define TEX_RGB   0.60f   /* the surface's albedo */
#define GROUND    0.55f   /* the ground quad's vertex tint */
#define AMB       0.50f   /* ambient */
#define LCOL      1.00f   /* directional light colour */
#define TOL       6       /* 8-bit rounding + driver slack */

static uint8_t px[W * H * 4];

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

static void proj3(const ame_camera *c, ame_v3 p, float *sx, float *sy) {
    float x = c->vp.m[0]*p.x + c->vp.m[4]*p.y + c->vp.m[8]*p.z + c->vp.m[12];
    float y = c->vp.m[1]*p.x + c->vp.m[5]*p.y + c->vp.m[9]*p.z + c->vp.m[13];
    float w = c->vp.m[3]*p.x + c->vp.m[7]*p.y + c->vp.m[11]*p.z + c->vp.m[15];
    *sx = (x / w * 0.5f + 0.5f) * (float)c->vw;
    *sy = (1.0f - (y / w * 0.5f + 0.5f)) * (float)c->vh;
}

/* the red channel of one pixel */
static int pixel(int x, int y) {
    return px[((y) * W + (x)) * 4];
}

/* Draw the ground + caster, optionally with the shadow armed, and read
 * back. `tex` is the texture on the GROUND (the surface whose albedo
 * matters); the caster is always the engine's white texture. */
static void draw_scene(ame_camera cam3, int lit_pass, int ground_tex,
                       bool with_shadow, int *under, int *far) {
    float g0[3] = { -4, 0, -4 }, g1[3] = { 4, 0, -4 };
    float g2[3] = { 4, 0, 4 }, g3[3] = { -4, 0, 4 };
    float cs[4][3] = { { 0.0f, 1.2f, -0.1f }, { 1.0f, 1.2f, -0.1f },
                       { 1.0f, 1.2f, 0.9f }, { 0.0f, 1.2f, 0.9f } };
    float gtint[4] = { GROUND, GROUND, GROUND, 1 };
    float ctint[4] = { 0.8f, 0.7f, 0.3f, 1 };
    float ux, uy, fx, fy;
    proj3(&cam3, ame_v3_(0.5f, 0.0f, 0.4f), &ux, &uy);
    proj3(&cam3, ame_v3_(-3.2f, 0.0f, -3.2f), &fx, &fy);
    int iu = (int)ux, iuy = (int)uy, ifx = (int)fx, ify = (int)fy;

    /* The shadow state is FRAME state: rp_shadow() ARMS it and it stays
     * armed until rp_shadow_off(). So the unshadowed measurement has to
     * disarm it explicitly - otherwise the previous case's shadow leaks
     * into this one and the "lit" sample is a shadowed one. */
    if (with_shadow) {
        rp_shadow(&(ame_rp_shadow){ .dir = { 0, -1, 0 },
            .center = { 0, 0, 0 }, .extent = 5.0f });
    } else {
        rp_shadow_off();
    }
    rp_begin_frame();
    ame_rp_pass_frame lit = { lit_pass };
    rp_pass_begin(&lit);
    rp_set_lit(1);
    rp_set_normal((float[3]){ 0, 1, 0 });
    rp_push_quad(&(ame_rp_quad){ .tex = ground_tex,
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
    *under = pixel(iu, iuy);
    *far = pixel(ifx, ify);
}

/* 8-bit value of a linear colour */
static int to8(float v) {
    float c = v * 255.0f;
    int i = (int)(c + 0.5f);
    if (i < 0) i = 0;
    if (i > 255) i = 255;
    return i;
}

int main(void) {
    printf("=== test_shadow_albedo (headless GL) ===\n");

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

    UT_CASE("render pipeline init");
    ame_camera cam3 = camera_make(&(ame_cam_desc){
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
        .clear = { 0.0f, 0.0f, 0.0f, 1.0f },
        .depth_test = true,
        .blend = true,
    };
    int rc = rp_init(&d);
    UT_ASSERTF(rc == 0, "rp_init rc=%d (renderer=%s)", rc, rp_gl_renderer());
    printf("    GL_RENDERER = %s\n", rp_gl_renderer());
    ame_rp_pass_desc litd = { .kind = AME_RP_PASS_LIT };
    int lit = rp_pass_create(&litd);
    UT_ASSERTF(lit >= 0, "lit pass creation failed");
    ame_rp_pass_desc shd = { .kind = AME_RP_PASS_SHADOW, .src = lit };
    UT_ASSERTF(rp_pass_create(&shd) >= 0, "shadow pass creation failed");

    /* a flat texture with the surface's albedo */
    UT_CASE("a textured surface");
    uint8_t texpix[4 * 4 * 4];
    for (int i = 0; i < 4 * 4; i++) {
        texpix[i * 4 + 0] = (uint8_t)(TEX_RGB * 255.0f + 0.5f);
        texpix[i * 4 + 1] = (uint8_t)(TEX_RGB * 255.0f + 0.5f);
        texpix[i * 4 + 2] = (uint8_t)(TEX_RGB * 255.0f + 0.5f);
        texpix[i * 4 + 3] = 255;
    }
    int tex = rp_load_texture(texpix, 4, 4, 4, true);
    UT_ASSERTF(tex > 0, "rp_load_texture failed (id=%d)", tex);

    ame_rp_light li = { .dir = { 0, -1, 0 }, .col = { LCOL, LCOL, LCOL },
        .amb = { AMB, AMB, AMB } };
    rp_lighting(&li);

    /* --- the control: the WHITE texture ------------------------------- */
    UT_CASE("the white texture is unchanged (the control)");
    {
        int lit_under, lit_far, sh_under, sh_far;
        draw_scene(cam3, lit, rp_white_texture(), false, &lit_under, &lit_far);
        draw_scene(cam3, lit, rp_white_texture(), true, &sh_under, &sh_far);
        int want_lit = to8(1.0f * GROUND * (AMB + LCOL));
        int want_sh = to8(1.0f * GROUND * AMB);
        printf("    white: lit %d (want %d), shadowed %d (want %d)\n",
               lit_under, want_lit, sh_under, want_sh);
        UT_ASSERTF(abs(lit_under - want_lit) <= TOL,
                   "white lit ground is %d, expected %d", lit_under, want_lit);
        UT_ASSERTF(abs(sh_under - want_sh) <= TOL,
                   "white shadowed ground is %d, expected %d", sh_under, want_sh);
        UT_ASSERTF(sh_under < lit_under,
                   "the shadow must darken the white ground (%d vs %d)",
                   sh_under, lit_under);
    }

    /* --- the defect: a TEXTURED surface ------------------------------- */
    UT_CASE("a textured surface keeps its albedo in shadow");
    {
        int lit_under, lit_far, sh_under, sh_far;
        draw_scene(cam3, lit, tex, false, &lit_under, &lit_far);
        draw_scene(cam3, lit, tex, true, &sh_under, &sh_far);
        int want_lit = to8(TEX_RGB * GROUND * (AMB + LCOL));
        int want_sh = to8(TEX_RGB * GROUND * AMB);
        printf("    textured: lit %d (want %d), shadowed %d (want %d)\n",
               lit_under, want_lit, sh_under, want_sh);

        /* the lit surface is the texture times the light - unaffected by
         * the shadow term, and the same before and after the fix */
        UT_ASSERTF(abs(lit_under - want_lit) <= TOL,
                   "textured lit ground is %d, expected %d", lit_under, want_lit);

        /* THE ASSERTION: the shadowed surface is the albedo-scaled
         * ambient, not black. Before the fix this was 0 - the direct
         * diffuse was subtracted WITHOUT the texture, which crushed the
         * whole shaded surface to black and took its ambient with it. */
        UT_ASSERTF(sh_under > 0,
                   "the shadowed textured ground is crushed to black (%d); "
                   "the shadow term must scale with the albedo", sh_under);
        UT_ASSERTF(abs(sh_under - want_sh) <= TOL,
                   "textured shadowed ground is %d, expected %d", sh_under,
                   want_sh);
        UT_ASSERTF(sh_under < lit_under,
                   "the shadow must still darken the textured ground (%d vs %d)",
                   sh_under, lit_under);

        /* outside the shadow nothing changes */
        UT_ASSERTF(sh_far == lit_far,
                   "outside the shadow must stay bit-exact (%d vs %d)",
                   lit_far, sh_far);
    }

    rp_shadow_off();
    rp_lighting_off();
    rp_free_texture(tex);

    UT_OK();
    return ut_done("test_shadow_albedo");
}
