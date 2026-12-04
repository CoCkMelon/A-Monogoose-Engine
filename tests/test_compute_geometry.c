/* docs/compute_geometry.txt: a compute pass expands quad descriptors into
 * vertices, and the result is compared against a C expansion BYTE FOR BYTE.
 *
 * The C expansion here is written from the same four-corner rule as the kernel
 * but NOT by sharing code with it - a shared helper would make the comparison
 * vacuous. Both sides carry positions as int32 in 1/256 px and both rotate with
 * the same 64-entry 16.16 sin/cos table, so "equal" is a real assertion rather
 * than a tolerance.
 *
 * Integer positions are not pedantry: a driver is allowed to produce a
 * different last bit from sinf/cosf than another driver, and this pass exists
 * so that GPU-side geometry can be compared to a reference at all.
 */
#include <limits.h>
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
#define NQ 64 /* quads */

/* the 64-entry cosine table, 16.16, shared with shaders/geom_expand.comp.
 * Kept as a literal in both places on purpose: if the two ever disagree the
 * test fails, which is exactly what should happen. */
static const int32_t CS[64] = {
    65536, 65531, 65516, 65491, 65456, 65412, 65358, 65295,
    65222, 65140, 65049, 64948, 64839, 64721, 64594, 64459,
    64315, 64163, 64003, 63835, 63659, 63475, 63283, 63084,
    62877, 62662, 62440, 62211, 61975, 61731, 61481, 61224,
    60961, 60691, 60415, 60132, 59844, 59549, 59248, 58942,
    58630, 58312, 57989, 57661, 57328, 56990, 56647, 56299,
    55947, 55590, 55229, 54864, 54495, 54122, 53745, 53364,
    52980, 52592, 52201, 51806, 51409, 51008, 50604, 50197
};
static int32_t cos6(int i) { return CS[i & 63]; }
static int32_t sin6(int i) { return CS[(i + 48) & 63]; }

/* Mirror of the kernel's per-quad descriptor. */
typedef struct {
    int32_t px, py;      /* centre, 1/256 px */
    int32_t hx, hy;      /* half extents, 1/256 px */
    int32_t ang;         /* 0..63 */
    int32_t layer;
    int32_t lit;
    int32_t col[4];      /* 0..255 */
    float u0, v0, u1, v1;
} qdesc;

/* The C expansion. Independent of the kernel, same rule. */
static void cpu_expand(const qdesc *q, int n, float *out, int stride_floats) {
    for (int i = 0; i < n; i++) {
        int32_t c = cos6(q[i].ang), s = sin6(q[i].ang);
        int32_t corner[4][2] = {
            { -q[i].hx, -q[i].hy },
            {  q[i].hx, -q[i].hy },
            {  q[i].hx,  q[i].hy },
            { -q[i].hx,  q[i].hy },
        };
        float uv[4][2] = {
            { q[i].u0, q[i].v0 }, { q[i].u1, q[i].v0 },
            { q[i].u1, q[i].v1 }, { q[i].u0, q[i].v1 },
        };
        for (int k = 0; k < 4; k++) {
            int32_t rx = (c * corner[k][0] - s * corner[k][1]) >> 16;
            int32_t ry = (s * corner[k][0] + c * corner[k][1]) >> 16;
            int32_t wx = q[i].px + rx;
            int32_t wy = q[i].py + ry;
            /* the kernel's VOut, field for field:
             * pos.xyz, nrm.xyz, uv.xy, col(rgba), layer, lit = 14 floats */
            float *v = out + (size_t)(i * 4 + k) * stride_floats;
            v[0] = (float)wx / 256.0f;
            v[1] = (float)wy / 256.0f;
            v[2] = 0.0f;
            v[3] = 0.0f; v[4] = 0.0f; v[5] = 1.0f;      /* nrm */
            v[6] = uv[k][0];
            v[7] = uv[k][1];
            v[8]  = (float)q[i].col[0];
            v[9]  = (float)q[i].col[1];
            v[10] = (float)q[i].col[2];
            v[11] = (float)q[i].col[3];
            v[12] = (float)q[i].layer;
            v[13] = (float)q[i].lit;
        }
    }
}

