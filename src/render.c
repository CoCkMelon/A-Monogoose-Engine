/* ame-next — render pipeline implementation (render.txt).
 * ONE renderer, modular passes: the default branchless textured program
 * plus app-created lit/shadow/DSDF/post/custom passes over ONE shared
 * batch (sort key = pass, texture, layer). GL entry points load through
 * an injected proc getter (SDL_GL_GetProcAddress / eglGetProcAddress /
 * emscripten). GLSL lives in shaders/ (baked to generated/shaders_gen),
 * composed with #include at init. */
#include <ame/render.h>
#include <ame/fs.h>
#include <stdint.h>

/* AME_GL_DIRECT: targets where the GLES3 entry points LINK directly and
 * no runtime loader table exists - web (WebGL2) and Android (bionic
 * libGLESv3; the NDK sysroot ships no desktop glcorearb.h). */
#if defined(__EMSCRIPTEN__) || defined(__ANDROID__) \
    || defined(AME_GL_TARGET_CHECK)
/* AME_GL_TARGET_CHECK is tools/gl_targets_check.sh exercising this branch on a
 * host with no GLES headers. It still needs SOME header of the right shape:
 * <GLES3/gl3.h> may be absent on a plain desktop, so the guarded one is used -
 * it has the same core typedefs and deliberately does NOT define the 4.3
 * enums, which is the property the check depends on. */
#if defined(AME_GL_TARGET_CHECK)
#include "gl_target_check_stub.h"
#else
#include <GLES3/gl3.h> /* GLES3 entry points LINK directly; no loader */
#endif
#define AME_GL_DIRECT 1
#elif defined(__APPLE__)
/* Apple ships no GL/glcorearb.h: the 3.2 core profile lives in
 * <OpenGL/gl3.h>, and its entry points LINK directly against
 * -framework OpenGL - the same shape as the GLES3 targets above, so this
 * reuses AME_GL_DIRECT instead of adding a third path (rp_set_gl_loader is
 * a no-op here exactly as it is on web and Android). Every function in
 * AME_GL_FUNCS is GL 3.0/3.1 core, which <OpenGL/gl3.h> declares; nothing
 * in the list needs the 3.3+ names that Apple only exposes as ARB
 * extensions. This job is COMPILE-ONLY coverage (ci.yml): no runtime claim
 * is made for Apple.
 *
 * GL_SILENCE_DEPRECATION is required on this path and only on this path.
 * Apple deprecated the whole OpenGL framework in macOS 10.14 and marks every
 * entry point with __deprecated_msg, so under the project's -Werror the 19
 * call sites in this file become errors:
 *   error: 'glCreateShader' is deprecated: first deprecated in macOS 10.14
 *          [-Werror,-Wdeprecated-declarations]
 * The macro is the one Apple's own headers suggest ("Define
 * GL_SILENCE_DEPRECATION to silence these warnings"). It is not a weakening
 * of -Werror, which stays on for everything else: the deprecation is a
 * statement about Apple's future SDKs, not a defect in a call, and the
 * alternative - dropping the GL calls - is not available. It is defined here
 * rather than in CMakeLists.txt so it cannot leak into the Linux, Windows,
 * Android or web builds, where these same names resolve through a loader
 * table to plain function pointers and are not deprecated at all. */
#define GL_SILENCE_DEPRECATION 1
#define AME_GL_DIRECT 1
#include <OpenGL/gl3.h>
#elif defined(_WIN32) && !defined(__MINGW32__)
/* Native Windows with MSVC/LLVM: the Khronos headers are not part of the
 * toolchain or the Windows SDK, so there is no <GL/glcorearb.h> to include -
 * the runner has only SDL3's own SDL_opengl.h. Using that is not an option:
 * this file takes an injected proc getter precisely so app_sdl.c owns every
 * SDL symbol and render.c stays platform-agnostic. So the registry header is
 * vendored under external/khronos (MIT, unedited, provenance and licence in
 * external/khronos/README.txt), the same way external/stb is vendored.
 * MinGW is excluded because its cross sysroot ships GL/ already, and the
 * windows-cross job compiles this file through the generic path below.
 * Loader path, not AME_GL_DIRECT: desktop GL entry points are resolved at
 * runtime through the injected getter on this target, exactly as on Linux. */
#include "../external/khronos/GL/glcorearb.h"
#else
#include <GL/glcorearb.h> /* Khronos core typedefs+enums; fns via loader */
#endif
#include <math.h>
#include <stdlib.h>
#include <string.h>
/* stb_image is vendored code; its optional static entry points are not all
 * used by the engine. Keep the engine's -Werror contract without making the
 * decoder copy noisy. */
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#endif
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#include "../external/stb/stb_image.h"
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif
#include "shaders_gen.h" /* baked GLSL modules (generated/, committed) */

/* ------------------------------------------------------------------ */
/* GL function table (loaded via injected getter)                      */
/* ------------------------------------------------------------------ */
#define AME_GL_FUNCS(X)                                                        \
    X(GETINTEGERV, GetIntegerv) \
    X(GENFRAMEBUFFERS, GenFramebuffers) X(BINDFRAMEBUFFER, BindFramebuffer) \
    X(FRAMEBUFFERTEXTURE2D, FramebufferTexture2D) X(CHECKFRAMEBUFFERSTATUS,  \
                                                    CheckFramebufferStatus) \
    X(GENRENDERBUFFERS, GenRenderbuffers) X(BINDRENDERBUFFER, BindRenderbuffer) \
    X(RENDERBUFFERSTORAGE, RenderbufferStorage)                              \
    X(FRAMEBUFFERRENDERBUFFER, FramebufferRenderbuffer) X(DRAWARRAYS,        \
                                                          DrawArrays)       \
    X(DELETEFRAMEBUFFERS, DeleteFramebuffers)                                \
    X(DELETERENDERBUFFERS, DeleteRenderbuffers) \
    X(UNIFORM3FV, Uniform3fv)       X(UNIFORM1F, Uniform1f)                     X(UNIFORM2F, Uniform2f) \
    X(CREATESHADER, CreateShader)   X(SHADERSOURCE, ShaderSource)              \
    X(COMPILESHADER, CompileShader) X(GETSHADERIV, GetShaderiv)                 \
    X(GETSHADERINFOLOG, GetShaderInfoLog) X(CREATEPROGRAM, CreateProgram)       \
    X(ATTACHSHADER, AttachShader)   X(LINKPROGRAM, LinkProgram)                 \
    X(GETPROGRAMIV, GetProgramiv)   X(GETPROGRAMINFOLOG, GetProgramInfoLog)     \
    X(DELETESHADER, DeleteShader)   \
    X(USEPROGRAM, UseProgram)       X(BINDATTRIBLOCATION, BindAttribLocation)   \
    X(GENBUFFERS, GenBuffers)       X(BINDBUFFER, BindBuffer)                   \
    X(BUFFERDATA, BufferData)       X(BUFFERSUBDATA, BufferSubData)             \
    X(GENVERTEXARRAYS, GenVertexArrays) X(BINDVERTEXARRAY, BindVertexArray)     \
    X(ENABLEVERTEXATTRIBARRAY, EnableVertexAttribArray)                         \
    X(VERTEXATTRIBPOINTER, VertexAttribPointer) X(DRAWELEMENTS, DrawElements)   \
    X(GETUNIFORMLOCATION, GetUniformLocation)                                  \
    X(UNIFORMMATRIX4FV, UniformMatrix4fv) X(UNIFORM1I, Uniform1i)               \
    X(GENTEXTURES, GenTextures)     X(BINDTEXTURE, BindTexture)                 \
    X(TEXIMAGE2D, TexImage2D)       X(TEXPARAMETERI, TexParameteri)             \
    X(TEXPARAMETERIV, TexParameteriv) X(TEXSUBIMAGE2D, TexSubImage2D)          \
    X(ACTIVETEXTURE, ActiveTexture) X(ENABLE, Enable) X(DISABLE, Disable)       \
    X(DEPTHFUNC, DepthFunc)         X(BLENDFUNC, BlendFunc)                     \
    X(DEPTHMASK, DepthMask)         X(CULLFACE, CullFace)                       \
    X(CLEARCOLOR, ClearColor)       X(CLEAR, Clear) X(VIEWPORT, Viewport)       \
    X(CLEARDEPTHF, ClearDepthf) /* GLES3 has NO glClearDepth (double):\
                                    * WebGL2 and the Android NDK reject it,\
                                    * which is how this got caught */          \
    X(READPIXELS, ReadPixels)       X(GETERROR, GetError) X(FINISH, Finish)     \
    X(GETBOOLEANV, GetBooleanv)     X(GETFLOATV, GetFloatv)                     \
    X(GETSTRING, GetString)         X(DELETETEXTURES, DeleteTextures)           \
    X(DELETEBUFFERS, DeleteBuffers) X(DELETEVERTEXARRAYS, DeleteVertexArrays)   \
    X(DELETEPROGRAM, DeleteProgram) X(PIXELSTOREI, PixelStorei)           \
    X(COLORMASK, ColorMask)       X(DRAWBUFFERS, DrawBuffers)                 \
    /* glBlitFramebuffer: GL 3.0 core AND GLES3 core, so it is on every target
     * this engine supports - which is exactly why presenting a frame from an
     * app target can be a blit rather than a second render pass. */          \
    X(BLITFRAMEBUFFER, BlitFramebuffer)
/* NOTE: no glDrawBuffer (singular): desktop-only, absent from GLES3/WebGL2.
 * The one depth-only FBO site uses glDrawBuffers(1, {GL_NONE}), which is
 * valid on desktop GL 3.0+ too — one call for every target. */

/* NAME is the Khronos UPPERCASE token, fn the exported glFunction name.
 * Web: no loader table at all — gl##fn resolves to the real GLES3 symbol,
 * so every call site below compiles unchanged for all targets. */
#ifdef AME_GL_DIRECT
#define AME_GL_DECL(NAME, fn) /* direct bind: nothing to declare */
#else
#define AME_GL_DECL(NAME, fn) static PFNGL##NAME##PROC gl##fn;
#endif
AME_GL_FUNCS(AME_GL_DECL)
#undef AME_GL_DECL
static ame_gl_getproc_fn g_getproc;

/* defined below, next to the capability block; load_gl() calls it, so the
 * prototype has to precede BOTH - a forward declaration placed inside the
 * desktop-only branch is invisible to the shared call site. */
static void load_compute_gl(void);

/* glClearDepth (the double-precision spelling) is OPTIONAL: GLES3 and WebGL2
 * do not have it at all, so it is not in AME_GL_FUNCS and a target without it
 * still initialises. It is preferred on desktop for a measured reason - see
 * clear_depth_value() below. */
#ifndef AME_GL_DIRECT
static PFNGLCLEARDEPTHPROC glClearDepthD;
#endif

/* COMPUTE ENTRY POINTS, COMMON SCOPE, on every target.
 *
 * Typed by hand rather than with PFNGL*PROC, because those typedefs do not
 * exist on the GLES3/Apple headers this file also builds against. They are
 * declared OUTSIDE the AME_GL_DIRECT split on purpose: on those targets they
 * stay NULL forever, every call site is behind compute_ready(), and the
 * storage-buffer code still has to COMPILE - which it did not, at first,
 * because these declarations were one `#ifndef` too deep. CI found that on
 * the emscripten and android jobs while the desktop build was clean. */
typedef void (*rp_get_buffer_sub_data_fn)(unsigned, long long, long long, void *);
/* Immutable-buffer storage + explicit flush, the pieces a persistently mapped
 * VBO needs. Optional in exactly the same sense as the compute entry points:
 * absent on GLES3/WebGL2 and on GL < 4.4, resolved by name on desktop. */
typedef void (*rp_buffer_storage_fn)(unsigned, long long, const void *,
                                     unsigned);
typedef void (*rp_flush_mapped_fn)(unsigned, long long, long long);
typedef void (*rp_dispatch_compute_fn)(unsigned, unsigned, unsigned);
typedef void (*rp_memory_barrier_fn)(unsigned);
typedef void (*rp_bind_buffer_base_fn)(unsigned, unsigned, unsigned);
/* GL 1.5, but resolved through the injected loader like everything else: the
 * direct-bind (GLES3/WebGL2/Apple) build has no declaration for it, so a direct
 * call would not compile there and a NULL pointer is the honest runtime test. */
typedef void (*rp_copy_buffer_sub_data_fn)(unsigned, unsigned, long long,
                                           long long, long long);
/* Compute writing a TEXTURE. Without this a kernel can only fill a buffer, so
 * "generate the texture on the GPU" was impossible until it existed: an app
 * could synthesise pixel data but had nowhere to put it that a sampler reads. */
/* unit, texture, level, layered, layer, access, format - SEVEN, matching
 * glBindImageTexture. (Declared with eight first, which the compiler caught.) */
typedef void (*rp_bind_image_texture_fn)(unsigned, unsigned, int, unsigned,
                                         int, unsigned, unsigned);

/* "possibly unused" is the correct state on the targets where compute cannot
 * exist (they are referenced only from the desktop loader and the call sites
 * behind compute_ready()). Silencing that here is narrower than dropping
 * -Wunused-variable for the file. */
/* Storage/flush enums. <GLES3/gl3.h> defines none of these, and the direct-bind
 * build compiles against it; the guard is the same pattern used below. */
#ifndef GL_MAP_READ_BIT
#define GL_MAP_READ_BIT  0x0001
#endif
#ifndef GL_MAP_WRITE_BIT
#define GL_MAP_WRITE_BIT 0x0002
#endif
#ifndef GL_MAP_PERSISTENT_BIT
#define GL_MAP_PERSISTENT_BIT 0x0040
#endif
#ifndef GL_MAP_COHERENT_BIT
#define GL_MAP_COHERENT_BIT   0x0080
#endif
#ifndef GL_MAP_FLUSH_EXPLICIT_BIT
#define GL_MAP_FLUSH_EXPLICIT_BIT 0x0010
#endif
#ifndef GL_DYNAMIC_STORAGE_BIT
#define GL_DYNAMIC_STORAGE_BIT 0x0100
#endif
#ifndef GL_CLIENT_STORAGE_BIT
#define GL_CLIENT_STORAGE_BIT 0x0200
#endif
#define RP_MAYBE_UNUSED __attribute__((unused))
static RP_MAYBE_UNUSED rp_get_buffer_sub_data_fn glGetBufferSubData_;
/* defined below load_gl(); declared here because load_gl() calls it */
static void gl_drain_errors(const char *who);
#ifndef AME_GL_DIRECT
static void load_buffer_storage_gl(void);
static RP_MAYBE_UNUSED PFNGLFENCESYNCPROC      glFenceSync_;
static RP_MAYBE_UNUSED PFNGLCLIENTWAITSYNCPROC glClientWaitSync_;
static RP_MAYBE_UNUSED PFNGLDELETESYNCPROC     glDeleteSync_;
#endif
static RP_MAYBE_UNUSED rp_buffer_storage_fn    glBufferStorage_;
static RP_MAYBE_UNUSED void *(*glMapBufferRange_)(unsigned, long long, long long,
                                                  unsigned);
static RP_MAYBE_UNUSED rp_flush_mapped_fn       glFlushMappedBufferRange_;
static RP_MAYBE_UNUSED rp_dispatch_compute_fn   glDispatchCompute_;
static RP_MAYBE_UNUSED rp_memory_barrier_fn     glMemoryBarrier_;
static RP_MAYBE_UNUSED rp_bind_buffer_base_fn   glBindBufferBase_;
static RP_MAYBE_UNUSED rp_copy_buffer_sub_data_fn glCopyBufferSubData_;
static RP_MAYBE_UNUSED rp_bind_image_texture_fn glBindImageTexture_;

static RP_MAYBE_UNUSED void (*glShaderStorageBlockBinding_)(unsigned, unsigned, unsigned);
static RP_MAYBE_UNUSED void (*glDispatchComputeIndirect_)(long long);
static RP_MAYBE_UNUSED void (*glGetIntegeri_v_)(unsigned, unsigned, int *);

/* Set the depth clear value.
 *
 * WHY THIS IS A FUNCTION AND NOT ONE CALL: resolving "glClearDepthf" through
 * eglGetProcAddress on a desktop EGL/llvmpipe context returns a NON-NULL
 * pointer that silently does nothing - no GL error, no warning, and
 * glGetFloatv(GL_DEPTH_CLEAR_VALUE) still reports the old value. The
 * consequence was invisible for a long time because the default is 1.0 and
 * almost every clear wants 1.0: it only surfaced when an app-authored
 * DEPTH_ONLY target asked for clear_depth = 0.5 and got 0.0. glClearDepth
 * (double) works on the same context, and GLES3/WebGL2 keep glClearDepthf
 * because they are the targets where glClearDepth does not exist. */
static void clear_depth_value(double d) {
#ifdef AME_GL_DIRECT
    glClearDepthf((float)d);   /* GLES3 / WebGL2 / Apple: one spelling */
#else
    if (glClearDepthD)
        glClearDepthD(d);
    else
        glClearDepthf((float)d);
#endif
}

/* Set ONCE, before rp_init: rp_init resolves every GL entry point through
 * this loader, so a call afterwards changes nothing that is already resolved
 * - previously it was accepted silently and the app kept whatever it had
 * (state-audit.txt #5, "documented but unenforced"). Late installs are now
 * refused loudly; a real context restart installs the loader for the next
 * init, between rp_shutdown and rp_init. */
static bool g_loader_consumed;

void rp_set_gl_loader(ame_gl_getproc_fn get_proc) {
    if (g_loader_consumed) {
        ame_set_error(AME_ERR_GL_LOADER,
                      "rp_set_gl_loader after rp_init: the loader is consumed "
                      "by rp_init - install it before init (or between "
                      "rp_shutdown and the next rp_init)");
        ame_log(AME_LOG_WARN,
                "ame rp: ignored rp_set_gl_loader() after rp_init");
        return;
    }
    g_getproc = get_proc;
}

static bool load_gl(void) {
#ifdef AME_GL_DIRECT
    (void)g_getproc; /* entry points are linked; nothing to resolve */
    return true;
#else
    if (!g_getproc) {
        ame_set_error(AME_ERR_GL_LOADER, "no OpenGL procedure loader was installed");
        return false;
    }
#define AME_GL_LOAD(NAME, fn)                                                 \
    gl##fn = (PFNGL##NAME##PROC)g_getproc("gl" #fn);                          \
    if (!gl##fn) {                                                             \
        ame_set_errorf(AME_ERR_GL_LOADER, "missing gl" #fn);                  \
        LOGD("ame rp: missing gl" #fn);                                       \
        return false;                                                          \
    }
    AME_GL_FUNCS(AME_GL_LOAD)
#undef AME_GL_LOAD
    /* best effort: absent on GLES3-style contexts, which is not an error */
    glClearDepthD = (PFNGLCLEARDEPTHPROC)g_getproc("glClearDepth");
    glGetBufferSubData_ = (rp_get_buffer_sub_data_fn)
        g_getproc("glGetBufferSubData");
    /* compute: ALL-OR-NOTHING and never fatal. A context without compute
     * (GLES 3.0, WebGL2, macOS at its 4.1 ceiling) must still initialise and
     * still draw; the only consequence is that rp_compute_caps() reports
     * compute_available = false and every rp_compute_* call refuses. Loading
     * these like the mandatory table would turn "this driver has no compute"
     * into "the engine will not start", which is the failure mode the whole
     * capabilities system exists to avoid. */
    load_compute_gl();
    /* BUFFER STORAGE IS NOT A COMPUTE FEATURE, and separating them is
     * deliberate: the VBO uses immutable storage in every build, while compute
     * is optional. Folding these into load_compute_gl() made AME_NO_COMPUTE=1
     * silently disable the VBO fast path too - caught by test_vbo_storage's
     * "mode 0 must be justified" case, which is exactly the coupling it exists
     * to find. Defined here, inside the desktop branch, because the direct-bind
     * targets have no immutable storage: their call is inside the #else this
     * line already sits in. */
    load_buffer_storage_gl();
    return true;
#endif
}

#ifndef AME_GL_DIRECT
/* Immutable storage + persistent mapping. Desktop only: the direct-bind targets
 * compile against headers without it and link no such entry points, so there is
 * nothing to resolve there and the pointers stay NULL (vbo_storage_init then
 * takes its documented fallback). */
static void load_buffer_storage_gl(void) {
    glBufferStorage_ = (rp_buffer_storage_fn)g_getproc("glBufferStorage");
    glMapBufferRange_ = (void *(*)(unsigned, long long, long long, unsigned))
        g_getproc("glMapBufferRange");
    glFlushMappedBufferRange_ = (rp_flush_mapped_fn)
        g_getproc("glFlushMappedBufferRange");
    glFenceSync_ = (PFNGLFENCESYNCPROC)g_getproc("glFenceSync");
    glClientWaitSync_ = (PFNGLCLIENTWAITSYNCPROC)g_getproc("glClientWaitSync");
    glDeleteSync_ = (PFNGLDELETESYNCPROC)g_getproc("glDeleteSync");
}
#endif

/* ------------------------------------------------------------------ */
/* exact sRGB->linear (IEC 61966-2-1), C side: engine-set colour uniforms
 * and tints decode here when the sRGB pipeline is on (docs/color.txt).
 * The shader half lives in shaders/common/color.glsl and must match. */
static float srgb_to_lin1(float c) {
    return c <= 0.04045f ? c / 12.92f
                         : (float)pow((c + 0.055f) / 1.055f, 2.4);
}
static const float *srgb_to_lin3(float dst[3], const float src[3]) {
    dst[0] = srgb_to_lin1(src[0]);
    dst[1] = srgb_to_lin1(src[1]);
    dst[2] = srgb_to_lin1(src[2]);
    return dst;
}

/* shader modules (baked into shaders_gen from shaders/)               */
/* ------------------------------------------------------------------ */
static const char *shader_find(const char *name) {
    for (int i = 0; i < ame_shader_count; i++)
        if (strcmp(ame_shaders[i].name, name) == 0)
            return ame_shaders[i].src;
    return NULL;
}

static bool buf_put(char **buf, size_t *len, size_t *cap, const char *s,
                    size_t n) {
    if (*len + n + 1 > *cap) {
        size_t ncap = *cap ? *cap * 2 : 1024;
        while (ncap < *len + n + 1)
            ncap *= 2;
        char *nb = realloc(*buf, ncap);
        if (!nb)
            return false;
        *buf = nb;
        *cap = ncap;
    }
    memcpy(*buf + *len, s, n);
    *len += n;
    (*buf)[*len] = 0;
    return true;
}

/* resolve #include "file.glsl" lines against the baked table (basename
 * match; CUSTOM app sources may include engine modules too). */
static bool compose_into(const char *src, char **buf, size_t *len,
                         size_t *cap, int depth) {
    if (depth > 8 || !src)
        return false;
    const char *p = src;
    while (*p) {
        const char *eol = strchr(p, '\n');
        size_t llen = eol ? (size_t)(eol - p) : strlen(p);
        if (llen > 10 && memcmp(p, "#include \"", 10) == 0) {
            const char *q = memchr(p + 10, '"', llen - 10);
            if (!q)
                return false;
            char name[64];
            size_t nlen = (size_t)(q - (p + 10));
            if (nlen == 0 || nlen >= sizeof name)
                return false;
            memcpy(name, p + 10, nlen);
            name[nlen] = 0;
            const char *inc = shader_find(name);
            if (!inc) {
                ame_set_errorf(AME_ERR_SHADER_SOURCE,
                               "shader module '%s' is missing", name);
                LOGD("ame rp: shader module '%s' missing", name);
                return false;
            }
            if (!compose_into(inc, buf, len, cap, depth + 1))
                return false;
        } else {
            if (!buf_put(buf, len, cap, p, llen))
                return false;
            if (!buf_put(buf, len, cap, "\n", 1))
                return false;
        }
        if (!eol)
            break;
        p = eol + 1;
    }
    return true;
}

/* composed (includes resolved) GLSL, malloc'd - free with free(). */
static char *shader_compose(const char *src) {
    char *buf = NULL;
    size_t len = 0, cap = 0;
    if (!compose_into(src, &buf, &len, &cap, 0)) {
        free(buf);
        return NULL;
    }
    if (!buf) {
        ame_set_error(AME_ERR_SHADER_SOURCE, "empty shader source");
        return NULL;
    }
    return buf;
}

/* ------------------------------------------------------------------ */
/* batch state (hot: rewritten in place every frame)                   */
/* ------------------------------------------------------------------ */
#define RP_MAX_QUADS_DEFAULT 16384  /* the documented default for .max_quads */
#define RP_PASS_MAX_DEFAULT 8
/* 64 Mi buckets = 256 MB of sort workspace. Generous on purpose: the default
 * 8x32x256 is 65 537 buckets, so this is ~1000x the historical need and only
 * a nonsense cap trips it. */
#define RP_BUCKET_CAP 67108864LL
#define RP_SAMPLER_BASE 2   /* unit 0 = batch, unit 1 = engine shadow */
#define RP_PASS_SAMPLERS 6  /* app units 2..7 */
#define RP_TARGET_MAX_PX 16384 /* per axis; GL_MAX_TEXTURE_SIZE floor is 16384
                                * everywhere we run, and a target is a
                                * full-frame render */
#define RP_TEX_MAX 32       /* the DEFAULT for .max_textures */
#define RP_LAYERS 256       /* the DEFAULT for .max_layers, and its CEILING:
                             * a layer is one byte of the sort key */
/* The sort key is pass*pages*layers + tex*layers + layer, so "pages" is just
 * tex_cap now. Kept as one name so the key formula reads as the key. */
#define RP_PAGES(tex_cap) ((tex_cap))

/* Sized internal formats: GLES3 headers name these, but the direct-bind build
 * is compiled against headers that do not always, and the texture upload below
 * needs them by name. Guarded, not #ifdef'd out, so both modes compile the same
 * code and only the values differ. */
#ifndef GL_RGB8
#define GL_RGB8  0x8051
#endif
#ifndef GL_RGBA8
#define GL_RGBA8 0x8058
#endif
/* sRGB pipeline (docs/color.txt): sized sRGB formats and the desktop
 * enable. GLES3/WebGL2 have no GL_FRAMEBUFFER_SRGB - sRGB attachments
 * convert automatically there - and the enable is only issued when the
 * live context is desktop GL (rp_init). */
#ifndef GL_SRGB8
#define GL_SRGB8 0x8C41
#endif
#ifndef GL_SRGB8_ALPHA8
#define GL_SRGB8_ALPHA8 0x8C43
#endif
#ifndef GL_FRAMEBUFFER_SRGB
#define GL_FRAMEBUFFER_SRGB 0x8DB9
#endif

typedef struct {
    float pos[3];
    float nrm[3];
    float uv[2];
    uint8_t col[4];
    float layer;
    float lit; /* 1 = shaded by the forward lights, 0 = unlit (UI) */
} rp_vertex; /* 44 bytes */

typedef struct {
    rp_vertex *verts;
    uint32_t *idx;
    uint32_t *want_idx;    /* scratch buffer for index order diffing */
    int quad_cap;
    int quad_count;
    /* per-quad sort keys; counting sort into draw order */
    uint8_t *q_pass;
    uint16_t *q_tex;
    uint8_t *q_layer;
    uint32_t *q_key;   /* precomputed at push: pass*8192 + tex*256 + layer */
    uint32_t *q_order;
    /* counting-sort workspace: counts/starts are per-bucket, touched
     * lists the buckets used by the current frame so clearing is
     * O(used) instead of O(65537). */
    uint32_t *counts;
    uint32_t *starts;
    uint32_t *touched;
    int bucket_count;
    /* WHICH QUAD SLOTS HOLD GPU-PRODUCED VERTICES. A slot flagged here was
     * written by a compute kernel, so its data is already in the VBO and must
     * not be re-uploaded from S.batch.verts - which holds nothing for it. */
    uint8_t *q_gpu;
    uint8_t *q_dirty;      /* per-slot membership flag for O(1) batch_mark_dirty */
    /* DIRTY TRACKING. The VBO and the IBO are uploaded for the RANGE of slots
     * that changed since the last upload, plus whatever the draw order added.
     * "Rewrite everything every frame" was the reason a compute-produced vertex
     * could never survive into a frame: the re-upload overwrote it. */
    uint32_t *dirty;       /* unique slot numbers pending upload */
    int dirty_count;
    int dirty_cap;
    int draw_order_dirty;  /* the index buffer still equals the current order */
} rp_batch;

/* one render pass: a program over the shared batch (SHADOW/POST own no
 * batch: they re-draw / consume other passes' output). Uniform locations
 * are -1 when the program lacks them; setting a -1 uniform is a silent
 * no-op, so arming needs no per-pass guards. */
typedef struct {
    bool used;
    int kind;
    int order;
    int seq; /* creation sequence: stable draw-order tiebreak */
    int src; /* SHADOW: source pass handle (the lit pass) */
    GLuint prog;
    GLint u_vp, u_tex;
    GLint u_ldir, u_lcol, u_lamb, u_ppos, u_pcol, u_prange;
    GLint u_svp, u_stex, u_shadow_amt, u_stexel;
    GLint u_dsdf_tsize, u_dsdf_range;
    /* own projection: false == arm u_vp from S.cam (the pre-existing
     * behaviour, and what every pass gets unless it asked otherwise) */
    bool own_view;
    float view[16];
    /* where this pass draws: -1 == the window (pre-existing behaviour),
     * >= 0 == an app-owned render target (rp_render_target) */
    int target;
    int blend, depth, cull;   /* AME_RP_*_INHERIT == 0 == pre-existing behaviour */
    /* AME_RP_DEPTHFUNC_INHERIT (0) == GL_LEQUAL, the frame's compare. Kept as
     * a per-pass field so the shadow branch's "it is always LEQUAL" invariant
     * has an owner instead of an assumption (audit #7). */
    int depthfunc;
    /* AME_RP_CLEAR_*: INHERIT (0) == this pass clears nothing. Applied on the
     * bind (bind_pass_target), where the viewport is the target's size. */
    int clear;
    float clear_color[4];
    float clear_depth;
    /* the target this pass last reported a feedback loop for, -1 for none.
     * The latch has to be per (pass, target) and not per session: a pass
     * can be retargeted (rp_pass_target), a target can be freed and its id
     * reused, and a second DISTINCT loop is a second bug the app has to
     * hear about. Reset to -1 wherever .target is reset, so breaking a
     * pairing re-arms its report. */
    int feedback_target;
    /* app sampler bindings, unit -> texture id; -1 = unbound. Units 0/1 are
     * engine-owned (the batch texture and the shadow map) and never stored
     * here. Sized by RP_PASS_SAMPLERS, indices offset by RP_SAMPLER_BASE. */
    int sampler[RP_PASS_SAMPLERS];
    bool app_samplers;  /* any binding set: skipped entirely when false */
    /* this pass's span of the sorted batch (computed per frame) */
    int span_first, span_count;
    bool target_fell_back; /* self-sample degraded to window this frame */
} rp_pass;

static bool pass_has_batch(int kind) {
    return kind == AME_RP_PASS_TEXTURED || kind == AME_RP_PASS_LIT
        || kind == AME_RP_PASS_DSDF || kind == AME_RP_PASS_CUSTOM;
}

typedef struct {
    /* There is deliberately NO `ame_rp_desc desc;` member here. It was removed
     * in S4 cleanup after the shrink below left it dead: 228 B of BSS with 0
     * reads and 0 writes repo-wide, 196 of it a second ame_camera. Keeping an
     * unused copy of the descriptor is not neutral - it is a standing
     * invitation to read setup state at draw time, which is the habit that
     * produced the S.live omission in the first place. */
    ame_camera cam;
    int vw, vh;
    rp_pass *passes;          /* heap: desc->max_passes */
    int pass_cap_now;         /* the pass table's usable size; equal to
                               * pass_cap, kept separate because pass 0 is
                               * created before anything else can be */
    int pass_count;
    int cur_pass;
    int *draw_seq;            /* heap: handles sorted by (order, seq) */
    int draw_count;
    int shadow_pass; /* -1 = none */
    int post_pass;   /* -1 = none */
    /* forward lighting state (defaults = the unlit look) */
    float l_dir[3], l_col[3], l_amb[3];
    float p_pos[3], p_col[3], p_range;
    /* app-owned render targets. A target IS a texture (its handle is its
     * texture id) plus an FBO and, if asked for, a depth renderbuffer. Sized
     * from .max_textures because a target occupies one registry slot - the
     * registry is the app's budget, and a target competes with spritesheets
     * for it, which is the honest accounting. */
    GLuint *target_fbo;
    GLuint *target_depth;
    int *target_kind;   /* AME_RP_TARGET_* per slot (1-based ids) */
    int target_cap;
    /* the pass currently drawing into a target, -1 when the window is bound:
     * the restore rule needs to know whether the frame's own GL state has to
     * come back mid-frame */
    int frame_fbo_pass;

    /* offscreen scene target + post compose (the POST pass module) */
    GLuint scene_fbo, scene_tex, scene_depth_rb;
    /* AME_RP_PRESENT_*: where the frame's own target is, and whether it is
     * then blitted to the real window. 0 == directly on the window, which is
     * what every app does today (audit #8 - the platform layer had no
     * app-owned surface concept at all). */
    /* Frame settings the app can move per frame (audit #9): reset to the
     * descriptor's values by rp_begin_frame, like every other frame-scoped
     * fact here. AME_RP_CLEAR_COLOR|DEPTH == 6 is the historical behaviour. */
    int  frame_clear_mode;   /* AME_RP_CLEAR_* for rp_begin_frame */
    /* The frame's clear colour. It is APP-SETTABLE but FRAME-SCOPED: a frame
     * must be reproducible from its own code, so a colour that was changed is
     * put back to the descriptor's value after the frame that used it. The
     * flag is what makes "changed" expressible - reverting unconditionally
     * would also undo the descriptor value the app deliberately set at init
     * and never touched, which is the same store. */
    float frame_clear[4];
    float desc_clear[4];     /* ame_rp_desc.clear, the value to revert to */
    bool  frame_clear_dirty; /* rp_frame_clear was called since the last frame */
    int present_target;   /* 0 == the window, > 0 == an app target */
    int present_mode;     /* AME_RP_PRESENT_* */
    int presented_frames; /* how many frames the present blit has run for */
    bool present_active;  /* this frame really renders into the target */
    GLint present_fbo; /* FB bound at begin_frame: the compose target
                        * (0 with SDL; a user FBO when embedded) */
    int scene_w, scene_h;
    GLuint post_vao, post_vbo;
    GLint u_ptex, u_ptint, u_pvig, u_dst_srgb;
    /* the sRGB pipeline's engine-owned present program (docs/color.txt):
     * when the pipeline is on and the app has no POST pass, the frame is
     * still composed through the POST module with identity settings, so
     * the linear->sRGB encode exists exactly once per frame either way. */
    GLuint pr_prog, pr_vao, pr_vbo;
    GLint pr_u_ptex, pr_u_ptint, pr_u_pvig, pr_u_dst_srgb;
    float post_tint[3], post_vig;
    /* directional shadow map (the SHADOW pass module) */
    GLuint shadow_fbo, shadow_tex;
    GLuint unit1_dummy; /* 1x1 complete texture on unit 1 until a shadow
                         * pass replaces it (an unsatisfied sampler is
                         * undefined on llvmpipe, even unsampled) */
    int shadow_res;
    bool shadow_on;    /* armed by rp_shadow for this frame */
    bool shadow_armed; /* the depth pre-pass actually ran this frame */
    float sh_dir[3], sh_center[3], sh_extent;
    ame_m4 svp;
    float dsdf_range;    /* cached atlas params, uploaded every frame  */
    float dsdf_tsize[2]; /* (bind-order independent, see rp_end_frame) */
    /* per-push stamps (like a tint: set, push, unset) */
    float stamp_nrm[3];
    float stamp_lit;
    GLuint vao, vbo, ibo;
    rp_batch batch;
    /* heap, sized from desc->max_textures at init: the caps are the app's.
     * NULL until rp_init allocates them. */
    GLuint *tex;
    int *tex_w, *tex_h, *tex_comps;
    int tex_count;
    int pass_cap;             /* desc->max_passes, resolved */
    int pages;                /* == tex_cap: the per-pass texture page count */
    int tex_cap;              /* desc->max_textures, resolved */
    int layer_cap;            /* desc->max_layers, resolved (<= 256) */
    int draws, quads;
    bool inited;
    bool has_cam;
    /* ORDER-1 (S4): the LIVE set, not a copy of the setup descriptor.
     *
     * S.desc used to be the whole ame_rp_desc (228 B), of which render.c only
     * ever read four fields - depth_test (5x), clear (4x), gles (3x), blend
     * (3x) - and zero reads of cam/width/height/max_quads. 196 of those 228
     * bytes were an ame_camera copied here AND into S.cam, two answers to
     * "which camera is installed" that can disagree. The setup-only fields are
     * consumed once, in rp_init, and the camera lives in S.cam alone. The dead
     * member itself is now gone (see the note at the head of this struct).
     *
     * Shrinking a struct has the SAME failure mode as a designated initializer,
     * one level down, and S4 hit it: replacing `S.desc = *desc;` with this
     * per-field copy assigned only .gles, so depth_test/blend/clear read zero
     * from static state for the whole session - no depth attachment, no
     * blending, glClearColor(0,0,0,0) in every app. Three CI jobs went red on
     * tests/test_render.c:416. tools/tier_gate.sh part B now fails the build if
     * any field declared here is not assigned in rp_init, because reads are not
     * evidence of a write. */
    struct {
        bool gles, depth_test, blend, srgb;
        float clear[4];
    } live;
    /* ORDER-1: a missing camera is a CALLER BUG, reported once rather than
     * every frame. Without the latch a 60 fps loop buries the one message
     * that explains the blank screen under 3600 identical lines. */
    bool no_cam_logged;
    int frame_blend;          /* rp_frame_blend override for this frame;
                               * -1 == use the descriptor's value */
    /* PERSISTENT MAP STATE for the batch VBO (docs/compute_geometry.txt (a)).
     * `vbo_mapped` is the base pointer of an immutable-storage buffer mapped for
     * the life of the context, or NULL when the VBO is an ordinary DYNAMIC_DRAW
     * buffer. Everything that touches vertex bytes goes through vbo_write(),
     * which does the right thing for both - there is one code path, not two. */
    void  *vbo_mapped;
    int    vbo_mapped_bytes;
    bool   vbo_coherent;
    void  *vbo_fence;
    /* WHICH SORT THE BATCH USES THIS SESSION (ame_rp_desc.sort_mode). Latched
     * at init and never re-read: the sort a frame runs must not depend on when
     * the frame happens to start, or the draw order becomes a timing artifact.
     * Honoured by rp_init after the capability is known - asking for the
     * pipeline without compute is REFUSED there, not downgraded. */
    int sort_mode;
} rp_state;

static rp_state S;

/* glClearColor TAKES LINEAR COMPONENTS: with FRAMEBUFFER_SRGB on and an
 * sRGB attachment the clear ENCODES the value (ARB_framebuffer_sRGB Q20,
 * consistent with Direct3D) - so authored sRGB clears decode here and the
 * spec's encode stores exactly the authored display value. Alpha is
 * coverage and passes through (docs/color.txt). */
static void clear_color_srgb(const float c[4]) {
    if (!S.live.srgb) {
        glClearColor(c[0], c[1], c[2], c[3]);
        return;
    }
    float lin[3];
    srgb_to_lin3(lin, c);
    glClearColor(lin[0], lin[1], lin[2], c[3]);
}

/* ORDER-1: is there a camera a draw could actually use?
 *
 * rp_has_camera() answers "was one installed", which is a different question:
 * rp_set_camera used to accept an AME_CAM_INVALID camera (a descriptor
 * camera_make rejected) and set has_cam = true, so the renderer believed it
 * had a camera whose vp is all zeros and drew every quad to a point. The
 * check here is on the VALUE, so a bad camera cannot become a drawable one by
 * being installed.
 *
 * Returns false and sets AME_ERR_INVALID_ARGUMENT (once - see the latch) when
 * there is nothing to draw with. */
static bool cam_ok_for_draw(const char *who) {
    if (S.has_cam
        && (S.cam.kind == AME_CAM_ORTHO2D || S.cam.kind == AME_CAM_PERSP3D)
        && S.cam.vw > 0 && S.cam.vh > 0 && S.cam.zoom >= 1)
        return true;
    ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                   "%s: no usable camera installed (install one with rp_init's "
                   ".cam or rp_set_camera; app_resize keeps it current)", who);
    if (!S.no_cam_logged) {
        S.no_cam_logged = true;
        ame_log_last_error();
    }
    return false;
}

/* forward: shadow/post target lifecycle (defined with the passes) */
static bool shadow_target_ensure(void);
static void shadow_target_free(void);
static bool scene_target_ensure(int w, int h);
static void scene_target_free(void);

/* the 330-core shader sources can never compile on an ES context
 * (WebGL2 included), so rp_init enables the 300-es branch itself when
 * the LIVE context says "OpenGL ES" - games keep passing whatever they
 * pass, desktop GL is unaffected. */
static bool gl_is_es(void) {
    const char *v = (const char *)glGetString(GL_VERSION);
    return v && strstr(v, "OpenGL ES") != NULL;
}

static const char *vs_head(void) {
    return S.live.gles ? "#version 300 es\nprecision highp float;\n"
                       : "#version 330 core\n";
}

static const char *fs_head(bool mediump) {
    if (!S.live.gles)
        return "#version 330 core\n";
    /* highp: shadow depth compare needs the mantissa (desktop GL
     * ignores precision qualifiers - goldens unaffected) */
    return mediump ? "#version 300 es\nprecision mediump float;\n"
                   : "#version 300 es\nprecision highp float;\n";
}

static GLuint compile(GLenum type, const char *head, const char *src) {
    /* the sRGB pipeline is a COMPILE-TIME contract (docs/color.txt): every
     * program - engine module or app custom - is compiled with AME_SRGB
     * defined when the pipeline is on, and without it when off, so the
     * off path is byte-identical to the pre-sRGB engine. */
    const char *defs = S.live.srgb ? "#define AME_SRGB 1\n" : "";
    const char *parts[3] = { head, defs, src };
    GLuint sh = glCreateShader(type);
    glShaderSource(sh, 3, parts, NULL);
    glCompileShader(sh);
    GLint ok = 0;
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetShaderInfoLog(sh, sizeof log, NULL, log);
        ame_set_errorf(AME_ERR_SHADER_COMPILE, "%s", log);
        LOGD("ame rp: shader compile error: %s", log);
        glDeleteShader(sh);
        return 0;
    }
    return sh;
}

