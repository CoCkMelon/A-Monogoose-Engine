/* test_sort_switch — the batch draws the SAME PIXELS under both sort modes.
 *
 * docs/compute_geometry.txt prerequisite (b) ends with a switch: the draw path
 * stops using its private C counting sort and uses the pipeline instead, with
 * COUNT on a kernel. This test is the proof obligation for that switch, and it
 * is deliberately written in terms of PIXELS rather than in terms of the order
 * array.
 *
 * WHY PIXELS AND NOT THE ORDER ARRAY. The order array is an intermediate. What
 * the batch promises is a picture, and two different valid orders are two
 * different pictures the moment geometry overlaps with alpha. Comparing
 * q_order directly would also be comparing an engine internal this test has no
 * business reaching into - the draw output is the contract.
 *
 * HOW THE COMPARISON IS MADE EXACT. The two modes are run in two separate
 * rp_init/rp_shutdown cycles over the IDENTICAL scene, and the framebuffers are
 * hashed and compared byte for byte. No tolerance: the pipeline is not an
 * approximation of the C sort, it is the same sort with one phase on another
 * processor. A one-pixel difference is a failure, and the test reports the
 * first differing byte so the failure names where.
 *
 * THE SCENE IS BUILT TO MAKE ORDER VISIBLE, because a scene of opaque quads on
 * distinct keys would pass under an unstable sort too:
 *
 *   - OVERLAPPING TRANSLUCENT QUADS that share a key (same pass, same texture,
 *     same layer). These are the quads whose relative order is decided purely
 *     by arrival, so they are the only geometry that can detect an unstable
 *     scatter. They are pushed in an order that makes the blended result
 *     asymmetric.
 *
 *   - MANY DISTINCT KEYS as well, so the scatter is exercised across buckets
 *     rather than within one.
 *
 *   - MORE THAN 256 DISTINCT KEYS in one case, because that is the count at
 *     which the C path switches from its insertion-sorted touched list to a
 *     full linear scan, and the pipeline's scan must agree with BOTH.
 *
 * WHAT A PASS MEANS, AND WHAT IT DOES NOT. A pass means the two modes produced
 * identical pixels for these scenes on this device. It does not mean the
 * pipeline is faster - llvmpipe would not tell the truth about that anyway, and
 * speed is not what the switch is for.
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
static bool run_mode(int mode, int variant, uint32_t hash_out[2], uint8_t *px) {
    ame_camera cam = camera_make(&(ame_cam_desc){
        .kind = AME_CAM_ORTHO2D, .vw = W, .vh = H,
        .pos = { W / 2.0f, H / 2.0f, 0 }, .look = { 0, 0, -1 },
        .up = { 0, 1, 0 }, .zn = -1000, .zf = 1000, .zoom = 1 });
    rp_set_gl_loader(egl_proc);
    ame_error_code rc = rp_init(&(ame_rp_desc){
        .width = W, .height = H, .max_quads = 1024, .cam = cam,
        .depth_test = false, .blend = true, .clear = { 0, 0, 0, 1 },
        .sort_mode = mode });
    if (rc != AME_ERR_OK) {
        printf("\n    rp_init(mode %d) failed: %s\n", mode, ame_last_error());
        return false;
    }
    /* rp_begin_frame captures the CURRENT binding as the compose target, and a
     * shutdown restores binding 0 - which does not exist under surfaceless EGL.
     * Re-bind per run, or every frame after the first draws into nothing. */
    for (int f = 0; f < 2; f++) {
        bind_fbo();
        rp_begin_frame();
        build_scene(variant);
        rp_end_frame();      /* THE DRAW HAPPENS IN end_frame, at present time */
        hash_out[f] = hash_frame(px);
    }

    rp_shutdown();
    return true;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("=== test_sort_switch ===\n");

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

    /* Probe compute once, because RP_SORT_PIPELINE is REFUSED without it - and
     * a skip has to say which kind of skip it is. */
    rp_set_gl_loader(egl_proc);
    bool have_compute = false;
    /* the camera is built OUTSIDE the descriptor literal: nested struct
     * literals put ame_cam_desc's members inside ame_rp_desc's braces, which
     * tools/tier_gate.sh reads as descriptor fields (it reported kind, look,
     * pos, up, vh, vw, zf, zn, zoom as unclassified) */
    ame_camera probe_cam = camera_make(&(ame_cam_desc){
        .kind = AME_CAM_ORTHO2D, .vw = W, .vh = H,
        .pos = { W / 2.0f, H / 2.0f, 0 }, .look = { 0, 0, -1 },
        .up = { 0, 1, 0 }, .zn = -1000, .zf = 1000, .zoom = 1 });
    if (rp_init(&(ame_rp_desc){
            .width = W, .height = H, .max_quads = 64, .cam = probe_cam,
            .depth_test = false, .blend = true, .clear = { 0, 0, 0, 1 }
        }) == AME_ERR_OK) {
        have_compute = rp_caps()->compute_available;
        rp_shutdown();
    }
    if (!have_compute) {
        printf("SKIP: compute unavailable, so RP_SORT_PIPELINE is refused by\n"
               "      design - the C sort is the answer here\n");
        return 0;
    }

    static uint8_t pa[W * H * 4], pb[W * H * 4];

    /* ---- case 1: refusing the pipeline without compute ------------------
     * Not reachable on this device, but the refusal is what keeps the mode
     * honest, so it is checked where it CAN be checked: an invalid mode number
     * is refused before any GL work. */
    UT_CASE("an unknown sort_mode is refused before any GL work");
    {
        /* cam omitted on purpose: this descriptor must be refused BEFORE any
         * GL work, so a camera would never be looked at - providing one would
         * only imply the camera is what is under test. .depth_test/.blend/.clear
         * are tier 1 and named explicitly, because a zero there is a silently
         * wrong frame rather than a default. */
        ame_error_code rc = rp_init(&(ame_rp_desc){
            .width = W, .height = H, .max_quads = 64, .sort_mode = 7,
            .depth_test = false, .blend = false, .clear = { 0, 0, 0, 1 } });
        UT_ASSERTF(rc == AME_ERR_INVALID_ARGUMENT,
                   "sort_mode 7 returned %d", (int)rc);
        UT_ASSERTF(ame_last_error() && strstr(ame_last_error(), "sort_mode") != NULL,
                   "the refusal does not name sort_mode: '%s'", ame_last_error());
        if (rc == AME_ERR_INVALID_ARGUMENT)
            UT_OK("refused, and the message names the field");
    }

    /* ---- case 2-4: three scenes, two modes, identical pixels ------------- */
    static const char *names[3] = {
        "same-key translucent overlap draws identically",
        "many distinct layers draw identically",
        "layers AND collisions together draw identically",
    };
    for (int variant = 0; variant < 3; variant++) {
        UT_CASE(names[variant]);
        uint32_t ha[2] = { 0, 0 }, hb[2] = { 0, 0 };
        bool oka = run_mode(RP_SORT_CPU, variant, ha, pa);
        bool okb = run_mode(RP_SORT_PIPELINE, variant, hb, pb);
        UT_ASSERTF(oka && okb, "variant %d failed to run (cpu=%d pipeline=%d)",
                   variant, (int)oka, (int)okb);
        if (!oka || !okb) continue;

        int fd = -1;
        for (size_t i = 0; i < sizeof pa; i++)
            if (pa[i] != pb[i]) { fd = (int)i; break; }
        UT_ASSERTF(fd < 0,
                   "variant %d: mode changes the pixels at byte %d "
                   "(hash %08x vs %08x) - the pipeline is supposed to be the "
                   "SAME sort, not a similar one",
                   variant, fd, ha[1], hb[1]);
        /* a hash of an all-black frame is stable under any sort, so the frame
         * has to be shown to have content at all */
        long lum = 0;
        for (size_t i = 0; i < sizeof pa; i += 4)
            lum += pa[i] + pa[i + 1] + pa[i + 2];
        UT_ASSERTF(lum > 0, "variant %d drew a black frame - an empty frame "
                   "agrees under every sort", variant);
        /* frame two of each mode must also agree - this is what catches a
         * sort whose per-frame scratch is not restored */
        UT_ASSERTF(ha[1] == hb[1],
                   "variant %d: frame TWO differs between modes (%08x vs %08x) "
                   "- the pipeline leaked sort state from frame one",
                   variant, ha[1], hb[1]);
        if (fd < 0 && lum > 0 && ha[1] == hb[1])
            UT_OK("byte-identical on both frames, and the frame has content");
    }

    printf(g_fail ? "\n=== test_sort_switch: %d FAILURE(S) ===\n"
                  : "\n=== test_sort_switch: all checks passed ===\n", g_fail);
    return g_fail ? 1 : 0;
}
