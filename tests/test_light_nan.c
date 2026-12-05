/* tests — the forward-lighting equation must not produce NaN (#208 section 3).
 *
 * THE DEFECT. shaders/common/lighting.glsl computed the point light's
 * diffuse term as
 *
 *     light += pcol * (max(dot(n, normalize(d3)), 0.0) * att * att);
 *
 * with d3 = ppos - pos. When the light sits AT the fragment, d3 is
 * vec3(0), and GLSL's normalize() is v * inversesqrt(dot(v, v)), so
 * normalize(vec3(0)) is 0 * inf, which is NaN. The NaN enters dot(),
 * then max(), then the light sum - and a lit surface with a NaN in its
 * colour goes black or garbage.
 *
 * WHY A GL TEST. This is a shader, so the regression has to RUN the
 * shader. The test compiles the REAL baked module - the same bytes the
 * engine ships, taken from the generated table, not a C replica of the
 * equation - into a compute kernel, runs it on the GPU and reads the
 * result back. A CPU mirror would have proved that the mirror is
 * correct, which is not the claim.
 *
 * WHY A COMPUTE KERNEL. The lighting function is a plain GLSL function
 * with no vertex-specific state, so it compiles into a compute kernel
 * unchanged, and a compute kernel can be dispatched and read back
 * without a framebuffer - which is what makes this observable headless.
 * The real render path reaches the same function through lit.frag.
 *
 * WHY THE max() SUBSTITUTION. The NaN's VISIBILITY is driver-dependent,
 * and that is the whole difficulty of pinning this defect. Measured on
 * this machine (Mesa/llvmpipe):
 *
 *   normalize(vec3(0))      -> NaN
 *   max(NaN, 0.0)           -> 0.0     (the NaN is SWALLOWED)
 *
 * Mesa's builtin max() is IEEE maxNum, which returns the OTHER operand
 * when one of them is a NaN. GLSL ES 3.0 words max() as "y if x < y;
 * otherwise it is x", under which a NaN PROPAGATES, and drivers that
 * follow that wording put the NaN into the light colour. So on this
 * driver the unfixed shader already looks harmless, and a test written
 * against the driver's own max() would be GREEN on the broken shader
 * and RED only on the drivers that propagate. A regression that fails
 * only on some machines is not a regression.
 *
 * So the test compiles the module TWICE: once with the driver's own
 * max(), and once with max() replaced by an explicit implementation of
 * the specification's wording -
 *
 *     float spec_max(float x, float y) {
 *         if (x != x) return x;      // a NaN in, a NaN out
 *         if (y != y) return y;
 *         return (x < y) ? y : x;
 *     }
 *     #define max(a, b) spec_max((a), (b))
 *
 * The explicit NaN test is not decoration: a plain "(x < y) ? y : x"
 * is folded back into a maxNum by the shader compiler (measured - every
 * spelling of the bare select was folded, and the NaN was swallowed
 * again), while the explicit NaN test survives it. (x != x) rather than
 * isnan(x) is used because isnan() needs GLSL 4.10 and the engine may
 * hand out a 3.3 compute context.
 *
 * The substitution changes NOTHING for finite inputs - the two kernels
 * are asserted to agree exactly on the ordinary case - so what it
 * removes is the driver variance and nothing else. The defect (a NaN
 * created by normalize and handed to max) is real on every driver; the
 * substitution only makes it visible everywhere.
 *
 * THE THREE CASES. The light exactly at the fragment (the NaN), the
 * light at a distance (the ordinary case, so the fix cannot be
 * "contribute nothing ever"), and the ordinary case again under the
 * substituted max (so the two kernels are known to agree).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include <EGL/egl.h>
#ifndef EGL_PLATFORM_SURFACELESS_MESA
#define EGL_PLATFORM_SURFACELESS_MESA 0x31DD
#endif
#include <GLES3/gl3.h> /* headers only; desktop GL via the loader */