/* build a program from baked module NAMES (custom=false) or app sources
 * (custom=true; #include still resolves engine modules). 0 on failure. */
static GLuint make_program(const char *vs, const char *fs, bool custom,
                           bool fs_mediump) {
    const char *vs_raw = custom ? vs : shader_find(vs);
    const char *fs_raw = custom ? fs : shader_find(fs);
    if (!vs_raw || !fs_raw) {
        ame_set_errorf(AME_ERR_SHADER_SOURCE, "%s / %s", vs, fs);
        LOGD("ame rp: shader source missing (%s / %s)", vs, fs);
        return 0;
    }
    char *vs_src = shader_compose(vs_raw);
    char *fs_src = shader_compose(fs_raw);
    GLuint prog = 0;
    GLuint vsh = 0, fsh = 0;
    if (vs_src && fs_src) {
        vsh = compile(GL_VERTEX_SHADER, vs_head(), vs_src);
        fsh = compile(GL_FRAGMENT_SHADER, fs_head(fs_mediump), fs_src);
    }
    if (vsh && fsh) {
        prog = glCreateProgram();
        glAttachShader(prog, vsh);
        glAttachShader(prog, fsh);
        /* shared vertex layout (render.h CUSTOM contract); names the
         * program lacks are silently ignored by the bind call */
        glBindAttribLocation(prog, 0, "a_pos");
        glBindAttribLocation(prog, 1, "a_nrm");
        glBindAttribLocation(prog, 4, "a_lit");
        glBindAttribLocation(prog, 2, "a_uv");
        glBindAttribLocation(prog, 3, "a_col");
        glLinkProgram(prog);
        GLint ok = 0;
        glGetProgramiv(prog, GL_LINK_STATUS, &ok);
        if (!ok) {
            char log[512];
            glGetProgramInfoLog(prog, sizeof log, NULL, log);
            ame_set_errorf(AME_ERR_SHADER_LINK, "%s", log);
            LOGD("ame rp: link error: %s", log);
            glDeleteProgram(prog);
            prog = 0;
        }
    }
    if (vsh)
        glDeleteShader(vsh); /* attached: freed with the program */
    if (fsh)
        glDeleteShader(fsh);
    free(vs_src);
    free(fs_src);
    return prog;
}

/* --- lifecycle ------------------------------------------------------------- */

static void rp_free_batch(void) {
    free(S.batch.verts);
    free(S.batch.idx);
    free(S.batch.want_idx);
    free(S.batch.q_pass);
    free(S.batch.q_tex);
    free(S.batch.q_layer);
    free(S.batch.q_key);
    free(S.batch.q_order);
    free(S.batch.counts);
    free(S.batch.starts);
    free(S.batch.touched);
    free(S.batch.q_gpu);
    free(S.batch.q_dirty);
    free(S.batch.dirty);
    memset(&S.batch, 0, sizeof S.batch);
}

static void scene_target_free(void) {
    if (S.scene_tex) glDeleteTextures(1, &S.scene_tex);
    if (S.scene_depth_rb) glDeleteRenderbuffers(1, &S.scene_depth_rb);
    if (S.scene_fbo) glDeleteFramebuffers(1, &S.scene_fbo);
    S.scene_fbo = S.scene_tex = S.scene_depth_rb = 0;
    S.scene_w = S.scene_h = 0;
}

static bool scene_target_ensure(int w, int h) {
    if (S.scene_fbo && S.scene_w == w && S.scene_h == h)
        return true;
    GLint prev_fb;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prev_fb);
    scene_target_free();
    glGenFramebuffers(1, &S.scene_fbo);
    glGenTextures(1, &S.scene_tex);
    glBindTexture(GL_TEXTURE_2D, S.scene_tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    /* sRGB pipeline (docs/color.txt): the compose target is SRGB8_ALPHA8,
     * so the blend unit decodes dst/encodes results around every blend -
     * the frame blends in LINEAR light and stores sRGB bytes, and the
     * present pass decodes then re-encodes (identity) at the window. */
    glTexImage2D(GL_TEXTURE_2D, 0,
                 S.live.srgb ? GL_SRGB8_ALPHA8 : GL_RGBA8, w, h, 0, GL_RGBA,
                 GL_UNSIGNED_BYTE, NULL);
    if (S.live.depth_test) {
        glGenRenderbuffers(1, &S.scene_depth_rb);
        glBindRenderbuffer(GL_RENDERBUFFER, S.scene_depth_rb);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, w, h);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, S.scene_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                           GL_TEXTURE_2D, S.scene_tex, 0);
    if (S.live.depth_test)
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                                  GL_RENDERBUFFER, S.scene_depth_rb);
    GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (status != GL_FRAMEBUFFER_COMPLETE) {
        ame_set_errorf(AME_ERR_GL_FRAMEBUFFER,
                       "scene framebuffer is incomplete (0x%x)",
                       (unsigned)status);
        glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)prev_fb);
        scene_target_free();
        return false;
    }
    /* restore the caller's binding (0 = SDL window; a host FBO when
     * embedded) - rp_begin_frame captures it as the compose target */
    glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)prev_fb);
    S.scene_w = w;
    S.scene_h = h;
    return true;
}

/* --- app-owned render targets ---------------------------------------------- */

/* A target is registered AS a texture: same registry, same ids, so a pass can
 * sample it by the id the app already holds. glGenTextures is therefore not
 * called here - the registry slot is the texture name. */

/* THE REGISTRY IS A SET OF SLOTS, NOT A CURSOR. Freeing a texture or a render
 * target returns its slot, and the next create takes the LOWEST free one, so an
 * app that streams assets - load a level's textures, free them, load the next
 * level's - is bounded by how many it holds at once rather than by how many it
 * has ever held. Measured before this: with .max_textures = 8, seven
 * create+free cycles exhausted the registry with AME_ERR_TEXTURE_LIMIT even
 * though not one texture was live, because S.tex_count only ever grew and a
 * freed id was never handed out again; twelve creates that were never freed hit
 * the same wall at the same count, which is the proof that freeing reclaimed
 * nothing.
 *
 * Slot 0 is the engine's 1x1 white texture: it is loaded first, while the
 * registry is empty, and rp_free_texture(0) is ignored, so it is live for the
 * whole session and can never be handed to an app resource.
 *
 * THE TRADE-OFF, stated because it is a behaviour change: an id an app kept
 * after freeing it can now name a LATER resource instead of being refused.
 * Before, a stale id was loud - rp_texture_size() returned false and the push
 * path refused it (see the `tex >= S.tex_count || !S.tex[tex]` test). A caller
 * that caches ids across a free must re-read them. */
static bool registry_slot_live(int i) {
    /* A DEPTH_ONLY target has no colour attachment but does have a texture and
     * a renderbuffer, so all three have to be looked at. */
    return S.tex[i] || S.target_fbo[i] || S.target_depth[i];
}

static int registry_live_count(void) {
    /* Guarded so rp_caps() can be called before rp_init() without reading
     * arrays that were never allocated. */
    if (!S.inited || !S.tex || !S.target_fbo || !S.target_depth)
        return 0;
    int live = 0;
    for (int i = 0; i < S.tex_count && i < S.tex_cap; i++)
        if (registry_slot_live(i))
            live++;
    return live;
}

static int registry_alloc_from(int first) {
    if (registry_live_count() >= S.tex_cap)
        return -1;                     /* genuinely full: every slot is live */
    for (int i = first; i < S.tex_count && i < S.tex_cap; i++)
        if (!registry_slot_live(i))
            return i;                  /* reclaim the lowest free slot */
    if (S.tex_count < S.tex_cap) {     /* otherwise grow, by one */
        int id = S.tex_count > first ? S.tex_count : first;
        if (id >= S.tex_cap)
            return -1;
        if (id + 1 > S.tex_count)
            S.tex_count = id + 1;      /* GROW ONLY - see the note above */
        return id;
    }
    return -1;
}

int rp_render_target(const ame_rp_target_desc *desc) {
    if (!S.inited) {
        ame_set_error(AME_ERR_NOT_INITIALIZED,
                      "call rp_init before creating a render target");
        return -1;
    }
    if (!desc || desc->width <= 0 || desc->height <= 0) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "render target needs positive width and height");
        return -1;
    }
    if (desc->width > RP_TARGET_MAX_PX || desc->height > RP_TARGET_MAX_PX) {
        ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                       "render target %dx%d exceeds the %d px limit on an "
                       "axis (a target is a full-frame render: an absurd size "
                       "is a bug at the callsite, not something to attempt)",
                       desc->width, desc->height, RP_TARGET_MAX_PX);
        return -1;
    }
    /* .kind with .depth as the back-compatible spelling of COLOR_DEPTH */
    int kind = (int)desc->kind;
    if (kind != AME_RP_TARGET_COLOR && kind != AME_RP_TARGET_COLOR_DEPTH
        && kind != AME_RP_TARGET_DEPTH_ONLY) {
        ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                       "render target kind %d is not 0..2", kind);
        return -1;
    }
    if (kind == AME_RP_TARGET_COLOR && desc->depth)
        kind = AME_RP_TARGET_COLOR_DEPTH;

    /* HANDLE 0 IS RESERVED. Registry slot 0 is the engine's 1x1 white
     * texture (rp_init loads it), so an APP resource never occupies 0 and a
     * zeroed pass descriptor can mean "the window" without a sentinel
     * constant. Targets are therefore allocated from 1. S.tex_count IS the
     * texture id, so the target's handle stays equal to its texture id - one
     * namespace, no mapping table. */
    int id = registry_alloc_from(1);
    if (id < 0) {
        ame_set_errorf(AME_ERR_TEXTURE_LIMIT,
                       "no room for a render target: all %d texture registry "
                       "slots hold a live texture or target (rp_caps()->"
                       "live_textures says how many). Free one with "
                       "rp_free_render_target() or rp_free_texture() - a freed "
                       "slot IS reclaimed and the lowest free id is reused - or "
                       "raise .max_textures.",
                       S.tex_cap);
        return -1;
    }
    GLint prev_fb, prev_active, prev_tex, prev_rb;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prev_fb);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &prev_active);
    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex);
    glGetIntegerv(GL_RENDERBUFFER_BINDING, &prev_rb);

    glGenTextures(1, &S.tex[id]);
    glBindTexture(GL_TEXTURE_2D, S.tex[id]);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER,
                    desc->nearest ? GL_NEAREST : GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER,
                    desc->nearest ? GL_NEAREST : GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glGenFramebuffers(1, &S.target_fbo[id]);
    glBindFramebuffer(GL_FRAMEBUFFER, S.target_fbo[id]);
    if (kind == AME_RP_TARGET_DEPTH_ONLY) {
        /* A DEPTH TEXTURE as the attachment, sampled through a plain
         * sampler2D with a manual compare - exactly what the engine shadow
         * does, and for the same reason (shadow samplers poison fragments on
         * llvmpipe even when never sampled). No colour attachment exists, so
         * the draw buffer list is set to NONE; without that the FBO is
         * incomplete on desktop GL. */
        glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT24, desc->width,
                     desc->height, 0, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT,
                     NULL);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                               GL_TEXTURE_2D, S.tex[id], 0);
        GLenum none_buf = GL_NONE;
        glDrawBuffers(1, &none_buf);
        S.tex_comps[id] = 1;   /* depth: one channel, and NOT pushable as a
                                * sprite (the push path refuses comps != 4
                                * targets explicitly) */
    } else {
        glTexImage2D(GL_TEXTURE_2D, 0,
                     S.live.srgb ? GL_SRGB8_ALPHA8 : GL_RGBA8,
                     desc->width, desc->height, 0,
                     GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                               GL_TEXTURE_2D, S.tex[id], 0);
    }
    if (kind == AME_RP_TARGET_COLOR_DEPTH) {
        glGenRenderbuffers(1, &S.target_depth[id]);
        glBindRenderbuffer(GL_RENDERBUFFER, S.target_depth[id]);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24,
                              desc->width, desc->height);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                                  GL_RENDERBUFFER, S.target_depth[id]);
    } else if (kind == AME_RP_TARGET_COLOR) {
        /* a color-only FBO must SAY so: without this the attachment list
         * still names GL_COLOR_ATTACHMENT0, which is fine, but an app that
         * later swaps in a depth renderbuffer would keep drawing with it
         * unattached. One call, and the state is explicit. */
        GLenum col = GL_COLOR_ATTACHMENT0;
        glDrawBuffers(1, &col);
    }
    GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    glBindRenderbuffer(GL_RENDERBUFFER, (GLuint)prev_rb);
    glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)prev_fb);
    glBindTexture(GL_TEXTURE_2D, (GLuint)prev_tex);
    glActiveTexture((GLenum)prev_active);
    if (st != GL_FRAMEBUFFER_COMPLETE) {
        ame_set_errorf(AME_ERR_GL_FRAMEBUFFER,
                       "render target framebuffer is incomplete (0x%x)",
                       (unsigned)st);
        if (S.target_depth[id]) glDeleteRenderbuffers(1, &S.target_depth[id]);
        glDeleteFramebuffers(1, &S.target_fbo[id]);
        glDeleteTextures(1, &S.tex[id]);
        S.target_fbo[id] = S.target_depth[id] = S.tex[id] = 0;
        return -1;
    }
    S.tex_w[id] = desc->width;
    S.tex_h[id] = desc->height;
    if (kind != AME_RP_TARGET_DEPTH_ONLY)
        S.tex_comps[id] = 4;
    S.target_kind[id] = kind;
    if (id + 1 > S.tex_count)
        S.tex_count = id + 1;   /* grow only: a reused low slot must not strand
                                 * the live slots above the mark, because
                                 * `id >= S.tex_count` is the validity test */
    return id;
}

void rp_free_render_target(int target) {
    if (!S.inited || target <= 0 || target >= S.tex_count)
        return;
    /* A pass still naming a freed target must NOT keep a GL name that no
     * longer exists: deleting the FBO and drawing into it again is a
     * driver-defined no-op at best. Reset those passes to the window here, at
     * the one moment the app declared the target dead. */
    bool reset_any = false;
    for (int h = 0; h < S.pass_count; h++) {
        if (S.passes[h].target == target) {
            S.passes[h].target = -1;
            S.passes[h].feedback_target = -1; /* the pairing is gone */
            reset_any = true;
        }
        for (int u = 0; u < RP_PASS_SAMPLERS; u++) {
            if (S.passes[h].sampler[u] == target)
                S.passes[h].sampler[u] = -1;
        }
    }
    if (S.present_target == target) {
        S.present_target = 0;
        S.present_active = false;
    }
    if (reset_any)
        LOGD("ame rp: render target %d freed while a pass still used it - "
             "that pass now draws to the window", target);
    if (S.target_depth[target]) {
        glDeleteRenderbuffers(1, &S.target_depth[target]);
        S.target_depth[target] = 0;
    }
    if (S.target_fbo[target]) {
        glDeleteFramebuffers(1, &S.target_fbo[target]);
        S.target_fbo[target] = 0;
    }
    if (S.tex[target]) {
        glDeleteTextures(1, &S.tex[target]);
        S.tex[target] = 0;
    }
    if (target < S.target_cap)
        S.target_kind[target] = AME_RP_TARGET_COLOR;
    S.tex_w[target] = 0;
    S.tex_h[target] = 0;
    S.tex_comps[target] = 0;
}

int rp_render_target_kind(int target) {
    if (!S.inited || target <= 0 || target >= S.target_cap
        || !S.target_fbo[target])
        return AME_RP_TARGET_KIND_NONE;
    return S.target_kind[target];
}

bool rp_render_target_size(int target, int *w, int *h) {
    if (!S.inited || target <= 0 || target >= S.target_cap
        || !S.target_fbo[target])
        return false;
    if (w) *w = S.tex_w[target];
    if (h) *h = S.tex_h[target];
    return true;
}

/* --- render passes ---------------------------------------------------------- */

/* draw sequence: handles sorted by (order, seq), rebuilt per create */
static void draw_seq_rebuild(void) {
    S.draw_count = 0;
    for (int h = 0; h < S.pass_count; h++) {
        int i = S.draw_count;
        /* stable insertion: h is the newest handle, so it sorts after
         * every existing pass on an order tie */
        while (i > 0
               && S.passes[S.draw_seq[i - 1]].order > S.passes[h].order) {
            S.draw_seq[i] = S.draw_seq[i - 1];
            i--;
        }
        S.draw_seq[i] = h;
        S.draw_count++;
    }
}

static void pass_teardown(int h) {
    rp_pass *P = &S.passes[h];
    if (P->prog)
        glDeleteProgram(P->prog);
    if (S.shadow_pass == h)
        S.shadow_pass = -1;
    if (S.post_pass == h)
        S.post_pass = -1;
    memset(P, 0, sizeof *P);
}

static int pass_create_inner(int kind, int order, int src, const char *vs,
                             const char *fs) {
    if (S.pass_count >= S.pass_cap_now) {
        ame_set_error(AME_ERR_PASS_LIMIT, "maximum render passes reached");
        return -1;
    }
    if ((kind == AME_RP_PASS_SHADOW && S.shadow_pass >= 0)
        || (kind == AME_RP_PASS_POST && S.post_pass >= 0)) {
        ame_set_error(AME_ERR_PASS_LIMIT,
                      "only one shadow pass and one post pass are supported");
        return -1; /* at most one shadow pass, at most one post pass */
    }
    if (kind == AME_RP_PASS_CUSTOM && (!vs || !fs)) {
        ame_set_error(AME_ERR_SHADER_SOURCE,
                      "custom passes require vertex and fragment sources");
        return -1;
    }
    if (kind == AME_RP_PASS_SHADOW
        && (src < 0 || src >= S.pass_count || !S.passes[src].used
            || !pass_has_batch(S.passes[src].kind))) {
        ame_set_error(AME_ERR_PASS_KIND,
                      "shadow pass source must be an existing batch pass");
        return -1;
    }
    if (kind < AME_RP_PASS_TEXTURED || kind > AME_RP_PASS_CUSTOM) {
        ame_set_error(AME_ERR_PASS_KIND, "unknown render pass kind");
        return -1;
    }

    const char *vs_name = NULL, *fs_name = NULL;
    bool custom = false, fs_mediump = false;
    switch (kind) {
    case AME_RP_PASS_TEXTURED:
        vs_name = "textured.vert"; fs_name = "textured.frag"; break;
    case AME_RP_PASS_LIT:
        vs_name = "lit.vert"; fs_name = "lit.frag"; break;
    case AME_RP_PASS_DSDF:
        vs_name = "dsdf.vert"; fs_name = "dsdf.frag"; break;
    case AME_RP_PASS_SHADOW:
        vs_name = "shadow_depth.vert"; fs_name = "shadow_depth.frag"; break;
    case AME_RP_PASS_POST:
        vs_name = "post.vert"; fs_name = "post.frag"; fs_mediump = true; break;
    case AME_RP_PASS_CUSTOM:
        vs_name = vs; fs_name = fs; custom = true; break;
    }

    int h = S.pass_count;
    rp_pass *P = &S.passes[h];
    memset(P, 0, sizeof *P);
    P->prog = make_program(vs_name, fs_name, custom, fs_mediump);
    if (!P->prog)
        return -1;
    P->used = true;
    P->kind = kind;
    P->order = order;
    P->feedback_target = -1;
    P->seq = h;
    P->src = src;
    S.pass_count++;

    P->u_vp = glGetUniformLocation(P->prog, "u_vp");
    P->u_tex = glGetUniformLocation(P->prog, "u_tex");
    P->u_ldir = glGetUniformLocation(P->prog, "u_ldir");
    P->u_lcol = glGetUniformLocation(P->prog, "u_lcol");
    P->u_lamb = glGetUniformLocation(P->prog, "u_lamb");
    P->u_ppos = glGetUniformLocation(P->prog, "u_ppos");
    P->u_pcol = glGetUniformLocation(P->prog, "u_pcol");
    P->u_prange = glGetUniformLocation(P->prog, "u_prange");
    P->u_svp = glGetUniformLocation(P->prog, "u_svp");
    P->u_stex = glGetUniformLocation(P->prog, "u_stex");
    P->u_shadow_amt = glGetUniformLocation(P->prog, "u_shadow_amt");
    P->u_stexel = glGetUniformLocation(P->prog, "u_stexel");
    P->u_dsdf_tsize = glGetUniformLocation(P->prog, "u_dsdf_tsize");
    P->u_dsdf_range = glGetUniformLocation(P->prog, "u_dsdf_range");
    glUseProgram(P->prog);
    glUniform1i(P->u_tex, 0);
    if (kind == AME_RP_PASS_LIT) {
        glUniform1i(P->u_stex, 1);
        glUniform1f(P->u_shadow_amt, 0.0f);
        glUniform1f(P->u_stexel, 1.0f / 2048.0f);
        /* no NaN before the first rp_shadow */
        glUniformMatrix4fv(P->u_svp, 1, GL_FALSE, ame_m4_identity().m);
    }
    if (kind == AME_RP_PASS_SHADOW) {
        S.shadow_pass = h;
        if (!shadow_target_ensure()) {
            S.pass_count--;
            pass_teardown(h);
            return -1;
        }
        /* the depth texture sits bound on unit 1 "for life" */
        GLint prev;
        glGetIntegerv(GL_ACTIVE_TEXTURE, &prev);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, S.shadow_tex);
        glActiveTexture((GLenum)prev);
    }
    if (kind == AME_RP_PASS_POST) {
        S.post_pass = h;
        /* fullscreen triangle: 3 verts cover the NDC quad exactly */
        static const float tri[6] = { -1, -1, 3, -1, -1, 3 };
        glGenVertexArrays(1, &S.post_vao);
        glBindVertexArray(S.post_vao);
        glGenBuffers(1, &S.post_vbo);
        glBindBuffer(GL_ARRAY_BUFFER, S.post_vbo);
        glBufferData(GL_ARRAY_BUFFER, sizeof tri, tri, GL_STATIC_DRAW);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (void *)0);
        glBindVertexArray(0);
        S.u_ptex = glGetUniformLocation(P->prog, "u_tex");
        S.u_ptint = glGetUniformLocation(P->prog, "u_tint");
        S.u_pvig = glGetUniformLocation(P->prog, "u_vig");
        S.u_dst_srgb = glGetUniformLocation(P->prog, "u_dst_srgb");
        S.post_tint[0] = S.post_tint[1] = S.post_tint[2] = 1;
        S.post_vig = 0;
        if (!scene_target_ensure(S.vw, S.vh)) {
            if (S.post_vbo) glDeleteBuffers(1, &S.post_vbo);
            if (S.post_vao) glDeleteVertexArrays(1, &S.post_vao);
            S.post_vbo = S.post_vao = 0;
            S.pass_count--;
            pass_teardown(h);
            return -1;
        }
    }
    draw_seq_rebuild();
    return h;
}

void rp_pass_sampler(int pass, int unit, int tex) {
    if (!S.inited) {
        ame_set_error(AME_ERR_NOT_INITIALIZED,
                      "call rp_init before setting pass samplers");
        return;
    }
    if (pass < 0 || pass >= S.pass_count || !S.passes[pass].used) {
        ame_set_error(AME_ERR_PASS_KIND, "rp_pass_sampler: unknown pass handle");
        return;
    }
    if (unit < 0) {   /* clear every app unit */
        for (int i = 0; i < RP_PASS_SAMPLERS; i++)
            S.passes[pass].sampler[i] = -1;
        return;
    }
    if (unit < RP_SAMPLER_BASE || unit >= RP_SAMPLER_BASE + RP_PASS_SAMPLERS) {
        ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                       "rp_pass_sampler: unit %d is outside the app range "
                       "%d..%d (unit 0 is the batch texture, unit 1 the "
                       "engine shadow)", unit, RP_SAMPLER_BASE,
                       RP_SAMPLER_BASE + RP_PASS_SAMPLERS - 1);
        return;
    }
    if (tex >= 0 && (tex >= S.tex_count || !S.tex[tex])) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "rp_pass_sampler: that handle is not a live texture");
        return;
    }
    S.passes[pass].sampler[unit - RP_SAMPLER_BASE] = tex;
    S.passes[pass].app_samplers = true;
}

void rp_present_target(int target, int mode) {
    if (!S.inited) {
        ame_set_error(AME_ERR_NOT_INITIALIZED,
                      "call rp_init before rp_present_target");
        return;
    }
    int want = target > 0 ? target : 0;
    if (want > 0) {
        if (want >= S.target_cap || !S.target_fbo[want]) {
            ame_set_error(AME_ERR_INVALID_ARGUMENT,
                          "rp_present_target: that handle is not a live "
                          "render target");
            return;
        }
        if (S.target_kind[want] == AME_RP_TARGET_DEPTH_ONLY) {
            ame_set_error(AME_ERR_TEXTURE_FORMAT,
                          "rp_present_target: a DEPTH_ONLY target has no "
                          "colour to present");
            return;
        }
        if (S.tex_w[want] != S.vw || S.tex_h[want] != S.vh) {
            ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                           "rp_present_target: the target is %dx%d but the "
                           "frame is %dx%d - present is a 1:1 blit (resize "
                           "the target, or use a pass with .target instead "
                           "for a scaled composite)", S.tex_w[want],
                           S.tex_h[want], S.vw, S.vh);
            return;
        }
    }
    if (mode < AME_RP_PRESENT_DIRECT || mode > AME_RP_PRESENT_MANUAL) {
        ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                       "rp_present_target: mode %d is not 0..%d", mode,
                       AME_RP_PRESENT_MANUAL);
        return;
    }
    S.present_target = want;
    S.present_mode = (int)mode;
}

int rp_presented_frames(void) {
    if (!S.inited)
        return 0;
    return S.presented_frames;
}

void rp_pass_depthfunc(int pass, int func) {
    if (!S.inited) {
        ame_set_error(AME_ERR_NOT_INITIALIZED,
                      "call rp_init before setting pass depth compare");
        return;
    }
    if (pass < 0 || pass >= S.pass_count || !S.passes[pass].used) {
        ame_set_error(AME_ERR_PASS_KIND,
                      "rp_pass_depthfunc: unknown pass handle");
        return;
    }
    if (func < 0)
        return;   /* -1 == leave unchanged, same rule as rp_pass_state */
    if (func > AME_RP_DEPTHFUNC_ALWAYS) {
        ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                       "rp_pass_depthfunc: %d is not 0..%d", func,
                       AME_RP_DEPTHFUNC_ALWAYS);
        return;
    }
    S.passes[pass].depthfunc = func;
}

int rp_pass_sampler_ref(int pass, int unit) {
    if (!S.inited || pass < 0 || pass >= S.pass_count || !S.passes[pass].used)
        return -1;
    if (unit < RP_SAMPLER_BASE || unit >= RP_SAMPLER_BASE + RP_PASS_SAMPLERS)
        return -1;
    return S.passes[pass].sampler[unit - RP_SAMPLER_BASE];
}

