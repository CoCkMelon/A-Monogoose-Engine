/* src/rhi_gl.c - the GL backend of the renderer's GPU interface (W3a of
 * the WebGPU pivot, #241; contract in src/internal/rhi.h).
 *
 * WHAT THIS FILE IS: today's GL code paths behind rhi_*, moved, not
 * re-modelled. Every op issues the same GL calls the render.c call
 * sites issued - the #134 Phase-2 discipline: pure code motion first
 * (capture parity proves it), behaviour changes later if at all.
 *
 * The proc table is the SAME list (src/internal/rp_gl_funcs.h, the X
 * macro) render.c declared before the split; tools/gl_abi_check.sh
 * keeps guarding it. Optional extensions (glClearDepth, glGetBufferSubData,
 * the sync trio, the compute set, the buffer-storage set) resolve
 * best-effort exactly as before and NULL means "absent" - the core's
 * documented fallbacks apply.
 *
 * Handles are 1-based indices into small tables; 0 is none (rhi.h).
 * The GL object name behind a handle never leaves this file. */
#include "internal/rhi.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <ame/error.h>

/* --- the GL header + the loader table ---------------------------------
 * The header split is render.c's old one, moved with the table: direct
 * bind on the targets that link GL, the vendored registry + loader
 * everywhere else (wasm32-wasi included: nothing links GL there). */
#if defined(__EMSCRIPTEN__) || defined(__ANDROID__) \
    || defined(AME_GL_TARGET_CHECK)
#if defined(AME_GL_TARGET_CHECK)
#include "gl_target_check_stub.h"
#else
#include <GLES3/gl3.h>
#endif
#define AME_GL_DIRECT 1
#elif defined(__APPLE__)
#define GL_SILENCE_DEPRECATION 1
#define AME_GL_DIRECT 1
#include <OpenGL/gl3.h>
#elif defined(_WIN32) && !defined(__MINGW32__) || defined(__wasi__)
/* native Windows with MSVC/LLVM has no Khronos headers in the toolchain,
 * and the wasi sysroot has none either (the GL-on-web path is SDLop's
 * #30 trampolines, loaded through the same loader table) - both take the
 * vendored registry header */
#include "../external/khronos/GL/glcorearb.h"
#else
#include <GL/glcorearb.h>
#endif

#include "internal/rp_gl_funcs.h"

/* GLES3/WebGL2 have no GL_FRAMEBUFFER_SRGB - sRGB attachments convert
 * automatically there, and the engine only issues the enable when the
 * live context is desktop GL (S.live.gles gates it). The fallback keeps
 * the enum COMPILING on the direct-bind targets where the call is never
 * made - the same define render.c carried when it owned these calls. */
#ifndef GL_FRAMEBUFFER_SRGB
#define GL_FRAMEBUFFER_SRGB 0x8DB9
#endif

#ifdef AME_GL_DIRECT
#define AME_GL_DECL(NAME, fn) /* direct bind: nothing to declare */
#else
#define AME_GL_DECL(NAME, fn) static PFNGL##NAME##PROC gl##fn;
#endif
AME_GL_FUNCS(AME_GL_DECL)

#ifndef AME_GL_DIRECT
typedef void (*rp_get_buffer_sub_data_fn)(unsigned, long long, long long,
                                          void *);
typedef void (*rp_buffer_storage_fn)(unsigned, long long, const void *,
                                     unsigned);
typedef void (*rp_flush_mapped_fn)(unsigned, long long, long long);
typedef void (*rp_dispatch_compute_fn)(unsigned, unsigned, unsigned);
typedef void (*rp_memory_barrier_fn)(unsigned);
static void *(*g_getproc)(const char *) = NULL;
static PFNGLCLEARDEPTHPROC glClearDepthD;
static rp_get_buffer_sub_data_fn glGetBufferSubData_;
static rp_buffer_storage_fn glBufferStorage_;
static void *(*glMapBufferRange_)(unsigned, long long, long long, unsigned);
static rp_flush_mapped_fn glFlushMappedBufferRange_;
static PFNGLFENCESYNCPROC glFenceSync_;
static PFNGLCLIENTWAITSYNCPROC glClientWaitSync_;
static PFNGLDELETESYNCPROC glDeleteSync_;
static rp_dispatch_compute_fn glDispatchCompute_;
static rp_memory_barrier_fn glMemoryBarrier_;
static void (*glBindBufferBase_)(unsigned, unsigned, unsigned);
static void (*glCopyBufferSubData_)(unsigned, unsigned, long long, long long,
                                    long long);
static void (*glBindImageTexture_)(unsigned, unsigned, int, int, int, unsigned,
                                   unsigned);
static void (*glShaderStorageBlockBinding_)(unsigned, unsigned, unsigned);
static void (*glDispatchComputeIndirect_)(long long);
static void (*glGetIntegeri_v_)(unsigned, unsigned, int *);

void rhi_set_loader(void *(*getproc)(const char *name)) {
    g_getproc = getproc;
}

static void *g_window;

void rhi_start(void *window) {
    g_window = window; /* the GL context already came with it */
}

bool rhi_ready(void) {
    (void)g_window;
    return true; /* GL comes up synchronously */
}

