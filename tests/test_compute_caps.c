/* docs/compute.txt, the capability half: an app must be able to ASK what the
 * GPU can do and get the truth, on every platform, without the answer ever
 * being assumed from a version string.
 *
 * The specific claim this pins is the one that overturned the first draft of
 * docs/compute.txt: the engine requests a 3.3 CORE context, and that is a
 * MINIMUM - a desktop driver answers with whatever it has (measured 4.5 on
 * Mesa/llvmpipe). So "we ask for 3.3" does NOT mean "compute is unreachable".
 * The capability has to be READ from the live context, not inferred.
 *
 * Runs on any target. Where compute cannot exist (GLES 3.0, WebGL2, Apple's
 * 4.1 ceiling) the correct answer is compute_available == false and the
 * engine still initialises and still draws - that is the assertion that has
 * to hold everywhere, so it is asserted unconditionally and the "true" case
 * is the conditional one.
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

static void *egl_proc(const char *name) {
    return (void *)eglGetProcAddress(name);
}

/* Same as egl_proc, but pretends the context exports no compute entry
 * points - the shape of every platform where compute does not exist. */
static void *no_compute_proc(const char *name) {
    static const char *const blocked[] = {
        "glDispatchCompute", "glMemoryBarrier", "glBindBufferBase",
        "glShaderStorageBlockBinding", "glDispatchComputeIndirect",
    };
    for (size_t i = 0; i < sizeof blocked / sizeof blocked[0]; i++)
        if (strcmp(name, blocked[i]) == 0)
            return NULL;
    return (void *)eglGetProcAddress(name);
}