void rp_pass_clear(int pass, int clear, const float *color, float depth) {
    if (!S.inited) {
        ame_set_error(AME_ERR_NOT_INITIALIZED,
                      "call rp_init before setting pass clear");
        return;
    }
    if (pass < 0 || pass >= S.pass_count || !S.passes[pass].used) {
        ame_set_error(AME_ERR_PASS_KIND, "rp_pass_clear: unknown pass handle");
        return;
    }
    if (clear < AME_RP_CLEAR_INHERIT || clear > AME_RP_CLEAR_ALL) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "rp_pass_clear: clear must be 0..4");
        return;
    }
    /* A pass clear is applied on the BIND, and the bind only clears an app
     * render target: rp_begin_frame already cleared the frame's own target,
     * and clearing it again mid-frame would wipe every earlier pass. So on a
     * pass that draws to the window these fields are stored and never read -
     * measured: rp_pass_clear(window, CLEAR_COLOR, blue) returned err 0 and
     * left 0 of 40960 px blue, where the same call on a pass with a .target
     * produced 30400. Pass 0 is the DEFAULT pass, so this is the first
     * mistake an app makes. Refuse it rather than accept it silently.
     * INHERIT with nothing else asked for is a request to change nothing, so
     * it stays accepted and a reset-by-assignment call cannot start failing. */
    if (S.passes[pass].target < 0
        && (clear != AME_RP_CLEAR_INHERIT || color || depth >= 0.0f)) {
        ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                       "rp_pass_clear: pass %d draws to the WINDOW, which "
                       "rp_begin_frame already clears - a pass clear only "
                       "applies to an app render target, so this call would "
                       "store values nothing ever reads. For the window "
                       "use rp_frame_clear() / rp_frame_clear_mode(), or "
                       "ame_rp_desc.clear at init; or give the pass a "
                       ".target (or rp_pass_target) and call this again.",
                       pass);
        return;
    }
    S.passes[pass].clear = clear;
    if (color)
        for (int i = 0; i < 4; i++)
            S.passes[pass].clear_color[i] = color[i];
    if (depth >= 0.0f)
        S.passes[pass].clear_depth = depth;
}

static void apply_blend_mode(int blend) {
    switch (blend) {
    case AME_RP_BLEND_NONE:
        glDisable(GL_BLEND);
        break;
    case AME_RP_BLEND_ALPHA:
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        break;
    case AME_RP_BLEND_ADD:
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE);
        break;
    case AME_RP_BLEND_MULT:
        glEnable(GL_BLEND);
        glBlendFunc(GL_DST_COLOR, GL_ZERO);
        break;
    default:
        break;
    }
}

static void restore_frame_blend_state(void) {
    if (S.frame_blend != -1) {
        if (S.frame_blend == AME_RP_BLEND_INHERIT)
            apply_blend_mode(S.live.blend ? AME_RP_BLEND_ALPHA
                                          : AME_RP_BLEND_NONE);
        else
            apply_blend_mode(S.frame_blend);
    } else {
        apply_blend_mode(S.live.blend ? AME_RP_BLEND_ALPHA
                                      : AME_RP_BLEND_NONE);
    }
}

void rp_pass_target(int pass, int target) {
    if (!S.inited) {
        ame_set_error(AME_ERR_NOT_INITIALIZED,
                      "call rp_init before setting pass targets");
        return;
    }
    if (pass < 0 || pass >= S.pass_count) {
        ame_set_error(AME_ERR_PASS_KIND, "rp_pass_target: unknown pass handle");
        return;
    }
    /* <= 0 is the window (0 is the reserved handle, -1 is what the API used
     * before handle 0 was reserved); either spelling is always valid. */
    if (target > 0 && (target >= S.target_cap || !S.target_fbo[target])) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "rp_pass_target: that handle is not a live render target");
        return;
    }
    S.passes[pass].target = target > 0 ? target : -1;
    S.passes[pass].feedback_target = -1; /* a new pairing reports afresh */
}

int rp_pass_create(const ame_rp_pass_desc *desc) {
    if (!desc) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT, "pass descriptor is NULL");
        return -1;
    }
    if (!S.inited) {
        ame_set_error(AME_ERR_NOT_INITIALIZED, "call rp_init before creating passes");
        return -1;
    }
    /* Validate per-pass enums BEFORE pass_create_inner allocates a pass slot
     * and compiles GL shaders; otherwise invalid state leaks a pass handle
     * and GPU program on failure. */
    if ((int)desc->blend < AME_RP_BLEND_INHERIT || (int)desc->blend > AME_RP_BLEND_MULT
        || (int)desc->depth < AME_RP_DEPTH_INHERIT || (int)desc->depth > AME_RP_DEPTH_READ
        || desc->cull < 0 || desc->cull > 2
        || (int)desc->clear < AME_RP_CLEAR_INHERIT || (int)desc->clear > AME_RP_CLEAR_ALL
        || (int)desc->depthfunc < AME_RP_DEPTHFUNC_INHERIT
        || (int)desc->depthfunc > AME_RP_DEPTHFUNC_ALWAYS) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "rp_pass_create: blend 0..4, depth 0..3, cull 0..2, clear 0..4, depthfunc 0..4");
        return -1;
    }
    if (desc->target > 0
        && (desc->target >= S.target_cap || !S.target_fbo[desc->target])) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "rp_pass_create: that handle is not a live render target");
        return -1;
    }
    /* A pass clear is applied on the BIND, and the bind only clears an app
     * render target: rp_begin_frame already cleared the frame's own target, and
     * clearing it again mid-frame would wipe every earlier pass. So on a pass
     * that draws to the window these fields would be stored and never read -
     * measured at 9cb1ab3 and re-measured at c8f0d53: a window pass with
     * .clear = AME_RP_CLEAR_COLOR and a green .clear_color returned
     * `handle 1 err=0` and left 0 of 40960 px green, where the pixel
     * instrument's control (ame_rp_desc.clear set green at init) gave 40960 of
     * 40960, and the same clear fields on a pass WITH a .target are honoured.
     * rp_pass_clear() has refused this since #43; the descriptor is the same
     * defect through a different door, so it gets the same answer. INHERIT stays
     * accepted: a zeroed descriptor means the window and asks for no clear,
     * which is the correct and by far the most common combination.
     *
     * Kept above pass_create_inner() for the reason the enum validation directly
     * above states: refusing after it leaks the pass slot and the GL program. */
    if (desc->target <= 0 && desc->clear != AME_RP_CLEAR_INHERIT) {
        ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                       "rp_pass_create: this pass draws to the WINDOW, which "
                       "rp_begin_frame already clears - a pass clear only "
                       "applies to an app render target, so .clear = %d would "
                       "be stored and never read. For the window use "
                       "rp_frame_clear() / rp_frame_clear_mode(), or "
                       "ame_rp_desc.clear at init; or give the pass a .target "
                       "and create it again. (.clear = AME_RP_CLEAR_INHERIT, "
                       "the zeroed default, is what a window pass wants.)",
                       (int)desc->clear);
        return -1;
    }
    int h = pass_create_inner(desc->kind, desc->order, desc->src,
                              desc->vs_src, desc->fs_src);
    if (h < 0) return h;
    if (desc->view) {
        S.passes[h].own_view = true;
        memcpy(S.passes[h].view, desc->view, sizeof S.passes[h].view);
    }
    /* target <= 0 == the window, unconditionally. With handle 0 reserved for
     * the window, the zeroed struct is correct and no sentinel is needed. */
    S.passes[h].target = desc->target > 0 ? desc->target : -1;
    /* clears: INHERIT (0) == "this pass clears nothing", which is what every
     * pass did before the field existed. A zeroed descriptor therefore stays
     * byte-identical, and the clear_color/clear_depth values are only read
     * when the mode asks for them. */
    for (int i = 0; i < RP_PASS_SAMPLERS; i++)
        S.passes[h].sampler[i] = -1;
    S.passes[h].depthfunc = (int)desc->depthfunc;
    S.passes[h].clear = AME_RP_CLEAR_INHERIT;
    S.passes[h].clear_depth = 1.0f;
    S.passes[h].feedback_target = -1;
    if (desc->clear != AME_RP_CLEAR_INHERIT) {
        S.passes[h].clear = (int)desc->clear;
        for (int ci = 0; ci < 4; ci++)
            S.passes[h].clear_color[ci] = desc->clear_color[ci];
        /* Zero means "use the documented default", the same ruling the header
         * states for .max_passes/.max_textures/.max_layers - and 1.0 IS the
         * documented default (docs/render.txt: "every .clear_depth other than
         * the default 1.0"), seeded a few lines above. Taking the descriptor's
         * zero verbatim is what made an omitted .clear_depth silently empty the
         * pass: measured at 9cb1ab3 and re-measured at c8f0d53 with a
         * COLOR_DEPTH target, a DEPTH_TEST pass and the default GL_LEQUAL,
         * clear_depth 0.0 drew 0 of 40960 px where 1.0 drew 23660, because the
         * sprite's fragment depth (0.75 here) never satisfies <= 0.0. A caller
         * who genuinely wants 0.0 - reversed-Z, say - has a door that can
         * express it: rp_pass_clear(h, AME_RP_CLEAR_DEPTH, NULL, 0.0f), whose
         * `depth >= 0.0f` test assigns the zero. */
        if (desc->clear_depth > 0.0f)
            S.passes[h].clear_depth = desc->clear_depth;
    }
    S.passes[h].blend = (int)desc->blend;
    S.passes[h].depth = (int)desc->depth;
    S.passes[h].cull = desc->cull;
    return h;
}

/* Change a pass's blend/depth/cull after creation. -1 leaves a field alone,
 * so a caller can change one thing without restating the other two. */
void rp_pass_state(int pass, int blend, int depth, int cull) {
    if (!S.inited) {
        ame_set_error(AME_ERR_NOT_INITIALIZED,
                      "call rp_init before setting pass state");
        return;
    }
    if (pass < 0 || pass >= S.pass_count || !S.passes[pass].used) {
        ame_set_error(AME_ERR_PASS_KIND, "rp_pass_state: unknown pass handle");
        return;
    }
    if (!pass_has_batch(S.passes[pass].kind)) {
        ame_set_error(AME_ERR_PASS_KIND,
                      "rp_pass_state: this pass kind draws no geometry");
        return;
    }
    if (blend != -1 && (blend < AME_RP_BLEND_INHERIT || blend > AME_RP_BLEND_MULT)) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT, "rp_pass_state: bad blend");
        return;
    }
    if (depth != -1 && (depth < AME_RP_DEPTH_INHERIT || depth > AME_RP_DEPTH_READ)) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT, "rp_pass_state: bad depth");
        return;
    }
    if (cull != -1 && (cull < 0 || cull > 2)) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT, "rp_pass_state: bad cull");
        return;
    }
    if (blend != -1)
        S.passes[pass].blend = blend;
    if (depth != -1)
        S.passes[pass].depth = depth;
    if (cull != -1)
        S.passes[pass].cull = cull;
}

void rp_frame_clear(const float rgba[4]) {
    if (!rgba) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT, "rp_frame_clear: NULL colour");
        return;
    }
    for (int i = 0; i < 4; i++)
        S.frame_clear[i] = rgba[i];
    S.frame_clear_dirty = true;
}

void rp_frame_depth_clear(bool on) {
    switch (S.frame_clear_mode) {
    case AME_RP_CLEAR_ALL:
        S.frame_clear_mode = on ? AME_RP_CLEAR_ALL : AME_RP_CLEAR_COLOR;
        break;
    case AME_RP_CLEAR_COLOR:
        S.frame_clear_mode = on ? AME_RP_CLEAR_ALL : AME_RP_CLEAR_COLOR;
        break;
    case AME_RP_CLEAR_DEPTH:
        S.frame_clear_mode = on ? AME_RP_CLEAR_DEPTH : AME_RP_CLEAR_NONE;
        break;
    default:   /* INHERIT/NONE: nothing is cleared, so nothing to add */
        S.frame_clear_mode = on ? AME_RP_CLEAR_DEPTH : AME_RP_CLEAR_NONE;
        break;
    }
}

void rp_frame_clear_mode(int clear) {
    if (clear == AME_RP_CLEAR_INHERIT) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "rp_frame_clear_mode: AME_RP_CLEAR_INHERIT has no outer "
                      "frame state to inherit (use AME_RP_CLEAR_ALL for "
                      "default or AME_RP_CLEAR_NONE to skip clearing)");
        return;
    }
    if (clear != AME_RP_CLEAR_NONE
        && clear != AME_RP_CLEAR_COLOR && clear != AME_RP_CLEAR_DEPTH
        && clear != AME_RP_CLEAR_ALL) {
        ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                       "rp_frame_clear_mode: %d is not an AME_RP_CLEAR_*",
                       clear);
        return;
    }
    S.frame_clear_mode = clear;
}

void rp_frame_depth(bool on) {
    if (!S.inited) {
        ame_set_error(AME_ERR_NOT_INITIALIZED,
                      "call rp_init before setting frame depth");
        return;
    }
    S.live.depth_test = on;
    if (on)
        glEnable(GL_DEPTH_TEST);
    else
        glDisable(GL_DEPTH_TEST);
}

void rp_frame_blend(int blend) {
    if (!S.inited) {
        ame_set_error(AME_ERR_NOT_INITIALIZED,
                      "call rp_init before setting frame blend");
        return;
    }
    if (blend == -1)
        return;
    if (blend < AME_RP_BLEND_INHERIT || blend > AME_RP_BLEND_MULT) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT, "rp_frame_blend: bad blend mode");
        return;
    }
    S.frame_blend = blend;
    /* applied immediately so the caller does not have to think about when:
     * the next pass's draw picks it up, and pass_state_restore restores to it
     * rather than to the descriptor value. */
    restore_frame_blend_state();
}

/* Replace a pass's projection after creation. NULL hands the pass back to the
 * camera. Refused for handles that cannot receive geometry, because a pass
 * whose view nobody reads is a silent no-op - the same reasoning as the
 * rp_set_camera guard. */
void rp_pass_view(int pass, const float *view) {
    if (!S.inited) {
        ame_set_error(AME_ERR_NOT_INITIALIZED,
                      "call rp_init before setting pass view");
        return;
    }
    if (pass < 0 || pass >= S.pass_count || !S.passes[pass].used) {
        ame_set_error(AME_ERR_PASS_KIND, "rp_pass_view: unknown pass handle");
        return;
    }
    if (!pass_has_batch(S.passes[pass].kind)) {
        ame_set_error(AME_ERR_PASS_KIND,
                      "rp_pass_view: this pass kind draws no geometry, so it "
                      "has no projection to set");
        return;
    }
    if (!view) {
        S.passes[pass].own_view = false;
        return;
    }
    S.passes[pass].own_view = true;
    memcpy(S.passes[pass].view, view, sizeof S.passes[pass].view);
}

void rp_pass_begin(const ame_rp_pass_frame *sel) {
    if (!S.inited) {
        ame_set_error(AME_ERR_NOT_INITIALIZED,
                      "call rp_init before beginning a pass");
        return;
    }
    if (!sel || sel->pass < 0 || sel->pass >= S.pass_count) {
        ame_set_error(AME_ERR_PASS_KIND, "invalid render pass selection");
        return;
    }
    if (!S.passes[sel->pass].used
        || !pass_has_batch(S.passes[sel->pass].kind)) {
        ame_set_error(AME_ERR_PASS_KIND, "selected pass cannot receive geometry");
        return;
    }
    S.cur_pass = sel->pass;
}

static bool cam_is_installed(const ame_camera *c) {
    if (!c)
        return false;
    if (c->vw > 0 || c->vh > 0)
        return true;
    for (int i = 0; i < 16; i++)
        if (c->vp.m[i] != 0.0f)
            return true;
    return false;
}

static void rp_shutdown_resources(void);
static void batch_reset_dirty(void);   /* dirty upload tracking, defined below */
static void batch_mark_dirty(int q);
static void compute_release(void);     /* compute SSBOs + program cache teardown */
static void geom_release(void);        /* compute geometry teardown, defined below */
static int load_texture_inner(const uint8_t *pixels, int w, int h, int comps,
                              bool nearest_sampling, bool linear_data);

/* ------------------------------------------------------------------ */
/* compute capability (docs/compute.txt)                               */
/* ------------------------------------------------------------------ */
/* The decisions this encodes, all of them the app's or the driver's:
 *
 *   - Compute is DESKTOP-ONLY for now. The engine's own 3.3 core request is
 *     a MINIMUM - measured, a Mesa driver answers it with a 4.5 context - so
 *     on Linux and Windows the capability is often already present with no
 *     configuration at all. On the platforms whose ceiling is below what
 *     compute needs (WebGL2 is capped at GLES 3.0 by spec; Apple caps at GL
 *     4.1) the capability is simply false. Nothing is emulated.
 *   - It is DETECTED, never assumed, and goes through the same injected
 *     loader as every other entry point. A NULL function pointer is the test,
 *     not a version string: drivers lie about versions, but they cannot lie
 *     about a symbol they do not export.
 *   - A failed load is NOT an error. load_gl() below stays all-or-nothing on
 *     the mandatory table; compute is the one group allowed to be absent, so
 *     that "this driver has no compute" never becomes "the engine will not
 *     start".
 *
 * Entry points are kept OUT of AME_GL_FUNCS on purpose: that table is
 * mandatory-by-construction (AME_GL_LOAD fails the whole init on a NULL), and
 * putting an optional feature in it would make every GLES 3.0 phone and every
 * WebGL2 browser fail to start. */
#ifdef AME_GL_DIRECT
/* GLES3/WebGL2/Apple: compute entry points do not exist in the headers these
 * targets build against, so they cannot be resolved by name here. The
 * capability is reported false unconditionally - which is the truth for the
 * targets in this branch, not a limitation of the design. */
static bool g_compute_ok;
static int  g_compute_major, g_compute_minor;
#define C_SSBO_CAP  0
#define C_MAX_DISPATCH 0
#define C_WORKGROUP_CAP 0
/* direct-bind targets have no immutable storage, so the persistent VBO path is
 * simply unavailable there and rp_init falls back. The globals come from the
 * common scope above; each call site is behind a NULL check. */
#define RP_NO_BUFFER_STORAGE 1

/* RP_MAYBE_UNUSED, and it is load-bearing: on these targets GL entry points are
 * LINKED, so load_gl() returns before reaching the call and nothing references
 * this function - under -Werror that is an unused-function ERROR, which is what
 * the web and android jobs reported (src/render.c:1825). A local build could not
 * see it: the desktop path CALLS it, and tools/gl_targets_check.sh compiles with
 * the flags below, where -Wunused-function was the only guard. */
RP_MAYBE_UNUSED static void load_compute_gl(void) {
    /* Nothing to resolve on these targets: the pointers above stay NULL and
     * every call site is behind compute_ready(), which is false here. */
    g_compute_ok = false;
}
RP_MAYBE_UNUSED static void *compute_proc(const char *name) { (void)name; return NULL; }
#else
/* Desktop: resolve by name through the same getter the mandatory table uses.
 * Declared by hand rather than through the table because they are optional. */
/* the pointers themselves are declared in the common scope above */
static bool g_compute_ok;
static int  g_compute_major, g_compute_minor;
static int  C_SSBO_CAP, C_MAX_DISPATCH;
/* GL_MAX_COMPUTE_WORK_GROUP_INVOCATIONS. Queried, never assumed: the spec floor
 * is 128 and desktop parts commonly allow 1024, so a hard-coded value would be
 * wrong on one side or the other. 0 means "not queried" - see compute_ready. */
static int  C_WORKGROUP_CAP;

static void *compute_proc(const char *name) {
    return g_getproc ? (void *)g_getproc(name) : NULL;
}

/* Ask the DRIVER what it can do, not the version string. Two independent
 * facts have to hold: the entry points are actually exported, and the caps
 * say the workgroup limits are usable. GL_MAX_COMPUTE_WORK_GROUP_COUNT and
 * GL_MAX_COMPUTE_WORK_GROUP_SIZE are GL 4.3 enums (0x91BE, 0x91BF); a driver
 * that rejects them as invalid enums does not have compute, whatever it
 * claims its version is. */
static void load_compute_gl(void) {
    g_compute_ok = false;
    /* AME_NO_COMPUTE=1 forces the capability FALSE, so the CPU fallback can be
     * EXERCISED on a machine that has compute.
     *
     * WHY THIS EXISTS (docs/compute_geometry.txt (d): "a CPU fallback that is
     * the same code path"). Without it, the fallback is only ever tested on
     * devices that never had compute - CI's llvmpipe does have it - so every
     * "the CPU path is the answer there" claim rests on code nobody ran. A
     * one-line override turns that into a job.
     *
     * It disables the capability at the SOURCE, before anything is queried, so
     * every downstream branch (rp_compute_run, sort_mode, the geometry entry
     * points) sees exactly what a GLES3 device sees. It is not a mock: no code
     * is bypassed, only the driver answer is replaced. */
    {
        const char *no = getenv("AME_NO_COMPUTE");
        if (no && no[0] && strcmp(no, "0") != 0) {
            ame_log(AME_LOG_INFO,
                    "compute: forced OFF by AME_NO_COMPUTE=1 - every compute "
                    "call will refuse and the CPU paths are what runs");
            return;   /* g_compute_ok stays false; nothing is resolved */
        }
    }
    g_compute_major = g_compute_minor = 0;
    C_SSBO_CAP = C_MAX_DISPATCH = 0;
    C_WORKGROUP_CAP = 0;
    glDispatchCompute_ = (rp_dispatch_compute_fn)compute_proc("glDispatchCompute");
    glMemoryBarrier_ = (rp_memory_barrier_fn)compute_proc("glMemoryBarrier");
    glBindBufferBase_ = (rp_bind_buffer_base_fn)compute_proc("glBindBufferBase");
    glCopyBufferSubData_ = (rp_copy_buffer_sub_data_fn)
        compute_proc("glCopyBufferSubData");
    glBindImageTexture_ = (rp_bind_image_texture_fn)
        compute_proc("glBindImageTexture");

    glShaderStorageBlockBinding_ = (void (*)(unsigned, unsigned, unsigned))
        compute_proc("glShaderStorageBlockBinding");
    glDispatchComputeIndirect_ = (void (*)(long long))
        compute_proc("glDispatchComputeIndirect");
    glGetIntegeri_v_ = (void (*)(unsigned, unsigned, int *))
        compute_proc("glGetIntegeri_v");
    if (!glDispatchCompute_ || !glMemoryBarrier_ || !glBindBufferBase_
        || !glGetBufferSubData_)
        return;   /* no readback == no tracking == do not advertise compute */
    /* glBindImageTexture is NOT in that list on purpose: it is needed only by
     * kernels that write a texture, and a driver missing it still runs buffer
     * kernels. rp_compute_run refuses out_tex != 0 in that case instead of
     * failing the whole capability. */

    /* GL 4.3 is the first version where compute exists at all; the engine's
     * request is 3.3, and a driver may hand back anything >= that. Read the
     * real numbers rather than the request. */
    GLint major = 0, minor = 0;
    glGetIntegerv(GL_MAJOR_VERSION, &major);
    glGetIntegerv(GL_MINOR_VERSION, &minor);
    g_compute_major = major;
    g_compute_minor = minor;
    if (major < 4 || (major == 4 && minor < 3)) {
        /* Entry points present but version too low: do not trust the
         * pointers alone. This is the GLES/compat-profile case where the
         * symbols exist but dispatch is not legal. */
        return;
    }
    /* GL_SHADER_STORAGE_BUFFER_BINDING per binding point tells us how many
     * SSBOs the context will actually hold - 0 means none, so compute with
     * SSBOs (the only shape this engine needs) is not usable. */
    {
        GLint ssbo = 0;
        /* GL_MAX_SHADER_STORAGE_BUFFER_BINDINGS == 0x90DD is a PLAIN integer
         * query, not an INDEXED one. Asking it through glGetIntegeri_v
         * returns 0 on a driver that has plenty of compute, which marks the
         * capability unavailable on exactly the machines that have it -
         * measured here before the fix: GL 4.5, 65535 work groups, and
         * "compute_available = 0". test_compute_caps is what caught it. */
        glGetIntegerv(0x90DD, &ssbo);
        C_SSBO_CAP = ssbo;
        GLint disp[3] = {0, 0, 0};
        /* GL_MAX_COMPUTE_WORK_GROUP_COUNT == 0x91BE */
        for (int i = 0; i < 3; i++)
            glGetIntegeri_v_(0x91BE, i, &disp[i]);
        C_MAX_DISPATCH = disp[0] < disp[1] ? (disp[0] < disp[2] ? disp[0] : disp[2])
                                           : (disp[1] < disp[2] ? disp[1] : disp[2]);
    }
    if (C_SSBO_CAP <= 0)
        return;
    /* The 2-D dispatch limit. 0x90EB is GL_MAX_COMPUTE_WORK_GROUP_INVOCATIONS;
     * if the query fails, fall back to the GLES 3.1 floor of 128 invocations
     * per workgroup rather than to "unlimited", because an unbounded check is
     * the same as no check. */
    while (glGetError() != GL_NO_ERROR) { }
    GLint wg = 0;
    glGetIntegerv(0x90EB, &wg);
    if (glGetError() != GL_NO_ERROR || wg <= 0)
        wg = 128;
    C_WORKGROUP_CAP = wg;
    g_compute_ok = true;
}
#endif

/* ------------------------------------------------------------------------- */
/* the batch VBO: immutable storage + a persistent mapping when available     */
/* ------------------------------------------------------------------------- */
/*
 * WHY THIS EXISTS (docs/compute_geometry.txt prerequisite (a)). A kernel can
 * write a buffer only if it can bind it, and a buffer whose contents the CPU
 * re-uploads every frame is exactly what made device-written vertices
 * impossible before #121. Persistent storage makes the VBO a stable,
 * GPU-writable resource for the whole session.
 *
 * THE FALLBACK IS THE SAME CODE PATH. Everything that writes vertex bytes calls
 * vbo_write(), which either memcpy's into the mapping and flushes, or calls
 * glBufferSubData on a DYNAMIC_DRAW buffer. No other code knows which mode is
 * live, so the two cannot drift.
 *
 * THE LADDER IS EXPLICIT, and each rung is a real device, not a guess:
 *
 *   1. immutable storage + coherent persistent map   - desktop GL 4.4
 *   2. immutable storage + persistent map + flushes  - no coherent support
 *   3. plain DYNAMIC_DRAW                            - GLES3, WebGL2, GL < 4.4
 *
 * The retry ladder exists because a driver is allowed to reject a flag
 * COMBINATION it cannot honour while supporting the individual features, and
 * "ask once and give up" would silently cost the fast path on such a device.
 * Every rung is verified by asking the driver, not by reading a version string -
 * the same rule compute capability follows.
 */
static void vbo_storage_init(size_t need) {
    S.vbo_mapped = NULL;
    S.vbo_mapped_bytes = 0;
    S.vbo_coherent = false;

#ifdef AME_GL_DIRECT
    ame_log(AME_LOG_INFO,
            "vbo: direct-bind GL target -> mode 0 (glBufferSubData)");
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)need, NULL, GL_DYNAMIC_DRAW);
    return;
#else
    if (!glBufferStorage_ || !glMapBufferRange_
        || !glFenceSync_ || !glClientWaitSync_ || !glDeleteSync_) {
        ame_log(AME_LOG_INFO,
                "vbo: missing glBufferStorage/glMapBufferRange/sync on this "
                "context -> mode 0 (glBufferSubData)");
        glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)need, NULL, GL_DYNAMIC_DRAW);
        return;
    }
    gl_drain_errors("vbo_storage_init");

    /* STORAGE FLAGS AND MAP FLAGS ARE NOT THE SAME SET, and conflating them was
     * a real bug caught by running this: GL_DYNAMIC_STORAGE_BIT is legal only
     * in glBufferStorage, and passing it to glMapBufferRange is
     * GL_INVALID_VALUE (0x0501). Measured: rung 1 created the storage fine and
     * then the map failed on a flag that was never valid there.
     *
     * A second, subtler consequence of the same mistake: storage is IMMUTABLE
     * once glBufferStorage succeeds, so retrying a different flag set on rung 2
     * is GL_INVALID_OPERATION (0x0502) - the ladder only has rungs while
     * storage has not been created. So coherency is chosen by trying the FULL
     * flag set first and, if the MAP is what fails, the buffer is already
     * immutable and the only remaining honest answer is the DYNAMIC_DRAW path. */
    GLbitfield map_coherent = GL_MAP_WRITE_BIT
                                         | GL_MAP_PERSISTENT_BIT
                                         | GL_MAP_COHERENT_BIT;
    GLbitfield storage_flags = map_coherent | GL_DYNAMIC_STORAGE_BIT;

    glBufferStorage_(GL_ARRAY_BUFFER, (long long)need, NULL, storage_flags);
    GLenum e = glGetError();
    if (e != GL_NO_ERROR) {
        if (!glFlushMappedBufferRange_) {
            ame_log(AME_LOG_INFO, "vbo: coherent storage refused 0x%04x and "
                    "glFlushMappedBufferRange missing -> mode 0", (unsigned)e);
            glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)need, NULL,
                         GL_DYNAMIC_DRAW);
            return;
        }
        /* Coherent storage was refused outright - the buffer does NOT exist
         * yet, so a second glBufferStorage with fewer bits is legal here. */
        ame_log(AME_LOG_INFO, "vbo: coherent storage refused 0x%04x, retrying "
                "non-coherent", (unsigned)e);
        storage_flags = GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT
                      | GL_DYNAMIC_STORAGE_BIT;
        glBufferStorage_(GL_ARRAY_BUFFER, (long long)need, NULL, storage_flags);
        e = glGetError();
        if (e != GL_NO_ERROR) {
            ame_log(AME_LOG_INFO, "vbo: bufferStorage refused 0x%04x -> mode 0",
                    (unsigned)e);
            glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)need, NULL,
                         GL_DYNAMIC_DRAW);
            return;
        }
        map_coherent = GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT
                     | GL_MAP_FLUSH_EXPLICIT_BIT;
    }

    /* MAP FLAGS ARE THE SUBSET OF THE STORAGE FLAGS THAT MAY BE REQUESTED AT
     * MAP TIME - never DYNAMIC_STORAGE_BIT. */
    void *p = glMapBufferRange_(GL_ARRAY_BUFFER, 0, (long long)need,
                                map_coherent);
    if (!p) {
        /* storage is immutable now, so there is no rung below this one: the
         * buffer keeps its immutable storage and the CPU writes it with
         * glBufferSubData, which is legal on an immutable buffer. */
        ame_log(AME_LOG_INFO, "vbo: persistent map failed 0x%04x -> mode 0 "
                "(immutable storage, glBufferSubData)",
                (unsigned)glGetError());
        return;
    }
    S.vbo_mapped = p;
    S.vbo_mapped_bytes = (int)need;
    S.vbo_coherent = (map_coherent & GL_MAP_COHERENT_BIT) != 0;
#endif
}

/* Write vertex bytes at `offset`. The ONE place that knows how the VBO is
 * backed. Called with GL_ARRAY_BUFFER already bound to S.vbo. */
static void vbo_write(size_t offset, size_t bytes, const void *src) {
    if (S.vbo_mapped) {
        memcpy((uint8_t *)S.vbo_mapped + offset, src, bytes);
        if (!S.vbo_coherent && glFlushMappedBufferRange_)
            glFlushMappedBufferRange_(GL_ARRAY_BUFFER, (long long)offset,
                                      (long long)bytes);
        return;
    }
    glBufferSubData(GL_ARRAY_BUFFER, (GLintptr)offset, (GLsizeiptr)bytes, src);
}