static bool load_gl(void) {
    if (!g_getproc) {
        ame_set_error(AME_ERR_GL_LOADER,
                      "no OpenGL procedure loader was installed");
        return false;
    }
#define AME_GL_LOAD(NAME, fn)                                                 \
    gl##fn = (PFNGL##NAME##PROC)g_getproc("gl" #fn);                          \
    if (!gl##fn) {                                                            \
        ame_set_errorf(AME_ERR_GL_LOADER, "missing gl" #fn);                  \
        return false;                                                         \
    }
    AME_GL_FUNCS(AME_GL_LOAD)
#undef AME_GL_LOAD
    /* best effort: absent on GLES3-style contexts, which is not an error */
    glClearDepthD = (PFNGLCLEARDEPTHPROC)g_getproc("glClearDepth");
    glGetBufferSubData_ = (rp_get_buffer_sub_data_fn)
        g_getproc("glGetBufferSubData");
    /* compute: ALL-OR-NOTHING and never fatal (the core's capability
     * system depends on that), buffer storage is NOT a compute feature */
    glDispatchCompute_ = (rp_dispatch_compute_fn)g_getproc("glDispatchCompute");
    glMemoryBarrier_ = (rp_memory_barrier_fn)g_getproc("glMemoryBarrier");
    glBindBufferBase_ = (void (*)(unsigned, unsigned, unsigned))
        g_getproc("glBindBufferBase");
    glCopyBufferSubData_ = (void (*)(unsigned, unsigned, long long, long long,
                                     long long))
        g_getproc("glCopyBufferSubData");
    glBindImageTexture_ = (void (*)(unsigned, unsigned, int, int, int,
                                    unsigned, unsigned))
        g_getproc("glBindImageTexture");
    glShaderStorageBlockBinding_ = (void (*)(unsigned, unsigned, unsigned))
        g_getproc("glShaderStorageBlockBinding");
    glDispatchComputeIndirect_ = (void (*)(long long))
        g_getproc("glDispatchComputeIndirect");
    glGetIntegeri_v_ = (void (*)(unsigned, unsigned, int *))
        g_getproc("glGetIntegeri_v");
    glBufferStorage_ = (rp_buffer_storage_fn)g_getproc("glBufferStorage");
    glMapBufferRange_ = (void *(*)(unsigned, long long, long long, unsigned))
        g_getproc("glMapBufferRange");
    glFlushMappedBufferRange_ = (rp_flush_mapped_fn)
        g_getproc("glFlushMappedBufferRange");
    glFenceSync_ = (PFNGLFENCESYNCPROC)g_getproc("glFenceSync");
    glClientWaitSync_ = (PFNGLCLIENTWAITSYNCPROC)g_getproc("glClientWaitSync");
    glDeleteSync_ = (PFNGLDELETESYNCPROC)g_getproc("glDeleteSync");
    return true;
}
#else /* AME_GL_DIRECT */
void rhi_set_loader(void *(*getproc)(const char *name)) {
    (void)getproc; /* entry points are linked; nothing to resolve */
}

static void *g_window;

void rhi_start(void *window) {
    g_window = window; /* the GL context already came with it */
}

bool rhi_ready(void) {
    (void)g_window;
    return true; /* GL comes up synchronously */
}

static bool load_gl(void) {
    return true;
}
#endif

/* --- handle tables ----------------------------------------------------
 * GROWABLE, and that is a correctness requirement, not tidiness: a
 * fixed slot count is a silent cap on the ENGINE's own limits (a fixed
 * 32-program table failed the "caps are the app's" case at 31 passes
 * when the app asked for 40 - the backend must never impose a limit the
 * API did not declare). Handles are 1-based indices and stay valid for
 * the table's life; destroyed entries are zeroed and re-used. */
enum { RH_FIRST_CAP = 64 };

static struct { bool used; unsigned id; size_t bytes; int usage; void *vbo_ptr;
                int vbo_mode; } *bufs;
static int bufs_n, bufs_cap;
static struct { bool used; bool external; unsigned id; int w, h, format; } *texs;
static int texs_n, texs_cap;
static struct { bool used; bool external; unsigned fbo, rb; } *tgts;
static int tgts_n, tgts_cap;
static struct { bool used; unsigned id; int stage; } *shds;
static int shds_n, shds_cap;
static struct { bool used; unsigned id; int vs, fs; } *prgs;
static int prgs_n, prgs_cap;
static struct { bool used; void *sync; } *fences;
static int fences_n, fences_cap;
static struct { bool used; unsigned id; } *vaos;
static int vaos_n, vaos_cap;

/* Occupancy is a USED FLAG at byte 0 of every table entry - NOT the
 * object's id/fbo field. Testing the object field bit once: a create
 * allocates its slot and fills the object LATER (glGen* runs after), and
 * the rhi_query_int adoption inside that window reused the still-zero
 * slot - the host's FBO and the new target ALIASED one handle and
 * clobbered each other (found by test_shadow_albedo rendering black:
 * the shadow target overwrote the test FBO's adopted name). */
static int alloc_slot(void **p, int *cap, int *n, size_t esz) {
    char *tbl = *p;
    for (int i = 1; i <= *n; i++)
        if (!*(unsigned char *)(tbl + (size_t)i * esz)) {
            /* ZERO THE WHOLE ENTRY: a reused slot keeps the previous
             * object's fields otherwise (a destroyed VBO's mapped
             * pointer and mode outlived it and poisoned the next one) */
            memset(tbl + (size_t)i * esz, 0, esz);
            tbl[(size_t)i * esz] = 1; /* used AT ALLOCATION */
            return i;
        }
    if (*n + 1 >= *cap) {
        int nc = *cap ? *cap * 2 : RH_FIRST_CAP;
        void *q = realloc(*p, (size_t)nc * esz);
        if (!q) return 0;
        memset((char *)q + (size_t)*cap * esz, 0,
               (size_t)(nc - *cap) * esz);
        *p = q;
        *cap = nc;
    }
    int slot = ++*n;
    memset((char *)*p + (size_t)slot * esz, 0, esz);
    ((unsigned char *)*p)[(size_t)slot * esz] = 1;
    return slot;
}

static void tables_free(void) {
    free(bufs); free(texs); free(tgts); free(shds); free(prgs); free(fences);
    bufs = NULL; texs = NULL; tgts = NULL; shds = NULL; prgs = NULL;
    fences = NULL;
    bufs_n = bufs_cap = texs_n = texs_cap = tgts_n = tgts_cap = 0;
    shds_n = shds_cap = prgs_n = prgs_cap = fences_n = fences_cap = 0;
}

static rhi_caps caps;

/* --- init/shutdown ---------------------------------------------------- */
const rhi_caps *rhi_get_caps(void) { return &caps; }

int rhi_init(void) {
    if (!load_gl())
        return 0;
    tables_free();
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &caps.max_texture);
    caps.npot = true; /* GL 2.0+ / ES 2.0+ core */
    caps.vbo_storage_mode = 0;
    caps.compute = false;
#ifndef AME_GL_DIRECT
    /* compute = the core's own rule, unchanged: dispatch + barrier +
     * storage binding + READBACK (no readback == no tracking == do not
     * advertise). Copy and image-load/store are separate capabilities -
     * a driver missing one refuses that specific call instead of losing
     * compute wholesale. */
    if (glDispatchCompute_ && glMemoryBarrier_ && glBindBufferBase_ &&
        glGetBufferSubData_) {
        GLint wg = 0;
        while (glGetError() != GL_NO_ERROR) { }
        /* 0x90EB (MAX_COMPUTE_WORK_GROUP_INVOCATIONS) is a PLAIN integer
         * query - asking an indexed getter returns 0 on hardware that has
         * plenty of compute, and calling it through an unchecked proc
         * pointer is a NULL call on a context without it */
        glGetIntegerv(0x90EB, &wg);
        if (glGetError() == GL_NO_ERROR && wg > 0)
            caps.compute = true;
    }
    caps.compute_images = glBindImageTexture_ != NULL;
    caps.buffer_copy = glCopyBufferSubData_ != NULL;
    caps.vbo_storage_mode = (glBufferStorage_ && glMapBufferRange_ &&
                             glFlushMappedBufferRange_) ? 1 : 0;
#endif
    return 1;
}

