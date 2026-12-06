/* imul_probe.c -- what does imulExtended actually DO on this driver?
 *
 * WHY THIS EXISTS. The compute kernel in shaders/geom_expand.comp rotates a
 * quad with a 16.16 fixed-point coefficient (|c| <= 65536) multiplied by a
 * coordinate in 1/256 px units (32768 for a 256 px sprite). That product does
 * not fit in an int32, so the kernel needs the exact 64-bit product. GLSL has
 * no 64-bit integer type before ARB_gpu_shader_int64, but imulExtended has
 * been core since GLSL 1.30 (GL 3.0), so using it does NOT raise the engine's
 * effective floor of GL 4.3.
 *
 * The semantics of imulExtended are what this probe measures, because the
 * kernel's arithmetic is built on them:
 *
 *   - which of the two out words carries the sign of a negative product,
 *   - how the low word is stored (as bits, or as a signed value),
 *   - whether the driver gets a CONSTANT-FOLDED operand right. There is a
 *     2026 report of an Intel iGPU computing wrong high words when one
 *     operand is folded to -1, -2 or -32768, so this is measured directly
 *     rather than assumed either way.
 *
 * Every result is compared against int64_t arithmetic in C, which is the
 * definition the kernel has to reproduce.
 *
 * Build: gcc -O1 -std=c2x imul_probe.c -o imul_probe -lEGL
 * Run:   ./imul_probe
 *
 * Nothing here is part of the engine build; see tools/probes/README.txt.
 */
#include <EGL/egl.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define GLAPIENTRY

typedef unsigned int   GLenum;
typedef unsigned int   GLuint;
typedef int            GLint;
typedef int            GLsizei;
typedef unsigned char  GLboolean;
typedef unsigned int   GLbitfield;
typedef ptrdiff_t      GLintptr;
typedef ptrdiff_t      GLsizeiptr;
typedef char           GLchar;

#define GL_COMPUTE_SHADER             0x91B9
#define GL_SHADER_STORAGE_BUFFER      0x90D2
#define GL_STATIC_DRAW                0x88E4
#define GL_COMPILE_STATUS             0x8B81
#define GL_LINK_STATUS                0x8B82
#define GL_MAJOR_VERSION              0x821B
#define GL_MINOR_VERSION              0x821C
#define GL_RENDERER                   0x1F01
#define GL_VERSION                    0x1F02
#define GL_SHADING_LANGUAGE_VERSION   0x8B8C
#define GL_SHADER_STORAGE_BARRIER_BIT 0x00002000

#define GLFUNC(ret, name, args) \
    typedef ret (GLAPIENTRY *PFN_##name) args; \
    static PFN_##name p_##name;

GLFUNC(GLuint, glCreateShader, (GLenum))
GLFUNC(void,   glShaderSource, (GLuint, GLsizei, const GLchar *const *, const GLint *))
GLFUNC(void,   glCompileShader, (GLuint))
GLFUNC(void,   glGetShaderiv, (GLuint, GLenum, GLint *))
GLFUNC(void,   glGetShaderInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *))
GLFUNC(GLuint, glCreateProgram, (void))
GLFUNC(void,   glAttachShader, (GLuint, GLuint))
GLFUNC(void,   glLinkProgram, (GLuint))
GLFUNC(void,   glGetProgramiv, (GLuint, GLenum, GLint *))
GLFUNC(void,   glGetProgramInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *))
GLFUNC(void,   glUseProgram, (GLuint))
GLFUNC(void,   glGenBuffers, (GLsizei, GLuint *))
GLFUNC(void,   glBindBuffer, (GLenum, GLuint))
GLFUNC(void,   glBufferData, (GLenum, GLsizeiptr, const void *, GLenum))
GLFUNC(void,   glGetBufferSubData, (GLenum, GLintptr, GLsizeiptr, void *))
GLFUNC(void,   glBindBufferBase, (GLenum, GLuint, GLuint))
GLFUNC(void,   glDispatchCompute, (GLuint, GLuint, GLuint))
GLFUNC(void,   glMemoryBarrier, (GLbitfield))
GLFUNC(void,   glGetIntegerv, (GLenum, GLint *))
GLFUNC(const unsigned char *, glGetString, (GLenum))
GLFUNC(GLenum, glGetError, (void))
GLFUNC(GLint,  glGetUniformLocation, (GLuint, const GLchar *))
GLFUNC(void,   glUniform1i, (GLint, GLint))