ame_error_code rp_init(const ame_rp_desc *desc) {
    /* the descriptor is const, and the environment override above can raise the
     * requested sort; everything below reads mode_req, never desc->sort_mode */
    int mode_req = desc ? desc->sort_mode : RP_SORT_CPU;
    ame_clear_error();
    if (S.inited)
        rp_shutdown();
    /* EVERY descriptor check happens here, before load_gl() and before the
     * default pass is created. A malformed descriptor must cost nothing:
     * load_gl() latches g_loader_consumed, pass 0 compiles shaders, and the
     * batch allocates - all of which a late rejection would leave behind for
     * the next rp_init in the same process (a test binary, a recovery path). */
    if (!desc) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT, "render descriptor is NULL");
        return AME_ERR_INVALID_ARGUMENT;
    }
    if (desc->width <= 0 || desc->height <= 0) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "render viewport must have positive dimensions");
        return AME_ERR_INVALID_ARGUMENT;
    }
    /* max_quads is REQUIRED and must be positive: the batch allocates
     * quad_cap entries and push refuses at quad_count >= quad_cap, so 0 is a
     * renderer that silently drops every quad with AME_ERR_BATCH_FULL -
     * "capacity exceeded" about a capacity the caller never chose. There is no
     * default here to fall back on: the old rp_desc_begin() seeded
     * RP_MAX_QUADS_DEFAULT (16384) inside the descriptor, which meant a
     * zeroed struct quietly got a working batch. That seed is gone, so an
     * omitted .max_quads is now an ERROR - loud, and caught at startup. */
    if (desc->max_quads <= 0) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "render max_quads must be positive (e.g. 16384)");
        return AME_ERR_INVALID_ARGUMENT;
    }
    /* .cam is OPTIONAL: an all-zero camera means "no camera yet" (the app
     * installs one with rp_set_camera, see app.h's resize rule). Anything
     * else must be a camera camera_make produced. */
    if (desc->cam.kind != AME_CAM_UNSET
        && desc->cam.kind != AME_CAM_ORTHO2D
        && desc->cam.kind != AME_CAM_PERSP3D) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "render camera was rejected by camera_make");
        return AME_ERR_INVALID_ARGUMENT;
    }
    {
        const ame_camera *c = &desc->cam;
        if ((c->kind == AME_CAM_ORTHO2D || c->kind == AME_CAM_PERSP3D)
            && (c->vw <= 0 || c->vh <= 0 || c->zoom < 1)) {
            ame_set_error(AME_ERR_INVALID_ARGUMENT,
                          "render camera has no usable viewport/zoom");
            return AME_ERR_INVALID_ARGUMENT;
        }
    }

    /* .sort_mode: any value other than the two stated constants is a caller
     * mistake, and guessing which one it meant would be the guess that decides
     * the draw order. Refused before any GL work, like every other descriptor
     * field. */
    if (desc->sort_mode != RP_SORT_CPU && desc->sort_mode != RP_SORT_PIPELINE) {
        ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                       "rp_init: sort_mode %d is neither RP_SORT_CPU (%d) nor "
                       "RP_SORT_PIPELINE (%d)", desc->sort_mode,
                       RP_SORT_CPU, RP_SORT_PIPELINE);
        return AME_ERR_INVALID_ARGUMENT;
    }

    /* AME_SORT_PIPELINE=1 OVERRIDES the descriptor for the whole engine.
     *
     * WHY AN ENGINE-LEVEL SWITCH, when ame_rp_desc.sort_mode already exists: the
     * descriptor is per-app, so proving the pipeline draws the same pixels as
     * the CPU sort required editing EVERY capture app to read an environment
     * variable - and only line_draw ever got that patch, so tests/test_sort_scan
     * covered one app's scene and the other four captures proved nothing about
     * the switch (docs/compute_geometry.txt (c)).
     *
     * Here it costs one read and applies to any app, existing or future, with no
     * per-app hook to forget. It can only ever ask for MORE than the app asked
     * for - it raises CPU to PIPELINE and never lowers a pipeline request - so it
     * cannot weaken an app's own guarantee. And like every other cap, the
     * pipeline is still REFUSED below if compute is missing: the override names
     * a demand, not a wish.
     *
     * AME_NO_COMPUTE=1 therefore wins over this, by construction, because the
     * refusal happens after the capability is known. */
    {
        const char *pipe = getenv("AME_SORT_PIPELINE");
        if (pipe && pipe[0] && strcmp(pipe, "0") != 0
            && desc->sort_mode == RP_SORT_CPU) {
            ame_log(AME_LOG_INFO,
                    "rp_init: AME_SORT_PIPELINE=1 raised sort_mode from the CPU "
                    "counting sort to the pipeline FOR THIS SESSION");
            mode_req = RP_SORT_PIPELINE;
        }
    }

    /* --- the app's caps: validated into locals before touching S -------- */
    int pass_cap  = desc->max_passes   > 0 ? desc->max_passes   : RP_PASS_MAX_DEFAULT;
    int tex_cap   = desc->max_textures > 0 ? desc->max_textures : RP_TEX_MAX;
    int layer_cap = desc->max_layers   > 0 ? desc->max_layers   : RP_LAYERS;
    if (pass_cap > AME_RP_PASS_MAX_HARD) {
        ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                       "rp_init: max_passes %d exceeds the hard limit %d "
                       "(pass handles are stored in one byte of the draw "
                       "sequence)", pass_cap, AME_RP_PASS_MAX_HARD);
        return ame_last_error_code();
    }
    if (layer_cap > RP_LAYERS) {
        ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                       "rp_init: max_layers %d exceeds %d - a layer is packed "
                       "into ONE BYTE of the sort key, and a silently merged "
                       "layer means sprites in the wrong order with no error "
                       "anywhere. Raising this needs a wider key.",
                       layer_cap, RP_LAYERS);
        return ame_last_error_code();
    }
    if (tex_cap > 65535) {   /* q_tex is uint16_t */
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "rp_init: max_textures must fit in 16 bits");
        return ame_last_error_code();
    }
    /* The sort workspace is passes x pages x layers uint32 buckets, and each
     * bucket is counted for EVERY quad - so the caps multiply. Refuse the
     * product before allocating instead of letting a plausible-looking
     * max_layers turn a 640 KB workspace into 12 GB and an OOM at startup. */
    {
        long long buckets = (long long)pass_cap * tex_cap * layer_cap;
        if (buckets > RP_BUCKET_CAP) {
            ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                           "rp_init: max_passes %d x max_textures %d x "
                           "max_layers %d = %lld sort buckets exceeds the "
                           "budget of %lld (the workspace is 4 bytes per "
                           "bucket, and it is reset per frame)", pass_cap,
                           tex_cap, layer_cap, buckets,
                           (long long)RP_BUCKET_CAP);
            return ame_last_error_code();
        }
    }

    if (!load_gl()) {
        if (ame_last_error_code() == AME_ERR_OK)
            ame_set_error(AME_ERR_GL_LOADER, "GL entry points are unavailable");
        return ame_last_error_code();
    }
    g_loader_consumed = true; /* the loader has done its job: late calls are
                               * no longer meaningful until a shutdown */

    /* .sort_mode == RP_SORT_PIPELINE is a DEMAND, not a preference. If compute
     * is absent the pipeline cannot run, and falling back to the CPU would leave
     * the app believing it was exercising the GPU path while drawing through C -
     * exactly the kind of claim this project refuses to make. So: refuse, name
     * the reason, and let the app choose RP_SORT_CPU.
     *
     * The WORKSPACE is prepared further down, once S.inited is set: the compute
     * buffer calls go through compute_ready(), which is false until then, and
     * preparing here silently produced no buffers at all (measured - every
     * frame then failed with "handle is not a live storage buffer" and the
     * frame drew black). */
    if (mode_req == RP_SORT_PIPELINE && !g_compute_ok) {
        ame_set_error(AME_ERR_UNSUPPORTED,
                      "rp_init: sort_mode RP_SORT_PIPELINE needs compute, which "
                      "this context does not have - run with RP_SORT_CPU, or "
                      "fail the app, but do not silently draw the wrong thing");
        return AME_ERR_UNSUPPORTED;
    }

    S.pass_cap  = pass_cap;
    S.tex_cap   = tex_cap;
    S.layer_cap = layer_cap;

    /* ORDER-1 defect found by CI on this very change: dropping `S.desc = *desc`
     * also dropped these three, because that one statement was doing double
     * duty as BOTH "copy the four live fields" and "copy everything else".
     * depth_test/blend silently became false and the Stage-2 lighting case went
     * flat (7307718 vs 7307718). A 20-byte live set must be filled field by
     * field, visibly, or the omission is exactly as invisible as the S3 one. */
    S.live.gles = desc->gles || gl_is_es();
    S.live.depth_test = desc->depth_test;
    S.live.blend = desc->blend;
    S.live.srgb = desc->srgb;
    for (int i = 0; i < 4; i++) S.live.clear[i] = desc->clear[i];
    if (S.live.srgb && !S.live.gles)
        glEnable(GL_FRAMEBUFFER_SRGB); /* sRGB attachments convert; the
                                        * window (non-sRGB) is unaffected */
    if (S.live.srgb) {
        S.pr_prog = make_program("post.vert", "post.frag", false, false);
        if (!S.pr_prog) {
            /* #248 item 3: the FRAMEBUFFER_SRGB enable above must not leak
             * out of a failed init - shutdown owns the undo (and every
             * partially-built resource already allocated). */
            rp_shutdown_resources();
            return AME_ERR_SHADER_COMPILE;
        }
        S.pr_u_ptex = glGetUniformLocation(S.pr_prog, "u_tex");
        S.pr_u_ptint = glGetUniformLocation(S.pr_prog, "u_tint");
        S.pr_u_pvig = glGetUniformLocation(S.pr_prog, "u_vig");
        S.pr_u_dst_srgb = glGetUniformLocation(S.pr_prog, "u_dst_srgb");
        static const float tri[6] = { -1, -1, 3, -1, -1, 3 };
        glGenVertexArrays(1, &S.pr_vao);
        glBindVertexArray(S.pr_vao);
        glGenBuffers(1, &S.pr_vbo);
        glBindBuffer(GL_ARRAY_BUFFER, S.pr_vbo);
        glBufferData(GL_ARRAY_BUFFER, sizeof tri, tri, GL_STATIC_DRAW);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (void *)0);
        glBindVertexArray(0);
    }
    for (int i = 0; i < 4; i++) S.frame_clear[i] = desc->clear[i];
    for (int i = 0; i < 4; i++) S.desc_clear[i] = desc->clear[i];
    S.frame_clear_dirty = false;
    /* rp_begin_frame has always cleared colour AND depth; that is the
     * starting point, and rp_frame_clear_mode moves it from there. */
    S.frame_clear_mode = AME_RP_CLEAR_ALL;
    S.cam = desc->cam;
    /* rp_init already refused AME_CAM_INVALID above, so this only has to
     * distinguish "a camera was supplied" (kind set, vw/vh > 0) from "no
     * camera yet" (all-zero). The vp-bytes scan in cam_is_installed is kept
     * for cameras handed in from other code paths; it is no longer the only
     * thing standing between a broken camera and the frame. */
    S.has_cam = cam_is_installed(&desc->cam);
    S.no_cam_logged = false;   /* a fresh init re-arms the ORDER-1 diagnostic */
    S.frame_blend = -1;        /* no override: the descriptor's blend rules */
    S.vw = desc->width;
    S.vh = desc->height;

    /* lighting defaults: the unlit look, identity normal */
    S.stamp_nrm[0] = 0; S.stamp_nrm[1] = 0; S.stamp_nrm[2] = 1;
    S.stamp_lit = 0;
    memset(S.l_dir, 0, sizeof S.l_dir);
    memset(S.l_col, 0, sizeof S.l_col);
    memset(S.l_amb, 0, sizeof S.l_amb);
    memset(S.p_pos, 0, sizeof S.p_pos);
    memset(S.p_col, 0, sizeof S.p_col);
    S.p_range = 0;
    S.dsdf_range = 8.0f; /* sane defaults until an atlas binds */
    S.dsdf_tsize[0] = 1.0f; S.dsdf_tsize[1] = 1.0f;
    S.cur_pass = 0;
    S.shadow_pass = -1;
    S.post_pass = -1;

    S.pages = S.tex_cap;
    S.pass_cap_now = S.pass_cap;
    S.passes = calloc((size_t)S.pass_cap, sizeof *S.passes);
    S.draw_seq = calloc((size_t)S.pass_cap, sizeof *S.draw_seq);
    S.target_fbo = calloc((size_t)S.tex_cap, sizeof *S.target_fbo);
    S.target_depth = calloc((size_t)S.tex_cap, sizeof *S.target_depth);
    S.target_kind = calloc((size_t)S.tex_cap, sizeof *S.target_kind);
    S.target_cap = S.tex_cap;
    S.frame_fbo_pass = -1;
    S.tex = calloc((size_t)S.tex_cap, sizeof *S.tex);
    S.tex_w = calloc((size_t)S.tex_cap, sizeof *S.tex_w);
    S.tex_h = calloc((size_t)S.tex_cap, sizeof *S.tex_h);
    S.tex_comps = calloc((size_t)S.tex_cap, sizeof *S.tex_comps);
    if (!S.passes || !S.draw_seq || !S.tex || !S.tex_w || !S.tex_h
        || !S.tex_comps || !S.target_fbo || !S.target_depth
        || !S.target_kind) {
        rp_shutdown_resources();
        ame_set_error(AME_ERR_OUT_OF_MEMORY,
                      "rp_init: could not allocate the pass/texture tables");
        return AME_ERR_OUT_OF_MEMORY;
    }

    /* pass 0: the default branchless textured pass (the UI pass) */
    if (pass_create_inner(AME_RP_PASS_TEXTURED, AME_RP_ORDER_DEFAULT, 0,
                          NULL, NULL) != 0) {
        ame_error_code err = ame_last_error_code();
        rp_shutdown_resources();
        if (err == AME_ERR_OK) {
            err = AME_ERR_SHADER_COMPILE;
            ame_set_error(err, "default textured pass failed");
        }
        return err;
    }

    /* batch buffers: allocated ONCE (setup), rewritten in place (hot) */
    S.batch.quad_cap = desc->max_quads;
    S.batch.verts = malloc(sizeof(rp_vertex) * (size_t)S.batch.quad_cap * 4);
    S.batch.idx = malloc(sizeof(uint32_t) * (size_t)S.batch.quad_cap * 6);
    S.batch.want_idx = malloc(sizeof(uint32_t) * (size_t)S.batch.quad_cap * 6);
    S.batch.q_pass = malloc(sizeof(uint8_t) * (size_t)S.batch.quad_cap);
    S.batch.q_tex = malloc(sizeof(uint16_t) * (size_t)S.batch.quad_cap);
    S.batch.q_layer = malloc(sizeof(uint8_t) * (size_t)S.batch.quad_cap);
    S.batch.q_key = malloc(sizeof(uint32_t) * (size_t)S.batch.quad_cap);
    S.batch.q_order = malloc(sizeof(uint32_t) * (size_t)S.batch.quad_cap);
    S.batch.bucket_count = S.pass_cap * S.pages * S.layer_cap + 1;
    /* Keep what the app asked for. Honoured below, once the GL loader has run
     * and the capability is known - it cannot be checked here. */
    S.sort_mode = mode_req;
    S.batch.counts = malloc(sizeof(uint32_t) * (size_t)S.batch.bucket_count);
    S.batch.starts = malloc(sizeof(uint32_t) * (size_t)S.batch.bucket_count);
    S.batch.touched = malloc(sizeof(uint32_t) * (size_t)S.batch.bucket_count);
    S.batch.q_gpu = calloc((size_t)S.batch.quad_cap, sizeof(uint8_t));
    S.batch.q_dirty = calloc((size_t)S.batch.quad_cap, sizeof(uint8_t));
    S.batch.dirty_cap = S.batch.quad_cap;
    S.batch.dirty = malloc(sizeof(uint32_t) * (size_t)S.batch.dirty_cap);
    if (!S.batch.verts || !S.batch.idx || !S.batch.want_idx || !S.batch.q_pass
        || !S.batch.q_tex || !S.batch.q_layer || !S.batch.q_key
        || !S.batch.q_order || !S.batch.counts || !S.batch.starts
        || !S.batch.touched || !S.batch.q_gpu || !S.batch.q_dirty
        || !S.batch.dirty) {
        rp_shutdown_resources();
        ame_set_error(AME_ERR_OUT_OF_MEMORY, "render batch allocation failed");
        return AME_ERR_OUT_OF_MEMORY;
    }
    memset(S.batch.counts, 0, sizeof(uint32_t) * (size_t)S.batch.bucket_count);
    for (int i = 0; i < S.batch.quad_cap * 6; i += 6) {
        uint32_t q = (uint32_t)i / 6;
        S.batch.idx[i + 0] = q * 4 + 0;
        S.batch.idx[i + 1] = q * 4 + 1;
        S.batch.idx[i + 2] = q * 4 + 2;
        S.batch.idx[i + 3] = q * 4 + 0;
        S.batch.idx[i + 4] = q * 4 + 2;
        S.batch.idx[i + 5] = q * 4 + 3;
    }

    glGenVertexArrays(1, &S.vao);
    glBindVertexArray(S.vao);
    glGenBuffers(1, &S.vbo);
    glBindBuffer(GL_ARRAY_BUFFER, S.vbo);
    /* IMMUTABLE STORAGE, MAPPED ONCE, WHEN THE CONTEXT CAN DO IT
     * (docs/compute_geometry.txt (a)). See vbo_storage_init(). */
    vbo_storage_init(sizeof(rp_vertex) * (size_t)S.batch.quad_cap * 4u);
    glGenBuffers(1, &S.ibo);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, S.ibo);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER,
                 sizeof(uint32_t) * (size_t)S.batch.quad_cap * 6, S.batch.idx,
                 GL_STATIC_DRAW);

    size_t stride = sizeof(rp_vertex);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, (GLsizei)stride,
                          (void *)offsetof(rp_vertex, pos));
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, (GLsizei)stride,
                          (void *)offsetof(rp_vertex, nrm));
    glEnableVertexAttribArray(2);
    glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, (GLsizei)stride,
                          (void *)offsetof(rp_vertex, uv));
    glEnableVertexAttribArray(4);
    glVertexAttribPointer(4, 1, GL_FLOAT, GL_FALSE, (GLsizei)stride,
                          (void *)offsetof(rp_vertex, lit));
    glEnableVertexAttribArray(3);
    glVertexAttribPointer(3, 4, GL_UNSIGNED_BYTE, GL_TRUE, (GLsizei)stride,
                          (void *)offsetof(rp_vertex, col));

    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    if (S.live.depth_test) {
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(GL_LEQUAL);
    } else {
        glDisable(GL_DEPTH_TEST);
    }
    if (S.live.blend) {
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    } else {
        glDisable(GL_BLEND);
    }

    /* white 1x1 texture = id 0 (always) */
    uint8_t white[4] = { 255, 255, 255, 255 };
    if (load_texture_inner(white, 1, 1, 4, true, true) < 0) {
        ame_error_code err = ame_last_error_code();
        rp_shutdown_resources();
        return err;
    }

    /* unit 1 always holds a COMPLETE texture (an unsatisfied sampler is
     * undefined on llvmpipe, even unsampled): a 1x1 dummy until a
     * shadow pass binds the real depth texture "for life" */
    {
        uint8_t one = 0;
        GLint prev;
        glGetIntegerv(GL_ACTIVE_TEXTURE, &prev);
        glGenTextures(1, &S.unit1_dummy);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, S.unit1_dummy);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, 1, 1, 0, GL_RED,
                     GL_UNSIGNED_BYTE, &one);
        glActiveTexture((GLenum)prev);
    }

    S.inited = true;

    /* Now that S.inited is set, compute_ready() is true and the sort workspace
     * can actually allocate. A failure here is a REFUSAL, not a downgrade: the
     * app asked for the pipeline and the pipeline is not available at this
     * size, so it is told, with the cap named by rp_sort_batch_prepare. */
    if (mode_req == RP_SORT_PIPELINE) {
        ame_error_code pr = rp_sort_batch_prepare(S.batch.quad_cap,
                                                  S.batch.bucket_count);
        if (pr != AME_ERR_OK) {
            rp_shutdown_resources();
            return pr;
        }
        /* The prepare's own report is the truth about what is live. If it did
         * not get GPU buffers (a partial allocation), the mode would be a CPU
         * sort wearing a GPU label - refuse rather than mislead. */
        if (!rp_sort_batch_caps().count_on_gpu) {
            rp_sort_batch_release();
            rp_shutdown_resources();
            ame_set_error(AME_ERR_PLATFORM,
                          "rp_init: sort workspace could not allocate its GPU "
                          "buffers, so RP_SORT_PIPELINE would silently run on "
                          "the CPU; use RP_SORT_CPU to accept that");
            return AME_ERR_PLATFORM;
        }
    }

    rp_viewport(S.vw, S.vh);
    S.draws = S.quads = 0;
    return AME_ERR_OK;
}

static void compute_release(void);       /* defined with compute pool below */

static void rp_shutdown_resources(void) {
    /* #248 item 3: rp_init enabled GL_FRAMEBUFFER_SRGB when
     * S.live.srgb && !S.live.gles; the undo lives here so both a normal
     * shutdown and a failed init unwind it. The condition MIRRORS the
     * enable exactly - a shutdown without a matching init frees NULL and
     * must not call into GL at all. */
    if (S.live.srgb && !S.live.gles)
        glDisable(GL_FRAMEBUFFER_SRGB);
    for (int i = 0; i < S.target_cap; i++) {
        if (S.target_depth && S.target_depth[i])
            glDeleteRenderbuffers(1, &S.target_depth[i]);
        if (S.target_fbo && S.target_fbo[i])
            glDeleteFramebuffers(1, &S.target_fbo[i]);
    }
    for (int i = 0; i < S.tex_count; i++)
        if (S.tex && S.tex[i])
            glDeleteTextures(1, &S.tex[i]);
    if (S.unit1_dummy)
        glDeleteTextures(1, &S.unit1_dummy);
#ifndef AME_GL_DIRECT
    if (S.vbo_fence && glDeleteSync_) {
        glDeleteSync_((GLsync)S.vbo_fence);
        S.vbo_fence = NULL;
    }
#endif
    if (S.vbo) glDeleteBuffers(1, &S.vbo);
    if (S.ibo) glDeleteBuffers(1, &S.ibo);
    if (S.vao) glDeleteVertexArrays(1, &S.vao);
    for (int h = 0; h < S.pass_count; h++)
        if (S.passes && S.passes[h].prog)
            glDeleteProgram(S.passes[h].prog);
    scene_target_free();
    shadow_target_free();
    if (S.pr_vbo) glDeleteBuffers(1, &S.pr_vbo);
    if (S.pr_vao) glDeleteVertexArrays(1, &S.pr_vao);
    if (S.pr_prog) glDeleteProgram(S.pr_prog);
    S.pr_prog = S.pr_vao = S.pr_vbo = 0;
    if (S.post_vbo) glDeleteBuffers(1, &S.post_vbo);
    if (S.post_vao) glDeleteVertexArrays(1, &S.post_vao);
    rp_free_batch();
    geom_release();   /* compute geometry: kernel programs, input buffer */
    rp_sort_batch_release();  /* from #188: the sort pool's buffers */
    compute_release(); /* compute SSBOs and cached kernel programs */
    /* the app-sized tables (rp_init allocates, rp_shutdown releases; a
     * rp_shutdown without a matching init frees NULL, which is fine) */
    free(S.passes);       S.passes = NULL;
    free(S.draw_seq);     S.draw_seq = NULL;
    free(S.tex);          S.tex = NULL;
    free(S.target_fbo);   S.target_fbo = NULL;
    free(S.target_depth); S.target_depth = NULL;
    free(S.target_kind);  S.target_kind = NULL;
    S.target_cap = 0;
    free(S.tex_w);        S.tex_w = NULL;
    free(S.tex_h);        S.tex_h = NULL;
    free(S.tex_comps);    S.tex_comps = NULL;
    memset(&S, 0, sizeof S);
    g_loader_consumed = false; /* a new loader may be installed for the next
                                * init: this is the supported restart path */
}

void rp_shutdown(void) {
    if (!S.inited)
        return;
    rp_shutdown_resources();
}

void rp_viewport(int w, int h) {
    if (!S.inited)
        return;
    if (w > 0 && h > 0) {
        S.vw = w;
        S.vh = h;
        glViewport(0, 0, w, h);
    }
}

/* stored only: rp_end_frame arms u_vp on every pass it draws.
 *
 * A camera that camera_make REJECTED carries kind == AME_CAM_INVALID and a
 * zeroed vp. Installing it would make rp_has_camera() true over a camera that
 * cannot project anything, which is the worst of both answers. Refuse it and
 * say so; the previous camera (if any) stays installed. */
void rp_set_camera(const ame_camera *cam) {
    if (!S.inited) {
        ame_set_error(AME_ERR_NOT_INITIALIZED,
                      "call rp_init before setting a camera");
        return;
    }
    if (!cam) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT, "rp_set_camera: camera is NULL");
        return;
    }
    if (cam->kind == AME_CAM_INVALID) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "rp_set_camera: refusing a camera camera_make rejected "
                      "(kind == AME_CAM_INVALID); the installed camera is kept");
        return;
    }
    if (cam->kind != AME_CAM_ORTHO2D && cam->kind != AME_CAM_PERSP3D) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "rp_set_camera: camera kind must be ORTHO2D or PERSP3D");
        return;
    }
    S.cam = *cam;
    S.has_cam = true;
    S.no_cam_logged = false;   /* a good install re-arms the diagnostic */
}

bool rp_has_camera(void) {
    return S.inited && S.has_cam;
}

/* What the batch VBO is actually backed by, so a test can assert the fast path
 * engaged instead of assuming it did. 0 = plain glBufferSubData,
 * 1 = persistent mapping (coherent), 2 = persistent mapping (explicit flush). */
int rp_vbo_storage_mode(void) {
    if (!S.vbo_mapped) return 0;
    return S.vbo_coherent ? 1 : 2;
}

const char *rp_gl_renderer(void) {
    if (!S.inited)
        return NULL;
    return (const char *)glGetString(GL_RENDERER);
}

/* --- textures --------------------------------------------------------------- */

/* coverage (A8) uploads expand to white+alpha RGBA on the CPU: WebGL2
 * has no texture swizzle, so R8 + swizzle can't be the portable path.
 * The expanded bytes sample exactly like (255,255,255,a) everywhere. */
static uint8_t *expand_a8_to_rgba(const uint8_t *a8, int w, int h) {
    size_t n = (size_t)w * (size_t)h;
    uint8_t *out = malloc(n * 4);
    if (!out)
        return NULL;
    for (size_t i = 0; i < n; i++) {
        out[i * 4] = 255;
        out[i * 4 + 1] = 255;
        out[i * 4 + 2] = 255;
        out[i * 4 + 3] = a8[i];
    }
    return out;
}

static int load_texture_inner(const uint8_t *pixels, int w, int h, int comps,
                              bool nearest_sampling, bool linear_data) {
    if (!pixels || w <= 0 || h <= 0) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "texture pixels and dimensions are required");
        return -1;
    }
    if (comps != 1 && comps != 3 && comps != 4) {
        ame_set_errorf(AME_ERR_TEXTURE_FORMAT,
                       "texture has unsupported component count %d", comps);
        return -1;
    }
    if (registry_live_count() >= S.tex_cap) {
        ame_set_errorf(AME_ERR_TEXTURE_LIMIT,
                       "maximum texture registry size reached: all %d slots "
                       "hold a live texture or render target (rp_caps()->"
                       "live_textures says how many). Free one with "
                       "rp_free_texture() - a freed slot IS reclaimed and the "
                       "lowest free id is reused, so an id kept across a free "
                       "can name a later resource - or raise .max_textures.",
                       S.tex_cap);
        return -1;
    }
    /* comps == 1 (coverage) expands to RGBA below; nothing passes 2 */
    GLenum fmt = comps == 4 ? GL_RGBA : comps == 3 ? GL_RGB : GL_RGBA;
    uint8_t *exp = NULL;
    const uint8_t *up = pixels;
    if (comps == 1) {
        exp = expand_a8_to_rgba(pixels, w, h);
        if (!exp) {
            ame_set_error(AME_ERR_OUT_OF_MEMORY, "coverage texture expansion failed");
            return -1;
        }
        up = exp;
    }
    /* From 0: that is how the engine's white texture gets id 0 when it is
     * loaded into an empty registry, and slot 0 is live for the whole session
     * afterwards, so no app texture can ever be handed it. */
    int id = registry_alloc_from(0);
    if (id < 0) {
        ame_set_error(AME_ERR_TEXTURE_LIMIT, "maximum texture registry size reached");
        free(exp);
        return -1;
    }
    glGenTextures(1, &S.tex[id]);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, S.tex[id]);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER,
                    nearest_sampling ? GL_NEAREST : GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER,
                    nearest_sampling ? GL_NEAREST : GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    /* THE 3rd ARGUMENT IS THE SIZED INTERNAL FORMAT, AND IT IS NOT `fmt`.
     *
     * This read `glTexImage2D(..., 0, (GLint)fmt, ...)`, i.e. GL_RGBA (0x1908)
     * as the internal format. GL accepts an unsized internal format and the
     * driver then picks one, so every texture uploaded this way sampled
     * correctly and nothing ever looked wrong - measured, the resulting
     * GL_TEXTURE_INTERNAL_FORMAT was 0x1908, NOT 0x8058.
     *
     * The cost appeared later: glBindImageTexture (compute image load/store)
     * requires the binding format to match a SIZED format, so these textures
     * could never be written by a kernel and every attempt raised
     * GL_INVALID_OPERATION with no hint that the upload was the cause. A
     * compute feature therefore could not work on any engine texture, and the
     * bug was in the texture upload, not in the compute code.
     *
     * COLOUR: sized. COVERAGE (comps == 1) keeps the unsized form because the
     * driver's expansion of a coverage mask to RGBA is the documented behaviour
     * for that path and changing it would alter text rendering. */
    /* sRGB pipeline (docs/color.txt): colour uploads (comps 3/4) are
     * sRGB-encoded bytes and get an sRGB internal format so sampling
     * decodes them to linear light - hardware, no shader work. Coverage
     * (comps == 1) and explicit DATA uploads (linear_data: distance
     * fields, masks) are linear by nature and are never decoded. */
    GLint internal_fmt = (comps == 1) ? (GLint)fmt
                      : (comps == 3) ? (S.live.srgb && !linear_data
                                            ? GL_SRGB8 : GL_RGB8)
                                     : (S.live.srgb && !linear_data
                                            ? GL_SRGB8_ALPHA8 : GL_RGBA8);
    glTexImage2D(GL_TEXTURE_2D, 0, internal_fmt, w, h, 0, fmt, GL_UNSIGNED_BYTE,
                 up);
    free(exp);
    S.tex_w[id] = w;
    S.tex_h[id] = h;
    S.tex_comps[id] = comps;
    return id;
}

int rp_load_texture(const uint8_t *pixels, int w, int h, int comps,
                    bool nearest_sampling) {
    if (!S.inited) {
        ame_set_error(AME_ERR_NOT_INITIALIZED,
                      "call rp_init before loading textures");
        return -1;
    }
    return load_texture_inner(pixels, w, h, comps, nearest_sampling, false);
}

int rp_load_texture_linear(const uint8_t *pixels, int w, int h, int comps,
                           bool nearest_sampling) {
    if (!S.inited) {
        ame_set_errorf(AME_ERR_NOT_INITIALIZED,
                       "call rp_init before loading textures");
        return -1;
    }
    /* DATA, not colour: distance fields, coverage masks, lookup tables.
     * Never decoded, whatever the pipeline says (docs/color.txt). */
    return load_texture_inner(pixels, w, h, comps, nearest_sampling, true);
}

int rp_load_texture_file(const char *path, bool nearest_sampling) {
    if (!S.inited) {
        ame_set_error(AME_ERR_NOT_INITIALIZED,
                      "call rp_init before loading textures");
        return -1;
    }
    if (!path || !path[0]) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT, "texture path is empty");
        return -1;
    }
    FILE *f = ame_fs_fopen(path, "rb");
    if (!f) {
        ame_set_errorf(AME_ERR_TEXTURE_DECODE, "%s: cannot open", path);
        return -1;
    }
    int w = 0, h = 0;
    stbi_uc *pixels = stbi_load_from_file(f, &w, &h, NULL, 4);
    fclose(f);
    if (!pixels) {
        const char *why = stbi_failure_reason();
        ame_set_errorf(AME_ERR_TEXTURE_DECODE, "%s: %s", path,
                       why ? why : "unknown decoder error");
        return -1;
    }
    int id = rp_load_texture(pixels, w, h, 4, nearest_sampling);
    stbi_image_free(pixels);
    return id;
}

bool rp_texture_size(int id, int *w, int *h) {
    if (!S.inited) {
        ame_set_error(AME_ERR_NOT_INITIALIZED,
                      "call rp_init before querying texture size");
        return false;
    }
    if (id < 0 || id >= S.tex_count || !S.tex[id]) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT, "invalid texture id");
        return false;
    }
    if (w)
        *w = S.tex_w[id];
    if (h)
        *h = S.tex_h[id];
    return true;
}

void rp_free_texture(int id) {
    /* slot 0 is the engine's white texture, not the app's to free: freeing it
     * would leave every sprite pushed with .tex = 0 drawing an empty handle,
     * and 0 is the value a zeroed sprite carries. */
    if (!S.inited || id <= 0 || id >= S.tex_count)
        return;
    if (id < S.target_cap && (S.target_fbo[id] || S.target_depth[id])) {
        rp_free_render_target(id);
        return;
    }
    if (!S.tex[id])
        return;
    /* A DEPTH_ONLY target's texture and its renderbuffer both hang off the
     * framebuffer, and rp_render_target deleted the fbo already; the texture
     * is still ours to delete here, and the kind slot must not outlive it or
     * a recycled id inherits "this is a depth map". */
    for (int h = 0; h < S.pass_count; h++) {
        for (int u = 0; u < RP_PASS_SAMPLERS; u++) {
            if (S.passes[h].sampler[u] == id)
                S.passes[h].sampler[u] = -1;
        }
    }
    glDeleteTextures(1, &S.tex[id]);
    S.tex[id] = 0;
    if (id < S.target_cap) {
        S.target_kind[id] = AME_RP_TARGET_COLOR;
        S.target_fbo[id] = 0;
    }
    S.tex_w[id] = 0;
    S.tex_h[id] = 0;
    S.tex_comps[id] = 0;
}

/* Update an existing texture IN PLACE (same id, same dims/format) -
 * the dynamic-texture path for software-rendered content (e.g. the
 * raymarch example: CPU shades a small buffer, uploads each frame,
 * draws one quad through the normal batch). Returns false on id/dim
 * mismatch (never reallocates behind the caller's back). */
bool rp_update_texture(int id, const uint8_t *pixels, int w, int h, int comps) {
    if (!S.inited) {
        ame_set_error(AME_ERR_NOT_INITIALIZED,
                      "call rp_init before updating textures");
        return false;
    }
    if (id < 0 || id >= S.tex_count || !S.tex[id] || !pixels) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT, "invalid texture update");
        return false;
    }
    if (w != S.tex_w[id] || h != S.tex_h[id]
        || comps != S.tex_comps[id]) {
        ame_set_error(AME_ERR_TEXTURE_FORMAT,
                      "texture update dimensions or format do not match");
        return false; /* dims/format must match the created texture */
    }
    GLenum fmt = comps == 4 ? GL_RGBA : comps == 3 ? GL_RGB : GL_RGBA;
    uint8_t *exp = NULL;
    const uint8_t *up = pixels;
    if (comps == 1) {
        exp = expand_a8_to_rgba(pixels, w, h);
        if (!exp) {
            ame_set_error(AME_ERR_OUT_OF_MEMORY, "coverage texture update expansion failed");
            return false;
        }
        up = exp;
    }
    glBindTexture(GL_TEXTURE_2D, S.tex[id]);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, fmt, GL_UNSIGNED_BYTE, up);
    free(exp);
    return true;
}

int rp_white_texture(void) { return 0; }

/* --- batch push -------------------------------------------------------------- */

static uint8_t col_byte(float c) {
    if (!(c > 0.0f))
        return 0;
    if (c >= 1.0f)
        return 255;
    return (uint8_t)(c * 255.0f);
}

static uint8_t layer_clamp(float layer) {
    int max_l = S.layer_cap > 0 ? S.layer_cap - 1 : 0;
    if (!(layer > 0.0f))
        return 0;
    if (layer >= (float)max_l)
        return (uint8_t)max_l;
    return (uint8_t)layer;
}

/* The write half of push_quad_common, after its validation: stamps the
 * four vertices and the sort bookkeeping of slot q. Shared verbatim by
 * the single-quad and bulk-run paths so their output cannot drift. */
static void push_quad_body(int q, int tex,
                           const float p0[3], const float p1[3],
                           const float p2[3], const float p3[3],
                           float u0, float v0, float u1, float v1,
                           const float tint[4], float layer,
                           bool dsdf_text) {
    S.batch.q_gpu[q] = 0;          /* CPU-written: this slot must be uploaded */
    batch_mark_dirty(q);
    rp_vertex *v = &S.batch.verts[q * 4];
    const float *ps[4] = { p0, p1, p2, p3 };
    float uvs[8] = { u0, v0, u1, v0, u1, v1, u0, v1 };
    /* per-quad constants, hoisted out of the 4-vertex loop: the packed
     * tint (4 col_byte clamps instead of 16) and the normal stamp
     * (one branch instead of four). Same bytes out. */
    uint8_t cr = col_byte(tint[0]), cg = col_byte(tint[1]);
    uint8_t cb = col_byte(tint[2]), ca = col_byte(tint[3]);
    float nn[3];
    float lit;
    if (dsdf_text) { /* text-module quad: THE ONLY marker source */
        nn[0] = 0; nn[1] = 1; nn[2] = 0;
        lit = 0.0f;
    } else if (S.stamp_lit >= 0.5f) {
        nn[0] = S.stamp_nrm[0]; nn[1] = S.stamp_nrm[1]; nn[2] = S.stamp_nrm[2];
        lit = S.stamp_lit;
    } else { /* unlit: normals are lighting data - canonical (0,0,1).
      * Guarantees no unlit quad can ever carry the DSDF marker. */
        nn[0] = 0; nn[1] = 0; nn[2] = 1;
        lit = S.stamp_lit;
    }
    for (int i = 0; i < 4; i++) {
        v[i].pos[0] = ps[i][0];
        v[i].pos[1] = ps[i][1];
        v[i].pos[2] = ps[i][2];
        v[i].nrm[0] = nn[0];
        v[i].nrm[1] = nn[1];
        v[i].nrm[2] = nn[2];
        v[i].lit = lit;
        v[i].uv[0] = uvs[i * 2];
        v[i].uv[1] = uvs[i * 2 + 1];
        v[i].col[0] = cr;
        v[i].col[1] = cg;
        v[i].col[2] = cb;
        v[i].col[3] = ca;
        v[i].layer = layer;
    }
    S.batch.q_pass[q] = (uint8_t)S.cur_pass;
    S.batch.q_tex[q] = (uint16_t)tex;
    S.batch.q_layer[q] = layer_clamp(layer);
    S.batch.q_key[q] = (uint32_t)S.cur_pass * (S.pages * S.layer_cap)
                     + (uint32_t)tex * S.layer_cap + S.batch.q_layer[q];
}