/* GL REUSES RAW IDS: if the host deleted its object and glGen* handed
 * the same name to one of ours, any adopted entry holding that name is
 * stale - evict it at creation or the lookup shadows the live handle */
static void evict_stale_adopt(unsigned name, int is_tex) {
    if (is_tex) {
        for (int i = 1; i <= texs_n; i++)
            if (texs[i].external && texs[i].id == name) {
                texs[i].used = false;
                texs[i].external = false;
                texs[i].id = 0;
            }
    } else {
        for (int i = 1; i <= tgts_n; i++)
            if (tgts[i].external && tgts[i].fbo == name) {
                tgts[i].used = false;
                tgts[i].external = false;
                tgts[i].fbo = 0;
            }
    }
}

void rhi_shutdown(void) {
    for (int i = 1; i <= bufs_n; i++)
        if (bufs[i].id) glDeleteBuffers(1, &bufs[i].id);
    for (int i = 1; i <= texs_n; i++)
        if (texs[i].id && !texs[i].external)
            glDeleteTextures(1, &texs[i].id);
    for (int i = 1; i <= tgts_n; i++) {
        if (tgts[i].external) continue;
        if (tgts[i].fbo) glDeleteFramebuffers(1, &tgts[i].fbo);
        if (tgts[i].rb) glDeleteRenderbuffers(1, &tgts[i].rb);
    }
    for (int i = 1; i <= shds_n; i++)
        if (shds[i].id) glDeleteShader(shds[i].id);
    for (int i = 1; i <= prgs_n; i++)
        if (prgs[i].id) glDeleteProgram(prgs[i].id);
    for (int i = 1; i <= vaos_n; i++)
        if (vaos[i].id) glDeleteVertexArrays(1, &vaos[i].id);
#ifndef AME_GL_DIRECT
    for (int i = 1; i <= fences_n; i++)
        if (fences[i].sync && glDeleteSync_) glDeleteSync_(fences[i].sync);
#endif
    free(vaos); vaos = NULL; vaos_n = vaos_cap = 0;
    tables_free();
}

/* --- resources --------------------------------------------------------- */
int rhi_buffer_create(size_t bytes, int usage) {
    int h = alloc_slot((void **)&bufs, &bufs_cap, &bufs_n, sizeof *bufs);
    if (!h) return 0;
    glGenBuffers(1, &bufs[h].id);
    unsigned target = (usage & RHI_USAGE_INDEX) ? GL_ELEMENT_ARRAY_BUFFER
                                                : GL_ARRAY_BUFFER;
#ifndef AME_GL_DIRECT
    /* GL_SHADER_STORAGE_BUFFER is GL 4.3 / ES 3.1: the direct-bind
     * headers are ES 3.0 and do not define it (they have no compute -
     * the caps say so first, so a STORAGE create there is already a
     * caller error) */
    if (usage & RHI_USAGE_STORAGE)
        target = GL_SHADER_STORAGE_BUFFER;
#endif
    glBindBuffer(target, bufs[h].id);
    if (!(usage & RHI_USAGE_VBO))
        glBufferData(target, (long long)bytes, NULL,
                     (usage & RHI_USAGE_DYNAMIC) ? GL_DYNAMIC_DRAW
                                                 : GL_STATIC_DRAW);
    bufs[h].bytes = bytes;
    bufs[h].usage = usage;
    return h;
}

void rhi_buffer_update(int buf, size_t offset, const void *data, size_t bytes) {
    if (!buf) return;
    unsigned target = (bufs[buf].usage & RHI_USAGE_INDEX)
                          ? GL_ELEMENT_ARRAY_BUFFER : GL_ARRAY_BUFFER;
#ifndef AME_GL_DIRECT
    if (bufs[buf].usage & RHI_USAGE_STORAGE)
        target = GL_SHADER_STORAGE_BUFFER;
#endif
    glBindBuffer(target, bufs[buf].id);
    glBufferSubData(target, (long long)offset, (long long)bytes, data);
}

bool rhi_buffer_copy(int dst, size_t dst_off, int src, size_t src_off,
                     size_t bytes) {
#ifndef AME_GL_DIRECT
    if (!dst || !src || !glCopyBufferSubData_) return false;
    glBindBuffer(GL_COPY_READ_BUFFER, bufs[src].id);
    glBindBuffer(GL_COPY_WRITE_BUFFER, bufs[dst].id);
    glCopyBufferSubData_(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER,
                         (long long)src_off, (long long)dst_off,
                         (long long)bytes);
    glBindBuffer(GL_COPY_READ_BUFFER, 0);
    glBindBuffer(GL_COPY_WRITE_BUFFER, 0);
    return true;
#else
    (void)dst; (void)dst_off; (void)src; (void)src_off; (void)bytes;
    return false;
#endif
}

bool rhi_buffer_read(int buf, void *out, size_t bytes) {
#ifndef AME_GL_DIRECT
    if (!buf || !glGetBufferSubData_) return false;
    unsigned target = (bufs[buf].usage & RHI_USAGE_STORAGE)
                          ? GL_SHADER_STORAGE_BUFFER
                          : (bufs[buf].usage & RHI_USAGE_INDEX)
                              ? GL_ELEMENT_ARRAY_BUFFER : GL_ARRAY_BUFFER;
    glBindBuffer(target, bufs[buf].id);
    glGetBufferSubData_(target, 0, (long long)bytes, out);
    return glGetError() == GL_NO_ERROR;
#else
    /* NO READ ON THE DIRECT-BIND TARGETS (the 8c928c0 audit): GLES has
     * no glGetBufferSubData and the map-based trio is the missing set
     * this build reports at runtime - returning the error flag here
     * read as SUCCESS with out untouched, the exact failure mode the
     * bool-verdict rule exists to prevent. */
    (void)buf; (void)out; (void)bytes;
    ame_set_error(AME_ERR_UNSUPPORTED,
                  "rhi_gl: buffer read needs glGetBufferSubData (the "
                  "direct-bind targets do not link it)");
    return false;
#endif
}