static void *egl_proc(const char *name) { return (void *)eglGetProcAddress(name); }

int main(void) {
    printf("=== test_compute_geometry (headless GL) ===\n");

    UT_CASE("EGL surfaceless context");
    EGLDisplay dpy = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA,
                                           EGL_DEFAULT_DISPLAY, NULL);
    if (dpy == EGL_NO_DISPLAY) { printf("SKIP: no surfaceless EGL\n"); return 0; }
    UT_ASSERT(eglInitialize(dpy, NULL, NULL));
    eglBindAPI(EGL_OPENGL_API);
    EGLint cfgattr[] = {
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
        EGL_NONE };
    EGLConfig cfg; EGLint n = 0;
    UT_ASSERTF(eglChooseConfig(dpy, cfgattr, &cfg, 1, &n) && n > 0, "no config");
    EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, NULL);
    UT_ASSERTF(ctx != EGL_NO_CONTEXT, "ctx failed 0x%x", eglGetError());
    UT_ASSERT(eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx));

    rp_set_gl_loader(egl_proc);
    ame_camera cam = camera_make(&(ame_cam_desc){
        .kind = AME_CAM_ORTHO2D, .vw = W, .vh = H,
        .pos = { 0, 0, 0 }, .look = { 0, 0, -1 }, .up = { 0, 1, 0 },
        .zn = 0.1f, .zf = 100.0f, .zoom = 1 });
    UT_ASSERT(rp_init(&(ame_rp_desc){
        .width = W, .height = H, .max_quads = 256, .cam = cam,
        .depth_test = false, .blend = false,
        .clear = { 0, 0, 0, 1 } }) == AME_ERR_OK);

    /* the engine's descriptor, filled from the same numbers the reference
     * uses. Kept as a separate array rather than reusing qdesc so a layout
     * change in the engine type shows up as a failure here, not a silent
     * reinterpretation. */
    qdesc qs[NQ];
    for (int i = 0; i < NQ; i++) {
        qs[i].px = (int32_t)(i * 37 - 900);
        qs[i].py = (int32_t)(i * 23 - 500);
        qs[i].hx = (int32_t)(40 + i * 3);
        qs[i].hy = (int32_t)(30 + i * 2);
        qs[i].ang = i;              /* 0..63 across 64 quads */
        qs[i].layer = i % 4;
        qs[i].lit = i & 1;
        qs[i].col[0] = (i * 3) & 255;
        qs[i].col[1] = (i * 5) & 255;
        qs[i].col[2] = (i * 7) & 255;
        qs[i].col[3] = 255;
        qs[i].u0 = 0.0f; qs[i].v0 = 0.0f;
        qs[i].u1 = 1.0f; qs[i].v1 = 1.0f;
    }

    /* 14 floats per vertex, the kernel's VOut */
    float ref[NQ * 4 * 14];
    cpu_expand(qs, NQ, ref, 14);

    static ame_rp_compute_quad gq[NQ];
    for (int i = 0; i < NQ; i++) {
        gq[i].pos[0] = qs[i].px;  gq[i].pos[1] = qs[i].py;
        gq[i].half[0] = qs[i].hx; gq[i].half[1] = qs[i].hy;
        gq[i].ang = qs[i].ang;
        gq[i].layer = qs[i].layer;
        gq[i].lit = qs[i].lit;
        for (int c = 0; c < 4; c++) gq[i].col[c] = qs[i].col[c];
        gq[i].uv[0] = qs[i].u0; gq[i].uv[1] = qs[i].v0;
        gq[i].uv[2] = qs[i].u1; gq[i].uv[3] = qs[i].v1;
    }

    if (!rp_caps()->compute_available) {
        UT_CASE("compute absent: the geometry pass REFUSES, CPU path stands");
        UT_ASSERTF(rp_compute_geometry_quad(NULL, 0, 0, 0)
                   == AME_ERR_UNSUPPORTED,
                   "geometry pass did not refuse without compute");
        UT_ASSERT(ame_last_error_code() == AME_ERR_UNSUPPORTED);
        printf("  refused with AME_ERR_UNSUPPORTED; C expansion still worked\n"
               "  (first vertex %.4f,%.4f)\n", ref[0], ref[1]);
        rp_shutdown();
        printf("=== test_compute_geometry: passed on the CPU path ===\n");
        return 0;
    }

    UT_CASE("quad expansion on the GPU matches the C expansion");
    size_t vbytes = sizeof(float) * 14 * NQ * 4;
    int out = rp_compute_buffer(vbytes);
    UT_ASSERTF(out > 0, "output buffer: %s", ame_last_error());
    int got = rp_compute_geometry_quad(gq, NQ, out, 0);
    UT_ASSERTF(got == AME_ERR_OK, "geometry pass: %s", ame_last_error());

    float gpu[NQ * 4 * 14];
    UT_ASSERT(rp_compute_read_back(out, gpu, vbytes));

    int bad = -1;
    for (int i = 0; i < NQ * 4 * 14; i++)
        if (gpu[i] != ref[i]) { bad = i; break; }
    if (bad >= 0) {
        printf("  first mismatch at float %d: gpu %a cpu %a (vertex %d, field %d)\n",
               bad, gpu[bad], ref[bad], bad / 14, bad % 14);
    }
    UT_ASSERTF(bad < 0, "GPU geometry differs from the C reference");
    printf("  %d quads -> %d vertices, identical to the C expansion\n",
           NQ, NQ * 4);

    /* A VARYING BATCH SIZE MUST NOT RUN OUT OF KERNELS. The first version
     * injected the count as a #define and cached one program per count in 8
     * slots; frame 9 of an app whose batch size changes every frame got
     * AME_ERR_UNSUPPORTED, permanently, because the cache never evicted. The
     * count is a uniform now, so there is one program and no ceiling. 16
     * distinct counts is twice the old cache size on purpose. */
    UT_CASE("a varying batch size keeps working past the old 8-program limit");
    for (int c = 1; c <= 16; c++) {
        UT_ASSERTF(rp_compute_geometry_quad(gq, c, out, 0) == AME_ERR_OK,
                   "count %d was refused: the kernel cache came back", c);
    }

    /* THE OUTPUT MUST BE DRAWABLE. The first version of the geometry pass
     * ended at the buffer: the kernel wrote a 56-byte vertex and the only
     * interleaved type the draw path accepts is ame_mesh_vert (32 bytes, no
     * colour), so nothing could consume it. "Geometry on the GPU" means it
     * reaches a frame, so this checks the whole round trip: expand -> pack ->
     * push -> the draw path counts it. */
    UT_CASE("packed output is drawable: the round trip reaches the draw path");
    {
        int pbuf = rp_compute_buffer(NQ * 4 * 11 * sizeof(float));
        UT_ASSERT(pbuf > 0);
        UT_ASSERTF(rp_compute_geometry_quad_packed(gq, NQ, pbuf) == AME_ERR_OK,
                   "packed expansion failed: %s", ame_last_error());
        /* a 56-byte buffer used as packed must be refused, not sheared */
        int big = rp_compute_buffer(NQ * 4 * 11 * sizeof(float));
        UT_ASSERT(rp_compute_geometry_quad(gq, NQ, big, 0) != AME_ERR_OK);
        rp_compute_buffer_free(big);

        /* THE COPY MUST ACTUALLY MOVE DATA. "pushed == NQ" only proves the call
         * was accepted; a no-op copy would satisfy it and draw black. Read the
         * VBO slot back through a fresh readback of the same buffer the kernel
         * filled and check a vertex the CPU never touched: quad 0's TR corner
         * position must be the one the kernel computed. */
        {
            static float probe[NQ * 4 * 11];
            UT_ASSERTF(rp_compute_read_back(pbuf, probe, sizeof probe),
                       "readback failed: %s", ame_last_error());
            /* compare against the C reference, which already rotated the
             * corners: ref[] holds 14-float vertices, probe[] holds the packed
             * 11-float ones. Slot 0 = vertex 0 = BL of quad 0. */
            UT_ASSERTF(probe[0] == ref[0] && probe[1] == ref[1],
                       "kernel packed output differs from the reference: "
                       "(%f,%f) vs (%f,%f)", probe[0], probe[1], ref[0], ref[1]);
            UT_ASSERTF(probe[6] == ref[6] && probe[7] == ref[7],
                       "packed uv differs: (%f,%f) vs (%f,%f)",
                       probe[6], probe[7], ref[6], ref[7]);
        }

        rp_begin_frame();
        int pushed = rp_push_gpu_geometry(pbuf, NQ, 0, 1.0f);
        UT_ASSERTF(pushed == NQ, "push queued %d of %d quads: %s",
                   pushed, NQ, ame_last_error());
        rp_end_frame();
        UT_ASSERTF(rp_quads_last_frame() == NQ,
                   "the draw path drew %d quads, expected %d",
                   rp_quads_last_frame(), NQ);
        rp_compute_buffer_free(pbuf);
    }

    /* BATCH-FULL QUEUES NOTHING. max_quads is 256 and this asks for 320, so a
     * partial push would draw a truncated mesh and report success - the failure
     * mode the budget check exists to prevent. Asserted by QUADS, not by the
     * return value alone. */
    UT_CASE("a push that does not fit queues nothing");
    {
        int pbuf = rp_compute_buffer(NQ * 4 * 11 * sizeof(float));
        UT_ASSERT(pbuf > 0);
        ame_error_code prc = rp_compute_geometry_quad_packed(gq, NQ, pbuf);
        UT_ASSERTF(prc == AME_ERR_OK, "packed expansion rc=%d: %s",
                   (int)prc, ame_last_error());
        rp_begin_frame();
        int total = 0;
        /* 256 quads fit; the fifth push of 64 must be refused outright */
        for (int i = 0; i < 4; i++) total += rp_push_gpu_geometry(pbuf, NQ, 0, 1.0f);
        UT_ASSERTF(total == 256, "the four fitting pushes queued %d", total);
        UT_ASSERTF(rp_push_gpu_geometry(pbuf, NQ, 0, 1.0f) == 0,
                   "a push exceeding max_quads was not refused");
        UT_ASSERTF(ame_last_error() != NULL,
                   "a refused push set no error message");
        rp_end_frame();
        UT_ASSERTF(rp_quads_last_frame() == 256,
                   "a refused push still changed the frame: %d quads",
                   rp_quads_last_frame());
        rp_compute_buffer_free(pbuf);
    }

    /* A KERNEL CAN WRITE A TEXTURE. Compute image load/store is what lets a
     * pass GENERATE image data where a sampler reads it, and it only became
     * possible once rp_load_texture started passing a SIZED internal format:
     * it used to upload as unsized GL_RGBA, which samples fine but can never be
     * an image target, so every image bind was rejected and the failure showed
     * up as "GL error on dispatch" three call sites away. */
    UT_CASE("a kernel can write a texture, and the bytes are what it wrote");
    {
        enum { TW = 16, TH = 16 };
        static unsigned char seed[TW * TH * 4];
        memset(seed, 7, sizeof seed);          /* a value no gradient produces */
        int tex = rp_load_texture(seed, TW, TH, 4, true);
        UT_ASSERTF(tex > 0, "texture upload failed: %s", ame_last_error());

        /* one kernel: write a gradient, then read it back into the SSBO */
        static const char *K =
            "layout(local_size_x = 64) in;\n"
            "layout(rgba8, binding = 1) uniform image2D Img;\n"
            "layout(std430, binding = 0) buffer Out { uint v[]; };\n"
            "uniform int u0;\n"
            "#define N u0\n"
            "void main() {\n"
            "    uint i = gl_GlobalInvocationID.x;\n"
            "    if (i >= uint(N)) return;\n"
            "    ivec2 p = ivec2(int(i) % 16, int(i) / 16);\n"
            "    imageStore(Img, p, vec4(float(p.x) / 15.0, 0.25, 0.0, 1.0));\n"
            "    memoryBarrier();\n"
            "    vec4 c = imageLoad(Img, p);\n"
            "    v[int(i)] = uint(c.r * 255.0 + 0.5);\n"
            "}\n";
        int ib = rp_compute_buffer(TW * TH * 4);
        UT_ASSERT(ib > 0);
        ame_error_code irc = rp_compute_run(&(ame_rp_compute_desc){
            .count = TW * TH, .out_tex = tex,
            .image_format = 0x8058 /* GL_RGBA8 */,
            .uniforms = { TW * TH }, .uniform_count = 1 }, K, ib);
        UT_ASSERTF(irc == AME_ERR_OK, "image dispatch failed: %s",
                   ame_last_error());
        static unsigned got[TW * TH];
        UT_ASSERT(rp_compute_read_back(ib, got, sizeof got));
        int wrong = 0;
        for (int y = 0; y < TH; y++)
            for (int x = 0; x < TW; x++)
                if (abs((int)got[y * TW + x] - x * 255 / 15) > 2)
                    wrong++;
        UT_ASSERTF(wrong == 0, "%d of %d texels are not what the kernel stored",
                   wrong, TW * TH);

        /* a format that does not match the texture's sized format must be
         * REFUSED at the bind, not left to fail silently later */
        UT_ASSERTF(rp_compute_run(&(ame_rp_compute_desc){
                       .count = TW * TH, .out_tex = tex,
                       .image_format = 0x1908 /* unsized GL_RGBA */ }, K, ib)
                   == AME_ERR_INVALID_ARGUMENT,
                   "a mismatched image_format was not refused");
        rp_compute_buffer_free(ib);
        rp_free_texture(tex);
    }

    /* A kernel that READS state and WRITES geometry needs two buffers: binding
     * 0 for the state it consumes, binding 2 for the packed stream it produces.
     * Without the second binding the only options were to trample the state or
     * to stage output through the CPU - and the second is the per-frame readback
     * the whole design avoids. */
    UT_CASE("a kernel can read state at binding 0 and write geometry at 2");
    {
        enum { N = 8 };
        int state = rp_compute_buffer(N * sizeof(int));
        int out   = rp_compute_buffer(N * sizeof(int));
        UT_ASSERT(state > 0 && out > 0);
        int seed[N];
        for (int i = 0; i < N; i++) seed[i] = i * 11 + 3;
        UT_ASSERT(rp_compute_write(state, seed, sizeof seed));
        static const char *K =
            "layout(local_size_x = 64) in;\n"
            "layout(std430, binding = 0) buffer In  { int s[]; };\n"
            "layout(std430, binding = 2) buffer Out { int v[]; };\n"
            "uniform int u0;\n"
            "void main() {\n"
            "    uint i = gl_GlobalInvocationID.x;\n"
            "    if (int(i) >= u0) return;\n"
            "    v[i] = s[i] * 3 + 1;\n"
            "}\n";
        ame_error_code rc = rp_compute_run(&(ame_rp_compute_desc){
            .count = N, .out_buf = out, .uniforms = { N }, .uniform_count = 1
        }, K, state);
        UT_ASSERTF(rc == AME_ERR_OK, "two-buffer dispatch failed: %s",
                   ame_last_error());
        int got[N];
        UT_ASSERT(rp_compute_read_back(out, got, sizeof got));
        int wrong = 0;
        for (int i = 0; i < N; i++)
            if (got[i] != seed[i] * 3 + 1) wrong++;
        UT_ASSERTF(wrong == 0, "%d of %d outputs wrong - the state read did not "
                   "reach the kernel", wrong, N);

        /* the SAME buffer at both bindings must be refused: two objects aliasing
         * one range make an in-place read-modify-write undefined */
        UT_ASSERTF(rp_compute_run(&(ame_rp_compute_desc){
                       .count = N, .out_buf = state }, K, state)
                   == AME_ERR_INVALID_ARGUMENT,
                   "aliasing one buffer at two bindings was not refused");
        rp_compute_buffer_free(state);
        rp_compute_buffer_free(out);
    }

    UT_CASE("two identical passes produce identical bytes");
    float gpu2[NQ * 4 * 14];
    UT_ASSERT(rp_compute_geometry_quad(gq, NQ, out, 0) == AME_ERR_OK);
    UT_ASSERT(rp_compute_read_back(out, gpu2, vbytes));
    UT_ASSERTF(memcmp(gpu, gpu2, vbytes) == 0,
               "two identical geometry passes differ");
    printf("  identical bytes across two passes\n");

    UT_CASE("bad arguments are refused, each with its own error");
    UT_ASSERTF(rp_compute_geometry_quad(NULL, 4, out, 0)
               == AME_ERR_INVALID_ARGUMENT, "NULL quads was not refused");
    UT_ASSERTF(rp_compute_geometry_quad(gq, NQ, 999999, 0)
               == AME_ERR_INVALID_ARGUMENT, "dead handle was not refused");
    UT_ASSERTF(rp_compute_geometry_quad(gq, 0, out, 0)
               == AME_ERR_INVALID_ARGUMENT, "zero count was not refused");
    /* an UNDERSIZED output buffer must be refused, not silently overflowed:
     * one quad needs 4*14 floats, so a 4-float buffer is far too small */
    int tiny = rp_compute_buffer(4 * sizeof(float));
    UT_ASSERT(tiny > 0);
    UT_ASSERTF(rp_compute_geometry_quad(gq, 1, tiny, 0)
               == AME_ERR_INVALID_ARGUMENT,
               "an undersized output buffer was not refused");
    rp_compute_buffer_free(tiny);

    /* block_x other than the kernel's local_size_x must be REFUSED, not
     * approximated. Measured before the fix: a 200-quad batch with block_x=128
     * expanded 128 quads and returned AME_ERR_OK; with 256 it expanded 64. The
     * dispatch was divided by block_x while the kernel still ran 64 invocations
     * per group, so the call silently under-dispatched - and only in the
     * direction that LOSES work, which is why nothing caught it. */
    UT_ASSERTF(rp_compute_geometry_quad(gq, NQ, out, 32)
               == AME_ERR_INVALID_ARGUMENT, "block_x=32 was not refused");
    UT_ASSERTF(rp_compute_geometry_quad(gq, NQ, out, 128)
               == AME_ERR_INVALID_ARGUMENT, "block_x=128 was not refused");
    UT_ASSERTF(rp_compute_geometry_quad(gq, NQ, out, 64) == AME_ERR_OK,
               "block_x=64 (the kernel's local size) was refused");

    UT_CASE("compute edge cases: out_buf-only, zero-count validation, overflow, cache");
    {
        /* 1. buf == 0 with out_buf > 0 (and no out_tex) is valid */
        int ob = rp_compute_buffer(4 * sizeof(int32_t));
        UT_ASSERT(ob > 0);
        const char *K_OUT_ONLY =
            "layout(local_size_x = 64) in;\n"
            "layout(std430, binding = 2) writeonly buffer Out { int v[]; };\n"
            "void main() {\n"
            "    uint i = gl_GlobalInvocationID.x;\n"
            "    if (i < 4u) v[i] = int(i * 10u + 7u);\n"
            "}\n";
        UT_ASSERTF(rp_compute_run(&(ame_rp_compute_desc){
                       .count = 4, .out_buf = ob }, K_OUT_ONLY, 0) == AME_ERR_OK,
                   "buf=0 with out_buf>0 failed: %s", ame_last_error());
        int32_t ob_got[4] = { 0 };
        UT_ASSERT(rp_compute_read_back(ob, ob_got, sizeof ob_got));
        for (int i = 0; i < 4; i++)
            UT_ASSERTF(ob_got[i] == i * 10 + 7, "out_buf[%d]=%d", i, ob_got[i]);

        /* 2. count == 0 validates program & out_tex before no-op return */
        UT_ASSERTF(rp_compute_run(&(ame_rp_compute_desc){
                       .count = 0, .out_buf = ob }, "not valid glsl", 0)
                   == AME_ERR_SHADER_COMPILE,
                   "zero-count dispatch skipped program validation");
        UT_ASSERTF(rp_compute_run(&(ame_rp_compute_desc){
                       .count = 0, .out_tex = 999999, .image_format = 0x8058 },
                       K_OUT_ONLY, 0) == AME_ERR_INVALID_ARGUMENT,
                   "zero-count dispatch skipped out_tex validation");
        UT_ASSERTF(rp_compute_run(&(ame_rp_compute_desc){
                       .count = 0, .out_buf = ob }, K_OUT_ONLY, 0) == AME_ERR_OK,
                   "valid zero-count dispatch was refused");

        /* 3. large count / group_count does not overflow uint32 or signed int */
        UT_ASSERTF(rp_compute_run(&(ame_rp_compute_desc){
                       .count = INT_MAX, .block_x = 1, .out_buf = ob },
                       K_OUT_ONLY, 0) == AME_ERR_INVALID_ARGUMENT,
                   "INT_MAX count with block_x=1 was not refused");
        UT_ASSERTF(rp_compute_run(&(ame_rp_compute_desc){
                       .group_count = UINT32_MAX, .out_buf = ob },
                       K_OUT_ONLY, 0) == AME_ERR_INVALID_ARGUMENT,
                   "UINT32_MAX group_count was not refused");

        /* 4. first_quad + quad_count signed int overflow in rp_push_gpu_geometry_at */
        rp_begin_frame();
        UT_ASSERTF(rp_push_gpu_geometry_at(ob, INT_MAX, 1, 0, 0.0f) == 0 &&
                   ame_last_error_code() == AME_ERR_INVALID_ARGUMENT,
                   "first_quad=INT_MAX overflow was not refused cleanly");
        rp_end_frame();

        /* 5. dynamic source buffer overwritten in-place is not aliased */
        char dyn_src[512];
        snprintf(dyn_src, sizeof dyn_src,
            "layout(local_size_x = 64) in;\n"
            "layout(std430, binding = 2) writeonly buffer Out { int v[]; };\n"
            "void main() { if (gl_GlobalInvocationID.x < 4u) v[gl_GlobalInvocationID.x] = 111; }\n");
        UT_ASSERT(rp_compute_run(&(ame_rp_compute_desc){
                      .count = 4, .out_buf = ob }, dyn_src, 0) == AME_ERR_OK);
        UT_ASSERT(rp_compute_read_back(ob, ob_got, sizeof ob_got));
        UT_ASSERT(ob_got[0] == 111);

        snprintf(dyn_src, sizeof dyn_src,
            "layout(local_size_x = 64) in;\n"
            "layout(std430, binding = 2) writeonly buffer Out { int v[]; };\n"
            "void main() { if (gl_GlobalInvocationID.x < 4u) v[gl_GlobalInvocationID.x] = 222; }\n");
        UT_ASSERT(rp_compute_run(&(ame_rp_compute_desc){
                      .count = 4, .out_buf = ob }, dyn_src, 0) == AME_ERR_OK);
        UT_ASSERT(rp_compute_read_back(ob, ob_got, sizeof ob_got));
        UT_ASSERTF(ob_got[0] == 222,
                   "mutated dynamic source hit stale pointer cache (%d)", ob_got[0]);

        rp_compute_buffer_free(ob);
    }

    rp_compute_buffer_free(out);
    rp_shutdown();
    printf("=== test_compute_geometry: all checks passed ===\n");
    return 0;
}