static bool push_quad_common(int tex,
                             const float p0[3], const float p1[3],
                             const float p2[3], const float p3[3],
                             float u0, float v0, float u1, float v1,
                             const float tint[4], float layer,
                             bool dsdf_text) {
    if (!S.inited) {
        ame_set_error(AME_ERR_NOT_INITIALIZED,
                      "call rp_init before pushing geometry");
        return false;
    }
    /* ORDER-1: no camera, no draw. Refusing HERE covers rp_push_quad,
     * rp_push_tri, rp_push_sprite, rp_push_sprite_screen, rp_push_mesh and
     * ame_text_draw in one place instead of six that can drift apart - the
     * module's own history is that five of six get the guard and the sixth
     * is found by a screenshot that is simply blank.
     *
     * Refusing BEFORE the capacity check matters: a no-camera frame would
     * otherwise fill the batch and report AME_ERR_BATCH_FULL, which points
     * the caller at the wrong defect entirely. */
    if (!S.inited) {
        ame_set_error(AME_ERR_NOT_INITIALIZED,
                      "call rp_init before pushing geometry");
        return false;
    }
    if (!cam_ok_for_draw("render"))
        return false;
    if (S.batch.quad_count >= S.batch.quad_cap) {
        ame_set_error(AME_ERR_BATCH_FULL, "render quad capacity was exceeded");
        return false;
    }
    /* A DEPTH_ONLY render target has no colour to sample: pushing it would
     * read whatever the driver returns for a depth attachment, so refuse
     * loudly and drop the quad rather than produce a wrong picture.
     * Keyed on the target KIND, never on comps: a legitimate A8 alpha atlas
     * also has one channel and must keep drawing. */
    if (tex > 0 && tex < S.target_cap && S.target_fbo[tex]
        && S.target_kind[tex] == AME_RP_TARGET_DEPTH_ONLY) {
        ame_set_error(AME_ERR_TEXTURE_FORMAT,
                      "a DEPTH_ONLY render target cannot be sampled as a "
                      "sprite texture (bind it as a sampler in a CUSTOM pass)");
        return false;
    }
    if (tex < 0 || tex >= S.tex_count || !S.tex[tex])
        tex = 0;
    int q = S.batch.quad_count++;
    push_quad_body(q, tex, p0, p1, p2, p3, u0, v0, u1, v1, tint, layer,
                   dsdf_text);
    return true;
}

void rp_push_tri(const ame_rp_tri *t) {
    if (!S.inited) {
        ame_set_error(AME_ERR_NOT_INITIALIZED,
                      "call rp_init before pushing geometry");
        return;
    }
    if (!t)
        return;
    /* p3 = p0 makes the second index triangle degenerate (zero area) */
    push_quad_common(t->tex, t->p0, t->p1, t->p2, t->p0, t->u0, t->v0,
                     t->u1, t->v1, t->tint, t->layer, false);
}

void rp_push_quad(const ame_rp_quad *q) {
    if (!S.inited) {
        ame_set_error(AME_ERR_NOT_INITIALIZED,
                      "call rp_init before pushing geometry");
        return;
    }
    if (!q)
        return;
    push_quad_common(q->tex, q->p0, q->p1, q->p2, q->p3, q->u0, q->v0,
                     q->u1, q->v1, q->tint, q->layer, false);
}

/* Text-module glyph quad: identical batching, but stamped as DSDF-capable
 * (nrm.y=1, unlit). The ONLY path that can set the marker - regular
 * quads/sprites/tris can never collide with it. */
void rp_push_text_quad(const ame_rp_quad *q) {
    if (!S.inited) {
        ame_set_error(AME_ERR_NOT_INITIALIZED,
                      "call rp_init before pushing geometry");
        return;
    }
    if (!q)
        return;
    push_quad_common(q->tex, q->p0, q->p1, q->p2, q->p3, q->u0, q->v0,
                     q->u1, q->v1, q->tint, q->layer, true);
}

/* lower-left anchored, +y up (world_y_up). Corners run bottom-left,
 * bottom-right, top-right, top-left so the UV ladder in push_quad_common
 * (p0->u0,v0 ... p2->u1,v1) still puts the IMAGE's top row at the quad's
 * TOP: the v pair is therefore handed over swapped for the y-down atlas
 * convention, which is what keeps every texture upright after the flip. */
void rp_push_sprite(const ame_rp_sprite *s) {
    if (!S.inited) {
        ame_set_error(AME_ERR_NOT_INITIALIZED,
                      "call rp_init before pushing geometry");
        return;
    }
    if (!s)
        return;
    /* z: an explicit world depth wins; 0 keeps the old layer-derived nudge.
     * The distinction is in the header - z is a POSITION, layer is a SORT
     * KEY, and a caller that sets both gets the position it asked for. */
    float z = (s->z != 0.0f) ? s->z : s->layer * 0.001f;
    float p0[3], p1[3], p2[3], p3[3];
    p0[0] = s->x;         p0[1] = s->y;         p0[2] = z; /* bottom-left  */
    p1[0] = s->x + s->w;  p1[1] = s->y;         p1[2] = z; /* bottom-right */
    p2[0] = s->x + s->w;  p2[1] = s->y + s->h;  p2[2] = z; /* top-right    */
    p3[0] = s->x;         p3[1] = s->y + s->h;  p3[2] = z; /* top-left     */
    if (s->rot != 0.0f) {
        /* Rotate the four corners about the rect's CENTRE. The == 0 test above
         * is exact and is what keeps every existing call site bit-identical:
         * a sprite that does not rotate never enters this branch, so no
         * sinf/cosf rounding can reach an existing frame. */
        float cx = s->x + s->w * 0.5f;
        float cy = s->y + s->h * 0.5f;
        float c = cosf(s->rot), sn = sinf(s->rot);
        float *pts[4] = { p0, p1, p2, p3 };
        for (int i = 0; i < 4; i++) {
            float dx = pts[i][0] - cx;
            float dy = pts[i][1] - cy;
            pts[i][0] = cx + dx * c - dy * sn;
            pts[i][1] = cy + dx * sn + dy * c;
        }
    }
    push_quad_common(s->tex, p0, p1, p2, p3, s->u0, s->v1, s->u1, s->v0,
                     s->tint, s->layer, false);
}

/* Bulk run: one texture + one sort layer for n rects (tilemap stripes,
 * sprite-sheet rows). Validation, texture lookup, the sort key and the
 * lighting stamp are computed ONCE for the run; the per-quad write is the
 * shared push_quad_body, so the batch output is byte-identical to n
 * rp_push_sprite calls (rot == 0, constant stamp) in the same order. */
int rp_push_sprite_run(int tex, float layer, const ame_rp_sprite *rects,
                       int n) {
    if (!rects || n <= 0)
        return 0;
    if (!S.inited) {
        ame_set_error(AME_ERR_NOT_INITIALIZED,
                      "call rp_init before pushing geometry");
        return 0;
    }
    if (!cam_ok_for_draw("render"))
        return 0;
    if (tex > 0 && tex < S.target_cap && S.target_fbo[tex]
        && S.target_kind[tex] == AME_RP_TARGET_DEPTH_ONLY) {
        ame_set_error(AME_ERR_TEXTURE_FORMAT,
                      "a DEPTH_ONLY render target cannot be sampled as a "
                      "sprite texture (bind it as a sampler in a CUSTOM pass)");
        return 0;
    }
    if (tex < 0 || tex >= S.tex_count || !S.tex[tex])
        tex = 0;
    const float z_default = layer * 0.001f;
    int pushed = 0;
    for (int i = 0; i < n; i++) {
        if (S.batch.quad_count >= S.batch.quad_cap) {
            ame_set_error(AME_ERR_BATCH_FULL,
                          "render quad capacity was exceeded");
            break;
        }
        const ame_rp_sprite *s = &rects[i];
        float z = (s->z != 0.0f) ? s->z : z_default;
        float p0[3], p1[3], p2[3], p3[3];
        p0[0] = s->x;         p0[1] = s->y;         p0[2] = z;
        p1[0] = s->x + s->w;  p1[1] = s->y;         p1[2] = z;
        p2[0] = s->x + s->w;  p2[1] = s->y + s->h;  p2[2] = z;
        p3[0] = s->x;         p3[1] = s->y + s->h;  p3[2] = z;
        int q = S.batch.quad_count++;
        push_quad_body(q, tex, p0, p1, p2, p3,
                       s->u0, s->v1, s->u1, s->v0, s->tint, layer, false);
        pushed++;
    }
    return pushed;
}

/* px_y_down entry point: the rect is given in WINDOW pixels exactly as a
 * 2D UI/editor author writes it (x,y = top-left, y grows DOWN), and the
 * conversion to world_y_up happens here, once, using the current camera
 * (coords.txt rule 2). Screen-space code never sees a world y. */
void rp_push_sprite_screen(const ame_rp_sprite *s) {
    if (!S.inited) {
        ame_set_error(AME_ERR_NOT_INITIALIZED,
                      "call rp_init before pushing geometry");
        return;
    }
    if (!s)
        return;
    float ox, oy;   /* world_y_up px of the view's TOP-LEFT */
    rp_screen_origin_y_up(&ox, &oy);
    ame_rp_sprite w = *s;
    w.x = ox + s->x;
    w.y = (oy - s->y) - s->h;   /* top edge -> y-up lower-left, one flip */
    rp_push_sprite(&w);
}

/* --- directional shadow target (depth-only FBO) ------------------ */
static bool shadow_target_ensure(void) {
    if (S.shadow_fbo)
        return true;
    S.shadow_res = 2048;
    /* save ALL state we touch; restore before returning (this runs at
     * pass creation AND mid-frame from the shadow pass). The depth texture is
     * created and left bound on unit 1 ONLY - unit 0 (the sprite sheet
     * unit) is never touched: binding a depth texture on unit 0 broke
     * every later lit draw on llvmpipe (probed the hard way). */
    GLint prev_fb, prev_active;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prev_fb);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &prev_active);
    glGenTextures(1, &S.shadow_tex);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, S.shadow_tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT24, S.shadow_res,
                 S.shadow_res, 0, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    /* plain depth reads; the FS compares manually (shadow samplers
     * poison fragments on llvmpipe even when never sampled) */
    glGenFramebuffers(1, &S.shadow_fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, S.shadow_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                           GL_TEXTURE_2D, S.shadow_tex, 0);
    /* depth-only: no color attachment may be written (DrawBuffers with
     * a single NONE is valid desktop GL 3.0+ AND GLES3: one call) */
    {
        GLenum none_buf = GL_NONE;
        glDrawBuffers(1, &none_buf);
    }
    GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (st != GL_FRAMEBUFFER_COMPLETE) {
        ame_set_errorf(AME_ERR_GL_FRAMEBUFFER,
                       "shadow framebuffer is incomplete (0x%x)",
                       (unsigned)st);
        LOGD("ame rp: shadow fbo incomplete 0x%x", (unsigned)st);
        glDeleteFramebuffers(1, &S.shadow_fbo);
        glDeleteTextures(1, &S.shadow_tex);
        S.shadow_fbo = S.shadow_tex = 0;
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, 0);
        glActiveTexture(prev_active);
        glBindFramebuffer(GL_FRAMEBUFFER, prev_fb);
        return false;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, prev_fb);
    glActiveTexture(prev_active);
    return true;
}

static void shadow_target_free(void) {
    if (S.shadow_fbo)
        glDeleteFramebuffers(1, &S.shadow_fbo);
    if (S.shadow_tex)
        glDeleteTextures(1, &S.shadow_tex);
    S.shadow_fbo = S.shadow_tex = 0;
}

void rp_shadow(const ame_rp_shadow *s) {
    if (!S.inited) {
        ame_set_error(AME_ERR_NOT_INITIALIZED,
                      "call rp_init before configuring shadow");
        return;
    }
    if (!s || s->extent <= 0.0f) {
        S.shadow_on = false;
        return;
    }
    /* light travels dir; the shadow camera sits opposite, looks along
     * dir through center, ortho box side 2*extent (look_at fallback
     * rule handles straight-down lights: pick z-up then) */
    ame_v3 d = ame_v3_norm(ame_v3_(s->dir[0], s->dir[1], s->dir[2]));
    ame_v3 c = ame_v3_(s->center[0], s->center[1], s->center[2]);
    ame_v3 up = fabsf(d.y) > 0.99f ? ame_v3_(0, 0, 1) : ame_v3_(0, 1, 0);
    ame_v3 eye = ame_v3_sub(c, ame_v3_scale(d, s->extent));
    ame_m4 view = ame_m4_look_at(eye, c, up);
    ame_m4 proj = ame_m4_ortho(-s->extent, s->extent, -s->extent, s->extent,
                               0.05f * s->extent, 3.0f * s->extent);
    S.svp = ame_m4_mul(proj, view);
    S.sh_dir[0] = d.x; S.sh_dir[1] = d.y; S.sh_dir[2] = d.z;
    S.sh_center[0] = c.x; S.sh_center[1] = c.y; S.sh_center[2] = c.z;
    S.sh_extent = s->extent;
    S.shadow_on = true;
}

void rp_shadow_off(void) {
    if (!S.inited)
        return;
    S.shadow_on = false;
}

/* --- frame ------------------------------------------------------------------- */

void rp_begin_frame(void) {
    if (!S.inited) {
        ame_set_error(AME_ERR_NOT_INITIALIZED,
                      "call rp_init before beginning a frame");
        return;
    }
    /* per-frame, like every other frame-scoped fact in this file: "did the
     * present blit run" is a question about THIS frame, and a monotonic
     * counter would answer a different one (an #8 test caught that). */
    S.presented_frames = 0;
    S.present_active = S.present_target > 0
        && S.present_target < S.target_cap
        && S.target_fbo[S.present_target]
        && S.tex_w[S.present_target] == S.vw
        && S.tex_h[S.present_target] == S.vh;
    /* FRAME-INDEPENDENT MODE STATE (docs/state-audit.txt #1).
     * The pass selection and the per-push stamps are frame state, not
     * process state: rp_init sets them once, but a frame must not inherit
     * what the PREVIOUS frame happened to leave behind. Before this reset,
     * a frame that ended inside a custom pass started the next one there,
     * and a frame that ended with rp_set_lit(1) made every push in the next
     * frame lit - so what a frame looked like depended on the frames before
     * it, and no capture was reproducible from that frame's own code.
     * Five stores per frame; the documented defaults are now enforced
     * rather than merely described. Tests: test_render, "frame
     * independence" cases. */
    /* rp_frame_blend applied GL state immediately, so resetting the FLAG here
     * is not enough: the blend func itself has to go back to the descriptor's
     * mode or the override leaks into the next frame's first draw. Caught by
     * the "override does not survive its frame" case, which compared two
     * frames and got the same hash - i.e. the leak was total, not subtle. */
    if (S.frame_blend != -1) {
        S.frame_blend = -1;
        if (S.live.blend) {
            glEnable(GL_BLEND);
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        } else {
            glDisable(GL_BLEND);
        }
    }

    S.cur_pass = 0;
    S.stamp_lit = 0.0f;
    S.stamp_nrm[0] = 0.0f;
    S.stamp_nrm[1] = 0.0f;
    S.stamp_nrm[2] = 1.0f;

    S.batch.quad_count = 0;
    batch_reset_dirty();
    S.draws = 0;
    S.quads = 0;
    S.frame_fbo_pass = -1;
    /* The frame's OWN target - what "the window" means for this frame - is
     * captured EVERY frame now, not only when a POST pass exists. It used to
     * be captured only in the post branch, which was invisible while the
     * engine never rebound anything mid-frame: with app targets, a pass that
     * draws into one and then restores "the frame's target" would have bound
     * whatever the LAST post pass in the process happened to capture (or 0
     * when a host had embedded us). A stale framebuffer id is not an error
     * anywhere - it is just the wrong place, silently. */
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &S.present_fbo);
    /* A present target and the frame must agree on their size. Checked every
     * frame, not only when the target was chosen: rp_viewport can move the
     * frame out from under it (that is the resize path), and the failure mode
     * is a torn or clipped frame that no error reports. One comparison per
     * frame; on a mismatch the frame goes to the window instead, with a
     * loud error, rather than presenting something wrong. */
    if (S.present_target > 0
        && (S.present_target >= S.target_cap
            || S.tex_w[S.present_target] != S.vw
            || S.tex_h[S.present_target] != S.vh)) {
        ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                       "present target %d is %dx%d but the frame is %dx%d: "
                       "the present blit is 1:1, so this frame goes to the "
                       "window (make a new target after rp_viewport, or use a "
                       "POST pass to composite at another size)",
                       S.present_target,
                       S.present_target < S.target_cap
                           ? S.tex_w[S.present_target] : 0,
                       S.present_target < S.target_cap
                           ? S.tex_h[S.present_target] : 0,
                       S.vw, S.vh);
    }
    if (S.post_pass >= 0 || S.live.srgb) {
        /* draw the frame OFFSCREEN, compose in rp_end_frame into
         * whatever target the app had bound (0 with an SDL window; an
         * embedding test/host FBO otherwise) */
        scene_target_ensure(S.vw, S.vh);
        glBindFramebuffer(GL_FRAMEBUFFER, S.scene_fbo);
    } else if (S.present_active) {
        /* the frame's own target is the APP's: draw the whole frame there,
         * clear it there (below), and blit it to the drawable at the end.
         * Not the scene target - that one belongs to the POST path and
         * nothing would ever read the app's target. */
        glBindFramebuffer(GL_FRAMEBUFFER, S.target_fbo[S.present_target]);
    }
    {
        GLbitfield bits = 0;
        if (S.frame_clear_mode == AME_RP_CLEAR_COLOR
            || S.frame_clear_mode == AME_RP_CLEAR_ALL)
            bits |= GL_COLOR_BUFFER_BIT;
        if (S.frame_clear_mode == AME_RP_CLEAR_DEPTH
            || S.frame_clear_mode == AME_RP_CLEAR_ALL)
            bits |= GL_DEPTH_BUFFER_BIT;
        if (bits) {
            clear_color_srgb(S.frame_clear);
            /* glClear respects the depth mask, and a frame that turned depth
             * writing off must still be able to clear depth - otherwise
             * "clear depth, do not write" is silently "clear nothing". */
            GLboolean had_mask = GL_TRUE;
            glGetBooleanv(GL_DEPTH_WRITEMASK, &had_mask);
            if (bits & GL_DEPTH_BUFFER_BIT)
                glDepthMask(GL_TRUE);
            glClear(bits);
            glDepthMask(had_mask);
        }
    }
    /* ONE FRAME ONLY: the colour is used above, then put back, so the next
     * frame is the descriptor's again unless the app says otherwise again.
     * Same rule as pass selection and the lit/normal stamps. */
    if (S.frame_clear_dirty) {
        for (int i = 0; i < 4; i++)
            S.frame_clear[i] = S.desc_clear[i];
        S.frame_clear_dirty = false;
    }
}

/* The framebuffer that "the frame's own target" means RIGHT NOW: the scene
 * target while composing, else the app's present target, else whatever the
 * host had bound. Every restore-to-the-window site goes through this, so a
 * present target cannot be half-honoured (a pass restoring "the window"
 * while the rest of the frame lands in a target is a frame split across two
 * surfaces, which no error reports). */
#define FRAME_TARGET_FBO()                                                    \
    ((S.post_pass >= 0 || S.live.srgb) ? S.scene_fbo                          \
                      : (S.present_active                                     \
                             ? S.target_fbo[S.present_target]                 \
                             : (GLuint)S.present_fbo))

/* draw one sorted-batch span, ranges grouped by texture */
/* Mark quad slot `q` as needing a VBO upload in O(1) via q_dirty[]. */
static void batch_mark_dirty(int q) {
    if (q < 0 || q >= S.batch.quad_cap)
        return;
    if (S.batch.q_dirty[q])
        return;
    if (S.batch.dirty_count >= S.batch.dirty_cap)
        return;   /* cannot happen: one entry per slot at most */
    S.batch.q_dirty[q] = 1;
    S.batch.dirty[S.batch.dirty_count++] = (uint32_t)q;
}

/* Reset the per-frame upload bookkeeping. Called from rp_begin_frame: the batch
 * is rebuilt per frame, so the dirty set starts empty (cleared in O(dirty_count))
 * and the index buffer's contents are whatever the LAST frame uploaded. */
static void batch_reset_dirty(void) {
    for (int i = 0; i < S.batch.dirty_count; i++)
        S.batch.q_dirty[S.batch.dirty[i]] = 0;
    S.batch.dirty_count = 0;
    S.batch.draw_order_dirty = 0;
}

/* Sort a uint32 array (insertion sort).
 *
 * "Real frames touch few" used to be true here and is not any more: the O(1)
 * batch_mark_dirty() of #123 means a frame that rewrites every slot puts
 * every slot in this list. Insertion sort is still the right choice, but for
 * a different reason - both callers assign q = S.batch.quad_count++, which is
 * monotonic, so the array arrives already ordered and this is O(n) on the
 * input that actually reaches it. A frame that reordered quads (none does
 * today) would make this O(n^2); sort_u32 is the place to look if a profiler
 * ever points here. */
static void sort_u32(uint32_t *a, int n) {
    for (int i = 1; i < n; i++) {
        uint32_t v = a[i];
        int j = i;
        while (j > 0 && a[j - 1] > v) { a[j] = a[j - 1]; j--; }
        a[j] = v;
    }
}

/* Draw `count` draw-order entries starting at `first`.
 *
 * The indices come from the IBO, which now HOLDS the draw order (slot q's two
 * triangles at 6*q). So the byte offset into the IBO is the DRAW ORDER position,
 * not a quad slot - which is why reordering is an index-buffer write and not a
 * vertex-buffer rewrite. `order[]` is still needed for the texture run (the
 * texture is per-quad state, the index is just geometry). */
static void draw_span(int first, int count) {
    uint32_t *order = S.batch.q_order;
    int i = first, end = first + count;
    while (i < end) {
        int tex = S.batch.q_tex[order[i]];
        int j = i + 1;
        while (j < end && S.batch.q_tex[order[j]] == tex)
            j++;
        glBindTexture(GL_TEXTURE_2D, S.tex[tex]);
        glDrawElements(GL_TRIANGLES, (j - i) * 6, GL_UNSIGNED_INT,
                       (void *)(sizeof(uint32_t) * 6 * (size_t)i));
        S.draws++;
        i = j;
    }
}

/* Per-pass GL state. Applied immediately before the pass's draw and RESTORED
 * after it, from the engine's own notion of "what the frame should look like"
 * (S.live.blend / S.live.depth_test) rather than by querying GL: the restore
 * target is the same state rp_init set, so a pass cannot leak an additive
 * blend into the pass drawn after it.
 *
 * A field left at _INHERIT (0) touches nothing, which is why every pass that
 * existed before these fields renders through exactly the same calls as
 * before. That is the compat argument, and the tests assert it by hash. */
/* AME_RP_DEPTHFUNC_* -> GL. INHERIT is the frame's compare, GL_LEQUAL. */
static GLenum gl_depthfunc(int f) {
    switch (f) {
    case AME_RP_DEPTHFUNC_LESS:    return GL_LESS;
    case AME_RP_DEPTHFUNC_GREATER: return GL_GREATER;
    case AME_RP_DEPTHFUNC_ALWAYS:  return GL_ALWAYS;
    case AME_RP_DEPTHFUNC_LEQUAL:  /* fall through: the engine default */
    default:                       return GL_LEQUAL;
    }
}

static void pass_state_apply(int h) {
    const rp_pass *P = &S.passes[h];
    if (P->blend != AME_RP_BLEND_INHERIT)
        apply_blend_mode(P->blend);
    if (P->depth != AME_RP_DEPTH_INHERIT) {
        switch (P->depth) {
        case AME_RP_DEPTH_OFF:
            glDisable(GL_DEPTH_TEST);
            break;
        case AME_RP_DEPTH_TEST:
            glEnable(GL_DEPTH_TEST);
            glDepthMask(GL_TRUE);
            break;
        case AME_RP_DEPTH_READ:
            glEnable(GL_DEPTH_TEST);
            glDepthMask(GL_FALSE);   /* read, do not write */
            break;
        default: break;
        }
    }
    if (P->depthfunc != AME_RP_DEPTHFUNC_INHERIT)
        glDepthFunc(gl_depthfunc(P->depthfunc));
    if (P->cull == 1) { glEnable(GL_CULL_FACE); glCullFace(GL_BACK); }
    else if (P->cull == 2) { glEnable(GL_CULL_FACE); glCullFace(GL_FRONT); }
}

static void pass_state_restore(int h) {
    const rp_pass *P = &S.passes[h];
    if (P->blend != AME_RP_BLEND_INHERIT)
        restore_frame_blend_state();
    if (P->depth != AME_RP_DEPTH_INHERIT) {
        if (S.live.depth_test) {
            glEnable(GL_DEPTH_TEST);
            glDepthFunc(GL_LEQUAL);
        } else {
            glDisable(GL_DEPTH_TEST);
        }
        glDepthMask(GL_TRUE);   /* the frame's own state always writes */
    } else if (P->depthfunc != AME_RP_DEPTHFUNC_INHERIT) {
        /* a pass may set the compare without touching the depth MODE; the
         * restore is keyed on what was changed, not on one of the two */
        glDepthFunc(GL_LEQUAL);
    }
    if (P->cull) glDisable(GL_CULL_FACE);
}

/* bind a pass's program + arm its uniforms (absent uniforms are -1 and
 * silently ignored, so one arming path serves every pass kind) */
static void pass_arm(int h) {
    rp_pass *P = &S.passes[h];
    glUseProgram(P->prog);
    /* one line, and the whole "UI that does not move with the world" case:
     * a pass with its own view projects with it, everything else keeps using
     * the camera exactly as before. */
    glUniformMatrix4fv(P->u_vp, 1, GL_FALSE,
                       P->own_view ? P->view : S.cam.vp.m);
    glUniform1i(P->u_tex, 0);
    if (P->kind == AME_RP_PASS_LIT) {
        glUniform3fv(P->u_ldir, 1, S.l_dir);
        /* engine-set colour uniforms decode to linear light when the sRGB
         * pipeline is on (docs/color.txt); a DIRECTION (u_ldir) and a
         * POSITION (u_ppos) are never colour and never decode */
        float lc[3], la[3], pc[3];
        const float *lcol = S.live.srgb ? srgb_to_lin3(lc, S.l_col)
                                        : (const float *)S.l_col;
        const float *lamb = S.live.srgb ? srgb_to_lin3(la, S.l_amb)
                                        : (const float *)S.l_amb;
        const float *pcol = S.live.srgb ? srgb_to_lin3(pc, S.p_col)
                                        : (const float *)S.p_col;
        glUniform3fv(P->u_lcol, 1, lcol);
        glUniform3fv(P->u_lamb, 1, lamb);
        glUniform3fv(P->u_ppos, 1, S.p_pos);
        glUniform3fv(P->u_pcol, 1, pcol);
        glUniform1f(P->u_prange, S.p_range);
        if (S.shadow_armed) {
            glUniform1f(P->u_shadow_amt, 1.0f);
            glUniformMatrix4fv(P->u_svp, 1, GL_FALSE, S.svp.m);
            glUniform1f(P->u_stexel, 1.0f / (float)S.shadow_res);
        } else {
            glUniform1f(P->u_shadow_amt, 0.0f);
        }
    } else if (P->kind == AME_RP_PASS_DSDF) {
        glUniform2f(P->u_dsdf_tsize, S.dsdf_tsize[0], S.dsdf_tsize[1]);
        glUniform1f(P->u_dsdf_range, S.dsdf_range);
    }
    /* app sampler bindings (rp_pass_sampler): re-applied every pass, because
     * the previous pass, the shadow pass and the engine's own passes all move
     * units around underneath us. A pass that binds none pays one loop of six
     * stores to -1 and two API calls, and touches no unit it does not own. */
    if (P->app_samplers) {
        GLint prev = 0;
        glGetIntegerv(GL_ACTIVE_TEXTURE, &prev);
        for (int i = 0; i < RP_PASS_SAMPLERS; i++) {
            int t = P->sampler[i];
            if (t < 0)
                continue;
            glActiveTexture((GLenum)(GL_TEXTURE0 + RP_SAMPLER_BASE + i));
            glBindTexture(GL_TEXTURE_2D, S.tex[t]);
            /* the uniform name is the app's own, so it is bound by unit
             * number through the shader's declared sampler ordering: the app
             * writes `u_s0..u_s5` and these exist only for CUSTOM passes. */
            char nm[8];
            nm[0] = 'u'; nm[1] = '_'; nm[2] = 's'; nm[3] = (char)('0' + i);
            nm[4] = 0;
            GLint loc = glGetUniformLocation(P->prog, nm);
            if (loc >= 0)
                glUniform1i(loc, RP_SAMPLER_BASE + i);
        }
        glActiveTexture((GLenum)prev);
    }
}

/* Bind the framebuffer a pass draws into, or restore the frame's own one.
 *
 * The frame's own binding is S.present_fbo, captured at rp_begin_frame (the
 * swapchain or, when a host embeds us, the app's FBO), OR S.scene_fbo when a
 * POST pass exists. Both are restored by value, not by "bind 0", which is what
 * keeps the embedding case working.
 *
 * The viewport follows the TARGET, not the window: a 256x256 reflection map
 * in a 960x540 window has to render at 256x256 or it is a crop. */
static void bind_pass_target(int h) {
    rp_pass *P = &S.passes[h];
    int want = P->target;
    if (want >= 0 && (want >= S.target_cap || !S.target_fbo[want])) {
        /* a target that vanished between frames (freed, or a stale id from
         * app state): fall back rather than draw into a deleted FBO */
        P->target = -1;
        P->feedback_target = -1;
        want = -1;
    }
    if (want < 0) {
        if (S.frame_fbo_pass < 0)
            return;  /* already on the frame's target: no rebind, no viewport
                      * change - the pre-target path, byte-identical */
        glBindFramebuffer(GL_FRAMEBUFFER, FRAME_TARGET_FBO());
        glViewport(0, 0, S.vw, S.vh);
        S.frame_fbo_pass = -1;
        return;
    }
    /* FEEDBACK GUARD. The header used to claim rp_pass_target refused this at
     * creation; it cannot, because whether a pass samples its own target
     * depends on what the app pushes, not on the descriptor. The check has to
     * happen here, where the span is known - and it has to DEGRADE, because
     * the alternative is a driver-dependent draw into an attachment that is
     * being sampled (silent UB on desktop, INVALID_OPERATION on WebGL).
     * Drawing to the window instead is a visible frame plus one loud error,
     * rather than pixels nobody can explain. */
    {
        bool self_sample = false;
        if (P->span_count > 0) {
            for (int i = P->span_first; i < P->span_first + P->span_count; i++) {
                if (S.batch.q_tex[S.batch.q_order[i]] == want) {
                    self_sample = true;
                    break;
                }
            }
            if (!self_sample) {
                for (int u = 0; u < RP_PASS_SAMPLERS; u++) {
                    if (P->sampler[u] == want) {
                        self_sample = true;
                        break;
                    }
                }
            }
        }
        if (self_sample) {
            if (P->feedback_target != want) {
                ame_set_errorf(AME_ERR_GL_FRAMEBUFFER,
                               "pass %d draws into render target %d while "
                               "sampling it - undefined in GL (a feedback "
                               "loop). The pass draws to the window instead.",
                               h, want);
                /* The error slot is ONE deep and every later refusal
                 * overwrites it, and nothing in the frame loop calls
                 * ame_log_last_error() - so a report that only lives there
                 * is a report the app never sees. Logged as well: stderr
                 * always, plus the log file when one is open. Still once
                 * per (pass, target), so a persistent loop is not a
                 * per-frame firehose. */
                ame_log_last_error();
                P->feedback_target = want;
            }
            P->target_fell_back = true;
            glBindFramebuffer(GL_FRAMEBUFFER, FRAME_TARGET_FBO());
            glViewport(0, 0, S.vw, S.vh);
            S.frame_fbo_pass = -1;
            return;
        }
    }
    glBindFramebuffer(GL_FRAMEBUFFER, S.target_fbo[want]);
    glViewport(0, 0, S.tex_w[want], S.tex_h[want]);
    S.frame_fbo_pass = want;

    /* THE CLEAR, on the bind. Only for an app target: the frame's own target
     * was already cleared by rp_begin_frame, and clearing it mid-frame would
     * wipe passes that already drew.
     *
     * GL state notes, both of which bit during development:
     *  - glClear RESPECTS the depth mask, and pass_state_apply may have left
     *    it FALSE (DEPTH_READ). Depth bits are forced writable around the
     *    clear and the pass's own mask is restored after it, not coerced.
     *  - the depth clear VALUE is the one piece of clear state the engine did
     *    not already load; it is saved/restored around the call for the same
     *    reason as the colour. It goes through clear_depth_value() and not
     *    glClearDepthf: resolving that name through eglGetProcAddress on a
     *    desktop EGL context gives a pointer that silently does nothing, so
     *    every clear_depth other than the default 1.0 was ignored. */
    if (P->clear == AME_RP_CLEAR_COLOR || P->clear == AME_RP_CLEAR_DEPTH
        || P->clear == AME_RP_CLEAR_ALL) {
        GLboolean had_mask = GL_TRUE;
        GLfloat had_depth = 1.0f;
        glGetBooleanv(GL_DEPTH_WRITEMASK, &had_mask);
        glGetFloatv(GL_DEPTH_CLEAR_VALUE, &had_depth);
        glDepthMask(GL_TRUE);
        if (P->clear != AME_RP_CLEAR_DEPTH) {
            clear_color_srgb(P->clear_color);
        }
        if (P->clear != AME_RP_CLEAR_COLOR)
            clear_depth_value(P->clear_depth);
        GLbitfield bits = 0;
        if (P->clear != AME_RP_CLEAR_DEPTH) bits |= GL_COLOR_BUFFER_BIT;
        if (P->clear != AME_RP_CLEAR_COLOR) bits |= GL_DEPTH_BUFFER_BIT;
        glClear(bits);
        /* restore everything: the frame's colour, the pass's mask, the depth
         * clear value. A leaked clear colour is the exact class of bug the
         * per-pass blend work already found once. */
        clear_color_srgb(S.live.clear);
        clear_depth_value(had_depth);
        glDepthMask(had_mask);
    }
}