void rhi_buffer_destroy(int buf) {
    if (!buf) return;
    glDeleteBuffers(1, &bufs[buf].id);
    bufs[buf].id = 0;
    bufs[buf].used = false;
}

void *rhi_vbo_mapped_ptr(int buf) {
    return buf ? bufs[buf].vbo_ptr : NULL;
}

int rhi_vbo_init(int buf, size_t bytes) {
    /* render.c's vbo_storage_init, moved VERBATIM in behavior: the
     * rung ladder below is measured code (storage flags vs map flags
     * are NOT the same set - GL_DYNAMIC_STORAGE_BIT in a map request is
     * GL_INVALID_VALUE; immutable storage cannot be retried once
     * created; the coherent rung fails into the explicit-flush rung and
     * both fall back to subdata writes on the same immutable buffer) */
    unsigned target = (bufs[buf].usage & RHI_USAGE_INDEX)
                          ? GL_ELEMENT_ARRAY_BUFFER : GL_ARRAY_BUFFER;
    glBindBuffer(target, bufs[buf].id);
    bufs[buf].vbo_ptr = NULL;
    bufs[buf].vbo_mode = 0;
#ifdef AME_GL_DIRECT
    ame_log(AME_LOG_INFO,
            "vbo: direct-bind GL target -> mode 0 (glBufferSubData)");
    glBufferData(target, (long long)bytes, NULL, GL_DYNAMIC_DRAW);
    return 0;
#else
    if (!glBufferStorage_ || !glMapBufferRange_
        || !glFenceSync_ || !glClientWaitSync_ || !glDeleteSync_) {
        ame_log(AME_LOG_INFO,
                "vbo: missing glBufferStorage/glMapBufferRange/sync on this "
                "context -> mode 0 (glBufferSubData)");
        glBufferData(target, (long long)bytes, NULL, GL_DYNAMIC_DRAW);
        return 0;
    }
    while (glGetError() != GL_NO_ERROR) { }

    unsigned map_coherent = 0x0001 /* GL_MAP_WRITE_BIT */
                          | 0x0040 /* GL_MAP_PERSISTENT_BIT */
                          | 0x0080 /* GL_MAP_COHERENT_BIT */;
    unsigned storage_flags = map_coherent
                           | 0x0200 /* GL_DYNAMIC_STORAGE_BIT */;

    glBufferStorage_(target, (long long)bytes, NULL, storage_flags);
    unsigned e = glGetError();
    if (e != 0) {
        if (!glFlushMappedBufferRange_) {
            ame_log(AME_LOG_INFO, "vbo: coherent storage refused 0x%04x and "
                    "glFlushMappedBufferRange missing -> mode 0", (unsigned)e);
            glBufferData(target, (long long)bytes, NULL, GL_DYNAMIC_DRAW);
            return 0;
        }
        ame_log(AME_LOG_INFO, "vbo: coherent storage refused 0x%04x, retrying "
                "non-coherent", (unsigned)e);
        storage_flags = 0x0001 | 0x0040 | 0x0200;
        glBufferStorage_(target, (long long)bytes, NULL, storage_flags);
        e = glGetError();
        if (e != 0) {
            ame_log(AME_LOG_INFO, "vbo: bufferStorage refused 0x%04x -> mode 0",
                    (unsigned)e);
            glBufferData(target, (long long)bytes, NULL, GL_DYNAMIC_DRAW);
            return 0;
        }
        map_coherent = 0x0001 | 0x0040
                     | 0x0010 /* GL_MAP_FLUSH_EXPLICIT_BIT */;
    }

    void *p = glMapBufferRange_(target, 0, (long long)bytes, map_coherent);
    if (!p) {
        ame_log(AME_LOG_INFO, "vbo: persistent map failed 0x%04x -> mode 0 "
                "(immutable storage, glBufferSubData)",
                (unsigned)glGetError());
        return 0;
    }
    bufs[buf].vbo_ptr = p;
    bufs[buf].vbo_mode = (map_coherent & 0x0080) ? 1 : 2;
    return bufs[buf].vbo_mode;
#endif
}

void rhi_vbo_flush(int buf, size_t offset, size_t bytes) {
#ifndef AME_GL_DIRECT
    if (!buf || bufs[buf].vbo_mode != 2 || !glFlushMappedBufferRange_) return;
    unsigned target = (bufs[buf].usage & RHI_USAGE_INDEX)
                          ? GL_ELEMENT_ARRAY_BUFFER : GL_ARRAY_BUFFER;
    glFlushMappedBufferRange_(target, (long long)offset, (long long)bytes);
#else
    (void)buf; (void)offset; (void)bytes;
#endif
}

static unsigned tex_internal(int format, int comps) {
    switch (format) {
    case RHI_TEX_RGB8: return GL_RGB8;
    case RHI_TEX_SRGB8: return GL_SRGB8;
    case RHI_TEX_RGBA8: return GL_RGBA8;
    case RHI_TEX_SRGB8_ALPHA8: return GL_SRGB8_ALPHA8;
    case RHI_TEX_DEPTH24: return GL_DEPTH_COMPONENT24;
    default: /* COVERAGE: the UNSIZED form - the driver's expansion of a
              * coverage mask to RGBA is the documented behaviour for that
              * path and changing it would alter text rendering (the
              * sized-internal lesson of load_texture_inner) */
        return comps == 1 ? GL_RED : comps == 3 ? GL_RGB : GL_RGBA;
    }
}

/* texture ops work on unit 0 and leave the active unit alone (the core
 * saves/restores it around its texture work; the ops must not be the
 * reason) */
