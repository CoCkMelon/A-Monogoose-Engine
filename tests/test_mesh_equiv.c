/* test_mesh_equiv — the levels.txt CHECK made executable (issue #222):
 *
 *   BOTH geometry paths - runtime OBJ (dev) and assimp2c/bake (ship) -
 *   produce the same in-memory mesh type and draw through the same
 *   renderer entry point, so a level can switch between them with no
 *   game-code change.
 *
 * The dev side is ame_obj_load_file() over tests/assets/equiv_nrm.obj /
 * equiv_nonrm.obj. The ship side is the assimp2c bake of the SAME files
 * (tests/assets/baked_equiv_*.h, committed exactly like baked_cube.h so
 * the tests build without Assimp - tools/CMakeLists.txt's rule). The two
 * sides are compared PER INDEX CORNER (pos/nrm within tolerance - uv is
 * deliberately NOT compared: the bake flips V (assimp2c's FlipUVs) while
 * the reader flips only on flip_v, a documented opt-in on the dev side),
 * which is invariant under assimp's JoinIdenticalVertices: the bake may
 * share verts where the runtime expands per corner, but every indexed
 * corner must carry the same data. Triangle count, group names/ranges
 * and rp_push_mesh acceptance complete the claim.
 *
 * The normal-less variant is the flat-face-normal fallback obj.h
 * promises ("a normal-less export still lights identically to the baked
 * path"): the fixture is flat-shaded (every vertex belongs to one face -
 * the faces are cracked toward their centroids), the exact scope where
 * assimp's GenSmoothNormals and the runtime's flat face normal agree.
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
#include "ame/mesh.h"
#include "ame/obj.h"
#include "ame/render.h"
#include "utest.h"

#include "assets/baked_equiv_nrm.h"
#include "assets/baked_equiv_nonrm.h"

#define W 64
#define H 64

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
        if (glCheckFramebufferStatus_(GL_FRAMEBUFFER) !=
            GL_FRAMEBUFFER_COMPLETE)
            return false;
    } else {
        glBindFramebuffer_(GL_FRAMEBUFFER, fbo);
    }
    return true;
}

/* Per-index corner comparison: walk both index streams and require the
 * corner DATA to agree. Invariant under JoinIdenticalVertices (the bake
 * may share verts where the runtime expands per face corner). */
static int compare_corner_data(const ame_mesh *dev,
                              const float baked_verts[][8],
                              int baked_vert_count,
                              const unsigned int *baked_idx,
                              int baked_idx_count,
                              float pos_tol, float nrm_tol,
                              const char *what)
{
    if (dev->idx_count != baked_idx_count) {
        UT_ASSERTF(0, "%s: triangle stream %d vs %d indices",
                   what, dev->idx_count, baked_idx_count);
        return -1;
    }
    for (int i = 0; i < baked_idx_count; i++) {
        const float *a = &dev->verts[dev->idx[i]].pos[0];
        const float *b = baked_verts[baked_idx[i]];
        for (int k = 0; k < 3; k++) {
            float d = fabsf(a[k] - b[k]);
            if (d > pos_tol) {
                UT_ASSERTF(0, "%s: corner %d pos[%d] %.6f vs %.6f (d=%.2e)",
                           what, i, k, a[k], b[k], (double)d);
                return -1;
            }
        }
        for (int k = 0; k < 3; k++) {
            float d = fabsf(a[3 + k] - b[3 + k]);
            if (d > nrm_tol) {
                UT_ASSERTF(0, "%s: corner %d nrm[%d] %.6f vs %.6f (d=%.2e)",
                           what, i, k, a[3 + k], b[3 + k], (double)d);
                return -1;
            }
        }
    }
    return 0;
}