/* An empty pass still clears its app target (render.h:172-173), but
 * bind_pass_target() clears where the pass stands in DRAW ORDER, so a
 * higher-.order empty pass sharing a target would erase what a lower-.order pass
 * had just rendered into it. Measured without this guard: the #37 clear-depth
 * regression case read 0 px where its own DEPTH_OFF control read 23660, because
 * `tested` (order 10) and `off` (order 11) share one target and only one of them
 * is fed per frame - a normal way to write an A/B control, and an app that
 * alternates two passes into one target loses the frame the same way.
 * So: skip the clear when an earlier pass in THIS frame's draw sequence already
 * drew into or cleared the same target. A lone empty clearing pass - the case
 * this behaviour was added for - has no earlier pass on that target and still
 * clears. span_count is reset for every pass before the draw loop runs, so the
 * scan reads this frame's state, and S.draw_count <= AME_RP_PASS_MAX_HARD (64)
 * bounds it without needing any new persistent state. Scope: the draw loop only;
 * the shadow compose block above draws through S.passes[src] and is not
 * considered here. */
static bool target_touched_earlier(int di, int target) {
    for (int dj = 0; dj < di; dj++) {
        const rp_pass *Q = &S.passes[S.draw_seq[dj]];
        if (Q->target != target || Q->target_fell_back)
            continue;
        if (Q->span_count > 0
            || Q->clear == AME_RP_CLEAR_COLOR
            || Q->clear == AME_RP_CLEAR_DEPTH
            || Q->clear == AME_RP_CLEAR_ALL)
            return true;
    }
    return false;
}

void rp_end_frame(void) {
    if (!S.inited) {
        ame_set_error(AME_ERR_NOT_INITIALIZED,
                      "call rp_init before ending a frame");
        return;
    }
    int n = S.batch.quad_count;
    bool has_empty_clear = false;
    for (int di = 0; di < S.draw_count; di++) {
        const rp_pass *P = &S.passes[S.draw_seq[di]];
        if (P->target > 0
            && (P->clear == AME_RP_CLEAR_COLOR
                || P->clear == AME_RP_CLEAR_DEPTH
                || P->clear == AME_RP_CLEAR_ALL)) {
            has_empty_clear = true;
            break;
        }
    }
    if (n == 0 && S.post_pass < 0 && !has_empty_clear && !S.present_active
        && !S.live.srgb)
        return; /* nothing to do; BUT with a post pass, target clear, active
                 * present target, or the sRGB pipeline we must still run (an
                 * empty pass that clears an app target still clears, a present
                 * target must still blit/restore, the sRGB compose must still
                 * deliver the clear and unbind - #248 item 5: the early return
                 * left S.scene_fbo bound past this call, and the next
                 * rp_begin_frame captured it as the compose target, a
                 * permanent self-sampling feedback loop - and the scene target
                 * must NEVER stay bound past this call) */

    for (int h = 0; h < S.pass_count; h++) {
        S.passes[h].span_first = S.passes[h].span_count = 0;
        S.passes[h].target_fell_back = false;
    }

    int drawn_quads = 0;
    if (n > 0) {
    /* WHICH SORT. RP_SORT_CPU (the default) is the code below, unchanged.
     * RP_SORT_PIPELINE routes COUNT through rp_sort_batch_count(), which runs
     * it on a kernel when compute exists. THE ORDER MUST BE IDENTICAL: this is
     * not a different sort, it is the same sort with one phase on another
     * processor, and the golden gate is what proves it - five pinned captures
     * compared byte for byte.
     *
     * THE ONE PLACE THE TWO COULD DIVERGE is the touched-list insertion sort.
     * The CPU path sorts `touched` to turn counts into offsets in key order.
     * The pipeline instead scans `key = 0 .. buckets-1` and skips empty
     * buckets. Those are the same sequence of assignments in the same order -
     * ascending key, each start = running total - so starts[] is identical, not
     * merely equivalent. Skipping empty buckets is also what makes the scan
     * affordable: the alternative (insertion-sorting a full touched list) was
     * already rejected below at ntouched > 256 for being O(n^2).
     *
     * THE TOUCHED LIST IS STILL BUILT on the pipeline path. It costs one pass
     * over keys during a pass we are already making, and the O(used) clear at
     * the end of this block depends on it. */
    int buckets = S.batch.bucket_count;
    uint32_t *counts = S.batch.counts;
    uint32_t *starts = S.batch.starts;
    uint32_t *touched = S.batch.touched;
    uint32_t *order = S.batch.q_order;
    int ntouched = 0;

    if (S.sort_mode == RP_SORT_PIPELINE) {
        /* NO touched list and NO counts[] on this path, and that is not an
         * omission. rp_sort_batch_count() owns its own histogram buffer and
         * writes `starts` from scratch every call, so the batch's per-bucket
         * counters are never read here. An earlier draft built the touched list
         * and cleared it "for consistency"; a mutation test showed the clear
         * could be deleted with no effect, which is what dead code looks like
         * when it is written to look load-bearing. It is gone. */
        ame_error_code src = rp_sort_batch_count(S.batch.q_key, n, starts,
                                                 buckets);
        if (src != AME_ERR_OK) {
            /* A failure here would silently draw LAST FRAME'S order or fall back
             * to CPU sort in RP_SORT_PIPELINE. The batch is well-formed by
             * construction (keys are computed from the caps at push time), so
             * this is a workspace or capability problem - report it and draw
             * nothing this frame rather than something wrong. */
            ame_log(AME_LOG_ERROR, "rp_end_frame: pipeline sort: %s",
                    ame_last_error());
            goto skip_batch;
        } else if (rp_sort_batch_scan(starts, buckets) != AME_ERR_OK) {
            /* The scan owns its own fallback (it returns OK after running on the
             * CPU), so a failure here means the workspace is inconsistent. Draw
             * nothing rather than a wrong order.
             *
             * AND NOTHING MEANS NOTHING, not "the CPU sort will cover it": both
             * failures above jump to skip_batch, because falling through to the
             * CPU counting sort below is a SILENT DOWNGRADE. RP_SORT_PIPELINE is
             * a demand, not a preference (rp_init refuses it without compute),
             * so a frame that suddenly ran the C sort while claiming the
             * pipeline would be a label describing a smaller picture than it
             * says - the one thing docs/compute_geometry.txt says must never
             * happen. Measured before this guard: a refused count drew a
             * correctly-sorted frame and the only evidence was a log line. */
            ame_log(AME_LOG_ERROR, "rp_end_frame: pipeline scan: %s",
                    ame_last_error());
            goto skip_batch;
        } else {
            /* SCATTER, CPU: stable, because it runs in arrival order */
            for (int i = 0; i < n; i++)
                order[starts[S.batch.q_key[i]]++] = (uint32_t)i;
            goto order_ready;
        }
    }
    /* counting sort quads by key = pass*8192 + tex*256 + layer (stable).
     * Prefix-sum kernel over precomputed q_key: the count phase records
     * touched buckets so clearing is O(used), not O(65537). Few distinct
     * keys (the common case) take the touched-list path; many distinct
     * keys fall back to a linear prefix scan (insertion-sorting a huge
     * touched list would be O(n^2)). Both produce the identical stable
     * order (proven by benches/bench_render_sort). */
    for (int i = 0; i < n; i++) {
        uint32_t key = S.batch.q_key[i];
        if (counts[key] == 0)
            touched[ntouched++] = key;
        counts[key]++;
    }
    if (ntouched <= 256) {
        /* insertion sort the tiny touched list by key */
        for (int i = 1; i < ntouched; i++) {
            uint32_t k = touched[i];
            int j = i;
            while (j > 0 && touched[j - 1] > k) {
                touched[j] = touched[j - 1];
                j--;
            }
            touched[j] = k;
        }
        uint32_t acc = 0;
        for (int i = 0; i < ntouched; i++) {
            uint32_t k = touched[i];
            starts[k] = acc;
            acc += counts[k];
        }
    } else {
        /* many distinct keys: linear prefix over the full range */
        uint32_t acc = 0;
        for (int key = 0; key < buckets; key++) {
            starts[key] = acc;
            acc += counts[key];
        }
    }
    for (int i = 0; i < n; i++) {
        uint32_t key = S.batch.q_key[i];
        order[starts[key]++] = (uint32_t)i;
    }
    for (int i = 0; i < ntouched; i++)
        counts[touched[i]] = 0; /* O(used) clear; invariant: all zero */

order_ready:
    /* BOTH PATHS ARRIVE HERE with S.batch.q_order holding the same bytes. That
     * is the point of the label: everything below - the upload diff, the pass
     * spans, the draws - is shared, so the two sorts cannot drift apart in what
     * they do AFTER ordering. Only the ordering itself differs in code. */
    ;

    /* UPLOAD ONLY WHAT CHANGED.
     *
     * This used to gather the whole batch into a staging array and
     * glBufferSubData the entire VBO EVERY frame. That was not just wasted work:
     * it is what made compute-produced geometry impossible, because a vertex
     * written by a kernel into the VBO was overwritten by the CPU copy before it
     * was ever drawn (measured - the device-side copy drew nothing). The
     * reorder was applied to the VERTICES because the draw used a fixed identity
     * index buffer.
     *
     * Now the reorder lives in the INDEX BUFFER, where it belongs: VBO slot N
     * holds quad N for as long as that slot exists, and draw order is a sequence
     * of indices. Consequences, all of them the point of the change:
     *
     *   - CPU pushes upload only the slots they wrote (tracked in `dirty`).
     *   - GPU-produced slots are never uploaded at all; the kernel already wrote
     *     them, and `q_gpu` records that so the uploader skips them.
     *   - The index buffer is uploaded only when the order actually differs from
     *     what the GPU holds, and then only the changed first index.
     */
    glBindVertexArray(S.vao);
    glBindBuffer(GL_ARRAY_BUFFER, S.vbo);

    /* 1. vertices: contiguous runs of dirty, non-GPU slots */
    if (S.batch.dirty_count > 0) {
#ifndef AME_GL_DIRECT
        if (S.vbo_mapped && S.vbo_fence) {
            GLsync sync = (GLsync)S.vbo_fence;
            GLenum wr = GL_TIMEOUT_EXPIRED;
            while (wr == GL_TIMEOUT_EXPIRED)
                wr = glClientWaitSync_(sync, GL_SYNC_FLUSH_COMMANDS_BIT,
                                       1000000000ULL);
            glDeleteSync_(sync);
            S.vbo_fence = NULL;
            /* Only ALREADY_SIGNALED / CONDITION_SATISFIED prove GPU completion;
             * on GL_WAIT_FAILED fall back to a synchronous drain before writing
             * into the shared persistent mapping. */
            if (wr != GL_ALREADY_SIGNALED && wr != GL_CONDITION_SATISFIED) {
                ame_set_error(AME_ERR_PLATFORM,
                              "render: glClientWaitSync failed; draining with glFinish");
                glFinish();
            }
        }
#endif
        sort_u32(S.batch.dirty, S.batch.dirty_count);
        int i = 0;
        while (i < S.batch.dirty_count) {
            uint32_t slot = S.batch.dirty[i];
            if (S.batch.q_gpu[slot]) { i++; continue; }
            int j = i + 1;
            /* a contiguous run of dirty slots uploads in one call */
            while (j < S.batch.dirty_count
                   && S.batch.dirty[j] == S.batch.dirty[j - 1] + 1
                   && !S.batch.q_gpu[S.batch.dirty[j]])
                j++;
            size_t first_byte = (size_t)slot * 4u * sizeof(rp_vertex);
            size_t nbytes = (size_t)(S.batch.dirty[j - 1] - slot + 1) * 4u
                            * sizeof(rp_vertex);
            vbo_write(first_byte, nbytes, &S.batch.verts[(size_t)slot * 4u]);
            i = j;
        }
    }

    /* 2. index buffer: the draw order, uploaded only where it changed */
    {
        /* build the order's index list, then diff it against what the GPU has.
         * S.batch.idx is the CPU mirror of the bound buffer. */
        uint32_t *want = S.batch.want_idx;
        int need = n * 6;
        for (int k = 0; k < n; k++) {
            uint32_t q = order[k];
            uint32_t *d = &want[k * 6];
            d[0] = q * 4 + 0; d[1] = q * 4 + 1; d[2] = q * 4 + 2;
            d[3] = q * 4 + 0; d[4] = q * 4 + 2; d[5] = q * 4 + 3;
        }
        /* first place the two sequences differ */
        int first_diff = -1;
        for (int k = 0; k < need; k++) {
            if (S.batch.idx[k] != want[k]) { first_diff = k; break; }
        }
        if (first_diff >= 0) {
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, S.ibo);
            glBufferSubData(GL_ELEMENT_ARRAY_BUFFER,
                            (GLintptr)(sizeof(uint32_t) * (size_t)first_diff),
                            (GLsizeiptr)(sizeof(uint32_t)
                                         * (size_t)(need - first_diff)),
                            &want[first_diff]);
            memcpy(&S.batch.idx[first_diff], &want[first_diff],
                   sizeof(uint32_t) * (size_t)(need - first_diff));
        }
    }

    /* per-pass spans: order[] is pass-major, so each pass owns one
     * contiguous span of the draw order */
    {
        int i = 0;
        while (i < n) {
            int pass = S.batch.q_pass[order[i]];
            int j = i + 1;
            while (j < n && S.batch.q_pass[order[j]] == pass)
                j++;
            S.passes[pass].span_first = i;
            S.passes[pass].span_count = j - i;
            i = j;
        }
    }

    glActiveTexture(GL_TEXTURE0);

    /* DEPTH PASS: the shadow source pass's span through the light VP;
     * unlit (UI) vertices collapse outside clip = never cast */
    S.shadow_armed = false;
    if (S.shadow_on && S.shadow_pass >= 0) {
        int src = S.passes[S.shadow_pass].src;
        if (src >= 0 && src < S.pass_count
            && S.passes[src].span_count > 0 && shadow_target_ensure()) {
            GLint prev_fb, prev_depthfunc = GL_LEQUAL;
            glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prev_fb);
            glBindFramebuffer(GL_FRAMEBUFFER, S.shadow_fbo);
            /* the shadow depth texture sits bound on unit 1 "for life":
             * unbind it while its own FBO is the draw target, else the
             * draw samples the attachment being written (feedback loop:
             * WebGL errors and skips the draw, desktop is silent UB). */
            glActiveTexture(GL_TEXTURE1);
            glBindTexture(GL_TEXTURE_2D, 0);
            glActiveTexture(GL_TEXTURE0);
            glViewport(0, 0, S.shadow_res, S.shadow_res);
            glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
            glDisable(GL_BLEND);
            glEnable(GL_DEPTH_TEST);
            /* the caster compare is LEQUAL, and it is SAVED rather than
             * assumed: a pass that ran before this one may have set it to
             * GL_LESS or GL_ALWAYS through .depthfunc, and this branch used
             * to set the default and never put back whatever it found (audit
             * #7 - the invariant was real, the guarantee was implicit). */
            glGetIntegerv(GL_DEPTH_FUNC, &prev_depthfunc);
            glDepthFunc(GL_LEQUAL);
            glClear(GL_DEPTH_BUFFER_BIT);
            rp_pass *DP = &S.passes[S.shadow_pass];
            glUseProgram(DP->prog);
            glUniformMatrix4fv(DP->u_svp, 1, GL_FALSE, S.svp.m);
            draw_span(S.passes[src].span_first, S.passes[src].span_count);
            glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
            glDepthFunc((GLenum)prev_depthfunc);
            restore_frame_blend_state();
            if (!S.live.depth_test)
                glDisable(GL_DEPTH_TEST);
            /* re-arm the shadow sampler for the main passes below */
            glActiveTexture(GL_TEXTURE1);
            glBindTexture(GL_TEXTURE_2D, S.shadow_tex);
            glActiveTexture(GL_TEXTURE0);
            glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)prev_fb);
            glViewport(0, 0, S.vw, S.vh);
            S.shadow_armed = true;
        }
    }
    drawn_quads = n;
    }
skip_batch:
    /* draw every non-empty pass in draw order (ranges grouped by texture), and
     * still clear any empty pass whose app target asked for a clear */
    for (int di = 0; di < S.draw_count; di++) {
        int h = S.draw_seq[di];
        const rp_pass *P = &S.passes[h];
        if (P->span_count == 0) {
            if (P->target > 0
                && (P->clear == AME_RP_CLEAR_COLOR
                    || P->clear == AME_RP_CLEAR_DEPTH
                    || P->clear == AME_RP_CLEAR_ALL)
                && !target_touched_earlier(di, P->target)) {
                bind_pass_target(h);
            }
            continue;
        }
        bind_pass_target(h);
        pass_arm(h);
        pass_state_apply(h);
        draw_span(P->span_first, P->span_count);
        pass_state_restore(h);
    }
    /* drawn_quads, not n: when the batch was skipped (a refused pipeline sort)
     * nothing was drawn, and reporting n would tell the debug counters a frame
     * rendered that did not. */
    S.quads = drawn_quads;
#ifndef AME_GL_DIRECT
    if (S.vbo_mapped && drawn_quads > 0 && glFenceSync_) {
        if (S.vbo_fence)
            glDeleteSync_((GLsync)S.vbo_fence);
        S.vbo_fence = (void *)glFenceSync_(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        if (!S.vbo_fence) {
            ame_set_error(AME_ERR_PLATFORM,
                          "render: glFenceSync returned NULL; draining with glFinish");
            glFinish();
        }
    }
#endif
    /* every pass has drawn: put the frame's own target back, whatever the
     * last pass chose. Without this, a frame whose final pass drew into an
     * app target would leave THAT bound, and rp_end_frame's compose (or the
     * next begin_frame's present_fbo capture) would go to the wrong place. */
    if (S.frame_fbo_pass >= 0) {
        glBindFramebuffer(GL_FRAMEBUFFER, FRAME_TARGET_FBO());
        glViewport(0, 0, S.vw, S.vh);
        S.frame_fbo_pass = -1;
    }
    if (S.post_pass >= 0 || S.live.srgb) {
        /* compose: into the active present target (if any, so the present
         * blit or manual readback sees the post-processed frame) or directly
         * to the default/host framebuffer; no depth, no blend; the fullscreen
         * triangle is exactly the offscreen image at identity settings
         * (u_tint=1, u_vig=0)
         *
         * sRGB (docs/color.txt): with the pipeline on and NO app POST pass,
         * the engine's own present program (the POST module at identity
         * settings) runs here instead - the module's AME_SRGB branch is the
         * ONE encode point of the frame, so the rule does not change whether
         * or not the app composites. */
        GLuint prog = S.post_pass >= 0 ? S.passes[S.post_pass].prog
                                       : S.pr_prog;
        GLint u_ptex = S.post_pass >= 0 ? S.u_ptex : S.pr_u_ptex;
        GLint u_ptint = S.post_pass >= 0 ? S.u_ptint : S.pr_u_ptint;
        GLint u_pvig = S.post_pass >= 0 ? S.u_pvig : S.pr_u_pvig;
        GLint u_dst = S.post_pass >= 0 ? S.u_dst_srgb : S.pr_u_dst_srgb;
        GLuint compose_fb = S.present_active
                                ? S.target_fbo[S.present_target]
                                : (GLuint)S.present_fbo;
        glBindFramebuffer(GL_FRAMEBUFFER, compose_fb);
        glViewport(0, 0, S.vw, S.vh);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_BLEND);
        glUseProgram(prog);
        /* #248 item 2: an app target is GL_SRGB8_ALPHA8 under the sRGB
         * pipeline and the hardware encodes on write - the shader's own
         * encode must stand down there or the frame comes out
         * srgb(srgb(linear)). The window (and any GL_RGBA8 destination)
         * keeps the shader as the one encode point. (-1 uniform location
         * = a non-sRGB build, where the whole branch is compiled out.) */
        glUniform1i(u_dst, S.present_active && S.live.srgb && !S.live.gles ? 1 : 0);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, S.scene_tex);
        glUniform1i(u_ptex, 0);
        /* the app's POST pass owns S.post_tint/S.post_vig; the engine's
         * present pass is IDENTITY (docs/color.txt: one encode point, no
         * effect) - S.post_tint is BSS-zero without an app post pass and
         * must never be read here */
        static const float identity_tint[3] = { 1, 1, 1 };
        const float *tint_src = S.post_pass >= 0 ? (const float *)S.post_tint
                                                 : identity_tint;
        float tint_lin[3];
        const float *tint = S.live.srgb ? srgb_to_lin3(tint_lin, tint_src)
                                        : tint_src;
        glUniform3fv(u_ptint, 1, tint);
        glUniform1f(u_pvig, S.post_pass >= 0 ? S.post_vig : 0.0f);
        glBindVertexArray(S.post_pass >= 0 ? S.post_vao : S.pr_vao);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glBindVertexArray(0);
        /* restore pipeline state for the next begin_frame */
        glUseProgram(S.passes[0].prog);
        if (S.live.depth_test)
            glEnable(GL_DEPTH_TEST);
        restore_frame_blend_state();
    }
    /* PRESENT THE FRAME FROM AN APP TARGET (audit #8).
     *
     * rp_present_target(t, mode) says "the frame's own pixels live in target
     * t; put them on the real drawable". The platform layer never needs to
     * know what a target is: it binds the window before rp_begin_frame and
     * swaps after rp_end_frame, exactly as before, and this blit happens in
     * between. That is the whole point of doing it here rather than teaching
     * app_sdl.c, app_web.c and Android about FBOs - the "what is the window"
     * answer stays a platform question with ONE fixed shape (a bound FBO),
     * while "what goes on it" becomes a renderer question.
     *
     * glBlitFramebuffer is GL 3.0 core AND GLES3 core, so this is the same
     * call on desktop, WebGL2 and Android; NEAREST because the sizes are
     * required equal (rp_present_target refuses a mismatch), so the filter
     * cannot change any pixel. Colour only: the window's depth buffer was
     * never readable by the app and presenting a colour image does not need
     * it. */
    if (S.present_active && S.present_mode != AME_RP_PRESENT_MANUAL) {
        /* BYTE-PRESERVING COPY (GL 4.6 §18.3.1): a blit from an sRGB
         * source DECODES on read while FRAMEBUFFER_SRGB is enabled, and
         * encodes again if the draw side is sRGB - so the same call is raw
         * on some drivers (NVIDIA) and converting on others (Mesa 25).
         * The contract of rp_present_target is "the window shows exactly
         * the same bytes as the app's target": toggle the enable around
         * the copy so the conversion is OFF on every desktop driver. GLES
         * has no such enable (blits there convert unconditionally) and is
         * served by the compose encoding instead (u_dst_srgb stays 0). */
        if (S.live.srgb && !S.live.gles)
            glDisable(GL_FRAMEBUFFER_SRGB);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, S.target_fbo[S.present_target]);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, (GLuint)S.present_fbo);
        glBlitFramebuffer(0, 0, S.vw, S.vh, 0, 0, S.vw, S.vh,
                          GL_COLOR_BUFFER_BIT, GL_NEAREST);
        glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)S.present_fbo);
        if (S.live.srgb && !S.live.gles)
            glEnable(GL_FRAMEBUFFER_SRGB);
        S.presented_frames++;
    } else if (S.present_active && S.present_mode == AME_RP_PRESENT_MANUAL) {
        /* the frame IS in the app's target; the app blits it out itself */
        glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)S.present_fbo);
    }
}

int rp_push_mesh(const ame_rp_mesh *m) {
    if (!S.inited) {
        ame_set_error(AME_ERR_NOT_INITIALIZED,
                      "call rp_init before pushing meshes");
        return 0;
    }
    if (!m || !m->verts || !m->idx || m->idx_count < 3 || m->vert_count <= 0) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "mesh requires vertices, indices, and at least one triangle");
        return 0;
    }
    if (!cam_ok_for_draw("render"))
        return 0;
    int tex = m->tex;
    if (tex > 0 && tex < S.target_cap && S.target_fbo[tex]
        && S.target_kind[tex] == AME_RP_TARGET_DEPTH_ONLY) {
        ame_set_error(AME_ERR_TEXTURE_FORMAT,
                      "a DEPTH_ONLY render target cannot be sampled as a "
                      "mesh texture (bind it as a sampler in a CUSTOM pass)");
        return 0;
    }
    if (tex < 0 || tex >= S.tex_count || !S.tex[tex])
        tex = 0;
    const float *M = m->xform;
    /* packed tint once per MESH (not per tri): same bytes out */
    uint8_t mcr = col_byte(m->tint[0]), mcg = col_byte(m->tint[1]);
    uint8_t mcb = col_byte(m->tint[2]), mca = col_byte(m->tint[3]);
    uint8_t mlayer = layer_clamp(m->layer);
    int pass = S.cur_pass;
    uint32_t mkey = (uint32_t)pass * (S.pages * S.layer_cap)
                  + (uint32_t)tex * S.layer_cap + mlayer;
    int tris = 0;
    for (int i = 0; i + 2 < m->idx_count; i += 3) {
        if (S.batch.quad_count >= S.batch.quad_cap) {
            ame_set_error(AME_ERR_BATCH_FULL, "render batch filled while pushing a mesh");
            break;
        }
        unsigned int ix[3] = { m->idx[i], m->idx[i + 1], m->idx[i + 2] };
        /* audit fix: a malformed baked asset (out-of-range index) must
         * not read past the vertex array - skip the bad triangle */
        if (ix[0] >= (unsigned)m->vert_count
            || ix[1] >= (unsigned)m->vert_count
            || ix[2] >= (unsigned)m->vert_count) {
            ame_set_error(AME_ERR_INVALID_ARGUMENT,
                          "mesh index is outside the vertex array");
            continue;
        }
        int q = S.batch.quad_count++;
        S.batch.q_gpu[q] = 0;
        batch_mark_dirty(q);
        rp_vertex *v = &S.batch.verts[q * 4];
        for (int k = 0; k < 4; k++) {
            /* k=3 repeats v0: the 4th index triangle is degenerate */
            const ame_mesh_vert *mv = &m->verts[ix[k < 3 ? k : 0]];
            float p[3] = { mv->pos[0], mv->pos[1], mv->pos[2] };
            float n[3] = { mv->nrm[0], mv->nrm[1], mv->nrm[2] };
            if (M) { /* column-major: out = M[:3,:3]*p + M[:3,3] */
                float tp[3], tn[3];
                for (int r2 = 0; r2 < 3; r2++) {
                    tp[r2] = M[r2] * p[0] + M[4 + r2] * p[1]
                           + M[8 + r2] * p[2] + M[12 + r2];
                    tn[r2] = M[r2] * n[0] + M[4 + r2] * n[1]
                           + M[8 + r2] * n[2];
                }
                p[0] = tp[0]; p[1] = tp[1]; p[2] = tp[2];
                n[0] = tn[0]; n[1] = tn[1]; n[2] = tn[2];
            }
            v[k].pos[0] = p[0]; v[k].pos[1] = p[1]; v[k].pos[2] = p[2];
            v[k].nrm[0] = n[0]; v[k].nrm[1] = n[1]; v[k].nrm[2] = n[2];
            v[k].uv[0] = mv->uv[0];
            v[k].uv[1] = mv->uv[1];
            v[k].col[0] = mcr;
            v[k].col[1] = mcg;
            v[k].col[2] = mcb;
            v[k].col[3] = mca;
            v[k].layer = m->layer;
            v[k].lit = S.stamp_lit; /* lit only under rp_set_lit(1) */
        }
        S.batch.q_pass[q] = (uint8_t)pass;
        S.batch.q_tex[q] = (uint16_t)tex;
        S.batch.q_layer[q] = mlayer;
        S.batch.q_key[q] = mkey;
        tris++;
    }
    return tris;
}

/* --- post pass uniforms ----------------------------------------------------- */

void rp_post(const ame_rp_post *p) {
    if (!S.inited || !p)
        return;
    S.post_tint[0] = p->tint[0];
    S.post_tint[1] = p->tint[1];
    S.post_tint[2] = p->tint[2];
    S.post_vig = p->vignette < 0 ? 0 : p->vignette;
}

/* world_y_up px of the view's TOP-LEFT corner (named: this is the corner a
 * px_y_down caller means by "the window's (0,0)"). Lower-left lives in
 * camera_world_origin_y_up. */
void rp_screen_origin_y_up(float *ox, float *oy) {
    if (!S.inited) {
        ame_set_error(AME_ERR_NOT_INITIALIZED,
                      "call rp_init before querying screen origin");
        if (ox) *ox = 0.0f;
        if (oy) *oy = 0.0f;
        return;
    }
    /* The canonical mapping is the ORTHO2D one: world_y_up px of the view's
     * top-left corner. On a PERSP3D camera there is no such corner - the view
     * is a frustum, and what "the window's (0,0)" means depends on the depth
     * you mean it at. camera_world_top_left_y_up does not test kind and would
     * happily return an ortho box derived from perspective fields:
     *
     *     measured, pos (0,3.2,3.4) look (0,0,0) fov 50 @ 800x600:
     *       camera_world_top_left_y_up -> (x  -400.0, y   303.2)
     *       true view height at the look depth  -> ~4.354
     *
     * That is a factor of ~70, and six call sites (text, sprite_screen, the
     * editor's caret, raymarch, a test) were silently given it. Rather than
     * invent a meaning, refuse: a 2D anchor does not exist under perspective.
     * The zeroed out-params are the documented failure shape for every other
     * query in camera.h. */
    if (S.has_cam && S.cam.kind == AME_CAM_PERSP3D) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "rp_screen_origin_y_up: a px_y_down screen anchor is an "
                      "ORTHO2D concept; this camera is PERSP3D (use "
                      "camera_screen_ray for picking)");
        if (ox) *ox = 0.0f;
        if (oy) *oy = 0.0f;
        return;
    }
    /* delegates to the camera's canonical mapping: build/origin/pick
     * can never disagree (they once did, by half a pixel) */
    camera_world_top_left_y_up(&S.cam, ox, oy);
}

bool rp_read_pixels(uint8_t *rgba_out, int w, int h) {
    if (!S.inited) {
        ame_set_error(AME_ERR_NOT_INITIALIZED,
                      "call rp_init before reading pixels");
        return false;
    }
    if (!rgba_out || w <= 0 || h <= 0) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "readback requires an output buffer and positive dimensions");
        return false;
    }
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba_out);
    /* flip rows to top-down */
    for (int y = 0; y < h / 2; y++) {
        uint8_t *a = rgba_out + (size_t)y * (size_t)w * 4;
        uint8_t *b = rgba_out + (size_t)(h - 1 - y) * (size_t)w * 4;
        for (int x = 0; x < w * 4; x++) {
            uint8_t t = a[x]; a[x] = b[x]; b[x] = t;
        }
    }
    return true;
}

/* the caps this session actually runs with (resolved once, in rp_init).
 * Read-only: an app that wants different numbers passes them in the
 * descriptor and inits again. */
/* ------------------------------------------------------------------ */
/* compute passes: storage buffers + dispatch (docs/compute.txt)       */
/* ------------------------------------------------------------------ */
/* Design rules this follows, each with a reason:
 *
 *  - STORAGE BUFFERS LIVE IN THEIR OWN REGISTRY, not the texture one. A
 *    texture id in the draw path means "sample this"; a storage buffer must
 *    never be sampled, and letting the two share a namespace is how an app
 *    ends up pushing a sprite whose texture is a SSBO.
 *  - EVERY ENTRY POINT REFUSES when compute is absent, with
 *    AME_ERR_UNSUPPORTED. Silently doing nothing would leave an app that
 *    forgot to check rp_caps() running on stale CPU state with no symptom.
 *  - THE DISPATCH IS ALWAYS THE SAME FOR THE SAME count/block. No map-and-
 *    round-up on the device, no "as many groups as fit": reproducibility
 *    depends on the dispatch being a function of the data shape alone.
 *  - READBACK IS A SYNC AND IS DOCUMENTED AS ONE. It exists so GPU state can
 *    be OBSERVED (tracking, golden comparison, debugging) - the user's point
 *    that GPU logic is trackable only holds if there is a way to look at it.
 *    Per-frame readback would cost more than the CPU loop it replaces, and
 *    the header says so.
 */
/* GL 4.3 enums used by the compute path. The GLES3/WebGL2/Apple headers this
 * file builds against predate compute entirely, and on those targets the
 * capability is false anyway - but the symbols still have to COMPILE, because
 * the storage-buffer functions are ordinary code that simply refuses at
 * runtime. Hardcoding the spec values is what lets one implementation serve
 * every target instead of growing an #ifdef per function. */
#ifndef GL_SHADER_STORAGE_BUFFER
#define GL_SHADER_STORAGE_BUFFER 0x90D2
#endif
/* GLES3 headers name neither; both are core in every desktop GL this targets. */
#ifndef GL_COPY_READ_BUFFER
#define GL_COPY_READ_BUFFER  0x8F36
#endif
#ifndef GL_COPY_WRITE_BUFFER
#define GL_COPY_WRITE_BUFFER 0x8F37
#endif
#ifndef GL_TEXTURE_2D
#define GL_TEXTURE_2D 0x0DE1
#endif
#ifndef GL_RGBA32F
#define GL_RGBA32F 0x8814
#endif
#ifndef GL_RGBA8
#define GL_RGBA8 0x8058
#endif
#ifndef GL_READ_WRITE
#define GL_READ_WRITE 0x88BA
#endif
#ifndef GL_COMPUTE_SHADER
#define GL_COMPUTE_SHADER 0x91B9
#endif
#ifndef GL_ALL_BARRIER_BITS
#define GL_ALL_BARRIER_BITS 0xFFFFFFFFu
#endif

#define RP_COMPUTE_BUFFERS 32

typedef struct {
    GLuint id;
    size_t bytes;
} rp_storage_buf;

static struct {
    rp_storage_buf buf[RP_COMPUTE_BUFFERS];
    GLuint prog_cache[8];
    char  *prog_src[8];        /* owned copy of kernel source for cache lookup */
    int prog_count;
} C;

static bool compute_ready(void) {
    return S.inited && g_compute_ok;
}

/* Find or create the buffer entry; -1 if the handle is not live. */
static int cbuf_index(int handle) {
    if (handle <= 0 || handle > RP_COMPUTE_BUFFERS)
        return -1;
    if (!C.buf[handle - 1].id)
        return -1;
    return handle - 1;
}


/* ======================================================================== */
/* the batch sort as a pipeline - docs/compute_geometry.txt precondition (b) */
/* ======================================================================== */
/*
 * The counting sort the draw path runs is three phases (COUNT, SCAN, SCATTER).
 * This is the same three phases, with the phases that have no ordering
 * dependency moved to kernels and the one that does left on the CPU, and the
 * result checked to be IDENTICAL - not merely valid.
 *
 * THE EQUIVALENCE TRICK. A GPU histogram needs the buckets cleared before it
 * runs, and the obvious way to do that (a clear kernel, then a count kernel)
 * costs two dispatches and a barrier. Instead the COUNT kernel is
 * self-clearing:
 *
 *     if (atomicCompSwap(bucket, 0u, 1u) == 0u)      // first arrival
 *         bucket = 1u + bucket;                      // stashes 1
 *     ...
 *     c = atomicAdd(bucket, 1u) - 1u;                // 1..n, then n+1
 *
 * so a bucket ends holding (count + 1) and needs no prior clear. The CPU then
 * reads (count + 1) - 1 and STORES ZERO, which is exactly the state the CPU
 * count phase leaves its workspace in. The buffers therefore need no clearing
 * between frames and the result is bit-identical to the CPU path rather than
 * coincidentally equal.
 *
 * THE PHASE THAT DID NOT MOVE, AND WHY. The scatter is `order[starts[key]++]
 * = i`. Two quads sharing a key must take distinct slots in ARRIVAL order, and
 * that is the definition of a stable sort. A parallel version either uses an
 * atomic (which hands out slots in whatever order the invocations happen to
 * run - not arrival order) or a per-element secondary sort. Both change which
 * of two same-key quads is drawn first, which changes the pixels on any
 * transparent geometry. It stays on the CPU, and rp_sort_batch_caps() says so
 * rather than pretending.
 */