/* ------------------------------------------------------------------ *
 * The shader. mul64/sub64/add64/shr16 are the EXACT helpers the
 * kernel will use, so the probe measures the real thing and not a
 * paraphrase of it.
 * ------------------------------------------------------------------ */
static const char *CS_SRC =
"#version 430 core\n"
"layout(local_size_x = 64) in;\n"
"struct Item { int a; int b; int c; int s; int px; int py; };\n"
"layout(std430, binding = 0) buffer In  { Item items[]; };\n"
"layout(std430, binding = 1) buffer Out { ivec4 outv[]; };\n"
"uniform int COUNT;\n"
"\n"
"/* exact 64-bit product of two int32, as two 32-bit words:\n"
" *   value = hi * 2^32 + lo, hi signed, lo unsigned */\n"
"void mul64(int a, int b, out int hi, out uint lo) {\n"
"    int msb, lsb;\n"
"    imulExtended(a, b, msb, lsb);\n"
"    hi = msb;\n"
"    lo = uint(lsb);\n"
"}\n"
"\n"
"/* (hi1,lo1) - (hi2,lo2), two's complement, unsigned so the wrap is\n"
" * defined rather than undefined */\n"
"void sub64(int hi1, uint lo1, int hi2, uint lo2, out int hi, out uint lo) {\n"
"    lo = lo1 - lo2;\n"
"    hi = int(uint(hi1) - uint(hi2) - (lo1 < lo2 ? 1u : 0u));\n"
"}\n"
"\n"
"void add64(int hi1, uint lo1, int hi2, uint lo2, out int hi, out uint lo) {\n"
"    lo = lo1 + lo2;\n"
"    hi = int(uint(hi1) + uint(hi2) + (lo < lo1 ? 1u : 0u));\n"
"}\n"
"\n"
"/* low 32 bits of floor(v / 65536), v = hi * 2^32 + lo */\n"
"int shr16_64(int hi, uint lo) {\n"
"    uint r = ((uint(hi) & 0xFFFFu) << 16) | (lo >> 16);\n"
"    return int(r);\n"
"}\n"
"\n"
"void main() {\n"
"    uint i = gl_GlobalInvocationID.x;\n"
"    if (i >= uint(COUNT)) return;\n"
"    Item it = items[i];\n"
"    int msb, lsb;\n"
"    imulExtended(it.a, it.b, msb, lsb);\n"
"    int hi1, hi2, rx, ry;\n"
"    uint lo1, lo2;\n"
"    mul64(it.c, it.px, hi1, lo1);\n"
"    mul64(it.s, it.py, hi2, lo2);\n"
"    sub64(hi1, lo1, hi2, lo2, rx, lo2);\n"
"    int rxi = shr16_64(rx, lo2);\n"
"    mul64(it.s, it.px, hi1, lo1);\n"
"    mul64(it.c, it.py, hi2, lo2);\n"
"    add64(hi1, lo1, hi2, lo2, ry, lo1);\n"
"    int ryi = shr16_64(ry, lo1);\n"
"    outv[i] = ivec4(msb, int(lsb), rxi, ryi);\n"
"}\n";

/* A second shader with the operands as LITERALS, so the compiler folds the
 * multiply at compile time. This is the shape the Intel report describes.
 * The two results go to separate buffers: adding them together to save a
 * buffer would risk an int32 overflow of its own, which is the very thing
 * this probe exists to measure. */