#include "ame/ame.h"
#include "ame/camera.h"
#include "ame/render.h"
#include "shaders_gen.h" /* the baked shader table - the REAL module */
#include "utest.h"

#define W 64
#define H 64

/* The buffer layout the kernel reads and writes.
 *   [0..2]  the point light's position (input)
 *   [4..6]  the resulting light colour (output)
 *   [7]     the directional ndl (output)
 */
#define BUF_FLOATS 8
#define OUT_R 4
#define OUT_G 5
#define OUT_B 6
#define OUT_NDL 7

/* The scene the kernel lights. Chosen so every expected number is
 * exact in binary floating point:
 *   nrm = (0,0,1)          -> n = (0,0,1)
 *   ldir = (0,0,-1)        -> ndl = dot((0,0,1),(0,0,1)) = 1
 *   lamb = 0.05, lcol = 0.2 -> light = 0.05 + 0.2 = 0.25
 *   pcol = (1,0,0)         -> the point light lands in red only
 *   prange = 10
 */
#define SCENE_FRAGMENT_X 1.0f
#define SCENE_FRAGMENT_Y 2.0f
#define SCENE_FRAGMENT_Z 3.0f

static void *egl_proc(const char *name)
{
    return (void *)eglGetProcAddress(name);
}

/* The REAL module, from the table the engine ships. */
static const char *find_module(const char *name)
{
    for (int i = 0; i < ame_shader_count; i++)
        if (strcmp(ame_shaders[i].name, name) == 0)
            return ame_shaders[i].src;
    return NULL;
}

/* The kernel: the real lighting function, with a main() that calls it.
 * The light's position comes from the buffer, so one program serves
 * both cases. */
static char *build_kernel(const char *prefix, const char *lighting)
{
    static const char tail[] =
        "\n"
        "layout(local_size_x = 1) in;\n"
        "layout(std430, binding = 0) buffer Out { float v[]; };\n"
        "void main() {\n"
        "    vec3 pos = vec3(1.0, 2.0, 3.0);\n"
        "    vec3 nrm = vec3(0.0, 0.0, 1.0);\n"
        "    vec3 ppos = vec3(v[0], v[1], v[2]);\n"
        "    float ndl;\n"
        "    vec3 light = ame_forward_light(nrm, pos, vec3(0.0, 0.0, -1.0),\n"
        "                                   vec3(0.2), vec3(0.05),\n"
        "                                   ppos, vec3(1.0, 0.0, 0.0), 10.0, ndl);\n"
        "    v[4] = light.r; v[5] = light.g; v[6] = light.b;\n"
        "    v[7] = ndl;\n"
        "}\n";
    size_t n = strlen(prefix) + strlen(lighting) + strlen(tail) + 1;
    char *src = (char *)malloc(n);
    if (!src)
        return NULL;
    snprintf(src, n, "%s%s%s", prefix, lighting, tail);
    return src;
}

/* Run the kernel with the point light at (px, py, pz) and read the
 * result back. Returns 0 on success. */
static int run_case(const char *kernel, int buf, float px, float py, float pz,
                    float out[BUF_FLOATS])
{
    float in[BUF_FLOATS];
    memset(in, 0, sizeof in);
    in[0] = px;
    in[1] = py;
    in[2] = pz;
    if (!rp_compute_write(buf, in, sizeof in))
        return -1;
    ame_error_code rc = rp_compute_run(&(ame_rp_compute_desc){ .count = 1 },
                                       kernel, buf);
    if (rc != AME_ERR_OK) {
        printf("\n  dispatch failed: %s\n", ame_last_error());
        return -1;
    }
    if (!rp_compute_read_back(buf, out, sizeof(float) * BUF_FLOATS))
        return -1;
    return 0;
}