/* The app owns this cap: overridable at compile time, refused loudly. The
 * default matches RP_MAX_DEFAULT-ish scale, not the bucket ceiling - a sort
 * workspace sized for the WORST case would be larger than most frames' batch. */
#ifndef RP_SORT_MAX_ELEMENTS
#define RP_SORT_MAX_ELEMENTS (1 << 20)
#endif

typedef struct {
    int      count;        /* elements the workspace holds */
    int      buckets;      /* buckets the workspace holds */
    int      keys_buf;     /* GPU: the key array, written by the caller */
    int      hist_buf;     /* GPU: histogram, never needs clearing */
    bool     prepared;
    /* The key staging array. rp_compute_write refuses a size mismatch, and a
     * batch SMALLER than the prepared workspace is legitimate (a light frame),
     * so the used prefix is copied into a full-size stage and uploaded whole.
     * The tail is never read: the kernel guards `i >= u0`. */
    uint32_t *stage;
    /* The count kernel source is built once and held, because it is templated
     * on block_x and the workspace size - and because the compute program cache
     * keys on the source POINTER, so a stack array would collide (measured:
     * two different kernels sharing an address reuse the first program). */
    /* Same reason as `stage`, for the histogram: read_back and write both
     * demand the buffer's exact size, so the workspace is read whole and the
     * used prefix taken out of it. */
    uint32_t *hist_stage;
    char    *count_src;
    /* THE SCAN (phase 2). A bucket-exclusive prefix sum over the histogram.
     *
     * The kernel is a WORKGROUP-BLOCKED scan with chaining: each workgroup
     * scan-includes its block, writes its total, and the LAST workgroup then
     * adds the exclusive prefix of the block totals across. Doing it in one
     * dispatch is what keeps it deterministic - the alternative (a second
     * dispatch per level) works too but multiplies the sync points for no gain
     * at these sizes.
     *
     * block_sums holds one uint per workgroup: ceil(buckets / SCAN_BLOCK). */
    int      scan_block_sums_buf;
    /* THE SCAN GETS ITS OWN BUCKET BUFFER. Sharing hist_buf looked tempting and
     * is a trap: the count kernel ADDS into the histogram (that is what makes it
     * self-clearing), so it depends on hist_buf being all zeros on entry - and
     * the scan leaves OFFSETS there. Measured consequence of the sharing: the
     * second frame's counts came back as offsets-plus-counts, the scatter wrote
     * outside order[], and a stable-sort test segfaulted in draw_span. A separate
     * buffer keeps each phase's invariant local instead of documenting a rule
     * two phases must agree on. */
    int      scan_buf;
    int      scan_blocks;
    char    *scan_src[3];   /* local scan, block sums, apply offsets */
    bool     last_run_on_gpu;
} rp_sort_ws;

static rp_sort_ws g_sort;

ame_rp_sort_caps rp_sort_batch_caps(void) {
    ame_rp_sort_caps c = { 0 };
    c.max_elements = RP_SORT_MAX_ELEMENTS;
    size_t ws_bytes = g_sort.prepared
        ? ((size_t)g_sort.count + (size_t)g_sort.buckets) * sizeof(uint32_t)
        : 0u;
    c.workspace_bytes = ws_bytes > (size_t)INT_MAX ? INT_MAX : (int)ws_bytes;
    /* The count kernel exists only where compute does, and only once prepare()
     * has allocated the buffers it writes into. Reporting true with no buffers
     * would be a capability claim the next call cannot honour. */
    /* BOTH phases must name their own buffers. prepared alone is not enough:
     * a partial allocation (the GPU buffers failed, the CPU path is live) would
     * otherwise report count_on_gpu = true and the next call would refuse -
     * a capability claim the next call cannot honour. */
    c.count_on_gpu = g_sort.prepared && rp_caps()->compute_available
                  && g_sort.keys_buf > 0 && g_sort.hist_buf > 0;
    /* The scan needs its own buffer for the per-block totals, so it is live only
     * when that allocated. Stated, not implied: a caller reading these knows
     * exactly which phases ran. The scatter is ALWAYS false - an unordered
     * scatter draws a different picture. */
    c.scan_on_gpu = g_sort.prepared && rp_caps()->compute_available
                 && g_sort.scan_block_sums_buf > 0 && g_sort.scan_buf > 0
                 && g_sort.scan_src[0] != NULL
                 && g_sort.scan_src[1] != NULL && g_sort.scan_src[2] != NULL;
    c.scatter_on_gpu = false;
    return c;
}

void rp_sort_batch_release(void) {
    if (g_sort.keys_buf > 0) rp_compute_buffer_free(g_sort.keys_buf);
    if (g_sort.hist_buf > 0) rp_compute_buffer_free(g_sort.hist_buf);
    if (g_sort.scan_block_sums_buf > 0)
        rp_compute_buffer_free(g_sort.scan_block_sums_buf);
    if (g_sort.scan_buf > 0)
        rp_compute_buffer_free(g_sort.scan_buf);
    /* NO free(count_src) / free(scan_src[]) HERE: since #179 both point into
     * static invariant buffers, precisely so the program cache's
     * pointer-identity keys stay valid across re-prepares. Freeing them would be
     * a free of static storage. (elem_buf is gone too - #163 removed the SSBO
     * that was allocated, uploaded to by nothing, and only ever freed.) */
    free(g_sort.stage);
    free(g_sort.hist_stage);
    memset(&g_sort, 0, sizeof g_sort);
}

/* Workgroup width for the count kernel. Fixed rather than app-sized because it
 * is a performance knob with no correctness meaning - unlike the dispatch grid,
 * which the app states. */
#define RP_SORT_BLOCK 64

/* Build the count kernel. Emitted as source text because the workgroup width is
 * baked into the `layout(local_size_x = ...)` line, and the value has to be the
 * same one the dispatch uses or the last workgroup reads past the batch. */
static bool sort_build_count_src(void) {
    static const char *body =
        "layout(local_size_x = %d) in;\n"
        "layout(std430, binding = 0) buffer Keys { uint k[]; };\n"
        "layout(std430, binding = 2) buffer Out  { uint o[]; };\n"
        "uniform int u0;   /* element count */\n"
        "uniform int u1;   /* bucket count  */\n"
        "void main()\n"
        "{\n"
        "    int i = int(gl_GlobalInvocationID.x);\n"
        "    if (i >= u0) return;\n"
        "    uint key = k[i];\n"
        "    if (key >= uint(u1)) return;\n"
        "    /* SELF-CLEARING. The first arrival swaps 0 -> 1, planting the seed;\n"
        "     * every arrival then adds 1, so a bucket ends at (count + 1). The\n"
        "     * CPU side subtracts the 1 and stores 0, which is exactly the state\n"
        "     * a CPU count phase leaves - so no clear pass exists, and two runs in\n"
        "     * a row cannot differ.\n"
        "     *\n"
        "     * The compare-swap's RESULT IS DISCARDED ON PURPOSE. Storing it back\n"
        "     * would write a stale value over a concurrent increment, which is a\n"
        "     * lost count that only shows up under contention. */\n"
        "    atomicCompSwap(o[key], 0u, 1u);\n"
        "    atomicAdd(o[key], 1u);\n"
        "}\n";
    static char buf[1024];
    static bool built;
    if (!built) {
        int n = snprintf(buf, sizeof buf, body, RP_SORT_BLOCK);
        if (n <= 0 || (size_t)n >= sizeof buf) {
            ame_set_error(AME_ERR_OUT_OF_MEMORY, "sort: kernel source");
            return false;
        }
        built = true;
    }
    g_sort.count_src = buf;
    return true;
}

/* SCAN_BLOCK is the workgroup width for the scan: a power of two so the
 * up-sweep indices are shifts. */
#define RP_SCAN_BLOCK 256

/* THE SCAN, IN THREE DISPATCHES, AND WHY IT CANNOT BE ONE.
 *
 * starts[k] must be the number of elements in buckets BELOW k: an exclusive
 * prefix sum over up to ~65k buckets. The tempting single-dispatch design is
 * "each workgroup scans its block, workgroup 0 scans the block totals, everyone
 * offsets itself" - and it is WRONG, because GLSL's `barrier()` is
 * WORKGROUP-LOCAL. There is no global barrier inside a dispatch, so workgroup 0
 * would be reading block totals that other workgroups had not written yet. That
 * is a race, and a race here means a non-deterministic draw order - the exact
 * class of defect the whole stable-sort argument exists to prevent.
 *
 * So the phases are separate dispatches, with an engine memory barrier between
 * them, which IS a real ordering guarantee:
 *
 *   A  per-block local inclusive scan -> h[] gets the exclusive local result,
 *      s[w] gets the block total            (grid: one workgroup per block)
 *   B  exclusive scan over s[]             (grid: ONE workgroup)
 *   C  h[i] += s[block of i]               (grid: one workgroup per block)
 *
 * Cost: three dispatches over a small array. Correctness: total order at every
 * step, so two runs cannot differ.
 */
static bool sort_build_scan_src(void) {
    /* A: local exclusive scan within a block, plus the block total. */
    static const char *a_src =
        "layout(local_size_x = BLK) in;\n"
        "layout(std430, binding = 0) buffer Hist { uint h[]; };\n"
        "layout(std430, binding = 2) buffer Sums { uint s[]; };\n"
        "uniform int u0;   /* bucket count */\n"
        "shared uint tmp[BLK];\n"
        "void main()\n"
        "{\n"
        "    int w  = int(gl_WorkGroupID.x);\n"
        "    int lt = int(gl_LocalInvocationID.x);\n"
        "    int i  = w * BLK + lt;\n"
        "    uint v = (i < u0) ? h[i] : 0u;\n"
        "    tmp[lt] = v;\n"
        "    barrier();\n"
        "    for (int off = 1; off < BLK; off <<= 1) {\n"
        "        uint add = (lt >= off) ? tmp[lt - off] : 0u;\n"
        "        barrier();\n"
        "        tmp[lt] += add;\n"
        "        barrier();\n"
        "    }\n"
        "    if (lt == BLK - 1) s[w] = tmp[lt];\n"
        "    if (i < u0) h[i] = tmp[lt] - v;   /* exclusive within the block */\n"
        "}\n";
    /* B: exclusive scan over the block totals. ONE workgroup, looping, because
     * the block count can exceed any workgroup size - and a serial loop in one
     * invocation is a total order by construction. */
    static const char *b_src =
        "layout(local_size_x = 1) in;\n"
        "layout(std430, binding = 2) buffer Sums { uint s[]; };\n"
        "uniform int u0;   /* number of blocks */\n"
        "void main()\n"
        "{\n"
        "    if (gl_GlobalInvocationID.x != 0u) return;\n"
        "    uint acc = 0u;\n"
        "    for (int b = 0; b < u0; b++) { uint t = s[b]; s[b] = acc; acc += t; }\n"
        "}\n";
    /* C: add each block's predecessor total onto every bucket in it. */
    static const char *c_src =
        "layout(local_size_x = BLK) in;\n"
        "layout(std430, binding = 0) buffer Hist { uint h[]; };\n"
        "layout(std430, binding = 2) buffer Sums { uint s[]; };\n"
        "uniform int u0;   /* bucket count */\n"
        "void main()\n"
        "{\n"
        "    int w  = int(gl_WorkGroupID.x);\n"
        "    int lt = int(gl_LocalInvocationID.x);\n"
        "    int i  = w * BLK + lt;\n"
        "    if (i < u0) h[i] += s[w];\n"
        "}\n";
    /* a_src/b_src/c_src are string LITERALS, not variables, so the table is
     * built here rather than at file scope - a `static` initialiser needs
     * constant expressions and a string literal is one, but the local array of
     * pointers above is not. */
    static char bufs[3][1536];
    static bool built;
    if (!built) {
        const char *tmpls[3];
        tmpls[0] = a_src; tmpls[1] = b_src; tmpls[2] = c_src;
        for (int k = 0; k < 3; k++) {
            char *out = bufs[k];
            size_t cap = sizeof bufs[k];
            const char *in = tmpls[k];
            size_t o = 0;
            for (size_t r = 0; in[r]; ) {
                if (strncmp(in + r, "BLK", 3) == 0) {
                    int w = snprintf(out + o, cap - o, "%d", RP_SCAN_BLOCK);
                    if (w <= 0 || (size_t)w >= cap - o) {
                        ame_set_error(AME_ERR_OUT_OF_MEMORY,
                                      "sort: scan kernel source");
                        return false;
                    }
                    o += (size_t)w;
                    r += 3;
                } else {
                    if (o + 2 > cap) {
                        ame_set_error(AME_ERR_OUT_OF_MEMORY,
                                      "sort: scan kernel source");
                        return false;
                    }
                    out[o++] = in[r++];
                }
            }
            out[o] = '\0';
        }
        built = true;
    }
    for (int k = 0; k < 3; k++) g_sort.scan_src[k] = bufs[k];
    return true;
}

ame_error_code rp_sort_batch_prepare(int count, int bucket_count) {
    if (count <= 0 || bucket_count <= 0) {
        ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                       "rp_sort_batch_prepare: %d elements over %d buckets - "
                       "both must be > 0", count, bucket_count);
        return AME_ERR_INVALID_ARGUMENT;
    }
    if (count > RP_SORT_MAX_ELEMENTS) {
        ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                       "rp_sort_batch_prepare: %d elements exceeds "
                       "RP_SORT_MAX_ELEMENTS (%d). Raising the cap is an app "
                       "decision, not a silent truncation.",
                       count, RP_SORT_MAX_ELEMENTS);
        return AME_ERR_INVALID_ARGUMENT;
    }
    if ((size_t)bucket_count > (size_t)PTRDIFF_MAX / sizeof(uint32_t)) {
        ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                       "rp_sort_batch_prepare: %d buckets exceeds buffer limit",
                       bucket_count);
        return AME_ERR_INVALID_ARGUMENT;
    }
    bool want_gpu = rp_caps()->compute_available;
    if (g_sort.prepared && g_sort.count >= count && g_sort.buckets >= bucket_count
        && (!want_gpu || (g_sort.keys_buf > 0 && g_sort.hist_buf > 0)))
        return AME_ERR_OK;

    rp_sort_batch_release();
    g_sort.count = count;
    g_sort.buckets = bucket_count;

    if (!sort_build_count_src())
        return AME_ERR_OUT_OF_MEMORY;
    g_sort.stage = calloc((size_t)count, sizeof(uint32_t));
    g_sort.hist_stage = calloc((size_t)bucket_count, sizeof(uint32_t));
    if (!g_sort.stage || !g_sort.hist_stage) {
        rp_sort_batch_release();
        ame_set_error(AME_ERR_OUT_OF_MEMORY, "sort: key staging");
        return AME_ERR_OUT_OF_MEMORY;
    }

    if (want_gpu) {
        g_sort.keys_buf = rp_compute_buffer((size_t)count * sizeof(uint32_t));
        g_sort.hist_buf = rp_compute_buffer((size_t)bucket_count * sizeof(uint32_t));
        if (g_sort.keys_buf > 0 && g_sort.hist_buf > 0) {
            /* the histogram must START zero or the self-clearing trick has no
             * ground to stand on; this is the one clear it ever needs */
            uint32_t *z = calloc((size_t)bucket_count, sizeof(uint32_t));
            if (!z) {
                rp_sort_batch_release();
                ame_set_error(AME_ERR_OUT_OF_MEMORY, "sort: histogram seed");
                return AME_ERR_OUT_OF_MEMORY;
            }
            bool ok = rp_compute_write(g_sort.hist_buf, z,
                                       (size_t)bucket_count * sizeof(uint32_t));
            free(z);
            if (!ok) { rp_sort_batch_release(); return AME_ERR_OUT_OF_MEMORY; }
            /* the scan's per-block totals. Sized for ceil(buckets / BLOCK), and
             * allocated once here because the scan must not allocate inside the
             * dispatch path. */
            g_sort.scan_blocks = (bucket_count + RP_SCAN_BLOCK - 1) / RP_SCAN_BLOCK;
            g_sort.scan_block_sums_buf = rp_compute_buffer(
                (size_t)g_sort.scan_blocks * sizeof(uint32_t));
            g_sort.scan_buf = rp_compute_buffer(
                (size_t)bucket_count * sizeof(uint32_t));
            if (g_sort.scan_block_sums_buf <= 0 || g_sort.scan_buf <= 0
                || !sort_build_scan_src()) {
                /* not fatal: the COUNT still runs on the GPU and the scan stays
                 * on the CPU, which rp_sort_batch_caps reports honestly */
                if (g_sort.scan_block_sums_buf > 0) {
                    rp_compute_buffer_free(g_sort.scan_block_sums_buf);
                    g_sort.scan_block_sums_buf = 0;
                }
                if (g_sort.scan_buf > 0) {
                    rp_compute_buffer_free(g_sort.scan_buf);
                    g_sort.scan_buf = 0;
                }
                ame_log(AME_LOG_INFO,
                        "sort: scan workspace unavailable, phase 2 stays on the "
                        "CPU (phase 1 stays on the GPU)");
            }
        } else {
            /* Not an error: the CPU is the answer. But say so rather than
             * leaving a half-allocated workspace whose caps claim GPU. */
            if (g_sort.keys_buf > 0) rp_compute_buffer_free(g_sort.keys_buf);
            if (g_sort.hist_buf > 0) rp_compute_buffer_free(g_sort.hist_buf);
            g_sort.keys_buf = g_sort.hist_buf = 0;
        }
    }
    g_sort.prepared = true;
    return AME_ERR_OK;
}

ame_error_code rp_sort_batch_count(const uint32_t *keys, int count,
                                   uint32_t *starts, int bucket_count) {
    if (count <= 0 || !keys || !starts || bucket_count <= 0) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "rp_sort_batch_count: invalid count, bucket_count, or NULL pointer");
        return AME_ERR_INVALID_ARGUMENT;
    }
    if (count > g_sort.count || bucket_count > g_sort.buckets) {
        ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                       "rp_sort_batch_count: %d elements / %d buckets does not "
                       "fit the workspace (%d / %d) - call "
                       "rp_sort_batch_prepare first",
                       count, bucket_count, g_sort.count, g_sort.buckets);
        return AME_ERR_INVALID_ARGUMENT;
    }

    ame_rp_sort_caps caps = rp_sort_batch_caps();
    if (caps.count_on_gpu) {
        /* A key outside [0, buckets) would write outside the histogram in the
         * kernel, so it is refused HERE with the element named. The kernel is
         * defensive too, but a refusal on the CPU names which key was wrong. */
        for (int i = 0; i < count; i++) {
            if (keys[i] >= (uint32_t)bucket_count) {
                ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                               "rp_sort_batch_count: key %u at element %d is "
                               "outside the %d buckets",
                               keys[i], i, bucket_count);
                return AME_ERR_INVALID_ARGUMENT;
            }
        }
        memcpy(g_sort.stage, keys, (size_t)count * sizeof(uint32_t));
        if (rp_compute_write(g_sort.keys_buf, g_sort.stage,
                             (size_t)g_sort.count * sizeof(uint32_t))) {
            unsigned groups = ((unsigned)count + RP_SORT_BLOCK - 1u) / RP_SORT_BLOCK;
            ame_error_code rc = rp_compute_run(&(ame_rp_compute_desc){
                .count = count, .block_x = RP_SORT_BLOCK,
                .group_count = groups,
                .uniforms = { count, bucket_count }, .uniform_count = 2,
                .out_buf = g_sort.hist_buf
            }, g_sort.count_src, g_sort.keys_buf);
            if (rc == AME_ERR_OK) {
                uint32_t *hist = g_sort.hist_stage;
                if (!rp_compute_read_back(g_sort.hist_buf, hist,
                                          (size_t)g_sort.buckets * sizeof(uint32_t)))
                    return AME_ERR_PLATFORM;
                /* THE EQUIVALENCE: the kernel leaves (count + 1) per bucket, so the
                 * CPU subtracts the 1 and stores 0 - exactly the state a CPU count
                 * phase leaves behind. A second consecutive call therefore starts
                 * from what the first one started from, which the test checks by
                 * running the same batch three times.
                 *
                 * The store-back writes the WHOLE workspace because the upload
                 * requires it; the tail past `bucket_count` is already zero and
                 * stays zero, so it costs nothing but the copy. */
                for (int k = 0; k < bucket_count; k++) {
                    if (hist[k] == 0u) { starts[k] = 0u; continue; }
                    starts[k] = hist[k] - 1u;
                    hist[k] = 0u;
                }
                (void)rp_compute_write(g_sort.hist_buf, hist,
                                       (size_t)g_sort.buckets * sizeof(uint32_t));
                g_sort.last_run_on_gpu = true;
                /* starts[] now holds COUNTS, not offsets: the scan that turns them
                 * into offsets is the phase still on the CPU, and the caller's next
                 * step (see the header: starts is a first slot only AFTER a scan). */
                return AME_ERR_OK;
            }
        }
        /* A failed upload or dispatch is not a licence to return wrong counts:
         * fall through to the CPU, which is always correct. */
        g_sort.last_run_on_gpu = false;
    }

    /* CPU path: identical arithmetic, so the two agree bit for bit. */
    memset(starts, 0, (size_t)bucket_count * sizeof(uint32_t));
    for (int i = 0; i < count; i++) {
        uint32_t key = keys[i];
        if (key >= (uint32_t)bucket_count) {
            ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                           "rp_sort_batch_count: key %u at element %d is "
                           "outside the %d buckets", key, i, bucket_count);
            return AME_ERR_INVALID_ARGUMENT;
        }
        starts[key]++;
    }
    g_sort.last_run_on_gpu = false;
    return AME_ERR_OK;
}

/* The CPU scan, factored out so the fallback and the verification test run the
 * SAME arithmetic. Ascending, so it is the definition, not an approximation. */
static void sort_scan_cpu(uint32_t *starts, int bucket_count) {
    uint32_t acc = 0;
    for (int k = 0; k < bucket_count; k++) {
        uint32_t c = starts[k];
        starts[k] = acc;
        acc += c;
    }
}

ame_error_code rp_sort_batch_scan(uint32_t *starts, int bucket_count) {
    if (!starts || bucket_count <= 0) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "rp_sort_batch_scan: zero-sized request");
        return AME_ERR_INVALID_ARGUMENT;
    }
    if (bucket_count > g_sort.buckets) {
        ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                       "rp_sort_batch_scan: %d buckets exceeds the workspace "
                       "(%d) - call rp_sort_batch_prepare first",
                       bucket_count, g_sort.buckets);
        return AME_ERR_INVALID_ARGUMENT;
    }

    ame_rp_sort_caps caps = rp_sort_batch_caps();
    if (caps.scan_on_gpu) {
        /* The histogram buffer currently holds the COUNTS uploaded by
         * rp_sort_batch_count(). Both phases agree on that exchange format:
         * counts go up, offsets come down. */
        uint32_t *stage = g_sort.hist_stage;
        memcpy(stage, starts, (size_t)bucket_count * sizeof(uint32_t));
        if (bucket_count < g_sort.buckets)
            memset(stage + bucket_count, 0,
                   (size_t)(g_sort.buckets - bucket_count) * sizeof(uint32_t));
        if (!rp_compute_write(g_sort.scan_buf, stage,
                              (size_t)g_sort.buckets * sizeof(uint32_t)))
            return AME_ERR_OUT_OF_MEMORY;

        const int blocks = (bucket_count + RP_SCAN_BLOCK - 1) / RP_SCAN_BLOCK;
        if (blocks > g_sort.scan_blocks) {
            /* Can only happen if prepare() has not run for this size, which the
             * workspace check above already refused. Say it rather than writing
             * outside the block-sums buffer. */
            ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                           "rp_sort_batch_scan: %d blocks exceeds the %d "
                           "prepared", blocks, g_sort.scan_blocks);
            return AME_ERR_INVALID_ARGUMENT;
        }
        ame_error_code rc;
        /* buf is binding 0 (the histogram), out_buf is binding 2 (block sums) -
         * the same two bindings the kernels declare. */
        rc = rp_compute_run(&(ame_rp_compute_desc){
            .count = bucket_count, .block_x = RP_SCAN_BLOCK,
            .group_count = (unsigned)blocks,
            .uniforms = { bucket_count }, .uniform_count = 1,
            .out_buf = g_sort.scan_block_sums_buf
        }, g_sort.scan_src[0], g_sort.scan_buf);
        if (rc == AME_ERR_OK) {
            /* B: exclusive scan of the block totals, one workgroup. */
            rc = rp_compute_run(&(ame_rp_compute_desc){
                .count = blocks, .block_x = 1, .group_count = 1u,
                .uniforms = { blocks }, .uniform_count = 1,
                .out_buf = g_sort.scan_block_sums_buf
            }, g_sort.scan_src[1], g_sort.scan_buf);
        }
        if (rc == AME_ERR_OK) {
            /* C: fold the block offsets back in. */
            rc = rp_compute_run(&(ame_rp_compute_desc){
                .count = bucket_count, .block_x = RP_SCAN_BLOCK,
                .group_count = (unsigned)blocks,
                .uniforms = { bucket_count }, .uniform_count = 1,
                .out_buf = g_sort.scan_block_sums_buf
            }, g_sort.scan_src[2], g_sort.scan_buf);
        }
        if (rc == AME_ERR_OK) {
            if (!rp_compute_read_back(g_sort.scan_buf, stage,
                                      (size_t)g_sort.buckets * sizeof(uint32_t)))
                return AME_ERR_PLATFORM;
            memcpy(starts, stage, (size_t)bucket_count * sizeof(uint32_t));
            return AME_ERR_OK;
        }
        /* A failed dispatch is not a licence to return wrong offsets. Fall
         * through to the CPU, which is correct by definition. */
        ame_log(AME_LOG_WARN,
                "sort: scan kernel dispatch failed (%s) - falling back to the "
                "CPU scan for this call", ame_last_error());
    }

    sort_scan_cpu(starts, bucket_count);
    return AME_ERR_OK;
}

int rp_compute_buffer(size_t bytes) {
    if (!compute_ready()) {
        /* Covers the AME_GL_DIRECT targets too: g_compute_ok is false there by
         * construction, so no storage-buffer call is ever reached. The GL
         * calls below are compiled everywhere and executed nowhere. */
        ame_set_error(AME_ERR_UNSUPPORTED,
                      "rp_compute_buffer: compute is not available on this "
                      "context (check rp_caps()->compute_available)");
        return -1;
    }
    if (bytes == 0 || bytes > (size_t)PTRDIFF_MAX) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      bytes == 0 ? "rp_compute_buffer: zero bytes"
                                 : "rp_compute_buffer: size exceeds GLsizeiptr");
        return -1;
    }
    for (int i = 0; i < RP_COMPUTE_BUFFERS; i++) {
        if (C.buf[i].id)
            continue;
        GLuint id = 0;
        glGenBuffers(1, &id);
        if (!id) {
            ame_set_error(AME_ERR_OUT_OF_MEMORY,
                          "rp_compute_buffer: glGenBuffers returned 0");
            return -1;
        }
        gl_drain_errors("rp_compute_buffer");
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, id);
        glBufferData(GL_SHADER_STORAGE_BUFFER, (GLsizeiptr)bytes, NULL,
                     GL_DYNAMIC_DRAW);
        GLenum ge = glGetError();
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
        if (ge != GL_NO_ERROR) {
            glDeleteBuffers(1, &id);
            ame_set_errorf(AME_ERR_OUT_OF_MEMORY,
                           "rp_compute_buffer: glBufferData(%zu) failed (GL 0x%04x)",
                           bytes, (unsigned)ge);
            return -1;
        }
        C.buf[i].id = id;
        C.buf[i].bytes = bytes;
        return i + 1;
    }
    ame_set_errorf(AME_ERR_UNSUPPORTED,
                   "rp_compute_buffer: all %d storage buffers are live",
                   RP_COMPUTE_BUFFERS);
    return -1;
}

void rp_compute_buffer_free(int handle) {
    if (!compute_ready())
        return;
    int i = cbuf_index(handle);
    if (i < 0)
        return;
    GLuint id = C.buf[i].id;
    glDeleteBuffers(1, &id);
    C.buf[i].id = 0;
    C.buf[i].bytes = 0;
}

bool rp_compute_buffer_size(int handle, size_t *bytes) {
    if (!compute_ready())
        return false;
    int i = cbuf_index(handle);
    if (i < 0)
        return false;
    if (bytes)
        *bytes = C.buf[i].bytes;
    return true;
}

bool rp_compute_write(int handle, const void *data, size_t bytes) {
    if (!compute_ready()) {
        ame_set_error(AME_ERR_UNSUPPORTED,
                      "rp_compute_write: compute is not available on this context");
        return false;
    }
    int i = cbuf_index(handle);
    if (i < 0) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "rp_compute_write: handle is not a live storage buffer");
        return false;
    }
    if (!data || bytes != C.buf[i].bytes) {
        /* A short write would leave the tail of the buffer holding whatever
         * the previous dispatch put there, and the kernel would read it as
         * valid state. Refusing is the only honest answer. */
        ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                       "rp_compute_write: %zu bytes given, buffer is %zu",
                       bytes, C.buf[i].bytes);
        return false;
    }
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, C.buf[i].id);
    glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, (GLsizeiptr)bytes, data);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    return true;
}

bool rp_compute_read_back(int handle, void *out, size_t bytes) {
    if (!compute_ready()) {
        ame_set_error(AME_ERR_UNSUPPORTED,
                      "rp_compute_read_back: compute is not available on this context");
        return false;
    }
    int i = cbuf_index(handle);
    if (i < 0) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "rp_compute_read_back: handle is not a live buffer");
        return false;
    }
    if (!out || bytes != C.buf[i].bytes) {
        ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                       "rp_compute_read_back: %zu bytes asked, buffer is %zu",
                       bytes, C.buf[i].bytes);
        return false;
    }
    /* glGetBufferSubData is a full pipeline sync. Documented, not hidden:
     * this is the debugging/golden path, and the caller pays for it. */
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, C.buf[i].id);
    glGetBufferSubData_(GL_SHADER_STORAGE_BUFFER, 0, (GLsizeiptr)bytes, out);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    return true;
}

/* Compile (or fetch) the kernel for `src`. Cached by source content in an
 * owned copy: an app passes a string literal, a table entry, or a dynamically
 * constructed buffer, and comparing content avoids both dangling pointers and
 * silent cache hits if a buffer is reused with different source. */
static GLuint compute_program(const char *src) {
    for (int i = 0; i < C.prog_count; i++)
        if (C.prog_src[i] && strcmp(C.prog_src[i], src) == 0)
            return C.prog_cache[i];
    if (C.prog_count >= (int)(sizeof C.prog_cache / sizeof C.prog_cache[0])) {
        ame_set_error(AME_ERR_UNSUPPORTED,
                      "compute program cache is full (8 distinct sources)");
        return 0;
    }
    /* The live context's version line is prepended here, exactly as the draw
     * path does for its shaders - a kernel written once must run on whatever
     * the driver actually gave us (measured: a 3.3 request often yields 4.5). */
    char head[64];
    snprintf(head, sizeof head, "#version %d%d0 core\n",
             g_compute_major, g_compute_minor);
    GLuint sh = glCreateShader(0x91B9 /* GL_COMPUTE_SHADER */);
    if (!sh) {
        /* glCreateShader returning 0 with no GL error is what a call from a
         * thread WITHOUT THE CONTEXT CURRENT looks like - it is not a driver
         * quirk and not a compile failure, and the info log is empty because no
         * shader object exists to log into. Name that possibility, because
         * "compute kernel failed to compile: <empty>" sent a whole example down
         * a shader-debugging path when the real answer was that it was being
         * dispatched from the step thread. */
        ame_set_error(AME_ERR_PLATFORM,
                      "rp_compute_run: glCreateShader returned 0 - the GL "
                      "context is not current on this thread. Compute must be "
                      "dispatched from app_render (the GL thread), not from "
                      "app_fixed, which runs on the step thread.");
        ame_log(AME_LOG_ERROR, "ame rp: %s", ame_last_error());
        return 0;
    }
    const char *parts[2] = { head, src };
    glShaderSource(sh, 2, parts, NULL);
    glCompileShader(sh);
    GLint ok = 0;
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024];
        log[0] = 0;
        glGetShaderInfoLog(sh, sizeof log, NULL, log);
        ame_set_errorf(AME_ERR_SHADER_COMPILE, "compute kernel: %s", log);
        ame_log(AME_LOG_ERROR, "ame rp: compute kernel failed to compile: %s",
                log);
        glDeleteShader(sh);
        return 0;
    }
    GLuint prog = glCreateProgram();
    glAttachShader(prog, sh);
    glLinkProgram(prog);
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[1024];
        log[0] = 0;
        glGetProgramInfoLog(prog, sizeof log, NULL, log);
        ame_set_errorf(AME_ERR_SHADER_LINK, "compute kernel: %s", log);
        glDeleteShader(sh);
        glDeleteProgram(prog);
        return 0;
    }
    glDeleteShader(sh);
    size_t slen = strlen(src) + 1;
    char *copy = malloc(slen);
    if (!copy) {
        glDeleteProgram(prog);
        ame_set_error(AME_ERR_OUT_OF_MEMORY, "compute kernel source cache");
        return 0;
    }
    memcpy(copy, src, slen);
    C.prog_src[C.prog_count] = copy;
    C.prog_cache[C.prog_count] = prog;
    C.prog_count++;
    return prog;
}

static void compute_release(void) {
    for (int i = 0; i < RP_COMPUTE_BUFFERS; i++) {
        if (C.buf[i].id) {
            glDeleteBuffers(1, &C.buf[i].id);
            C.buf[i].id = 0;
            C.buf[i].bytes = 0;
        }
    }
    for (int i = 0; i < C.prog_count; i++) {
        if (C.prog_cache[i])
            glDeleteProgram(C.prog_cache[i]);
        C.prog_cache[i] = 0;
        /* prog_src is an OWNED copy (compute_program malloc's it for the cache
         * key). This branch's rewrite of this function set the pointer to NULL
         * without freeing it, which LeakSanitizer caught as a 283+227 byte leak
         * in test_compute_transform. Trunk's version freed it. */
        free(C.prog_src[i]);
        C.prog_src[i] = NULL;
    }
    C.prog_count = 0;
}