int rhi_texture_create(int w, int h, int format) {
    int hnd = alloc_slot((void **)&texs, &texs_cap, &texs_n, sizeof *texs);
    if (!hnd) return 0;
    glGenTextures(1, &texs[hnd].id);
    evict_stale_adopt(texs[hnd].id, 1);
    texs[hnd].w = w;
    texs[hnd].h = h;
    texs[hnd].format = format;
    int prev = rhi_query_int(RHI_Q_ACTIVE_TEXTURE);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, texs[hnd].id);
    unsigned internal = tex_internal(format, 4);
    unsigned layout = format == RHI_TEX_DEPTH24 ? GL_DEPTH_COMPONENT : GL_RGBA;
    unsigned type = format == RHI_TEX_DEPTH24 ? GL_UNSIGNED_INT : GL_UNSIGNED_BYTE;
    glTexImage2D(GL_TEXTURE_2D, 0, (int)internal, w, h, 0, layout, type, NULL);
    glActiveTexture(GL_TEXTURE0 + prev);
    return hnd;
}

void rhi_texture_upload(int tex, int x, int y, int w, int h,
                        const void *pixels, int comps) {
    if (!tex) return;
    int prev = rhi_query_int(RHI_Q_ACTIVE_TEXTURE);
    glActiveTexture(GL_TEXTURE0);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    unsigned layout = comps == 1 ? GL_RED : comps == 3 ? GL_RGB : GL_RGBA;
    unsigned internal = tex_internal(texs[tex].format, comps);
    glBindTexture(GL_TEXTURE_2D, texs[tex].id);
    if (x == 0 && y == 0 && w == texs[tex].w && h == texs[tex].h)
        glTexImage2D(GL_TEXTURE_2D, 0, (int)internal, w, h, 0, layout,
                     GL_UNSIGNED_BYTE, pixels);
    else
        glTexSubImage2D(GL_TEXTURE_2D, 0, x, y, w, h, layout,
                        GL_UNSIGNED_BYTE, pixels);
    glActiveTexture(GL_TEXTURE0 + prev);
}

void rhi_texture_params(int tex, bool linear, bool clamp) {
    if (!tex) return;
    int prev = rhi_query_int(RHI_Q_ACTIVE_TEXTURE);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, texs[tex].id);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER,
                    linear ? GL_LINEAR : GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER,
                    linear ? GL_LINEAR : GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S,
                    clamp ? GL_CLAMP_TO_EDGE : GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T,
                    clamp ? GL_CLAMP_TO_EDGE : GL_REPEAT);
    glActiveTexture(GL_TEXTURE0 + prev);
}

void rhi_texture_destroy(int tex) {
    if (!tex || texs[tex].external) return;
    glDeleteTextures(1, &texs[tex].id);
    texs[tex].id = 0;
    texs[tex].used = false;
}

/* targets: the core ASSEMBLES them from its own texture + an optional
 * depth renderbuffer; the FBO machinery stays behind the interface */
int rhi_target_create(int w, int h, int tex, int kind) {
    int t = alloc_slot((void **)&tgts, &tgts_cap, &tgts_n, sizeof *tgts);
    if (!t) return 0;
    int prev_fb = rhi_query_int(RHI_Q_FRAMEBUFFER);
    /* the RENDERBUFFER binding is observable raw state the core's tests
     * pin (rp_render_target "restores GL bindings"): save/restore it
     * around the assembly like the FBO binding */
    GLint prev_rb = 0;
    glGetIntegerv(GL_RENDERBUFFER_BINDING, &prev_rb);
    glGenFramebuffers(1, &tgts[t].fbo);
    evict_stale_adopt(tgts[t].fbo, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, tgts[t].fbo);
    if (kind == RHI_TGT_DEPTH_ONLY) {
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                               GL_TEXTURE_2D, texs[tex].id, 0);
        unsigned none_buf = GL_NONE;
        glDrawBuffers(1, &none_buf);
    } else {
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                               GL_TEXTURE_2D, texs[tex].id, 0);
        if (kind == RHI_TGT_COLOR_DEPTH) {
            glGenRenderbuffers(1, &tgts[t].rb);
            glBindRenderbuffer(GL_RENDERBUFFER, tgts[t].rb);
            glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24,
                                  w, h);
            glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                                      GL_RENDERBUFFER, tgts[t].rb);
        }
        /* the engine set this explicitly ("One call, and the state is
         * explicit" - a later depth-renderbuffer swap must not leave
         * draws with no attachment) */
        unsigned col = GL_COLOR_ATTACHMENT0;
        glDrawBuffers(1, &col);
    }
    /* the caller's binding survives assembly (0 = the window; a host FBO
     * when embedded - rp_begin_frame captures it as the compose target) */
    rhi_begin(prev_fb);
    glBindRenderbuffer(GL_RENDERBUFFER, (GLuint)prev_rb);
    return t;
}

void rhi_target_destroy(int t) {
    if (!t || tgts[t].external) return; /* an adopted host object is not ours */
    if (tgts[t].fbo) glDeleteFramebuffers(1, &tgts[t].fbo);
    if (tgts[t].rb) glDeleteRenderbuffers(1, &tgts[t].rb);
    tgts[t].fbo = tgts[t].rb = 0;
    tgts[t].used = false;
}

bool rhi_target_complete(int t) {
    if (!t) return false;
    int prev_fb = rhi_query_int(RHI_Q_FRAMEBUFFER);
    glBindFramebuffer(GL_FRAMEBUFFER, tgts[t].fbo);
    unsigned s = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    rhi_begin(prev_fb);
    return s == GL_FRAMEBUFFER_COMPLETE;
}

void rhi_active_texture(int unit) {
    glActiveTexture(GL_TEXTURE0 + unit);
}

/* --- shaders/programs -------------------------------------------------- */
int rhi_shader_create(int stage, int nparts, const char *const *parts) {
    int h = alloc_slot((void **)&shds, &shds_cap, &shds_n, sizeof *shds);
    if (!h) return 0;
    unsigned st;
    switch (stage) {
    case RHI_STAGE_VERTEX: st = GL_VERTEX_SHADER; break;
    case RHI_STAGE_FRAGMENT: st = GL_FRAGMENT_SHADER; break;
#ifdef AME_GL_DIRECT
    default: return 0; /* no compute on the direct-bind targets - the
                        * caps say so and the core refuses first */
#else
    default: st = GL_COMPUTE_SHADER; break;
#endif
    }
    shds[h].id = glCreateShader(st);
    if (!shds[h].id) return 0;
    glShaderSource(shds[h].id, nparts, parts, NULL);
    glCompileShader(shds[h].id);
    shds[h].stage = stage;
    return h;
}

void rhi_shader_destroy(int s) {
    if (!s) return;
    glDeleteShader(shds[s].id);
    shds[s].id = 0;
    shds[s].used = false;
}