static const char *CS_FOLD_SRC =
"#version 430 core\n"
"layout(local_size_x = 64) in;\n"
"layout(std430, binding = 0) buffer In  { int xs[]; };\n"
"layout(std430, binding = 1) buffer Out { ivec4 outv[]; };\n"
"layout(std430, binding = 2) buffer Out2 { ivec2 outw[]; };\n"
"uniform int COUNT;\n"
"void main() {\n"
"    uint i = gl_GlobalInvocationID.x;\n"
"    if (i >= uint(COUNT)) return;\n"
"    int x = xs[i];\n"
"    int h1, l1, h2, l2, h3, l3;\n"
"    imulExtended(-1,     x, h1, l1);\n"
"    imulExtended(-2,     x, h2, l2);\n"
"    imulExtended(-32768, x, h3, l3);\n"
"    outv[i] = ivec4(h1, int(l1), h2, int(l2));\n"
"    outw[i] = ivec2(h3, int(l3));\n"
"}\n";

struct Item {
    int32_t a, b, c, s, px, py;
};

static void load_gl(void) {
#define LOAD(ret, name, args) \
    p_##name = (PFN_##name)eglGetProcAddress(#name);
    LOAD(GLuint, glCreateShader, (GLenum))
    LOAD(void,   glShaderSource, (GLuint, GLsizei, const GLchar *const *, const GLint *))
    LOAD(void,   glCompileShader, (GLuint))
    LOAD(void,   glGetShaderiv, (GLuint, GLenum, GLint *))
    LOAD(void,   glGetShaderInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *))
    LOAD(GLuint, glCreateProgram, (void))
    LOAD(void,   glAttachShader, (GLuint, GLuint))
    LOAD(void,   glLinkProgram, (GLuint))
    LOAD(void,   glGetProgramiv, (GLuint, GLenum, GLint *))
    LOAD(void,   glGetProgramInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *))
    LOAD(void,   glUseProgram, (GLuint))
    LOAD(void,   glGenBuffers, (GLsizei, GLuint *))
    LOAD(void,   glBindBuffer, (GLenum, GLuint))
    LOAD(void,   glBufferData, (GLenum, GLsizeiptr, const void *, GLenum))
    LOAD(void,   glGetBufferSubData, (GLenum, GLintptr, GLsizeiptr, void *))
    LOAD(void,   glBindBufferBase, (GLenum, GLuint, GLuint))
    LOAD(void,   glDispatchCompute, (GLuint, GLuint, GLuint))
    LOAD(void,   glMemoryBarrier, (GLbitfield))
    LOAD(void,   glGetIntegerv, (GLenum, GLint *))
    LOAD(const unsigned char *, glGetString, (GLenum))
    LOAD(GLenum, glGetError, (void))
    LOAD(GLint,  glGetUniformLocation, (GLuint, const GLchar *))
    LOAD(void,   glUniform1i, (GLint, GLint))
#undef LOAD
}

static GLuint build(const char *src, const char *what) {
    GLuint sh = p_glCreateShader(GL_COMPUTE_SHADER);
    p_glShaderSource(sh, 1, &src, NULL);
    p_glCompileShader(sh);
    GLint ok = 0;
    p_glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048];
        GLsizei n = 0;
        p_glGetShaderInfoLog(sh, (GLsizei)sizeof log, &n, log);
        log[sizeof log - 1] = 0;
        printf("FAIL: %s did not compile:\n%s\n", what, log);
        return 0;
    }
    GLuint pr = p_glCreateProgram();
    p_glAttachShader(pr, sh);
    p_glLinkProgram(pr);
    p_glGetProgramiv(pr, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[2048];
        GLsizei n = 0;
        p_glGetProgramInfoLog(pr, (GLsizei)sizeof log, &n, log);
        log[sizeof log - 1] = 0;
        printf("FAIL: %s did not link:\n%s\n", what, log);
        return 0;
    }
    return pr;
}