/* --- compute-side geometry (docs/compute_geometry.txt) --------------------
 *
 * A QUAD descriptor becomes four vertices in ONE dispatch. This is the first
 * thing that produces GEOMETRY on the GPU rather than generic state, and it is
 * deliberately the smallest version of that idea: the app owns the output
 * buffer, the draw path is untouched, and the result is compared against a C
 * expansion byte for byte.
 *
 * WHY THE KERNEL IS BAKED. The four-corner rule and the vertex layout are
 * engine knowledge. An app writing its own expansion would duplicate both, and
 * the duplicate would drift the first time the layout changed. Baking it means
 * there is one copy, it ships on native and web with no runtime file IO, and
 * it cannot disagree with the C reference without failing a test.
 *
 * THE DESCRIPTOR IS THE KERNEL'S, NOT THE ENGINE'S. ame_rp_compute_quad mirrors
 * shaders/geom_expand.comp's QDesc field for field. If that struct changes, the
 * kernel and this struct change together - which is why they are next to each
 * other in this comment and in the test. */
/* Kernel state, file scope so rp_shutdown_resources can release it: a program
 * and a buffer that outlive the context they were made in are a leak the next
 * rp_init inherits. */
static GLuint geom_prog;
static GLint  geom_prog_count_loc = -1;
static GLint  geom_prog_packed_loc = -1;
static GLuint geom_qbuf;
static size_t geom_qbuf_cap;
static int32_t *geom_packed;
static size_t geom_packed_cap;

/* ANY GL ERROR REPORTED BY THIS FILE MUST BE ONE THIS FILE CAUSED.
 *
 * Every "check glGetError() after the operation" in the compute paths reports the
 * FIRST error the context holds, which may have been left by an unrelated call
 * earlier in the frame. Measured: rp_compute_geometry_quad returned
 * AME_ERR_PLATFORM ?GL error on dispatch? on a frame where the dispatch was
 * perfectly fine, because the app had touched an incomplete framebuffer first.
 * A check that cannot name its own error is worse than no check: it sends the
 * reader to the wrong line, and it makes a working path look broken.
 *
 * Draining before the operation is the contract: whatever was already there is
 * reported as a warning against its own (unknown) cause, and what remains
 * afterwards belongs to the operation that just ran. */
static void gl_drain_errors(const char *who) {
    GLenum e = glGetError();
    while (e != GL_NO_ERROR) {
        ame_log(AME_LOG_WARN,
                "ame rp: %s: a GL error 0x%04x was already pending before this "
                "call; not attributing it to the operation", who, (unsigned)e);
        e = glGetError();
    }
}

static void geom_release(void) {
    if (geom_prog)
        glDeleteProgram(geom_prog);
    geom_prog = 0;
    geom_prog_count_loc = -1;
    geom_prog_packed_loc = -1;
    if (geom_qbuf) {
        glDeleteBuffers(1, &geom_qbuf);
        geom_qbuf = 0;
    }
    geom_qbuf_cap = 0;
    free(geom_packed);
    geom_packed = NULL;
    geom_packed_cap = 0;
}

/* One program, compiled once, with COUNT as a UNIFORM.
 *
 * The first version injected the count as a #define and cached one program per
 * count, in 8 slots. Measured: an app whose batch size varies per frame (100,
 * 101, 102, ...) got eight successes and then AME_ERR_UNSUPPORTED on EVERY
 * later frame - a permanent failure, since the cache never evicts and the
 * counts keep changing. That is a defect an app would meet on its first minute
 * of normal use, and it existed only because the compile-time constant was
 * chosen for a bounds test that a uniform does exactly as well.
 *
 * The cost of the uniform is one glGetUniformLocation and one glUniform1i per
 * call. The benefit is that the number of programs is ONE regardless of how the
 * app batches, so there is no cache to fill, no eviction policy to justify and
 * no count-dependent refusal path. */
static GLuint compute_geometry_program(void) {
    if (geom_prog)
        return geom_prog;
    const char *src = shader_find("geom_expand.comp");
    if (!src) {
        ame_set_error(AME_ERR_SHADER_SOURCE, "geom_expand.comp is not baked");
        return 0;
    }
    char head[64];
    snprintf(head, sizeof head, "#version %d%d0 core\n",
             g_compute_major, g_compute_minor);
    GLuint sh = glCreateShader(GL_COMPUTE_SHADER);
    if (!sh) {
        ame_set_error(AME_ERR_OUT_OF_MEMORY,
                      "compute_geometry_program: glCreateShader returned 0");
        return 0;
    }
    const char *parts[2] = { head, src };
    glShaderSource(sh, 2, parts, NULL);
    glCompileShader(sh);
    GLint ok = 0;
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024];
        log[0] = 0;
        glGetShaderInfoLog(sh, sizeof log, NULL, log);
        ame_set_errorf(AME_ERR_SHADER_COMPILE, "geom_expand.comp: %s", log);
        ame_log(AME_LOG_ERROR, "ame rp: geometry kernel: %s", log);
        glDeleteShader(sh);
        return 0;
    }
    GLuint prog = glCreateProgram();
    glAttachShader(prog, sh);
    glLinkProgram(prog);
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    glDeleteShader(sh);
    if (!ok) {
        char log[1024];
        log[0] = 0;
        glGetProgramInfoLog(prog, sizeof log, NULL, log);
        ame_set_errorf(AME_ERR_SHADER_LINK, "geom_expand.comp: %s", log);
        glDeleteProgram(prog);
        return 0;
    }
    geom_prog = prog;
    geom_prog_count_loc = glGetUniformLocation(prog, "COUNT");
    geom_prog_packed_loc = glGetUniformLocation(prog, "PACKED");
    /* A -1 here is NOT fatal: it means the driver optimised the uniform away,
     * which it may legitimately do when the bound test is provably redundant.
     * Log it, because silently dispatching a kernel that cannot see the count
     * is the kind of thing that only shows up as missing geometry later. */
    if (geom_prog_count_loc < 0)
        ame_log(AME_LOG_WARN,
                "ame rp: geometry kernel: COUNT uniform not found; the driver "
                "removed the bounds test, so dispatch sizes must stay exact");
    return geom_prog;
}

/* THE CONSUMER. rp_compute_geometry_quad produces kernel output; this turns it
 * into drawable triangles without ever bringing the bytes back to the CPU.
 *
 * WHY THIS EXISTS. The first version of the geometry pass ended at the buffer:
 * the kernel wrote 14 floats per vertex and NOTHING could draw them. The only
 * interleaved type the draw path accepts is ame_mesh_vert (32 bytes, pos/nrm/uv,
 * no colour - per-vertex colour does not exist in it at all), so handing it a
 * VOut array would have read col/layer/lit as the next vertex's position. A
 * pass whose output nothing consumes is not geometry on the GPU, it is a buffer
 * on the GPU, so the conversion lives here and is the reason GL_QUADS is enough
 * of an index buffer for the whole batch.
 *
 * The kernel emits corners in BL, BR, TR, TL order - the same order the CPU
 * expansion uses - so the static index buffer is exactly the one the quad path
 * already builds: (q0,q1,q2) and (q0,q2,q3). No second convention is invented.
 *
 * BUDGETED LIKE EVERY OTHER PUSH. The batch has a fixed quad capacity and a
 * dispatch that overflows it is refused BEFORE anything is queued, because a
 * partial push would draw a truncated mesh and report success. */
int rp_push_gpu_geometry(int quad_buf, int quad_count, int tex, float layer) {
    return rp_push_gpu_geometry_at(quad_buf, 0, quad_count, tex, layer);
}

int rp_push_gpu_geometry_at(int quad_buf, int first_quad, int quad_count,
                            int tex, float layer) {
    if (!S.inited) {
        ame_set_error(AME_ERR_NOT_INITIALIZED,
                      "call rp_init before pushing geometry");
        return 0;
    }
    if (quad_count <= 0) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "rp_push_gpu_geometry: quad_count must be > 0");
        return 0;
    }
    int bi = cbuf_index(quad_buf);
    if (bi < 0) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "rp_push_gpu_geometry: buffer handle is not live");
        return 0;
    }
    /* The buffer must hold the PACKED 44-byte vertex, not the 56-byte VOut:
     * this consumer reads bytes that are already in the batch's own layout, so
     * the copy below is a copy and not a reinterpretation. */
    if (first_quad < 0) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "rp_push_gpu_geometry_at: negative first_quad");
        return 0;
    }
    const uint64_t total_quads = (uint64_t)(unsigned)first_quad
                               + (uint64_t)(unsigned)quad_count;
    const uint64_t need64 = total_quads * 4u * (uint64_t)sizeof(rp_vertex);
    if ((uint64_t)C.buf[bi].bytes < need64) {
        ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                       "rp_push_gpu_geometry: buffer holds %zu of the %llu bytes "
                       "%d packed quads need (build it with "
                       "rp_compute_geometry_quad_packed)",
                       C.buf[bi].bytes, (unsigned long long)need64, quad_count);
        return 0;
    }
    if (!cam_ok_for_draw("render"))
        return 0;
    if (tex > 0 && tex < S.target_cap && S.target_fbo[tex]
        && S.target_kind[tex] == AME_RP_TARGET_DEPTH_ONLY) {
        ame_set_error(AME_ERR_TEXTURE_FORMAT,
                      "a DEPTH_ONLY render target cannot be sampled as a texture");
        return 0;
    }
    if (tex < 0 || tex >= S.tex_count || !S.tex[tex])
        tex = 0;
    int room = S.batch.quad_cap - S.batch.quad_count;
    if (quad_count > room) {
        ame_set_errorf(AME_ERR_BATCH_FULL,
                       "rp_push_gpu_geometry: %d quads do not fit, %d left in the "
                       "batch (max_quads is the app's)", quad_count, room);
        return 0;
    }

    int base = S.batch.quad_count;
    /* TRUE DEVICE-SIDE COPY, which this could not be before.
     *
     * The first version of this function glCopyBufferSubData'd straight into
     * S.vbo and drew NOTHING: rp_end_frame gathered the whole batch into a CPU
     * staging array and re-uploaded the entire VBO every frame, so the copy was
     * overwritten before it was drawn. That forced rewrite was an engine bug in
     * its own right; with it gone (see rp_end_frame - VBO slot N now belongs to
     * quad N for its whole life, and reordering is an index-buffer write) a
     * device-side copy lands somewhere that survives.
     *
     * The slots are also flagged q_gpu so the uploader skips them: it has no CPU
     * data for them and must not "restore" anything over the kernel's output. */
    if (!glCopyBufferSubData_) {
        ame_set_error(AME_ERR_UNSUPPORTED,
                      "rp_push_gpu_geometry: glCopyBufferSubData is unavailable "
                      "on this context, so the device-side copy cannot happen");
        return 0;
    }
    glBindBuffer(GL_COPY_READ_BUFFER, C.buf[bi].id);
    glBindBuffer(GL_COPY_WRITE_BUFFER, S.vbo);
    /* The BINDS are not what we want to police: measured on Mesa/llvmpipe
     * surfaceless, binding an SSBO as a copy source raises
     * GL_INVALID_FRAMEBUFFER_OPERATION (0x0506) while the binding itself is set
     * correctly (glGetIntegerv confirms) and the copy that follows succeeds. Any
     * error already pending at this point cannot be the copy's, so drain here
     * and attribute whatever follows to the copy alone. */
    gl_drain_errors("rp_push_gpu_geometry (pre-copy)");
    glCopyBufferSubData_(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER,
                         (GLintptr)((size_t)first_quad * 4u * sizeof(rp_vertex)),
                         (GLintptr)((size_t)base * 4u * sizeof(rp_vertex)),
                         (GLsizeiptr)((size_t)quad_count * 4u
                                      * sizeof(rp_vertex)));
    glBindBuffer(GL_COPY_READ_BUFFER, 0);
    glBindBuffer(GL_COPY_WRITE_BUFFER, 0);

    int pass = S.cur_pass;
    uint8_t mla = layer_clamp(layer);
    for (int q = 0; q < quad_count; q++) {
        int slot = base + q;
        S.batch.q_pass[slot] = (uint8_t)pass;
        S.batch.q_tex[slot] = (uint16_t)tex;
        S.batch.q_layer[slot] = mla;
        S.batch.q_key[slot] = (uint32_t)pass * (S.pages * S.layer_cap)
                            + (uint32_t)tex * S.layer_cap + mla;
    }
    /* GPU-produced slots: the kernel already wrote the VBO for these, so they
     * must be EXCLUDED from the uploader. Before the dirty-tracking change the
     * uploader would have overwritten them from S.batch.verts, which holds
     * nothing for a GPU slot - the overwrite was why the device-side copy drew
     * nothing. */
    for (int q = 0; q < quad_count; q++)
        S.batch.q_gpu[base + q] = 1;
    S.batch.quad_count += quad_count;
    {
        GLenum ge = glGetError();
        if (ge != GL_NO_ERROR) {
            /* the quads are already counted, so undo the count rather than leave
             * a truncated mesh queued under a success return */
            S.batch.quad_count = base;
            ame_set_errorf(AME_ERR_PLATFORM,
                           "rp_push_gpu_geometry: GL error 0x%04x on the "
                           "device-side copy", (unsigned)ge);
            return 0;
        }
    }
    return quad_count;
}


ame_error_code rp_compute_run(const ame_rp_compute_desc *desc,
                              const char *program, int buf) {
    if (!compute_ready()) {
        ame_set_error(AME_ERR_UNSUPPORTED,
                      "rp_compute_run: compute is not available on this "
                      "context - keep the CPU path");
        return AME_ERR_UNSUPPORTED;
    }
    if (!desc || !program) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "rp_compute_run: NULL descriptor or program");
        return AME_ERR_INVALID_ARGUMENT;
    }
    /* THE STATE BUFFER IS OPTIONAL WHEN THE KERNEL WRITES AN IMAGE.
     *
     * A kernel whose entire output is pixels - "generate this texture" - has no
     * state to keep in a buffer, and requiring a dummy one would make the caller
     * allocate, bind and free a buffer that is never read. That is exactly the
     * shape a texture-generating example has, so `buf = 0` is legal when
     * desc->out_tex names a live texture; binding SSBO 0 then simply does not
     * happen, and a kernel that declared one gets a GL error instead of silence.
     *
     * With no image output, `buf` is still required: a dispatch with no inputs
     * and no outputs can only be a mistake. */
    /* SECOND BUFFER at binding 2: the write-only geometry stream of a kernel
     * that also reads state from binding 0. Same buffer twice is refused - the
     * program would see two objects aliasing one range, and an in-place
     * read-modify-write through both is undefined. */
    int bi = cbuf_index(buf);
    int bo = desc->out_buf ? cbuf_index(desc->out_buf) : -1;
    if (desc->out_buf && bo < 0) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "rp_compute_run: desc.out_buf is not a live buffer");
        return AME_ERR_INVALID_ARGUMENT;
    }
    if (desc->out_tex < 0) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "rp_compute_run: out_tex is not a live texture");
        return AME_ERR_INVALID_ARGUMENT;
    }
    if (bi < 0 && !(buf == 0 && (desc->out_tex > 0 || bo >= 0))) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "rp_compute_run: buffer handle is not live (a dispatch "
                      "needs a state buffer, out_buf, or an image output to write)");
        return AME_ERR_INVALID_ARGUMENT;
    }
    if (desc->count < 0) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "rp_compute_run: negative count");
        return AME_ERR_INVALID_ARGUMENT;
    }
    if (bo >= 0 && bo == bi) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "rp_compute_run: desc.out_buf names the same buffer as "
                      "the state argument; a kernel that reads and writes one "
                      "buffer must use a single binding, not two");
        return AME_ERR_INVALID_ARGUMENT;
    }
    unsigned bx = desc->block_x ? desc->block_x : 64u;
    unsigned by = desc->block_y;      /* 0 = 1-D, the historical behaviour */
    unsigned groups, groups_y = 1u;
    if (by) {
        /* 2-D: the grid is STATED, both axes, exactly as glDispatchCompute takes
         * it. Nothing is inferred from `count`, because a total does not say how
         * wide the data is - deriving the grid was tried and produced a correct-
         * looking dispatch that covered 16 of 64 columns. */
        if (desc->group_count_y == 0) {
            ame_set_error(AME_ERR_INVALID_ARGUMENT,
                          "rp_compute_run: block_y is set but group_count_y is "
                          "0, so one axis of the grid is unknown; state both");
            return AME_ERR_INVALID_ARGUMENT;
        }
        uint64_t wx = (uint64_t)bx * (uint64_t)by;
        int wg_cap = C_WORKGROUP_CAP;
        if (wg_cap > 0 && wx > (uint64_t)(unsigned)wg_cap) {
            ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                           "rp_compute_run: workgroup %ux%u = %llu invocations "
                           "exceeds this device's limit of %d",
                           bx, by, (unsigned long long)wx, wg_cap);
            return AME_ERR_INVALID_ARGUMENT;
        }
        groups = desc->group_count;         /* X, stated */
        groups_y = desc->group_count_y;     /* Y, stated */
        if (groups == 0) {
            ame_set_error(AME_ERR_INVALID_ARGUMENT,
                          "rp_compute_run: block_y is set but group_count is 0");
            return AME_ERR_INVALID_ARGUMENT;
        }
        int max_dispatch = C_MAX_DISPATCH;
        if (max_dispatch > 0
            && ((uint64_t)groups > (uint64_t)(unsigned)max_dispatch
                || (uint64_t)groups_y > (uint64_t)(unsigned)max_dispatch)) {
            ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                           "rp_compute_run: grid %ux%u exceeds the device's "
                           "per-axis limit of %d workgroups",
                           groups, groups_y, max_dispatch);
            return AME_ERR_INVALID_ARGUMENT;
        }
    } else if (desc->group_count_y) {
        /* a caller that set a Y grid without a workgroup height meant to get a
         * 2-D dispatch; silently ignoring the field would draw half a result */
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "rp_compute_run: group_count_y is set but block_y is 0 - "
                      "set block_y to make the dispatch 2-D");
        return AME_ERR_INVALID_ARGUMENT;
    } else {
        uint64_t groups64;
        if (desc->group_count) {
            groups64 = (uint64_t)desc->group_count;
        } else {
            /* Derived ONLY from the data shape - see the design note above. */
            groups64 = desc->count
                ? ((uint64_t)(unsigned)desc->count + (uint64_t)bx - 1u) / (uint64_t)bx
                : 0u;
        }
        int max_dispatch = C_MAX_DISPATCH;
        if (groups64 > (uint64_t)UINT32_MAX) {
            ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                           "rp_compute_run: %llu groups exceeds uint32 range",
                           (unsigned long long)groups64);
            return AME_ERR_INVALID_ARGUMENT;
        }
        if (max_dispatch > 0 && groups64 > (uint64_t)(unsigned)max_dispatch) {
            ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                           "rp_compute_run: %llu groups exceeds the device limit %d",
                           (unsigned long long)groups64, max_dispatch);
            return AME_ERR_INVALID_ARGUMENT;
        }
        groups = (unsigned)groups64;
    }
    /* A TEXTURE OUTPUT goes to binding point 1, so binding 0 stays the state
     * buffer every existing kernel already assumes. Image load/store needs
     * GL 4.2 / GLES 3.1, which is NEWER than compute itself (4.3) only in
     * name - any context with compute has it in practice - but the entry
     * point is resolved on its own so a driver without it refuses this
     * specific call rather than the whole capability. */
    int use_image = desc->out_tex > 0;
    if (use_image) {
        if (!glBindImageTexture_) {
            ame_set_error(AME_ERR_UNSUPPORTED,
                          "rp_compute_run: this driver has no glBindImageTexture, "
                          "so a kernel cannot write a texture (out_tex)");
            return AME_ERR_UNSUPPORTED;
        }
        if (desc->out_tex >= S.tex_count || !S.tex[desc->out_tex]) {
            ame_set_error(AME_ERR_INVALID_ARGUMENT,
                          "rp_compute_run: out_tex is not a live texture");
            return AME_ERR_INVALID_ARGUMENT;
        }
        if (desc->image_format != GL_RGBA32F && desc->image_format != GL_RGBA8) {
            ame_set_error(AME_ERR_INVALID_ARGUMENT,
                          "rp_compute_run: image_format must be GL_RGBA32F "
                          "(0x8814) or GL_RGBA8 (0x8058)");
            return AME_ERR_INVALID_ARGUMENT;
        }
    }
    GLuint prog = compute_program(program);
    if (!prog)
        return ame_last_error_code();
    if (groups == 0) {
        /* A zero-count dispatch is legal and a no-op once inputs and program
         * have been validated. */
        return AME_ERR_OK;
    }

    gl_drain_errors("rp_compute_run");
    glUseProgram(prog);
    /* INT UNIFORMS: `desc->uniforms` are set as u0.u1.u2... in order.
     *
     * Without this a kernel could not be told HOW MANY elements to touch. The
     * first version of the solar example declared `uniform int W; uniform int H;`
     * and got W = H = 0 - every invocation returned immediately and the dispatch
     * still reported success, because an unset uniform is zero and zero is a
     * legal loop bound. A kernel whose bounds come from the caller needs them to
     * ARRIVE, and there was no path for that.
     *
     * Only ints: every dispatch shape so far is a count, a size or an index, and
     * a float would reintroduce the reproducibility problem the integer state is
     * there to avoid. -1 marks "not present", which is the same convention
     * glGetUniformLocation uses. */
    for (int u = 0; u < 6 && u < desc->uniform_count; u++) {
        char nm[8];
        snprintf(nm, sizeof nm, "u%d", u);
        GLint loc = glGetUniformLocation(prog, nm);
        if (loc >= 0)
            glUniform1i(loc, desc->uniforms[u]);
    }
    if (bi >= 0)
        glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, 0, C.buf[bi].id);
    if (bo >= 0)
        glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, 2, C.buf[bo].id);
    if (use_image) {
        glBindImageTexture_(1u, S.tex[desc->out_tex], 0, GL_FALSE, 0,
                            GL_READ_WRITE, (unsigned)desc->image_format);
        /* A REJECTED IMAGE BIND MUST BE REPORTED AS THAT, not as a later
         * dispatch failure. The binding format has to match the texture's SIZED
         * internal format; when it does not, GL raises InvalidOperation here and
         * the kernel then silently writes nowhere. Checking at the bind names
         * the actual problem; checking after the dispatch reported "GL error on
         * dispatch" and sent three probes down the wrong path. */
        GLenum ie = glGetError();
        if (ie != GL_NO_ERROR) {
            ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                           "rp_compute_run: binding texture %d as an image "
                           "failed (GL 0x%04x). The image_format must match the "
                           "texture's SIZED internal format - GL_RGBA8 (0x8058) "
                           "for an RGBA8 texture. Textures uploaded before the "
                           "sized-internal-format fix are unsized and cannot be "
                           "image targets.", desc->out_tex, (unsigned)ie);
            if (bi >= 0)
                glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, 0, 0);
            if (bo >= 0)
                glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, 2, 0);
            glUseProgram(0);
            return AME_ERR_INVALID_ARGUMENT;
        }
    }
    if (bi >= 0)
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, C.buf[bi].id);
    glDispatchCompute_(groups, groups_y, 1u);
    /* Every consumer of the buffer after this point - readback, a later
     * dispatch, or the draw path - needs the writes visible, so the barrier
     * is part of the operation and not the caller's job to remember. */
    glMemoryBarrier_(GL_ALL_BARRIER_BITS);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, 0, 0);
    if (bo >= 0)
        glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, 2, 0);
    /* UNBINDING IS NOT OPTIONAL, AND IS NOT WHAT DROPS THE WRITE. The shader's
     * image binding is captured by the dispatch, so clearing unit 1 here only
     * stops a LATER dispatch from inheriting it. (A probe that queried
     * GL_IMAGE_BINDING_NAME after the call saw 0 and wrongly blamed this line:
     * querying the binding after the dispatch says nothing about what the
     * dispatch saw.) */
    if (use_image)
        glBindImageTexture_(1u, 0u, 0, GL_FALSE, 0, GL_READ_WRITE, 0x8814u);
    glUseProgram(0);
    {
        GLenum ge = glGetError();
        if (ge != GL_NO_ERROR) {
            ame_set_errorf(AME_ERR_PLATFORM,
                           "rp_compute_run: GL error 0x%04x on dispatch "
                           "(image output: %s)", (unsigned)ge,
                           use_image ? "yes" : "no");
            return AME_ERR_PLATFORM;
        }
    }
    return AME_ERR_OK;
}

const ame_rp_caps *rp_caps(void) {
    static ame_rp_caps c;
    c.passes = S.pass_cap;
    c.textures = S.tex_cap;
    c.layers = S.layer_cap;
    /* The one field that is LIVE state rather than a ceiling, and the only way
     * an app can tell "the registry is full" from "the registry is full of
     * slots I already freed" - which is what made the exhaustion above silent.
     * registry_live_count() is guarded, so this is 0 before rp_init. */
    c.live_textures = registry_live_count();
    c.compute_available = g_compute_ok;
    c.compute_gl_major = g_compute_major;
    c.compute_gl_minor = g_compute_minor;
    c.compute_ssbo_bindings = C_SSBO_CAP;
    c.compute_max_work_groups = C_MAX_DISPATCH;
    return &c;
}

int rp_draw_calls_last_frame(void) { return S.draws; }
int rp_quads_last_frame(void)      { return S.quads; }

/* --- forward lighting API --------------------------------------------------- */

void rp_set_lit(int on) {
    S.stamp_lit = on ? 1.0f : 0.0f;
}

/* Cache DSDF atlas parameters (range in atlas texels, w/h atlas size).
 * Cached only - rp_end_frame uploads them with the program bound, so
 * callers never depend on WHICH program is current at call time (the
 * text module binds right after rp_init, before any frame). */
void rp_set_dsdf_atlas(const ame_rp_dsdf_atlas *a) {
    if (!a)
        return;
    S.dsdf_range = a->range;
    S.dsdf_tsize[0] = 1.0f / (float)a->w;
    S.dsdf_tsize[1] = 1.0f / (float)a->h;
}

void rp_set_normal(const float n[3]) {
    if (!n)
        return;
    float l = sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
    if (l > 1e-12f) {
        S.stamp_nrm[0] = n[0] / l;
        S.stamp_nrm[1] = n[1] / l;
        S.stamp_nrm[2] = n[2] / l;
    }
}

void rp_lighting(const ame_rp_light *l) {
    if (!l)
        return;
    float len = sqrtf(l->dir[0] * l->dir[0] + l->dir[1] * l->dir[1]
                      + l->dir[2] * l->dir[2]);
    if (len > 1e-12f) {
        S.l_dir[0] = l->dir[0] / len;
        S.l_dir[1] = l->dir[1] / len;
        S.l_dir[2] = l->dir[2] / len;
    }
    S.l_col[0] = l->col[0]; S.l_col[1] = l->col[1]; S.l_col[2] = l->col[2];
    S.l_amb[0] = l->amb[0]; S.l_amb[1] = l->amb[1]; S.l_amb[2] = l->amb[2];
}

void rp_point_light(const ame_rp_point_light *l) {
    if (!l)
        return;
    S.p_pos[0] = l->pos[0]; S.p_pos[1] = l->pos[1]; S.p_pos[2] = l->pos[2];
    S.p_col[0] = l->col[0]; S.p_col[1] = l->col[1]; S.p_col[2] = l->col[2];
    S.p_range = l->range;
}

void rp_lighting_off(void) {
    memset(S.l_dir, 0, sizeof S.l_dir);
    memset(S.l_col, 0, sizeof S.l_col);
    memset(S.l_amb, 0, sizeof S.l_amb);
    memset(S.p_pos, 0, sizeof S.p_pos);
    memset(S.p_col, 0, sizeof S.p_col);
    S.p_range = 0;
}
static ame_error_code geom_expand(const ame_rp_compute_quad *quads, int count,
                                  int out_buf, unsigned block_x, bool packed);

ame_error_code rp_compute_geometry_quad(const ame_rp_compute_quad *quads,
                                        int count, int out_buf,
                                        unsigned block_x) {
    return geom_expand(quads, count, out_buf, block_x, false);
}

ame_error_code rp_compute_geometry_quad_packed(const ame_rp_compute_quad *quads,
                                               int count, int out_buf) {
    /* packed: the batch's own 44-byte vertex, 11 four-byte slots, so the
     * result can go straight into the batch VBO with a device-side copy */
    return geom_expand(quads, count, out_buf, 0u, true);
}

static ame_error_code geom_expand(const ame_rp_compute_quad *quads, int count,
                                  int out_buf, unsigned block_x, bool packed) {
    if (!compute_ready()) {
        ame_set_error(AME_ERR_UNSUPPORTED,
                      "rp_compute_geometry_quad: compute is not available on "
                      "this context - keep the CPU expansion");
        return AME_ERR_UNSUPPORTED;
    }
    if (!quads || count <= 0) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "rp_compute_geometry_quad: no quads");
        return AME_ERR_INVALID_ARGUMENT;
    }
    int oi = cbuf_index(out_buf);
    if (oi < 0) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "rp_compute_geometry_quad: output handle is not live");
        return AME_ERR_INVALID_ARGUMENT;
    }
    /* The output must hold 4 vertices per quad at the kernel's vertex stride.
     * Checking it here turns "the kernel silently wrote past the end of the
     * buffer" into a refused call. */
    const uint64_t need64 = (uint64_t)(unsigned)count * 4u
                          * (packed ? 11u : 14u) * (uint64_t)sizeof(float);
    if ((uint64_t)C.buf[oi].bytes < need64) {
        ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                       "rp_compute_geometry_quad: output buffer is %zu bytes, "
                       "needs %llu for %d %s quads", C.buf[oi].bytes,
                       (unsigned long long)need64, count,
                       packed ? "packed" : "debug");
        return AME_ERR_INVALID_ARGUMENT;
    }

    /* block_x says how many INVOCATIONS one work group runs, so the dispatch
     * has to be divided by the local size, not by the caller's number. The
     * first version divided by block_x and silently under-dispatched: measured,
     * a 200-quad batch with block_x=128 expanded 128 quads and returned
     * AME_ERR_OK, and with block_x=256 it expanded 64. Over-dispatching was
     * harmless (the kernel's bounds test caught the extras), which is exactly
     * why the loss was invisible - only the lossy direction fails, and it fails
     * with a success code.
     *
     * local_size_x is fixed at 64 in the kernel, so block_x cannot change it;
     * asking for anything else is a request this kernel cannot honour. Saying
     * so is better than quietly doing something the app did not ask for. */
    if (block_x != 0 && block_x != 64) {
        ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                       "rp_compute_geometry_quad: block_x must be 0 or 64 (the "
                       "kernel's local_size_x); got %u. A different value would "
                       "change how many invocations run per group, and the "
                       "kernel is compiled with 64.", block_x);
        return AME_ERR_INVALID_ARGUMENT;
    }
    const uint64_t bx = 64u;
    uint64_t groups64 = ((uint64_t)(unsigned)count + bx - 1u) / bx;
    int max_dispatch = C_MAX_DISPATCH;
    if (groups64 > (uint64_t)UINT32_MAX) {
        ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                       "rp_compute_geometry_quad: %llu groups exceeds uint32 range",
                       (unsigned long long)groups64);
        return AME_ERR_INVALID_ARGUMENT;
    }
    if (max_dispatch > 0 && groups64 > (uint64_t)(unsigned)max_dispatch) {
        ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                       "rp_compute_geometry_quad: %llu groups exceeds the device limit %d",
                       (unsigned long long)groups64, max_dispatch);
        return AME_ERR_INVALID_ARGUMENT;
    }
    unsigned groups = (unsigned)groups64;

    GLuint prog = compute_geometry_program();
    if (!prog)
        return ame_last_error_code();

    /* Upload the descriptors into a buffer the app never sees: they are inputs
     * for one dispatch, and lending the app a handle it did not ask for would
     * put an engine-owned buffer in its registry. */
    /* PACK TO THE KERNEL'S FLAT LAYOUT - 15 ints per quad, indices as
     * documented in shaders/geom_expand.comp. Uploading the C struct directly
     * is what broke the first version: std430 pads a struct to its largest
     * member's alignment, so the GPU read a 64-byte stride against the C
     * 60-byte one and every field after `lit` shifted. The two layouts are
     * now written out on both sides and a test compares them. */
    size_t ucount = (size_t)count;
    size_t need_ints = ucount * 15u;
    size_t need_bytes = need_ints * sizeof(int32_t);
    if (need_ints / 15u != ucount || need_bytes / sizeof(int32_t) != need_ints) {
        ame_set_error(AME_ERR_OUT_OF_MEMORY,
                      "rp_compute_geometry_quad: packing buffer");
        return AME_ERR_OUT_OF_MEMORY;
    }
    if (geom_packed_cap < need_ints) {
        free(geom_packed);
        geom_packed = malloc(sizeof(int32_t) * need_ints);
        geom_packed_cap = geom_packed ? need_ints : 0;
    }
    int32_t *qrec = geom_packed;
    if (!qrec) {
        ame_set_error(AME_ERR_OUT_OF_MEMORY,
                      "rp_compute_geometry_quad: packing buffer");
        return AME_ERR_OUT_OF_MEMORY;
    }
    for (int i = 0; i < count; i++) {
        int32_t *o = &qrec[(size_t)i * 15u];
        o[0] = quads[i].pos[0];  o[1] = quads[i].pos[1];
        o[2] = quads[i].half[0]; o[3] = quads[i].half[1];
        o[4] = quads[i].ang;
        o[5] = quads[i].layer;
        o[6] = quads[i].lit;
        o[7] = quads[i].col[0];  o[8] = quads[i].col[1];
        o[9] = quads[i].col[2];  o[10] = quads[i].col[3];
        /* uv travels bit-cast: same bits, no float/int conversion anywhere */
        memcpy(&o[11], &quads[i].uv[0], sizeof(float));
        memcpy(&o[12], &quads[i].uv[1], sizeof(float));
        memcpy(&o[13], &quads[i].uv[2], sizeof(float));
        memcpy(&o[14], &quads[i].uv[3], sizeof(float));
    }

    if (!geom_qbuf) {
        glGenBuffers(1, &geom_qbuf);
        geom_qbuf_cap = 0;
    }
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, geom_qbuf);
    size_t qbytes = sizeof(int32_t) * need_ints;
    if (geom_qbuf_cap < qbytes) {
        geom_qbuf_cap = qbytes;
        glBufferData(GL_SHADER_STORAGE_BUFFER, (GLsizeiptr)geom_qbuf_cap, NULL,
                     GL_DYNAMIC_DRAW);
    }
    glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, (GLsizeiptr)qbytes, qrec);

    gl_drain_errors("rp_compute_geometry_quad");
    glUseProgram(prog);
    if (geom_prog_count_loc >= 0)
        glUniform1i(geom_prog_count_loc, count);
    if (geom_prog_packed_loc >= 0)
        glUniform1i(geom_prog_packed_loc, packed ? 1 : 0);
    glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, 0, geom_qbuf);
    glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, 1, C.buf[oi].id);
    glDispatchCompute_(groups, 1, 1);
    glMemoryBarrier_(GL_ALL_BARRIER_BITS);
    glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, 1, 0);
    glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, 0, 0);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    glUseProgram(0);
    if (glGetError() != GL_NO_ERROR) {
        ame_set_error(AME_ERR_PLATFORM,
                      "rp_compute_geometry_quad: GL error on dispatch");
        return AME_ERR_PLATFORM;
    }
    return AME_ERR_OK;
}