int rhi_program_create(int vs, int fs) {
    int p = alloc_slot((void **)&prgs, &prgs_cap, &prgs_n, sizeof *prgs);
    if (!p) return 0;
    prgs[p].id = glCreateProgram();
    if (!prgs[p].id) return 0;
    glAttachShader(prgs[p].id, shds[vs].id);
    if (fs) glAttachShader(prgs[p].id, shds[fs].id);
    prgs[p].vs = vs;
    prgs[p].fs = fs;
    return p;
}

bool rhi_program_link(int program) {
    if (!program) return false;
    glLinkProgram(prgs[program].id);
    return rhi_program_ok(program);
}

void rhi_program_destroy(int p) {
    if (!p) return;
    glDeleteProgram(prgs[p].id);
    prgs[p].id = 0;
    prgs[p].used = false;
}

void rhi_program_bind_attrib(int program, int index, const char *name) {
    if (program) glBindAttribLocation(prgs[program].id, index, name);
}

static void info_log(unsigned obj, int is_program, char *buf, size_t cap) {
    /* (status helpers below use the same objects) */
    if (!buf || !cap) return;
    buf[0] = '\0';
    GLint len = 0;
    if (is_program)
        glGetProgramiv(obj, GL_INFO_LOG_LENGTH, &len);
    else
        glGetShaderiv(obj, GL_INFO_LOG_LENGTH, &len);
    if (len > 0) {
        if (is_program)
            glGetProgramInfoLog(obj, (int)cap, &len, buf);
        else
            glGetShaderInfoLog(obj, (int)cap, &len, buf);
        buf[cap - 1] = '\0';
    }
}

void rhi_shader_log(int shader, char *buf, size_t cap) {
    if (shader) info_log(shds[shader].id, 0, buf, cap);
    else if (buf && cap) buf[0] = '\0';
}

bool rhi_shader_ok(int shader) {
    if (!shader) return false;
    GLint ok = GL_FALSE;
    glGetShaderiv(shds[shader].id, GL_COMPILE_STATUS, &ok);
    return ok == GL_TRUE;
}

bool rhi_program_ok(int program) {
    if (!program) return false;
    GLint ok = GL_FALSE;
    glGetProgramiv(prgs[program].id, GL_LINK_STATUS, &ok);
    return ok == GL_TRUE;
}

void rhi_program_log(int program, char *buf, size_t cap) {
    if (program) info_log(prgs[program].id, 1, buf, cap);
    else if (buf && cap) buf[0] = '\0';
}

int rhi_uniform_loc(int program, const char *name) {
    int loc = program ? glGetUniformLocation(prgs[program].id, name) : -1;
    return loc;
}

void rhi_uniform_1f(int loc, float v) { glUniform1f(loc, v); }
void rhi_uniform_2f(int loc, float x, float y) { glUniform2f(loc, x, y); }
void rhi_uniform_1i(int loc, int v) { glUniform1i(loc, v); }
void rhi_uniform_3fv(int loc, const float *v, int count) {
    glUniform3fv(loc, count, v);
}
void rhi_uniform_m4(int loc, const float *m, int count) {
    glUniformMatrix4fv(loc, count, GL_FALSE, m);
}

void rhi_use(int program) {
    glUseProgram(program ? prgs[program].id : 0);
}

/* layouts ARE VAOs on GL - the same object the core kept before the
 * split, so the state sequences are the ones the code always issued */
int rhi_layout_create(void) {
    int l = alloc_slot((void **)&vaos, &vaos_cap, &vaos_n, sizeof *vaos);
    if (!l) return 0;
    glGenVertexArrays(1, &vaos[l].id);
    glBindVertexArray(vaos[l].id);
    return l;
}

void rhi_layout_destroy(int l) {
    if (!l) return;
    glDeleteVertexArrays(1, &vaos[l].id);
    vaos[l].id = 0;
    vaos[l].used = false;
}

void rhi_bind_layout(int l) {
    glBindVertexArray(l ? vaos[l].id : 0);
}

void rhi_attrib(int layout, int index, int size, int type, bool normalized,
                size_t stride, size_t offset) {
    static const unsigned types[] = { GL_FLOAT, GL_UNSIGNED_BYTE,
                                      GL_UNSIGNED_SHORT, GL_UNSIGNED_INT,
                                      GL_INT, GL_BYTE };
    if (!layout) return;
    glBindVertexArray(vaos[layout].id);
    glEnableVertexAttribArray(index);
    glVertexAttribPointer(index, size, types[type], normalized,
                          (int)stride, (void *)offset);
}

void rhi_bind_texture(int unit, int tex) {
    /* atomic and unit-safe: its only visible effect is the UNIT's
     * binding; the active-unit cursor is the core's to move */
    int prev = rhi_query_int(RHI_Q_ACTIVE_TEXTURE);
    glActiveTexture(GL_TEXTURE0 + unit);
    glBindTexture(GL_TEXTURE_2D, tex ? texs[tex].id : 0);
    glActiveTexture(GL_TEXTURE0 + prev);
}

void rhi_bind_vertex(int stream, int buf, size_t offset, size_t stride) {
    (void)stream;
    glBindBuffer(GL_ARRAY_BUFFER, buf ? bufs[buf].id : 0);
    (void)offset; (void)stride;
}

static unsigned g_index_type = GL_UNSIGNED_INT;

void rhi_bind_index(int buf, int type) {
    static const unsigned types[] = { GL_FLOAT, GL_UNSIGNED_BYTE,
                                      GL_UNSIGNED_SHORT, GL_UNSIGNED_INT,
                                      GL_INT, GL_BYTE };
    g_index_type = types[type & 7];
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, buf ? bufs[buf].id : 0);
}

void rhi_draw_indexed(size_t count, size_t first_index) {
    size_t sz = g_index_type == GL_UNSIGNED_INT ? 4
              : g_index_type == GL_UNSIGNED_SHORT ? 2 : 1;
    glDrawElements(GL_TRIANGLES, (int)count, g_index_type,
                   (void *)(sz * first_index));
}

void rhi_draw(size_t count, size_t first) {
    glDrawArrays(GL_TRIANGLES, (int)first, (int)count);
}

void rhi_draw_fullscreen(void) {
    glDrawArrays(GL_TRIANGLES, 0, 3);
}

/* --- frame ------------------------------------------------------------- */
void rhi_frame_begin(void) { }
void rhi_frame_end(void) {
    glFinish();
}

