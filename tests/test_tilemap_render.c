/* tests/test_tilemap_render.c - tilemap drawing THROUGH the renderer:
 * the bulk-run seam (rp_push_sprite_run) and the culled tilemap draw.
 *
 * The pins:
 *   1. rp_push_sprite_run is BYTE-IDENTICAL to n x rp_push_sprite (the
 *      historical call path), whatever the run split.
 *   2. ame_tilemap_draw (full view) is byte-identical to the historical
 *      per-tile loop - the oracle is the old algorithm, kept verbatim.
 *   3. ame_tilemap_draw_culled draws EXACTLY the cells that strictly
 *      overlap the view and changes nothing else.
 *   4. The strict-overlap boundary rule (touching from outside = skip).
 *   5. Batch-full mid-run: partial return, AME_ERR_BATCH_FULL once.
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
#include "ame/tilemap.h"
#include "utest.h"

#define W 64
#define H 64

static uint8_t px[W * H * 4];
static uint8_t px_a[W * H * 4];
static uint8_t px_b[W * H * 4];

static void *egl_proc(const char *name)
{
    return (void *)eglGetProcAddress(name);
}

/* a hand-made FBO (surfaceless EGL has no default framebuffer); calling
 * it again just REBINDS it - the engine draws into the bound FBO, and
 * rp_init/rp_end_frame can leave another one bound. */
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

/* THE ORACLE: the historical ame_tilemap_draw algorithm (per-tile
 * rp_push_sprite), kept verbatim as the reference the new bulk path must
 * match byte for byte. */
static int oracle_tilemap_draw(const ame_tilemap *tm, int tex, float ox,
                               float oy, float layer_z)
{
    if (!tm)
        return 0;
    bool atlas = tm->tileset.tilecount > 0 && tm->tileset.columns > 0
                 && tex > 0;
    float tw = (float)tm->tile_width;
    float th = (float)tm->tile_height;
    int pushed = 0;
    for (int l = 0; l < tm->layer_count; l++) {
        for (int y = 0; y < tm->layer[l].height; y++) {
            for (int x = 0; x < tm->layer[l].width; x++) {
                int32_t gid = tm->layer[l].data[y * tm->layer[l].width + x];
                if (gid == 0)
                    continue;
                float u0 = 0, v0 = 0, u1 = 1, v1 = 1;
                float tint[4] = { 1, 1, 1, 1 };
                if (atlas) {
                    int local = (int)gid - tm->tileset.firstgid;
                    if (local < 0 || local >= tm->tileset.tilecount)
                        continue;
                    int cx = local % tm->tileset.columns;
                    int cy = local / tm->tileset.columns;
                    int rows = (tm->tileset.tilecount
                                + tm->tileset.columns - 1)
                               / tm->tileset.columns;
                    u0 = (float)cx / tm->tileset.columns;
                    u1 = (float)(cx + 1) / tm->tileset.columns;
                    v0 = 1.0f - (float)(cy + 1) / rows;
                    v1 = 1.0f - (float)cy / rows;
                } else {
                    /* the historical gid_tint, verbatim */
                    uint32_t h = (uint32_t)gid * 2654435761u;
                    tint[0] = 0.25f + 0.7f * ((h >> 0 & 0xFF) / 255.0f);
                    tint[1] = 0.25f + 0.7f * ((h >> 8 & 0xFF) / 255.0f);
                    tint[2] = 0.25f + 0.7f * ((h >> 16 & 0xFF) / 255.0f);
                    tint[3] = 1.0f;
                }
                ame_rp_sprite sp = {
                    .tex = tex,
                    .x = ox + (float)x * tw,
                    .y = oy - (float)(y + 1) * th,
                    .w = tw,
                    .h = th,
                    .u0 = u0, .v0 = v0, .u1 = u1, .v1 = v1,
                    .tint = { tint[0], tint[1], tint[2], tint[3] },
                    .layer = layer_z + (float)l,
                };
                rp_push_sprite(&sp);
                pushed++;
            }
        }
    }
    return pushed;
}