int main(void)
{
    printf("=== test_mesh_equiv (OBJ path == assimp2c bake path, #222) ===\n");

    UT_CASE("with normals: dev OBJ and bake agree per indexed corner");
    {
        ame_mesh m;
        ame_mesh_init(&m);
        UT_ASSERTF(ame_obj_load_file(AME_EQUIV_NRM, &m) == 0,
                   "%s must load, got '%s'",
                   AME_EQUIV_NRM, ame_last_error_detail());
        UT_ASSERTF(m.idx_count == baked_equiv_nrm_idx_count,
                   "triangle stream: dev %d vs baked %d",
                   m.idx_count, baked_equiv_nrm_idx_count);
        UT_ASSERT(compare_corner_data(&m, baked_equiv_nrm_verts,
                                      baked_equiv_nrm_vert_count,
                                      baked_equiv_nrm_idx,
                                      baked_equiv_nrm_idx_count,
                                      1e-5f, 1e-3f, "equiv_nrm") == 0);
        ame_mesh_free(&m);
        UT_OK();
    }

    UT_CASE("normal-less: the flat-face fallback matches the bake (#222)");
    {
        /* obj.h's specific claim: "faces without normals get the
         * (normalized) flat face normal, so a normal-less export still
         * lights identically to the baked path". The fixture is cracked
         * flat-shaded geometry (every vertex in one face), the scope
         * where assimp's GenSmoothNormals IS the flat face normal. */
        ame_mesh m;
        ame_mesh_init(&m);
        UT_ASSERTF(ame_obj_load_file(AME_EQUIV_NONRM, &m) == 0,
                   "%s must load, got '%s'",
                   AME_EQUIV_NONRM, ame_last_error_detail());
        UT_ASSERTF(m.idx_count == baked_equiv_nonrm_idx_count,
                   "triangle stream: dev %d vs baked %d",
                   m.idx_count, baked_equiv_nonrm_idx_count);
        /* positions exact-ish (same ASCII floats through two parsers);
         * normals within 1e-3 (two independent normal computations) */
        UT_ASSERT(compare_corner_data(&m, baked_equiv_nonrm_verts,
                                      baked_equiv_nonrm_vert_count,
                                      baked_equiv_nonrm_idx,
                                      baked_equiv_nonrm_idx_count,
                                      1e-5f, 1e-3f, "equiv_nonrm") == 0);
        ame_mesh_free(&m);
        UT_OK();
    }

    UT_CASE("group names and ranges: the dev groups tile the mesh (#222)");
    {
        /* assimp2c bakes mesh[0] as ONE flattened mesh (its documented
         * single-mesh contract), so the equivalence for groups is: the
         * dev side's named groups tile [0, idx_count) exactly - the
         * invariant rp_push_mesh draw ranges rely on - and the bake
         * covers the same whole. */
        ame_mesh m;
        ame_mesh_init(&m);
        UT_ASSERT(ame_obj_load_file(AME_EQUIV_NRM, &m) == 0);
        UT_ASSERTF(m.group_count == 1,
                   "the fixture is one group ('equiv_body'), got %d",
                   m.group_count);
        const ame_mesh_group *g = ame_mesh_group_find(&m, "equiv_body");
        UT_ASSERTF(g != NULL, "group 'equiv_body' must survive the loader");
        UT_ASSERTF(g->first_idx == 0 && g->idx_count == m.idx_count,
                   "'equiv_body' must tile the whole index buffer: "
                   "first=%d count=%d (idx_count=%d)",
                   g->first_idx, g->idx_count, m.idx_count);
        UT_ASSERTF(m.idx_count == baked_equiv_nrm_idx_count,
                   "the bake must cover the same whole: %d vs %d",
                   m.idx_count, baked_equiv_nrm_idx_count);
        ame_mesh_free(&m);
        UT_OK();
    }

    UT_CASE("EGL surfaceless context");
    {
        EGLDisplay dpy = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA,
                                               EGL_DEFAULT_DISPLAY, NULL);
        UT_ASSERTF(dpy != EGL_NO_DISPLAY, "no surfaceless EGL display");
        UT_ASSERT(eglInitialize(dpy, NULL, NULL));
        eglBindAPI(EGL_OPENGL_API);
        EGLint cfgattr[] = {
            EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
            EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
            EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
            EGL_ALPHA_SIZE, 8, EGL_NONE };
        EGLConfig cfg;
        EGLint n = 0;
        UT_ASSERTF(eglChooseConfig(dpy, cfgattr, &cfg, 1, &n) && n > 0,
                   "no GL config (n=%d)", n);
        EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, NULL);
        UT_ASSERTF(ctx != EGL_NO_CONTEXT, "ctx failed egl_err=0x%x",
                   eglGetError());
        UT_ASSERT(eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx));
        UT_ASSERT(make_fbo(W, H));

        UT_CASE("both paths push through the SAME rp_push_mesh entry (#222)");
        {
            ame_cam_desc cd = {
                .kind = AME_CAM_ORTHO2D, .vw = W, .vh = H,
                .zn = -1000.0f, .zf = 1000.0f,
                .zoom = 1, .snap = 1,
            };
            ame_camera cam = camera_make(&cd);
            rp_set_gl_loader(egl_proc);
            ame_rp_desc d = {
                .width = W, .height = H,
                .max_quads = 4096,
                .cam = cam,
                .clear = { 0.05f, 0.06f, 0.09f, 1.0f },
                .depth_test = true,
                .blend = true,
            };
            int rc = rp_init(&d);
            UT_ASSERTF(rc == 0, "rp_init rc=%d (%s)", rc, rp_gl_renderer());

            /* the DEV side: the runtime-loaded mesh arrives unchanged */
            ame_mesh dev;
            ame_mesh_init(&dev);
            UT_ASSERT(ame_obj_load_file(AME_EQUIV_NRM, &dev) == 0);
            ame_rp_mesh rm = {
                .tex = 0,
                .verts = dev.verts,
                .vert_count = dev.vert_count,
                .idx = dev.idx,
                .idx_count = dev.idx_count,
                .xform = NULL,
                .tint = { 1, 1, 1, 1 },
                .layer = 0,
            };
            rp_begin_frame();
            int tris = rp_push_mesh(&rm);
            rp_end_frame();
            UT_ASSERTF(tris == dev.idx_count / 3,
                       "dev mesh: %d tris pushed, expected %d",
                       tris, dev.idx_count / 3);

            /* the SHIP side: the baked arrays ARE ame_mesh_vert rows
             * (levels.txt: one mesh type, two sources) */
            ame_rp_mesh bm = {
                .tex = 0,
                .verts = (const ame_mesh_vert *)baked_equiv_nrm_verts,
                .vert_count = baked_equiv_nrm_vert_count,
                .idx = baked_equiv_nrm_idx,
                .idx_count = baked_equiv_nrm_idx_count,
                .xform = NULL,
                .tint = { 1, 1, 1, 1 },
                .layer = 0,
            };
            rp_begin_frame();
            tris = rp_push_mesh(&bm);
            rp_end_frame();
            UT_ASSERTF(tris == baked_equiv_nrm_idx_count / 3,
                       "baked mesh: %d tris pushed, expected %d",
                       tris, baked_equiv_nrm_idx_count / 3);

            /* and the normal-less pair, same entry point */
            ame_mesh dev2;
            ame_mesh_init(&dev2);
            UT_ASSERT(ame_obj_load_file(AME_EQUIV_NONRM, &dev2) == 0);
            ame_rp_mesh rm2 = rm;
            rm2.verts = dev2.verts;
            rm2.vert_count = dev2.vert_count;
            rm2.idx = dev2.idx;
            rm2.idx_count = dev2.idx_count;
            rp_begin_frame();
            tris = rp_push_mesh(&rm2);
            rp_end_frame();
            UT_ASSERTF(tris == dev2.idx_count / 3,
                       "dev (normal-less): %d tris pushed, expected %d",
                       tris, dev2.idx_count / 3);
            ame_rp_mesh bm2 = bm;
            bm2.verts = (const ame_mesh_vert *)baked_equiv_nonrm_verts;
            bm2.vert_count = baked_equiv_nonrm_vert_count;
            bm2.idx = baked_equiv_nonrm_idx;
            bm2.idx_count = baked_equiv_nonrm_idx_count;
            rp_begin_frame();
            tris = rp_push_mesh(&bm2);
            rp_end_frame();
            UT_ASSERTF(tris == baked_equiv_nonrm_idx_count / 3,
                       "baked (normal-less): %d tris pushed, expected %d",
                       tris, baked_equiv_nonrm_idx_count / 3);

            ame_mesh_free(&dev);
            ame_mesh_free(&dev2);
            UT_OK();
        }
    }

    return ut_done("test_mesh_equiv");
}