/* The light's expected colour, in the two geometries:
 *   coincident: no direction, so no point contribution -> 0.25 gray
 *   5 units away: att = 1 - 5/10 = 0.5, att^2 = 0.25, dot(n, d3n) = 1
 *                 -> red = 0.25 + 0.25 = 0.5, green = 0.25
 */
#define LIGHT_GRAY 0.25f
#define LIGHT_RED_FAR 0.5f

/* UT_ASSERT* returns from the enclosing function, so this one returns int
 * and the caller checks it - that keeps the failure message attached to
 * the case that failed rather than to the helper. */
static int assert_finite(const char *what, const float out[BUF_FLOATS])
{
    if (!isfinite(out[OUT_R])) {
        printf("FAIL\n    %s: light.r is %g (NaN or inf)\n", what, out[OUT_R]);
        return 1;
    }
    if (!isfinite(out[OUT_G])) {
        printf("FAIL\n    %s: light.g is %g (NaN or inf)\n", what, out[OUT_G]);
        return 1;
    }
    if (!isfinite(out[OUT_B])) {
        printf("FAIL\n    %s: light.b is %g (NaN or inf)\n", what, out[OUT_B]);
        return 1;
    }
    if (!isfinite(out[OUT_NDL])) {
        printf("FAIL\n    %s: ndl is %g (NaN or inf)\n", what, out[OUT_NDL]);
        return 1;
    }
    return 0;
}