void rhi_begin(int target) {
    glBindFramebuffer(GL_FRAMEBUFFER, target ? tgts[target].fbo : 0);
}

void rhi_end(void) {
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

void rhi_blit(int src, int dst, int sx, int sy, int sw, int sh,
              int dx, int dy, int dw, int dh) {
    glBindFramebuffer(GL_READ_FRAMEBUFFER, src ? tgts[src].fbo : 0);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, dst ? tgts[dst].fbo : 0);
    glBlitFramebuffer(sx, sy, sx + sw, sy + sh, dx, dy, dx + dw, dy + dh,
                      GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

void rhi_draw_buffers(int n, int attachment0) {
    (void)attachment0; /* the core's only shapes: none, or attachment 0 */
    unsigned bufs[1] = { GL_COLOR_ATTACHMENT0 };
    glDrawBuffers(n > 0 ? 1 : 0, n > 0 ? bufs : (const unsigned *)0);
}

static void clear_depth_value(double d) {
    /* render.c's measured workaround, moved VERBATIM: resolving
     * "glClearDepthf" through eglGetProcAddress on a desktop EGL/
     * llvmpipe context returns a NON-NULL pointer that silently does
     * nothing - no GL error, and glGetFloatv(GL_DEPTH_CLEAR_VALUE)
     * still reports the old value. glClearDepth (double) is the
     * spelling that works there; GLES3/WebGL2 keep only the f form. */
#ifdef AME_GL_DIRECT
    glClearDepthf((float)d);
#else
    if (glClearDepthD)
        glClearDepthD(d);
    else
        glClearDepthf((float)d);
#endif
}

void rhi_clear_color(float r, float g, float b, float a) {
    glClearColor(r, g, b, a);
}

void rhi_clear_depth(double d) {
    clear_depth_value(d);
}

void rhi_clear_mask(int mask) {
    GLbitfield bits = 0;
    if (mask & RHI_CLEAR_COLOR) bits |= GL_COLOR_BUFFER_BIT;
    if (mask & RHI_CLEAR_DEPTH) bits |= GL_DEPTH_BUFFER_BIT;
    glClear(bits);
}

void rhi_viewport(int x, int y, int w, int h) { glViewport(x, y, w, h); }

void rhi_enable(int cap) {
    switch (cap) {
    case RHI_DEPTH_TEST: glEnable(GL_DEPTH_TEST); break;
    case RHI_BLEND: glEnable(GL_BLEND); break;
    case RHI_CULL_FACE: glEnable(GL_CULL_FACE); break;
    case RHI_FRAMEBUFFER_SRGB: glEnable(GL_FRAMEBUFFER_SRGB); break;
    default: break;
    }
}

void rhi_disable(int cap) {
    switch (cap) {
    case RHI_DEPTH_TEST: glDisable(GL_DEPTH_TEST); break;
    case RHI_BLEND: glDisable(GL_BLEND); break;
    case RHI_CULL_FACE: glDisable(GL_CULL_FACE); break;
    case RHI_FRAMEBUFFER_SRGB: glDisable(GL_FRAMEBUFFER_SRGB); break;
    default: break;
    }
}

void rhi_depth_func(int func) { glDepthFunc(func); }
void rhi_depth_mask(bool write) { glDepthMask(write ? GL_TRUE : GL_FALSE); }
void rhi_blend_fn(int src, int dst) { glBlendFunc(src, dst); }
void rhi_cull_face(int face) { glCullFace(face); }
void rhi_color_mask(bool r, bool g, bool b, bool a) {
    glColorMask(r, g, b, a);
}

/* --- compute ----------------------------------------------------------- */
void rhi_bind_storage(int slot, int buf) {
#ifndef AME_GL_DIRECT
    if (glBindBufferBase_)
        glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, slot,
                          buf ? bufs[buf].id : 0);
#else
    (void)slot; (void)buf;
#endif
}

void rhi_bind_image(int slot, int tex, bool write, unsigned format) {
#ifndef AME_GL_DIRECT
    if (glBindImageTexture_)
        glBindImageTexture_(slot, tex ? texs[tex].id : 0, 0, GL_FALSE, 0,
                            write ? GL_READ_WRITE : GL_READ_ONLY, format);
#else
    (void)slot; (void)tex; (void)write; (void)format;
#endif
}

void rhi_dispatch(unsigned gx, unsigned gy, unsigned gz) {
#ifndef AME_GL_DIRECT
    if (glDispatchCompute_) glDispatchCompute_(gx, gy, gz);
#else
    (void)gx; (void)gy; (void)gz;
#endif
}

void rhi_barrier(void) {
#ifndef AME_GL_DIRECT
    /* ALL bits, as the core's call always did: every consumer of a
     * kernel's writes - readback, a later dispatch, the draw path -
     * must see them */
    if (glMemoryBarrier_)
        glMemoryBarrier_(GL_ALL_BARRIER_BITS);
#endif
}

/* --- readback + sync --------------------------------------------------- */
bool rhi_read_pixels(int target, int x, int y, int w, int h, void *out) {
    /* the read CHANGES NO BINDING STATE: the core's capture reads
     * whatever is bound (the frame's own target) and the callers keep
     * drawing afterwards as if nothing happened - leaving the default
     * framebuffer bound here silently moved every later draw to the
     * window (caught by the pixel tests: frames after a capture drew
     * into the wrong surface) */
    int prev_fb = rhi_query_int(RHI_Q_FRAMEBUFFER);
    /* DRAIN stale errors first: glGetError is the whole context's flag,
     * and a failed upload from minutes ago would otherwise poison THIS
     * read's verdict - the read would return false over pixels it read
     * fine, with no engine error set (caught by W3c.2c's browser parity
     * gate: a WebGL texImage2D that disliked an internalformat made the
     * capture fail as "AME_ERR_OK: success") */
    while (glGetError() != GL_NO_ERROR) {}
    /* BOUNDS AND LIVENESS (the 8c928c0 audit): the handle is 0 (the
     * window) or a USED target slot - an unchecked index reads a freed
     * slot's stale fbo name or runs off the table entirely */
    if (target != 0 && (target < 0 || target > tgts_n ||
                        !tgts[target].used)) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "rhi_gl: readback target is not live");
        return false;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, target ? tgts[target].fbo : 0);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(x, y, w, h, GL_RGBA, GL_UNSIGNED_BYTE, out);
    rhi_begin(prev_fb);
    /* the verdict is part of the contract: a failed read must not read
     * as success (the core captured uninitialized pixels and returned
     * true - found by the e81b62d re-audit) */
    return glGetError() == GL_NO_ERROR;
}