/* floor(n / 65536) without relying on >> for negative values */
static int64_t floor_shr16(int64_t n) {
    return (n >= 0) ? (n >> 16) : ~((~n) >> 16);
}

int main(void) {
    printf("=== imul_probe: what imulExtended does on this driver ===\n");

    EGLDisplay dpy = eglGetPlatformDisplay(0x31DD /* EGL_PLATFORM_SURFACELESS_MESA */,
                                           EGL_DEFAULT_DISPLAY, NULL);
    if (dpy == EGL_NO_DISPLAY) { printf("SKIP: no surfaceless EGL\n"); return 0; }
    if (!eglInitialize(dpy, NULL, NULL)) { printf("SKIP: eglInitialize failed\n"); return 0; }
    eglBindAPI(EGL_OPENGL_API);
    EGLint cfgattr[] = {
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
        EGL_NONE };
    EGLConfig cfg; EGLint ncfg = 0;
    if (!eglChooseConfig(dpy, cfgattr, &cfg, 1, &ncfg) || ncfg <= 0) {
        printf("SKIP: no config\n"); return 0;
    }
    EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, NULL);
    if (ctx == EGL_NO_CONTEXT) { printf("SKIP: no context\n"); return 0; }
    eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx);
    load_gl();

    GLint major = 0, minor = 0;
    p_glGetIntegerv(GL_MAJOR_VERSION, &major);
    p_glGetIntegerv(GL_MINOR_VERSION, &minor);
    printf("context: %d.%d  renderer: %s\n", major, minor,
           (const char *)p_glGetString(GL_RENDERER));
    printf("GLSL   : %s\n", (const char *)p_glGetString(GL_SHADING_LANGUAGE_VERSION));

    /* ---------------- part A: semantics of the two out words ------------- */
    GLuint prog = build(CS_SRC, "imulExtended probe");
    if (!prog) return 1;
    p_glUseProgram(prog);

    struct Item items[] = {
        { 65536,  32768, 65536, 56299,  32768,  32768 },
        { 65536,  32767, 65536, 56299,  32767,  32767 },
        {-65536, -32768, 65536, 56299, -32768, -32768 },
        {-65536,  32768, 65536, 56299,  32768, -32768 },
        { 65536,  65536, 65536, 56299,  65536,  65536 },
        { 65535,  65535, 65535, 56299,  65535,  65535 },
        { 2147483647, 2, 65536, 56299, 100000, 100000 },
        {-2147483647 - 1, -2147483647 - 1, 65536, 56299, -100000, -100000 },
        {-2147483647 - 1, 1, 65536, 56299, -100000, 100000 },
        { 123456789, 987654321, 65536, 56299, 65536, -65536 },
        { -1, 3, 65536, 56299, 65536, 65536 },
        { -1, -3, 65536, 56299, -65536, -65536 },
        { 0, 5, 65536, 56299, 0, 0 },
        { 5, 0, 65536, 56299, 0, 0 },
        { 1, 1, 65536, 56299, 1, 1 },
        { 65536, -65536, 65536, 56299, 200000, -200000 },
        {-65536, 65536, 65536, 56299, 200000, -200000 },
        { 65536, 32769, 65536, 56299, 32769, -32769 },
    };
    const int N = (int)(sizeof items / sizeof items[0]);
    /* The readback arrays are declared HERE, before the buffers are sized,
     * because the buffer must be at least as large as the readback. */
    struct { int32_t msb, lsb, rx, ry; } got[64];
    struct { int32_t a, b, c, d; } fgot[64];
    struct { int32_t a, b; } fgot2[64];
    GLuint inbuf = 0, outbuf = 0, outbuf2 = 0;
    p_glGenBuffers(1, &inbuf);
    p_glGenBuffers(1, &outbuf);
    p_glGenBuffers(1, &outbuf2);
    p_glBindBuffer(GL_SHADER_STORAGE_BUFFER, inbuf);
    p_glBufferData(GL_SHADER_STORAGE_BUFFER, (GLsizeiptr)sizeof items, items, GL_STATIC_DRAW);
    /* The output buffers are sized for the WHOLE readback array, not for the
     * items: a readback larger than the buffer is GL_INVALID_VALUE, and the
     * readback then returns zeros, which looks exactly like "the shader
     * computed nothing". That is what the first run of this probe did. */
    p_glBindBuffer(GL_SHADER_STORAGE_BUFFER, outbuf);
    p_glBufferData(GL_SHADER_STORAGE_BUFFER, (GLsizeiptr)sizeof got, NULL, GL_STATIC_DRAW);
    p_glBindBuffer(GL_SHADER_STORAGE_BUFFER, outbuf2);
    p_glBufferData(GL_SHADER_STORAGE_BUFFER, (GLsizeiptr)sizeof fgot2, NULL, GL_STATIC_DRAW);
    p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, inbuf);
    p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, outbuf);

    GLint loc = p_glGetUniformLocation(prog, "COUNT");
    p_glUniform1i(loc, N);
    p_glDispatchCompute((GLuint)((N + 63) / 64), 1, 1);
    p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);

    memset(got, 0, sizeof got);
    p_glBindBuffer(GL_SHADER_STORAGE_BUFFER, outbuf);
    p_glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, (GLsizeiptr)sizeof got, got);
    printf("glGetError after dispatch: 0x%x\n", p_glGetError());

    int bad = 0;
    printf("\n--- part A: imulExtended(a,b) vs int64 ---\n");
    printf("%12s %12s | %12s %12s | %s\n", "a", "b", "gpu msb", "cpu msb", "verdict");
    for (int i = 0; i < N; i++) {
        int64_t p = (int64_t)items[i].a * (int64_t)items[i].b;
        int32_t want_msb = (int32_t)(p >> 32);
        uint32_t want_lsb = (uint32_t)((uint64_t)p & 0xFFFFFFFFu);
        int32_t gpu_msb = got[i].msb;
        int32_t gpu_lsb = got[i].lsb;
        int ok_msb = (gpu_msb == want_msb);
        int ok_lsb = ((uint32_t)gpu_lsb == want_lsb);
        /* the rotation the kernel actually performs */
        int64_t rx = (int64_t)items[i].c * (int64_t)items[i].px
                   - (int64_t)items[i].s * (int64_t)items[i].py;
        int64_t ry = (int64_t)items[i].s * (int64_t)items[i].px
                   + (int64_t)items[i].c * (int64_t)items[i].py;
        int32_t want_rx = (int32_t)(uint32_t)(uint64_t)floor_shr16(rx);
        int32_t want_ry = (int32_t)(uint32_t)(uint64_t)floor_shr16(ry);
        int ok_rx = (got[i].rx == want_rx);
        int ok_ry = (got[i].ry == want_ry);
        const char *v = (ok_msb && ok_lsb && ok_rx && ok_ry) ? "ok" : "MISMATCH";
        if (strcmp(v, "ok") != 0) bad++;
        printf("%12d %12d | %12d %12d | %s%s%s%s%s\n", items[i].a, items[i].b,
               gpu_msb, want_msb, v,
               ok_msb ? "" : " MSB",
               ok_lsb ? "" : " LSB",
               ok_rx ? "" : " RX",
               ok_ry ? "" : " RY");
        if (!ok_rx || !ok_ry)
            printf("      rot: gpu (%d,%d) cpu (%d,%d)\n", got[i].rx, got[i].ry,
                   want_rx, want_ry);
    }
    printf("part A: %d of %d mismatched\n", bad, N);

    /* ---------------- part B: constant-folded operands ------------------- */
    printf("\n--- part B: constant-folded operands ---\n");
    GLuint fprog = build(CS_FOLD_SRC, "constant-folded probe");
    if (!fprog) return 1;
    p_glUseProgram(fprog);
    int32_t xs[] = { 0, 1, -1, 2, 65536, -65536, 32768, -32768,
                      100000, -100000, 2147483647, -2147483647 - 1,
                      123456789, -123456789, 7, -7 };
    const int NX = (int)(sizeof xs / sizeof xs[0]);
    p_glBindBuffer(GL_SHADER_STORAGE_BUFFER, inbuf);
    p_glBufferData(GL_SHADER_STORAGE_BUFFER, (GLsizeiptr)sizeof xs, xs, GL_STATIC_DRAW);
    p_glBindBuffer(GL_SHADER_STORAGE_BUFFER, outbuf);
    p_glBufferData(GL_SHADER_STORAGE_BUFFER, (GLsizeiptr)sizeof fgot, NULL, GL_STATIC_DRAW);
    p_glBindBuffer(GL_SHADER_STORAGE_BUFFER, outbuf2);
    p_glBufferData(GL_SHADER_STORAGE_BUFFER, (GLsizeiptr)sizeof fgot2, NULL, GL_STATIC_DRAW);
    p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, inbuf);
    p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, outbuf);
    p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, outbuf2);
    loc = p_glGetUniformLocation(fprog, "COUNT");
    p_glUniform1i(loc, NX);
    p_glDispatchCompute((GLuint)((NX + 63) / 64), 1, 1);
    p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
    memset(fgot, 0, sizeof fgot);
    memset(fgot2, 0, sizeof fgot2);
    p_glBindBuffer(GL_SHADER_STORAGE_BUFFER, outbuf);
    p_glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, (GLsizeiptr)sizeof fgot, fgot);
    p_glBindBuffer(GL_SHADER_STORAGE_BUFFER, outbuf2);
    p_glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, (GLsizeiptr)sizeof fgot2, fgot2);

    int fbad = 0;
    for (int i = 0; i < NX; i++) {
        int64_t x = xs[i];
        /* h1,l1 = (-1)*x ; h2,l2 = (-2)*x ; h3,l3 = (-32768)*x */
        int64_t v1 = x * -1;
        int64_t v2 = x * -2;
        int64_t v3 = x * -32768;
        int32_t w1 = (int32_t)(v1 >> 32);
        int32_t w2 = (int32_t)(v2 >> 32);
        int32_t w3 = (int32_t)(v3 >> 32);
        uint32_t l1 = (uint32_t)((uint64_t)v1 & 0xFFFFFFFFu);
        uint32_t l2 = (uint32_t)((uint64_t)v2 & 0xFFFFFFFFu);
        uint32_t l3 = (uint32_t)((uint64_t)v3 & 0xFFFFFFFFu);
        int ok = 1;
        if (fgot[i].a != w1) ok = 0;
        if ((uint32_t)fgot[i].b != l1) ok = 0;
        if (fgot[i].c != w2) ok = 0;
        if ((uint32_t)fgot[i].d != l2) ok = 0;
        if (fgot2[i].a != w3) ok = 0;
        if ((uint32_t)fgot2[i].b != l3) ok = 0;
        if (!ok) {
            fbad++;
            printf("  MISMATCH x=%12d: gpu(-1:%d,%u) (-2:%d,%u) (-32768:%d,%u)"
                   "  cpu(-1:%d,%u) (-2:%d,%u) (-32768:%d,%u)\n",
                   xs[i], fgot[i].a, (uint32_t)fgot[i].b, fgot[i].c,
                   (uint32_t)fgot[i].d, fgot2[i].a, (uint32_t)fgot2[i].b,
                   w1, l1, w2, l2, w3, l3);
        }
    }
    printf("part B: %d of %d constant-folded cases mismatched\n", fbad, NX);

    printf("\nRESULT: %s\n", (bad == 0 && fbad == 0) ? "all cases agree with int64_t"
                                                     : "SOME CASES DISAGREE");
    return (bad == 0 && fbad == 0) ? 0 : 1;
}