int main(void) {
    printf("=== test_compute_caps (headless GL) ===\n");

    UT_CASE("EGL surfaceless context (same recipe as test_render)");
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
    UT_ASSERTF(eglChooseConfig(dpy, cfgattr, &cfg, 1, &n) && n > 0,
               "no GL config (n=%d)", n);
    EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, NULL);
    UT_ASSERTF(ctx != EGL_NO_CONTEXT, "ctx failed egl_err=0x%x", eglGetError());
    UT_ASSERT(eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx));

    UT_CASE("caps are all-zero before rp_init");
    /* rp_caps() is documented as safe before init; a caller that reads it
     * early must see "nothing available", not garbage from an unallocated
     * session. compute_available is the field an app branches on, so a true
     * here would make an app take the GPU path into an uninitialised
     * renderer - the worst possible wrong answer. */
    const ame_rp_caps *pre = rp_caps();
    UT_ASSERT(!pre->compute_available);

    UT_CASE("rp_init with the engine's usual 3.3-shaped request");
    rp_set_gl_loader(egl_proc);
    /* the descriptor needs the fields camera_make validates, not just the
     * two obvious ones: it rejects a camera it cannot use, and rp_init
     * rejects that camera in turn. */
    ame_camera cam = camera_make(&(ame_cam_desc){
        .kind = AME_CAM_ORTHO2D,
        .vw = W, .vh = H,
        .pos = { 0.0f, 0.0f, 0.0f },
        .look = { 0.0f, 0.0f, -1.0f },
        .up = { 0.0f, 1.0f, 0.0f },
        .zn = 0.1f, .zf = 100.0f,
        .zoom = 1 });
    ame_error_code rc = rp_init(&(ame_rp_desc){
        .width = W, .height = H, .max_quads = 256, .cam = cam,
        /* named, not defaulted: a zero here is a SILENTLY WRONG FRAME, so the
         * tier gate requires every site to state them. This test draws one
         * flat sprite and reads it back, so depth testing is deliberately
         * off and blending is irrelevant - both are stated as choices. */
        .depth_test = false, .blend = false,
        .clear = { 0.0f, 0.0f, 0.0f, 1.0f } });
    UT_ASSERT(rc == AME_ERR_OK);

    UT_CASE("compute capability is REPORTED, not assumed");
    const ame_rp_caps *c = rp_caps();
    printf("  compute_available   = %d\n", (int)c->compute_available);
    printf("  driver GL           = %d.%d\n",
           c->compute_gl_major, c->compute_gl_minor);
    printf("  ssbo bindings       = %d\n", c->compute_ssbo_bindings);
    printf("  max work groups     = %d\n", c->compute_max_work_groups);

    /* THE INVARIANT, on every platform: the fields are consistent with each
     * other. A context claiming compute while reporting zero SSBO bindings
     * would send an app down a GPU path that cannot bind a buffer, and it
     * would fail at dispatch time with no useful error. */
    if (c->compute_available) {
        UT_ASSERTF(c->compute_ssbo_bindings > 0,
                   "compute_available with %d SSBO bindings",
                   c->compute_ssbo_bindings);
        UT_ASSERTF(c->compute_max_work_groups > 0,
                   "compute_available with %d work groups",
                   c->compute_max_work_groups);
        UT_ASSERTF(c->compute_gl_major > 4 ||
                   (c->compute_gl_major == 4 && c->compute_gl_minor >= 3),
                   "compute_available on GL %d.%d, which cannot have it",
                   c->compute_gl_major, c->compute_gl_minor);
        printf("  -> this driver HAS compute; the GPU path is usable\n");
    } else {
        UT_ASSERTF(c->compute_ssbo_bindings == 0,
                   "compute unavailable but reports %d SSBO bindings",
                   c->compute_ssbo_bindings);
        printf("  -> no compute here; the CPU path is the only path, and\n"
               "     rp_init still succeeded, which is the point\n");
    }

    UT_CASE("the renderer still works with compute absent OR present");
    /* Detection must not change the ordinary path. One frame, drawn and
     * read back, on whichever branch this machine took. */
    rp_begin_frame();
    rp_push_sprite(&(ame_rp_sprite){
        .tex = 0, .x = 0, .y = 0, .w = 8, .h = 8,
        .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
        .tint = { 1, 1, 1, 1 }, .layer = 0 });
    rp_end_frame();
    /* NOT a pixel assertion. An EGL SURFACELESS context has no default
     * framebuffer (test_render.c creates an FBO for exactly this reason), so
     * rp_read_pixels() reads memory that was never rendered into. The first
     * version of this test asserted "pixel sum > 0" and PASSED locally by
     * reading uninitialised bytes - under ASan the same memory is zeroed and
     * the assertion failed with "nothing was drawn". A test that passes for
     * the wrong reason is worse than no test; the honest question here is
     * only whether the renderer still ACCEPTED and completed a frame. */
    int quads = rp_quads_last_frame();
    UT_ASSERTF(quads == 1, "the frame did not take the pushed quad (%d)", quads);
    printf("  frame completed with %d quad, renderer unaffected by compute\n",
           quads);

    rp_shutdown();

    /* --- the NEGATIVE path, forced rather than hoped for ----------------
     * This machine HAS compute, so the "absent" branch above never runs here.
     * That branch is the one that matters on WebGL2, on macOS and on GLES 3.0
     * phones, so it is exercised directly instead of being trusted.
     *
     * The loader below forwards everything to EGL EXCEPT the compute entry
     * points, which it refuses. That is precisely what load_compute_gl sees on
     * a platform without compute, so the detection logic is the real one -
     * only its input is simulated. If this ever reports compute_available,
     * the capability is being assumed from a version string somewhere.
     *
     * Note it has to be a SEPARATE rp_init: the loader is consumed once and
     * late installs are refused by design (rp_shutdown re-arms it). */
    UT_CASE("a context with no compute entry points reports none");
    rp_set_gl_loader(no_compute_proc);
    rc = rp_init(&(ame_rp_desc){
        .width = W, .height = H, .max_quads = 16, .cam = cam,
        .depth_test = false, .blend = false,   /* named: see the note above */
        .clear = { 0, 0, 0, 1 } });
    UT_ASSERTF(rc == AME_ERR_OK,
               "rp_init FAILED on a context without compute (rc=%d) - an "
               "optional feature must never block startup", (int)rc);
    const ame_rp_caps *nc = rp_caps();
    printf("  with compute entry points hidden: compute_available = %d\n",
           (int)nc->compute_available);
    UT_ASSERTF(!nc->compute_available,
               "compute reported available while every compute entry point "
               "was refused - the capability is being assumed");
    UT_ASSERTF(nc->compute_ssbo_bindings == 0,
               "compute unavailable but reports %d SSBO bindings",
               nc->compute_ssbo_bindings);

    UT_CASE("and the renderer still draws with compute absent");
    rp_begin_frame();
    rp_push_sprite(&(ame_rp_sprite){
        .tex = 0, .x = 0, .y = 0, .w = 8, .h = 8,
        .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
        .tint = { 1, 1, 1, 1 }, .layer = 0 });
    rp_end_frame();
    UT_ASSERTF(rp_quads_last_frame() == 1,
               "compute absent broke the ordinary draw path");
    printf("  frame completed anyway - absence cost nothing\n");

    rp_shutdown();
    printf("=== test_compute_caps: all checks passed ===\n");
    return 0;
}