int rhi_fence(void) {
#ifndef AME_GL_DIRECT
    if (!glFenceSync_) return 0;
    int f = alloc_slot((void **)&fences, &fences_cap, &fences_n,
                       sizeof *fences);
    if (!f) return 0;
    fences[f].sync = glFenceSync_(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    return f;
#else
    return 0;
#endif
}

bool rhi_wait(int fence) {
#ifndef AME_GL_DIRECT
    /* the core's loop, moved: spin on 1s timeouts until the signal
     * lands; ONLY ALREADY_SIGNALED / CONDITION_SATISFIED prove GPU
     * completion, and anything else (GL_WAIT_FAILED) is the caller's
     * fallback case */
    if (!fence || !fences[fence].sync || !glClientWaitSync_) return true;
    unsigned wr = 0x911B; /* GL_TIMEOUT_EXPIRED */
    while (wr == 0x911B)
        wr = (unsigned)(uintptr_t)glClientWaitSync_(
            fences[fence].sync, 0x0001 /* GL_SYNC_FLUSH_COMMANDS_BIT */,
            1000000000ull);
    return wr == 0x911A /* ALREADY_SIGNALED */
        || wr == 0x911C /* CONDITION_SATISFIED */;
#else
    (void)fence;
    return true;
#endif
}

void rhi_fence_destroy(int fence) {
#ifndef AME_GL_DIRECT
    if (!fence || !fences[fence].sync) return;
    if (glDeleteSync_) glDeleteSync_(fences[fence].sync);
    fences[fence].sync = NULL;
    fences[fence].used = false;
#else
    (void)fence;
#endif
}

/* --- queries + errors --------------------------------------------------- */
int rhi_query_int(int what) {
    int v = 0;
    switch (what) {
    /* The binding queries return HANDLES, not GL names: the core's
     * save/restore sites feed them straight back to rhi_begin /
     * rhi_bind_texture. 0 = the backbuffer / no texture, which is
     * exactly what the raw names meant. */
    case RHI_Q_FRAMEBUFFER: {
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &v);
        if (v == 0) return 0;
        /* OWNED entries first: GL reuses raw IDs, so a stale adopted
         * entry can shadow a live owned one if the scan meets it first */
        for (int i = 1; i <= tgts_n; i++)
            if (tgts[i].used && !tgts[i].external &&
                tgts[i].fbo == (unsigned)v) return i;
        for (int i = 1; i <= tgts_n; i++)
            if (tgts[i].used && tgts[i].external &&
                tgts[i].fbo == (unsigned)v) return i;
        /* EXTERNAL target - a host's own FBO (the embedded case every
         * capture path insists on: a test's framebuffer, a page's). The
         * core rebinds what the query returned, so adopt the raw name as
         * a handle. Never destroyed by us - it is not ours. */
        {
            int t = alloc_slot((void **)&tgts, &tgts_cap, &tgts_n,
                               sizeof *tgts);
            if (t) {
                tgts[t].fbo = (unsigned)v;
                tgts[t].external = true;
            }
            return t;
        }
    }
    case RHI_Q_ACTIVE_TEXTURE:
        glGetIntegerv(GL_ACTIVE_TEXTURE, &v);
        return v - (int)GL_TEXTURE0; /* unit index */
    case RHI_Q_TEXTURE_BINDING: {
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &v);
        if (v == 0) return 0;
        for (int i = 1; i <= texs_n; i++)
            if (texs[i].used && !texs[i].external &&
                texs[i].id == (unsigned)v) return i;
        for (int i = 1; i <= texs_n; i++)
            if (texs[i].used && texs[i].external &&
                texs[i].id == (unsigned)v) return i;
        /* external texture (same adoption rule as targets) */
        {
            int hnd = alloc_slot((void **)&texs, &texs_cap, &texs_n,
                                 sizeof *texs);
            if (hnd) {
                texs[hnd].id = (unsigned)v;
                texs[hnd].external = true;
            }
            return hnd;
        }
    }
    case RHI_Q_DEPTH_FUNC: glGetIntegerv(GL_DEPTH_FUNC, &v); break;
    case RHI_Q_GL_MAJOR: glGetIntegerv(GL_MAJOR_VERSION, &v); break;
    case RHI_Q_GL_MINOR: glGetIntegerv(GL_MINOR_VERSION, &v); break;
    case RHI_Q_MAX_TEXTURE: glGetIntegerv(GL_MAX_TEXTURE_SIZE, &v); break;
    case RHI_Q_SSBO_MAX: glGetIntegerv(0x90DC /* MAX_SHADER_STORAGE_BLOCKS */,
                                       &v); break;
    case RHI_Q_WORKGROUP_MAX:
        glGetIntegerv(0x90EB /* MAX_COMPUTE_WORK_GROUP_INVOCATIONS */, &v);
        break;
    case RHI_Q_WORKGROUP_COUNT_X:
    case RHI_Q_WORKGROUP_COUNT_Y:
    case RHI_Q_WORKGROUP_COUNT_Z:
#ifndef AME_GL_DIRECT
        if (glGetIntegeri_v_)
            glGetIntegeri_v_(0x91BE /* MAX_COMPUTE_WORK_GROUP_COUNT */,
                             (unsigned)(what - RHI_Q_WORKGROUP_COUNT_X), &v);
#endif
        break;
    default: v = 0; break;
    }
    return v;
}

bool rhi_query_bool(int what) {
    GLboolean b = GL_FALSE;
    if (what == RHI_Q_DEPTH_WRITEMASK) glGetBooleanv(GL_DEPTH_WRITEMASK, &b);
    return b == GL_TRUE;
}

float rhi_query_float(int what) {
    float v = 0.0f;
    if (what == RHI_Q_DEPTH_CLEAR) glGetFloatv(GL_DEPTH_CLEAR_VALUE, &v);
    return v;
}

unsigned rhi_error(void) { return glGetError(); }
void rhi_finish(void) { glFinish(); }
const char *rhi_string(int which) {
    return (const char *)glGetString(which == RHI_STR_VERSION ? GL_VERSION
                                                             : GL_RENDERER);
}