static int nonzero_gids(const ame_tilemap *tm)
{
    int n = 0;
    for (int l = 0; l < tm->layer_count; l++)
        for (int i = 0; i < tm->layer[l].width * tm->layer[l].height; i++)
            if (tm->layer[l].data[i] != 0)
                n++;
    return n;
}

static void fill_map(ame_tilemap *tm, int w, int h, int layers, int holes)
{
    memset(tm, 0, sizeof *tm);
    tm->width = w;
    tm->height = h;
    tm->tile_width = 8;
    tm->tile_height = 8;
    tm->layer_count = layers;
    for (int l = 0; l < layers; l++) {
        tm->layer[l].width = w;
        tm->layer[l].height = h;
        for (int i = 0; i < w * h; i++)
            tm->layer[l].data[i] =
                (holes && (i % 7 == 3)) ? 0 : 1 + ((i * 5 + l * 3) % 9);
    }
}

static uint32_t lcg_state = 12345;
static float lcg(void)
{
    lcg_state = lcg_state * 1103515245u + 12345u;
    return (float)((lcg_state >> 16) & 0x7fff) / 32768.0f;
}

int main(void)
{
    printf("=== test_tilemap_render (headless GL) ===\n");

    UT_CASE("EGL surfaceless context");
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

    ame_camera cam = camera_make(&(ame_cam_desc){
        .kind = AME_CAM_ORTHO2D, .vw = W, .vh = H,
        .zn = -1000.0f, .zf = 1000.0f, .zoom = 1, .snap = 1,
    });
    rp_set_gl_loader(egl_proc);
    ame_rp_desc d = {
        .width = W, .height = H, .max_quads = 4096,
        .cam = cam,
        .clear = { 0, 0, 0, 1 },
        .depth_test = false,
        .blend = true,
    };
    UT_ASSERTF(rp_init(&d) == AME_ERR_OK, "rp_init: %s",
               ame_last_error_detail());

    UT_CASE("rp_push_sprite_run == N x rp_push_sprite (byte-equal)");
    {
        static ame_rp_sprite rs[96];
        for (int i = 0; i < 96; i++) {
            float s = 4.0f + lcg() * 8.0f;
            rs[i] = (ame_rp_sprite){
                .x = -30.0f + lcg() * 56.0f,
                .y = -30.0f + lcg() * 56.0f,
                .w = s, .h = s * 0.75f,
                .u0 = lcg(), .v0 = lcg(),
                .u1 = 0.5f + lcg() * 0.5f, .v1 = 0.5f + lcg() * 0.5f,
                .tint = { lcg(), lcg(), lcg(), 0.5f + lcg() * 0.5f },
                .layer = 2.0f,
            };
        }
        make_fbo(W, H);
        rp_begin_frame();
        int na = 0;
        for (int i = 0; i < 96; i++)
            { rp_push_sprite(&rs[i]); na++; }
        rp_end_frame();
        rp_read_pixels(px_a, W, H);
        make_fbo(W, H);
        rp_begin_frame();
        int nb = rp_push_sprite_run(0, 2.0f, rs, 96);
        rp_end_frame();
        rp_read_pixels(px_b, W, H);
        UT_ASSERTF(nb == 96, "run pushed %d != 96", nb);
        UT_ASSERTF(memcmp(px_a, px_b, sizeof px_a) == 0,
                   "run frame differs from per-sprite frame");
        /* and split into three runs - same bytes again */
        make_fbo(W, H);
        rp_begin_frame();
        int nc = rp_push_sprite_run(0, 2.0f, rs, 40)
               + rp_push_sprite_run(0, 2.0f, rs + 40, 40)
               + rp_push_sprite_run(0, 2.0f, rs + 80, 16);
        rp_end_frame();
        rp_read_pixels(px_b, W, H);
        UT_ASSERTF(nc == 96, "split runs pushed %d != 96", nc);
        UT_ASSERTF(memcmp(px_a, px_b, sizeof px_a) == 0,
                   "split runs differ from one run");
    }

    UT_CASE("full-view draw == historical per-tile loop (2 layers)");
    {
        static ame_tilemap tm;
        fill_map(&tm, 8, 6, 2, /*holes=*/1);
        int expect = nonzero_gids(&tm);
        make_fbo(W, H);
        rp_begin_frame();
        int na = oracle_tilemap_draw(&tm, 0, -32.0f, 24.0f, 1.0f);
        rp_end_frame();
        rp_read_pixels(px_a, W, H);
        make_fbo(W, H);
        rp_begin_frame();
        int nb = ame_tilemap_draw(&tm, 0, -32.0f, 24.0f, 1.0f);
        rp_end_frame();
        rp_read_pixels(px_b, W, H);
        UT_ASSERTF(na == expect && nb == expect,
                   "counts oracle=%d draw=%d expect=%d", na, nb, expect);
        UT_ASSERTF(memcmp(px_a, px_b, sizeof px_a) == 0,
                   "bulk tilemap frame differs from the historical loop");
    }

    UT_CASE("culled draw == same pixels, exactly the visible cells");
    {
        static ame_tilemap tm;
        fill_map(&tm, 8, 6, 1, /*holes=*/1);
        /* the view in world space; the FBO covers [-32,32]^2 */
        float vx0 = -16, vy0 = -8, vx1 = 16, vy1 = 8;
        /* count the STRICT-overlap cells by hand */
        int expect = 0;
        for (int y = 0; y < 6; y++)
            for (int x = 0; x < 8; x++) {
                if (tm.layer[0].data[y * 8 + x] == 0)
                    continue;
                float px0 = -32.0f + (float)x * 8.0f;
                float py0 = 24.0f - (float)(y + 1) * 8.0f;
                if (px0 < vx1 && px0 + 8.0f > vx0
                    && py0 < vy1 && py0 + 8.0f > vy0)
                    expect++;
            }
        /* reference frame: the same map with the outside cells REMOVED,
         * drawn full-view - pixel identity needs no coordinate mapping */
        static ame_tilemap tmv;
        tmv = tm;
        for (int y = 0; y < 6; y++)
            for (int x = 0; x < 8; x++) {
                float px0 = -32.0f + (float)x * 8.0f;
                float py0 = 24.0f - (float)(y + 1) * 8.0f;
                if (!(px0 < vx1 && px0 + 8.0f > vx0
                      && py0 < vy1 && py0 + 8.0f > vy0))
                    tmv.layer[0].data[y * 8 + x] = 0;
            }
        make_fbo(W, H);
        rp_begin_frame();
        int na = ame_tilemap_draw(&tmv, 0, -32.0f, 24.0f, 1.0f);
        rp_end_frame();
        rp_read_pixels(px_a, W, H);
        make_fbo(W, H);
        rp_begin_frame();
        int nb = ame_tilemap_draw_culled(&tm, 0, -32.0f, 24.0f, 1.0f,
                                         vx0, vy0, vx1, vy1);
        rp_end_frame();
        rp_read_pixels(px_b, W, H);
        UT_ASSERTF(na == expect && nb == expect,
                   "counts removed-map=%d culled=%d expect=%d",
                   na, nb, expect);
        UT_ASSERTF(memcmp(px_a, px_b, sizeof px_a) == 0,
                   "culled frame differs from the visible-cells-only frame");
    }

    UT_CASE("strict-overlap boundary rule (touch from outside = skip)");
    {
        static ame_tilemap tm;
        fill_map(&tm, 1, 1, 1, /*holes=*/0);
        /* cell world rect: ox=-4..4, oy - 8 .. oy = -4..4 (ox=-4, oy=4) */
        struct { float x0, y0, x1, y1; int want; } bt[] = {
            { -4, -4,  4,  4, 1 }, /* exact cover: drawn   */
            { -12, -4, -4,  4, 0 }, /* touches LEFT edge   */
            {  4, -4, 12,  4, 0 }, /* touches RIGHT edge  */
            { -4, -12,  4, -4, 0 }, /* touches BOTTOM edge */
            { -4,   4,  4, 12, 0 }, /* touches TOP edge    */
            { -5, -5, -3,  3, 1 }, /* 1-unit overlap left */
            {  3, -5,  5,  3, 1 }, /* 1-unit overlap right */
            { -5, -5,  3, -3, 1 }, /* 1-unit overlap below */
            { -5,  3,  3,  5, 1 }, /* 1-unit overlap above */
            { -20, -20, -6, 20, 0 }, /* fully left          */
        };
        for (unsigned i = 0; i < sizeof bt / sizeof bt[0]; i++) {
            int got = ame_tilemap_draw_culled(&tm, 0, -4.0f, 4.0f, 1.0f,
                                              bt[i].x0, bt[i].y0,
                                              bt[i].x1, bt[i].y1);
            UT_ASSERTF(got == bt[i].want,
                       "view %g,%g..%g,%g: pushed %d, want %d",
                       (double)bt[i].x0, (double)bt[i].y0,
                       (double)bt[i].x1, (double)bt[i].y1, got, bt[i].want);
        }
    }

    UT_CASE("batch-full mid-run: partial return, BATCH_FULL set once");
    {
        rp_shutdown();
        ame_rp_desc d2 = d;
        d2.max_quads = 4;
        UT_ASSERTF(rp_init(&d2) == AME_ERR_OK, "rp_init(4): %s",
                   ame_last_error_detail());
        static ame_rp_sprite rs[6];
        for (int i = 0; i < 6; i++)
            rs[i] = (ame_rp_sprite){ .x = (float)i * 2.0f, .w = 2,
                                     .h = 2, .layer = 1 };
        make_fbo(W, H);
        rp_begin_frame();
        int got = rp_push_sprite_run(0, 1.0f, rs, 6);
        UT_ASSERTF(got == 4, "run returned %d, want 4", got);
        UT_ASSERTF(ame_last_error_code() == AME_ERR_BATCH_FULL,
                   "err %d, want BATCH_FULL", (int)ame_last_error_code());
        rp_end_frame();
        rp_shutdown();
        UT_ASSERTF(rp_init(&d) == AME_ERR_OK, "rp_init restore: %s",
                   ame_last_error_detail());
    }

    UT_CASE("atlas UVs: bulk draw == historical loop");
    {
        /* 4x4 atlas of distinct colours */
        static uint8_t atlas[32 * 32 * 4];
        for (int ty = 0; ty < 4; ty++)
            for (int tx = 0; tx < 4; tx++)
                for (int py = 0; py < 8; py++)
                    for (int px2 = 0; px2 < 8; px2++) {
                        int i = ((ty * 8 + py) * 32 + tx * 8 + px2) * 4;
                        atlas[i + 0] = (uint8_t)(40 + ty * 50);
                        atlas[i + 1] = (uint8_t)(40 + tx * 50);
                        atlas[i + 2] = 200;
                        atlas[i + 3] = 255;
                    }
        int tid = rp_load_texture(atlas, 32, 32, 4, true);
        UT_ASSERTF(tid > 0, "rp_load_texture: %s", ame_last_error_detail());
        static ame_tilemap tm;
        fill_map(&tm, 8, 6, 1, /*holes=*/1);
        tm.tileset = (ame_tileset_info){ .firstgid = 1, .tilecount = 16,
                                         .columns = 4 };
        make_fbo(W, H);
        rp_begin_frame();
        int na = oracle_tilemap_draw(&tm, tid, -32.0f, 24.0f, 1.0f);
        rp_end_frame();
        rp_read_pixels(px_a, W, H);
        make_fbo(W, H);
        rp_begin_frame();
        int nb = ame_tilemap_draw(&tm, tid, -32.0f, 24.0f, 1.0f);
        rp_end_frame();
        rp_read_pixels(px_b, W, H);
        UT_ASSERTF(na == nb, "counts oracle=%d draw=%d", na, nb);
        UT_ASSERTF(memcmp(px_a, px_b, sizeof px_a) == 0,
                   "atlas bulk frame differs from the historical loop");
    }

    printf("ALL TESTS PASSED\n");
    return 0;
}