int main(void)
{
    printf("=== test_light_nan (headless GL) ===\n");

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
        EGL_NONE
    };
    EGLConfig cfg;
    EGLint n = 0;
    UT_ASSERTF(eglChooseConfig(dpy, cfgattr, &cfg, 1, &n) && n > 0,
               "no GL config (n=%d)", n);
    EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, NULL);
    UT_ASSERTF(ctx != EGL_NO_CONTEXT, "ctx failed egl_err=0x%x", eglGetError());
    UT_ASSERT(eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx));

    rp_set_gl_loader(egl_proc);
    ame_camera cam = camera_make(&(ame_cam_desc){
        .kind = AME_CAM_ORTHO2D,
        .vw = W, .vh = H,
        .pos = { 0.0f, 0.0f, 0.0f },
        .look = { 0.0f, 0.0f, -1.0f },
        .up = { 0.0f, 1.0f, 0.0f },
        .zn = 0.1f, .zf = 100.0f,
        .zoom = 1
    });
    ame_error_code rc = rp_init(&(ame_rp_desc){
        .width = W, .height = H, .max_quads = 16, .cam = cam,
        .depth_test = false, .blend = false,
        .clear = { 0.0f, 0.0f, 0.0f, 1.0f }
    });
    UT_ASSERT(rc == AME_ERR_OK);

    if (!rp_caps()->compute_available) {
        printf("SKIP: compute unavailable (the C path is the answer here)\n");
        rp_shutdown();
        return 0;
    }

    const char *lighting = find_module("lighting.glsl");
    UT_ASSERTF(lighting != NULL, "the baked table has no lighting.glsl");

    /* Two kernels over the SAME module: the driver's own max(), and max()
     * replaced by the GLSL ES 3.0 wording ("y if x < y; otherwise x") with
     * the NaN case made explicit - a plain select is folded back into a
     * maxNum by the shader compiler and would swallow the NaN again. */
    static const char spec_max[] =
        "float spec_max(float x, float y) {\n"
        "    if (x != x) return x;\n"
        "    if (y != y) return y;\n"
        "    return (x < y) ? y : x;\n"
        "}\n"
        "#define max(a, b) spec_max((a), (b))\n";
    char *kernel = build_kernel("", lighting);
    char *kernel_spec = build_kernel(spec_max, lighting);
    UT_ASSERT(kernel != NULL);
    UT_ASSERT(kernel_spec != NULL);

    int buf = rp_compute_buffer(sizeof(float) * BUF_FLOATS);
    UT_ASSERT(buf > 0);

    /* CASE 1: the light sits exactly AT the fragment. d3 is vec3(0) and
     * normalize(vec3(0)) is NaN. Under the spec's max() the NaN reaches
     * the light sum, which is what the defect looks like to a user. */
    UT_CASE("a point light at the fragment is not NaN (spec max)");
    {
        float out[BUF_FLOATS];
        UT_ASSERT(run_case(kernel_spec, buf, SCENE_FRAGMENT_X, SCENE_FRAGMENT_Y,
                           SCENE_FRAGMENT_Z, out) == 0);
        UT_ASSERT(assert_finite("coincident", out) == 0);
        /* With no direction there is no point contribution: the light is
         * the ambient plus the directional term, and nothing else. */
        UT_ASSERTF(fabsf(out[OUT_R] - LIGHT_GRAY) < 1e-4f,
                   "light.r is %g, expected %g (no point contribution)",
                   out[OUT_R], LIGHT_GRAY);
        UT_ASSERTF(fabsf(out[OUT_G] - LIGHT_GRAY) < 1e-4f,
                   "light.g is %g, expected %g", out[OUT_G], LIGHT_GRAY);
    }

    /* CASE 2: the same scene under the driver's own max(). On a driver
     * that swallows the NaN this is already finite today; on a driver
     * that follows the spec it is the same assertion as case 1. Either
     * way it must be finite, and it must be finite for the right reason
     * - the value is the same as case 1's. */
    UT_CASE("a point light at the fragment is not NaN (driver max)");
    {
        float out[BUF_FLOATS];
        UT_ASSERT(run_case(kernel, buf, SCENE_FRAGMENT_X, SCENE_FRAGMENT_Y,
                           SCENE_FRAGMENT_Z, out) == 0);
        UT_ASSERT(assert_finite("coincident/driver", out) == 0);
        UT_ASSERTF(fabsf(out[OUT_R] - LIGHT_GRAY) < 1e-4f,
                   "light.r is %g, expected %g", out[OUT_R], LIGHT_GRAY);
    }

    /* CASE 3: the ordinary case, five units away. The point light has to
     * keep working, so the fix cannot be "contribute nothing ever". This
     * also proves the two kernels agree on finite inputs - the max()
     * macro changes nothing but the NaN handling. */
    UT_CASE("a point light at a distance still contributes");
    {
        float out[BUF_FLOATS];
        float out_spec[BUF_FLOATS];
        UT_ASSERT(run_case(kernel, buf, SCENE_FRAGMENT_X, SCENE_FRAGMENT_Y,
                           SCENE_FRAGMENT_Z + 5.0f, out) == 0);
        UT_ASSERT(assert_finite("distant", out) == 0);
        UT_ASSERTF(fabsf(out[OUT_R] - LIGHT_RED_FAR) < 1e-4f,
                   "light.r is %g, expected %g", out[OUT_R], LIGHT_RED_FAR);
        UT_ASSERTF(fabsf(out[OUT_G] - LIGHT_GRAY) < 1e-4f,
                   "light.g is %g, expected %g (the point light is red only)",
                   out[OUT_G], LIGHT_GRAY);

        UT_ASSERT(run_case(kernel_spec, buf, SCENE_FRAGMENT_X, SCENE_FRAGMENT_Y,
                           SCENE_FRAGMENT_Z + 5.0f, out_spec) == 0);
        UT_ASSERT(assert_finite("distant/spec", out_spec) == 0);
        UT_ASSERTF(fabsf(out[OUT_R] - out_spec[OUT_R]) < 1e-6f
                   && fabsf(out[OUT_G] - out_spec[OUT_G]) < 1e-6f,
                   "the two kernels disagree on a finite input: %g/%g vs %g/%g",
                   out[OUT_R], out[OUT_G], out_spec[OUT_R], out_spec[OUT_G]);
    }

    rp_compute_buffer_free(buf);
    free(kernel);
    free(kernel_spec);
    rp_shutdown();
    return ut_done("test_light_nan");
}
