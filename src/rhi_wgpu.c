/* src/rhi_wgpu.c - the WebGPU backend of the renderer's GPU interface
 * (W3b of the WebGPU pivot, #241; contract in src/internal/rhi.h).
 *
 * The substrate is SDLop's WebGPU bridge (its "Add browser WebGPU
 * support", merged): the standard WebGPU C API in <webgpu/webgpu.h>,
 * forwarded to the browser's navigator.gpu by web/webgpu.mjs, plus
 * SDL_Window <-> WGPUSurface glue in <SDL3/SDLop_webgpu.h>. Shader
 * content is the BAKE'S WGSL (tools/shader_wgsl_bake.py), never GLSL
 * (the W2 ruling: API-specific shaders, translated at build time).
 *
 * SLICE 2a: shaders, programs, the bake's reflect map, and typed uniform
 * writes land on top of slice 1's bring-up, resources, fences and state
 * capture. Passes, pipelines keyed on draw state, draws and present
 * remain W3b.2b; the slice 1 refusals stay rather than reporting success
 * for work the backend did not do. THREE LIMITS of this slice are
 * contract-visible, named here and again where they bite:
 *  - shader status is ASYNC in WebGPU: bad WGSL still returns a module
 *    object (the bridge's createShaderModule cannot fail on it), so
 *    rhi_shader_ok means "created, no error observed yet" - NOT the
 *    compile verdict GL gives - and a Validation error-scope latch feeds
 *    rhi_shader_log when the real verdict lands;
 *  - compute kernels are REFUSED: the core passes GLSL kernel source
 *    (the W2 ruling wants API-specific source) and the //ame-reflect map
 *    does not cover the kernel's explicit std430/image bindings;
 *  - the uniform setters write per-binding SCRATCH buffers, correct for a
 *    frame whose uniforms are written once before one draw - a frame with
 *    several draws changing uniforms needs W3b.2b's ring (see
 *    write_uniform's note).
 * Still to come for 2b: the reflect vocabulary's storage/image kinds (and
 * a depth kind - texture2d is a filterable float sample today), then the
 * pipelines, passes, draws and present.
 *
 * ASYNC REALITIES, stated up front:
 *  - the device only exists after the host's event loop turns, so
 *    bring-up is TWO-PHASE (rhi_start / rhi_ready) and the bootstrap
 *    waits before rhi_init;
 *  - rhi_buffer_read cannot be synchronous in a browser (mapAsync needs
 *    the loop) and there is no JSPI promise today, so it refuses with a
 *    named error - the compute readback path stays GL-side until the
 *    core's readback is made async;
 *  - fences are submission tokens only: the core fences exactly one
 *    thing (the mapped VBO, whose mode is 0 here - no persistent maps),
 *    so the fence path is never entered and returns honest no-ops. */
#include "internal/rhi.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#include <ame/error.h>

#include <SDL3/SDL.h>
#include <SDL3/SDLop_webgpu.h>

/* ---- handle tables (the same shape as rhi_gl.c) --------------------- */
enum { RW_FIRST_CAP = 64 };

static struct { bool used; WGPUBuffer buf; size_t bytes; int usage; } *bufs;
static int bufs_n, bufs_cap;
static struct { bool used; WGPUTexture tex; WGPUTextureView view;
                WGPUSampler samp; int w, h, format; } *texs;
static int texs_n, texs_cap;
static struct { bool used; WGPUTextureView color, depth; int w, h, kind; } *tgts;
static int tgts_n, tgts_cap;

enum { RW_FLOAT, RW_INT, RW_VEC2, RW_VEC3, RW_VEC4, RW_MAT4, RW_TEXTURE2D };
typedef struct { char *name; int binding, type; } rw_reflect;
typedef struct { const rw_reflect *entry; WGPUBuffer buf; int unit; } rw_binding;

static struct { bool used, alive; WGPUShaderModule module; int stage;
                size_t refs, map_n; rw_reflect *map; char *diag; } *shaders;
static int shaders_n, shaders_cap;
typedef struct {
    bool used;
    int vs, fs;
    char **attribs;
    size_t attribs_cap, map_n;
    rw_binding *map;
    WGPUBindGroupLayout group;
    WGPUPipelineLayout layout;
    char *diag;
} rw_program;
static rw_program *programs;
static int programs_n, programs_cap;
static int g_program;

/* Texture slots are draw-time inputs (W3b.2b); changing a unit does not
 * change a program's sampler-to-unit assignment. */
static struct { int active; int *tex; size_t cap; } units;

static int alloc_slot(void **p, int *cap, int *n, size_t esz) {
    char *tbl = *p;
    for (int i = 1; i <= *n; i++)
        if (!*(unsigned char *)(tbl + (size_t)i * esz)) {
            memset(tbl + (size_t)i * esz, 0, esz);
            tbl[(size_t)i * esz] = 1;
            return i;
        }
    if (*n + 1 >= *cap) {
        int nc = *cap ? *cap * 2 : RW_FIRST_CAP;
        void *q = realloc(*p, (size_t)nc * esz);
        if (!q) return 0;
        memset((char *)q + (size_t)*cap * esz, 0, (size_t)(nc - *cap) * esz);
        *p = q;
        *cap = nc;
    }
    int slot = ++*n;
    memset((char *)*p + (size_t)slot * esz, 0, esz);
    ((unsigned char *)*p)[(size_t)slot * esz] = 1;
    return slot;
}

/* ---- bring-up ------------------------------------------------------- */
static void *g_window;
static WGPUInstance g_instance;
static WGPUAdapter g_adapter;
static WGPUDevice g_device;
static WGPUQueue g_queue;
static WGPUSurface g_surface;
static WGPUTextureFormat g_surface_format;
static rhi_caps g_caps;
static bool g_failed;

static void on_device(WGPURequestDeviceStatus st, WGPUDevice dev,
                      WGPUStringView msg, void *u1, void *u2) {
    (void)u1; (void)u2;
    if (st != WGPURequestDeviceStatus_Success || !dev) {
        ame_set_errorf(AME_ERR_PLATFORM, "rhi_wgpu: device request failed: %.*s",
                       (int)msg.length, msg.data ? msg.data : "");
        g_failed = true;
        return;
    }
    g_device = dev;
    g_queue = wgpuDeviceGetQueue(dev);
    /* the surface belongs to the window the bootstrap named */
    g_surface = SDLop_WebGPUCreateSurface((SDL_Window *)g_window, g_instance);
    if (!g_surface) {
        ame_set_errorf(AME_ERR_PLATFORM, "rhi_wgpu: no surface: %s",
                       SDL_GetError());
        g_failed = true;
        return;
    }
    g_surface_format = SDLop_WebGPUGetPreferredCanvasFormat();
}

static void on_adapter(WGPURequestAdapterStatus st, WGPUAdapter ad,
                       WGPUStringView msg, void *u1, void *u2) {
    (void)u1; (void)u2;
    if (st != WGPURequestAdapterStatus_Success || !ad) {
        ame_set_errorf(AME_ERR_PLATFORM, "rhi_wgpu: adapter request failed: %.*s",
                       (int)msg.length, msg.data ? msg.data : "");
        g_failed = true;
        return;
    }
    g_adapter = ad;
    WGPUDeviceDescriptor d = WGPU_DEVICE_DESCRIPTOR_INIT;
    WGPURequestDeviceCallbackInfo cb = WGPU_REQUEST_DEVICE_CALLBACK_INFO_INIT;
    cb.mode = WGPUCallbackMode_AllowSpontaneous;
    cb.callback = on_device;
    (void)wgpuAdapterRequestDevice(ad, &d, cb);
}

void rhi_start(void *window) {
    g_window = window;
    if (g_instance || g_failed)
        return;
    if (!SDLop_WebGPUAvailable()) {
        ame_set_error(AME_ERR_PLATFORM,
                      "rhi_wgpu: this browser exposes no navigator.gpu");
        g_failed = true;
        return;
    }
    g_instance = wgpuCreateInstance(NULL);
    if (!g_instance) {
        ame_set_error(AME_ERR_PLATFORM, "rhi_wgpu: wgpuCreateInstance failed");
        g_failed = true;
        return;
    }
    WGPURequestAdapterOptions o = WGPU_REQUEST_ADAPTER_OPTIONS_INIT;
    WGPURequestAdapterCallbackInfo cb = WGPU_REQUEST_ADAPTER_CALLBACK_INFO_INIT;
    cb.mode = WGPUCallbackMode_AllowSpontaneous;
    cb.callback = on_adapter;
    (void)wgpuInstanceRequestAdapter(g_instance, &o, cb);
}

bool rhi_ready(void) {
    return g_device != NULL;
}

const rhi_caps *rhi_get_caps(void) { return &g_caps; }

int rhi_init(void) {
    if (!g_device) {
        ame_set_error(AME_ERR_NOT_INITIALIZED,
                      "rhi_wgpu: rhi_init before the device is ready "
                      "(the bootstrap must wait for rhi_ready)");
        return 0;
    }
    memset(&g_caps, 0, sizeof g_caps);
    /* NO persistent maps on WebGPU: the VBO ladder is mode 0 and the
     * core takes its subdata path. Compute and image load/store exist
     * (the copies and dispatches are slice 2); readback does NOT
     * (mapAsync needs the host's event loop - see the file header). */
    g_caps.vbo_storage_mode = 0;
    g_caps.compute = true;
    g_caps.compute_images = true;
    g_caps.buffer_copy = true;
    g_caps.npot = true;
    WGPULimits lim = WGPU_LIMITS_INIT;
    if (wgpuDeviceGetLimits(g_device, &lim) == WGPUStatus_Success)
        g_caps.max_texture = (int)lim.maxTextureDimension2D;
    else
        g_caps.max_texture = 2048;
    return 1;
}

void rhi_shutdown(void) {
    for (int i = 1; i <= programs_n; i++)
        rhi_program_destroy(i);
    for (int i = 1; i <= shaders_n; i++)
        rhi_shader_destroy(i);
    free(programs); programs = NULL; programs_n = programs_cap = 0;
    free(shaders); shaders = NULL; shaders_n = shaders_cap = 0;
    free(units.tex); units.tex = NULL; units.cap = 0; units.active = 0;
    for (int i = 1; i <= texs_n; i++) {
        if (!texs[i].used) continue;
        if (texs[i].view) wgpuTextureViewRelease(texs[i].view);
        if (texs[i].samp) wgpuSamplerRelease(texs[i].samp);
        if (texs[i].tex) wgpuTextureRelease(texs[i].tex);
    }
    for (int i = 1; i <= bufs_n; i++)
        if (bufs[i].used && bufs[i].buf) wgpuBufferRelease(bufs[i].buf);
    for (int i = 1; i <= tgts_n; i++)
        if (tgts[i].used) {
            if (tgts[i].depth) wgpuTextureViewRelease(tgts[i].depth);
            if (tgts[i].color) wgpuTextureViewRelease(tgts[i].color);
        }
    free(bufs); bufs = NULL; bufs_n = bufs_cap = 0;
    free(texs); texs = NULL; texs_n = texs_cap = 0;
    free(tgts); tgts = NULL; tgts_n = tgts_cap = 0;
    if (g_surface) { wgpuSurfaceRelease(g_surface); g_surface = NULL; }
    if (g_device) { wgpuDeviceRelease(g_device); g_device = NULL; }
    if (g_adapter) { wgpuAdapterRelease(g_adapter); g_adapter = NULL; }
    if (g_instance) { wgpuInstanceRelease(g_instance); g_instance = NULL; }
}

/* ---- resources ------------------------------------------------------ */
int rhi_buffer_create(size_t bytes, int usage) {
    int h = alloc_slot((void **)&bufs, &bufs_cap, &bufs_n, sizeof *bufs);
    if (!h) return 0;
    WGPUBufferDescriptor d = WGPU_BUFFER_DESCRIPTOR_INIT;
    d.size = bytes ? bytes : 4; /* WebGPU forbids zero-size buffers */
    d.usage = WGPUBufferUsage_CopyDst | WGPUBufferUsage_CopySrc;
    if (usage & RHI_USAGE_INDEX)
        d.usage |= WGPUBufferUsage_Index;
    if (usage & RHI_USAGE_STORAGE)
        d.usage |= WGPUBufferUsage_Storage;
    if (!(usage & RHI_USAGE_INDEX) && !(usage & RHI_USAGE_STORAGE))
        d.usage |= WGPUBufferUsage_Vertex;
    bufs[h].buf = wgpuDeviceCreateBuffer(g_device, &d);
    if (!bufs[h].buf) return 0;
    bufs[h].bytes = bytes;
    bufs[h].usage = usage;
    return h;
}

void rhi_buffer_update(int buf, size_t offset, const void *data, size_t bytes) {
    if (!buf || !data) return;
    wgpuQueueWriteBuffer(g_queue, bufs[buf].buf, offset, data, bytes);
}

bool rhi_buffer_copy(int dst, size_t dst_off, int src, size_t src_off,
                     size_t bytes) {
    if (!dst || !src) return false;
    WGPUCommandEncoder e = wgpuDeviceCreateCommandEncoder(g_device, NULL);
    wgpuCommandEncoderCopyBufferToBuffer(e, bufs[src].buf, src_off,
                                         bufs[dst].buf, dst_off, bytes);
    WGPUCommandBuffer cb = wgpuCommandEncoderFinish(e, NULL);
    wgpuQueueSubmit(g_queue, 1, &cb);
    wgpuCommandBufferRelease(cb);
    wgpuCommandEncoderRelease(e);
    return true;
}

void rhi_buffer_read(int buf, void *out, size_t bytes) {
    /* see the header: mapAsync needs the host's event loop, so a
     * synchronous read cannot exist here today */
    (void)buf; (void)out; (void)bytes;
    ame_set_error(AME_ERR_UNSUPPORTED,
                  "rhi_wgpu: buffer readback is asynchronous on this backend; "
                  "the core's synchronous readback stays GL-side until it is "
                  "made async");
}

void rhi_buffer_destroy(int buf) {
    if (!buf) return;
    if (bufs[buf].buf) wgpuBufferRelease(bufs[buf].buf);
    bufs[buf].buf = NULL;
    bufs[buf].used = false;
}

static WGPUTextureFormat tex_format(int format) {
    switch (format) {
    case RHI_TEX_RGB8: /* WebGPU has no RGB8: RGBA8 is the honest widening
                        * (the core uploads 3-channel data as 4) */
    case RHI_TEX_RGBA8: return WGPUTextureFormat_RGBA8Unorm;
    case RHI_TEX_SRGB8:
    case RHI_TEX_SRGB8_ALPHA8: return WGPUTextureFormat_RGBA8UnormSrgb;
    case RHI_TEX_DEPTH24: return WGPUTextureFormat_Depth32Float;
    default: return WGPUTextureFormat_RGBA8Unorm; /* COVERAGE */
    }
}

int rhi_texture_create(int w, int h, int format) {
    int t = alloc_slot((void **)&texs, &texs_cap, &texs_n, sizeof *texs);
    if (!t) return 0;
    WGPUTextureDescriptor d = WGPU_TEXTURE_DESCRIPTOR_INIT;
    d.size.width = (uint32_t)w;
    d.size.height = (uint32_t)h;
    d.format = tex_format(format);
    d.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst;
    if (format != RHI_TEX_DEPTH24)
        d.usage |= WGPUTextureUsage_RenderAttachment;
    if (format == RHI_TEX_RGBA8 || format == RHI_TEX_COVERAGE ||
        format == RHI_TEX_RGB8)
        d.usage |= WGPUTextureUsage_StorageBinding;
    texs[t].tex = wgpuDeviceCreateTexture(g_device, &d);
    if (!texs[t].tex) return 0;
    texs[t].view = wgpuTextureCreateView(texs[t].tex, NULL);
    WGPUSamplerDescriptor s = WGPU_SAMPLER_DESCRIPTOR_INIT;
    texs[t].samp = wgpuDeviceCreateSampler(g_device, &s);
    texs[t].w = w;
    texs[t].h = h;
    texs[t].format = format;
    return t;
}

void rhi_texture_upload(int tex, int x, int y, int w, int h,
                        const void *pixels, int comps) {
    if (!tex || !pixels) return;
    (void)comps; /* the core expands coverage to RGBA and colour uploads
                  * are RGBA; the widening of 3-channel data is slice 2's
                  * staging detail, noted in rhi.h */
    WGPUTexelCopyBufferLayout l = WGPU_TEXEL_COPY_BUFFER_LAYOUT_INIT;
    l.bytesPerRow = (uint32_t)(w * 4);
    WGPUTexelCopyTextureInfo dst = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
    dst.texture = texs[tex].tex;
    dst.origin = (WGPUOrigin3D){ (uint32_t)x, (uint32_t)y, 0 };
    WGPUExtent3D size = { (uint32_t)w, (uint32_t)h, 1 };
    wgpuQueueWriteTexture(g_queue, &dst, pixels, (size_t)w * (size_t)h * 4,
                          &l, &size);
}

void rhi_texture_params(int tex, bool linear, bool clamp) {
    if (!tex) return;
    WGPUSamplerDescriptor s = WGPU_SAMPLER_DESCRIPTOR_INIT;
    s.magFilter = linear ? WGPUFilterMode_Linear : WGPUFilterMode_Nearest;
    s.minFilter = linear ? WGPUFilterMode_Linear : WGPUFilterMode_Nearest;
    s.addressModeU = clamp ? WGPUAddressMode_ClampToEdge : WGPUAddressMode_Repeat;
    s.addressModeV = clamp ? WGPUAddressMode_ClampToEdge : WGPUAddressMode_Repeat;
    wgpuSamplerRelease(texs[tex].samp);
    texs[tex].samp = wgpuDeviceCreateSampler(g_device, &s);
}

void rhi_texture_destroy(int tex) {
    if (!tex) return;
    if (texs[tex].view) wgpuTextureViewRelease(texs[tex].view);
    if (texs[tex].samp) wgpuSamplerRelease(texs[tex].samp);
    if (texs[tex].tex) wgpuTextureRelease(texs[tex].tex);
    texs[tex].used = false;
}

/* targets: the same assembly model (the core's texture + a kind) */
int rhi_target_create(int w, int h, int tex, int kind) {
    int t = alloc_slot((void **)&tgts, &tgts_cap, &tgts_n, sizeof *tgts);
    if (!t) return 0;
    tgts[t].w = w;
    tgts[t].h = h;
    tgts[t].kind = kind;
    if (kind == RHI_TGT_DEPTH_ONLY) {
        tgts[t].depth = texs[tex].view;
    } else {
        tgts[t].color = texs[tex].view;
        if (kind == RHI_TGT_COLOR_DEPTH) {
            /* the depth attachment is the backend's own texture (the GL
             * backend owned a renderbuffer here) */
            WGPUTextureDescriptor d = WGPU_TEXTURE_DESCRIPTOR_INIT;
            d.size.width = (uint32_t)w;
            d.size.height = (uint32_t)h;
            d.format = WGPUTextureFormat_Depth32Float;
            d.usage = WGPUTextureUsage_RenderAttachment;
            WGPUTexture dt = wgpuDeviceCreateTexture(g_device, &d);
            tgts[t].depth = dt ? wgpuTextureCreateView(dt, NULL) : NULL;
            if (dt) wgpuTextureRelease(dt);
        }
    }
    return t;
}

void rhi_target_destroy(int t) {
    if (!t) return;
    if (tgts[t].depth && tgts[t].kind == RHI_TGT_COLOR_DEPTH)
        wgpuTextureViewRelease(tgts[t].depth);
    if (tgts[t].color) wgpuTextureViewRelease(tgts[t].color);
    tgts[t].used = false;
}

bool rhi_target_complete(int t) {
    /* WebGPU validates at draw time; a target assembled from live views
     * is complete as constructed */
    return t && tgts[t].used && (tgts[t].color || tgts[t].depth);
}

/* ---- fences (submission tokens; see the header) --------------------- */
static int g_fences;

int rhi_fence(void) {
    return ++g_fences; /* a token, not a waitable object - the only
                        * fence user (the mapped VBO) never runs here */
}

bool rhi_wait(int fence) {
    (void)fence;
    return true; /* nothing to wait for: no persistent maps */
}

void rhi_fence_destroy(int fence) {
    (void)fence;
}

/* ---- slice 2 surface: honest refusals ------------------------------- */
void rhi_frame_begin(void) { }
void rhi_frame_end(void) {
    ame_set_error(AME_ERR_UNSUPPORTED,
                  "rhi_wgpu: rhi_frame_end/present lands with the draw pass "
                  "(W3b.2)");
}

void rhi_begin(int target) { (void)target; }
void rhi_end(void) { }
void rhi_blit(int src, int dst, int sx, int sy, int sw, int sh,
              int dx, int dy, int dw, int dh) {
    (void)src; (void)dst; (void)sx; (void)sy; (void)sw; (void)sh;
    (void)dx; (void)dy; (void)dw; (void)dh;
    ame_set_error(AME_ERR_UNSUPPORTED, "rhi_wgpu: blit lands with the draw pass");
}
void rhi_draw_buffers(int n, int attachment0) { (void)n; (void)attachment0; }

/* the state capture is the pipeline key's input (W3b.2); today it is
 * stored and no GPU object changes */
static struct { int depth_on, func, blend_on, src, dst, cull_on, face;
                int mask; int vp[4]; int fb_srgb; } st;

void rhi_enable(int cap) {
    if (cap == RHI_DEPTH_TEST) st.depth_on = 1;
    else if (cap == RHI_BLEND) st.blend_on = 1;
    else if (cap == RHI_CULL_FACE) st.cull_on = 1;
    else if (cap == RHI_FRAMEBUFFER_SRGB) st.fb_srgb = 1;
}
void rhi_disable(int cap) {
    if (cap == RHI_DEPTH_TEST) st.depth_on = 0;
    else if (cap == RHI_BLEND) st.blend_on = 0;
    else if (cap == RHI_CULL_FACE) st.cull_on = 0;
    else if (cap == RHI_FRAMEBUFFER_SRGB) st.fb_srgb = 0;
}
void rhi_depth_func(int func) { st.func = func; }
void rhi_depth_mask(bool write) { st.mask = write ? 1 : 0; }
void rhi_blend_fn(int src, int dst) { st.src = src; st.dst = dst; }
void rhi_cull_face(int face) { st.face = face; }
void rhi_color_mask(bool r, bool g, bool b, bool a) {
    (void)r; (void)g; (void)b; (void)a; /* pipeline-independent on wgpu
                                         * (per-draw write mask) - slice 2 */
}
void rhi_viewport(int x, int y, int w, int h) {
    st.vp[0] = x; st.vp[1] = y; st.vp[2] = w; st.vp[3] = h;
}

void rhi_clear_color(float r, float g, float b, float a) {
    (void)r; (void)g; (void)b; (void)a;
}
void rhi_clear_depth(double d) { (void)d; }
void rhi_clear_mask(int mask) {
    (void)mask;
    ame_set_error(AME_ERR_UNSUPPORTED, "rhi_wgpu: clears land with the draw pass");
}

/* ---- shaders and the bake's reflect map ----------------------------- */
static void *grow_array(void *p, size_t *cap, size_t need, size_t esz) {
    if (need <= *cap) return p;
    if (need > SIZE_MAX / esz) return NULL;
    size_t nc = *cap <= SIZE_MAX / esz / 2 ? *cap * 2 : need;
    if (nc < need) nc = need;
    void *q = realloc(p, nc * esz);
    if (!q) return NULL;
    memset((char *)q + *cap * esz, 0, (nc - *cap) * esz);
    *cap = nc;
    return q;
}

static char *copy_name(const char *name, size_t len) {
    char *s = malloc(len + 1);
    if (!s) return NULL;
    memcpy(s, name, len);
    s[len] = '\0';
    return s;
}

static char *copy_msg(WGPUStringView msg) {
    /* a runaway diagnostic cannot eat the heap */
    size_t n = msg.data ? msg.length : 0;
    if (n > 1024) n = 1024;
    return copy_name(msg.data ? msg.data : "", n);
}

static char *join_source(int nparts, const char *const *parts, size_t *len) {
    if (nparts <= 0 || !parts) return NULL;
    *len = 0;
    for (int i = 0; i < nparts; i++) {
        if (!parts[i]) return NULL;
        size_t n = strlen(parts[i]);
        if (n > SIZE_MAX - 1 - *len) return NULL;
        *len += n;
    }
    char *src = malloc(*len + 1);
    if (!src) return NULL;
    char *p = src;
    for (int i = 0; i < nparts; i++) {
        size_t n = strlen(parts[i]);
        memcpy(p, parts[i], n);
        p += n;
    }
    *p = '\0';
    return src;
}

typedef struct { const char *p; size_t n; } rw_word;

static bool reflect_space(char c) {
    return c == ' ' || c == '\t' || c == '\r';
}

static rw_word reflect_word(const char **p, const char *end) {
    while (*p < end && reflect_space(**p)) ++*p;
    const char *start = *p;
    while (*p < end && !reflect_space(**p)) ++*p;
    return (rw_word){ start, (size_t)(*p - start) };
}

static bool word_is(rw_word word, const char *s) {
    return word.n == strlen(s) && memcmp(word.p, s, word.n) == 0;
}

static bool reflect_binding(rw_word word, int *binding) {
    if (!word.n) return false;
    *binding = 0;
    for (size_t i = 0; i < word.n; i++) {
        int digit = word.p[i] - '0';
        if (digit < 0 || digit > 9 || *binding > (INT_MAX - digit) / 10)
            return false;
        *binding = *binding * 10 + digit;
    }
    return true;
}

static int reflect_type(rw_word kind, rw_word type) {
    if (word_is(kind, "texture2d") && !type.n) return RW_TEXTURE2D;
    if (!word_is(kind, "uniform")) return -1;
    if (word_is(type, "float")) return RW_FLOAT;
    if (word_is(type, "int")) return RW_INT;
    if (word_is(type, "vec2")) return RW_VEC2;
    if (word_is(type, "vec3")) return RW_VEC3;
    if (word_is(type, "vec4")) return RW_VEC4;
    if (word_is(type, "mat4")) return RW_MAT4;
    return -1;
}

static const char *parse_reflect(const char *src, const char *end,
                                 rw_reflect **map, size_t *n) {
    static const char prefix[] = "//ame-reflect:";
    size_t cap = 0;
    while (src < end) {
        const char *line = src;
        const char *eol = memchr(src, '\n', (size_t)(end - src));
        if (!eol) eol = end;
        src = eol < end ? eol + 1 : end;
        while (line < eol && reflect_space(*line)) line++;
        if ((size_t)(eol - line) < sizeof prefix - 1 ||
            memcmp(line, prefix, sizeof prefix - 1) != 0)
            continue;
        line += sizeof prefix - 1;
        rw_word name = reflect_word(&line, eol);
        rw_word number = reflect_word(&line, eol);
        rw_word kind = reflect_word(&line, eol);
        rw_word type = reflect_word(&line, eol);
        int binding, t = reflect_type(kind, type);
        if (!name.n || !reflect_binding(number, &binding) || t < 0 ||
            reflect_word(&line, eol).n)
            return "malformed //ame-reflect entry";
        rw_reflect *q = grow_array(*map, &cap, *n + 1, sizeof **map);
        if (!q) return "could not allocate the //ame-reflect map";
        *map = q;
        char *s = copy_name(name.p, name.n);
        if (!s) return "could not allocate a //ame-reflect name";
        q[(*n)++] = (rw_reflect){ s, binding, t };
    }
    return NULL;
}

static void free_reflect(rw_reflect *map, size_t n) {
    for (size_t i = 0; i < n; i++)
        free(map[i].name);
    free(map);
}

/* THE VERDICT LATCH (header limit 1). The error-scope callback receives
 * a shader's validation verdict asynchronously. u1 is the MODULE the
 * scope wrapped - the lookup is by module, never by handle, because a
 * destroyed handle can be reused before the callback lands and a stale
 * verdict must never poison its successor. */
static void on_shader_scope(WGPUPopErrorScopeStatus status, WGPUErrorType type,
                            WGPUStringView msg, void *u1, void *u2) {
    (void)u2;
    if (status != WGPUPopErrorScopeStatus_Success ||
        type == WGPUErrorType_NoError)
        return;
    for (int i = 1; i <= shaders_n; i++)
        if (shaders[i].used && shaders[i].module == (WGPUShaderModule)u1) {
            free(shaders[i].diag);
            shaders[i].diag = copy_msg(msg);
            return;
        }
}

int rhi_shader_create(int stage, int nparts, const char *const *parts) {
    static const char *const names[] = {
        [RHI_STAGE_VERTEX] = "vertex",
        [RHI_STAGE_FRAGMENT] = "fragment",
        [RHI_STAGE_COMPUTE] = "compute",
    };
    rw_reflect *map = NULL;
    size_t n = 0, len;
    char *src = NULL;
    const char *why = "invalid stage";
    int s = 0;
    if (stage == RHI_STAGE_COMPUTE) {
        /* REFUSED, not stubbed (header limit 2): the core passes GLSL
         * kernel source here (the W2 ruling wants API-specific source)
         * and the //ame-reflect map does not cover the kernel's explicit
         * std430/image bindings - a layout built from the map alone would
         * silently omit them. W3b.2b adds the storage/image reflect
         * kinds and the dispatch that consumes them. */
        ame_set_error(AME_ERR_UNSUPPORTED,
                      "rhi_wgpu: compute kernels are refused on this backend "
                      "until kernel source and bindings have a WGSL story");
        return 0;
    }
    if (stage < RHI_STAGE_VERTEX || stage > RHI_STAGE_COMPUTE) goto fail;
    why = "the device is not ready";
    if (!g_device) goto fail;
    why = "could not join WGSL source parts";
    src = join_source(nparts, parts, &len);
    if (!src) goto fail;
    why = parse_reflect(src, src + len, &map, &n);
    if (why) goto fail;
    why = "could not allocate a shader handle";
    s = alloc_slot((void **)&shaders, &shaders_cap, &shaders_n, sizeof *shaders);
    if (!s) goto fail;
    WGPUShaderSourceWGSL wgsl = WGPU_SHADER_SOURCE_WGSL_INIT;
    wgsl.code = (WGPUStringView){ src, len };
    WGPUShaderModuleDescriptor d = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
    d.nextInChain = &wgsl.chain;
    /* VERIFICATION IS ASYNC (header limit 1): bad WGSL still returns a
     * module object - the bridge's createShaderModule cannot fail on it -
     * so wrap the creation in a Validation error scope and let the pop
     * carry the verdict to the latch. The pop runs even on a NULL module:
     * an unpopped scope leaks on the device and swallows later errors. */
    wgpuDevicePushErrorScope(g_device, WGPUErrorFilter_Validation);
    WGPUShaderModule m = wgpuDeviceCreateShaderModule(g_device, &d);
    WGPUPopErrorScopeCallbackInfo cb = WGPU_POP_ERROR_SCOPE_CALLBACK_INFO_INIT;
    cb.mode = WGPUCallbackMode_AllowSpontaneous;
    cb.callback = on_shader_scope;
    cb.userdata1 = m;
    (void)wgpuDevicePopErrorScope(g_device, cb);
    why = "wgpuDeviceCreateShaderModule failed";
    if (!m) goto fail;
    free(src);
    shaders[s].module = m;
    shaders[s].stage = stage;
    shaders[s].map = map;
    shaders[s].map_n = n;
    shaders[s].refs = 1;
    shaders[s].alive = true;
    return s;

fail:
    if (s) shaders[s].used = false;
    free(src);
    free_reflect(map, n);
    ame_set_errorf(AME_ERR_PLATFORM, "rhi_wgpu: %s shader creation failed: %s",
                   stage >= RHI_STAGE_VERTEX && stage <= RHI_STAGE_COMPUTE
                       ? names[stage] : "unknown-stage", why);
    return 0;
}

bool rhi_shader_ok(int shader) {
    /* WHAT THIS CAN AND CANNOT CLAIM (header limit 1): WebGPU compiles
     * WGSL asynchronously, so this is "the module exists and no error has
     * been observed yet" - not the compile verdict GL's query gives. The
     * verdict lands in the error-scope latch, which then flips this to
     * false and carries the message to rhi_shader_log. */
    return shader > 0 && shader <= shaders_n && shaders[shader].used &&
           shaders[shader].alive && shaders[shader].module &&
           !shaders[shader].diag;
}

/* Attached modules must survive deletion of the public shader handle:
 * W3b.2b creates pipelines after link, when the draw state is known. */
static void shader_release(int s) {
    if (--shaders[s].refs) return;
    wgpuShaderModuleRelease(shaders[s].module);
    free_reflect(shaders[s].map, shaders[s].map_n);
    free(shaders[s].diag);
    shaders[s].diag = NULL;
    shaders[s].used = false;
}

void rhi_shader_destroy(int shader) {
    if (!rhi_shader_ok(shader)) return;
    shaders[shader].alive = false;
    shader_release(shader);
}

static void copy_log(char *buf, size_t cap, const char *msg) {
    if (!buf || !cap) return;
    size_t n = strlen(msg);
    if (n >= cap) n = cap - 1;
    memcpy(buf, msg, n);
    buf[n] = '\0';
}

void rhi_shader_log(int shader, char *buf, size_t cap) {
    /* rhi.h: empty when the backend has none to report - the latched
     * verdict IS the report, and there is no synchronous one */
    if (buf && cap) buf[0] = '\0';
    if (shader > 0 && shader <= shaders_n && shaders[shader].used &&
        shaders[shader].diag)
        copy_log(buf, cap, shaders[shader].diag);
}

/* ---- programs and per-binding uniform storage ---------------------- */
static rw_program *get_program(int p) {
    return p > 0 && p <= programs_n && programs[p].used ? &programs[p] : NULL;
}

static int attach_shader(int s) {
    if (!s) return 0;
    if (!rhi_shader_ok(s)) return -1;
    shaders[s].refs++;
    return s;
}

int rhi_program_create(int vs, int fs) {
    int p = alloc_slot((void **)&programs, &programs_cap, &programs_n,
                       sizeof *programs);
    if (!p) {
        ame_set_error(AME_ERR_PLATFORM, "rhi_wgpu: could not allocate a program");
        return 0;
    }
    programs[p].vs = attach_shader(vs);
    programs[p].fs = attach_shader(fs);
    return p;
}

void rhi_program_bind_attrib(int program, int index, const char *name) {
    rw_program *p = get_program(program);
    if (!p || index < 0 || !name) return;
    char **q = grow_array(p->attribs, &p->attribs_cap, (size_t)index + 1,
                          sizeof *p->attribs);
    if (q) {
        p->attribs = q;
        char *s = copy_name(name, strlen(name));
        if (s) {
            free(q[index]);
            q[index] = s;
            return;
        }
    }
    ame_set_error(AME_ERR_PLATFORM, "rhi_wgpu: could not store an attrib name");
}

static void program_unlink(rw_program *p) {
    if (p->layout) wgpuPipelineLayoutRelease(p->layout);
    if (p->group) wgpuBindGroupLayoutRelease(p->group);
    for (size_t i = 0; i < p->map_n; i++)
        if (p->map[i].buf) wgpuBufferRelease(p->map[i].buf);
    free(p->map);
    free(p->diag);
    p->layout = NULL;
    p->group = NULL;
    p->map = NULL;
    p->map_n = 0;
    p->diag = NULL;
}

static size_t uniform_block_size(int type) {
    return type == RW_MAT4 ? 64 : 16;
}

static size_t describe_binding(const rw_reflect *entry, bool compute,
                                WGPUBindGroupLayoutEntry *out) {
    WGPUBindGroupLayoutEntry e = WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT;
    e.binding = (uint32_t)entry->binding;
    /* The bake's fragment base is 32; declaration order is not visibility. */
    e.visibility = compute ? WGPUShaderStage_Compute :
                   e.binding < 32 ? WGPUShaderStage_Vertex : WGPUShaderStage_Fragment;
    if (entry->type == RW_TEXTURE2D) {
        e.texture.sampleType = WGPUTextureSampleType_Float;
        e.texture.viewDimension = WGPUTextureViewDimension_2D;
        out[0] = e;
        WGPUBindGroupLayoutEntry s = WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT;
        s.binding = e.binding + 1;
        s.visibility = e.visibility;
        s.sampler.type = WGPUSamplerBindingType_Filtering;
        out[1] = s;
        return 2;
    }
    e.buffer.type = WGPUBufferBindingType_Uniform;
    e.buffer.minBindingSize = uniform_block_size(entry->type);
    out[0] = e;
    return 1;
}

bool rhi_program_link(int program) {
    rw_program *p = get_program(program);
    if (!p || !g_device) {
        ame_set_error(AME_ERR_NOT_INITIALIZED,
                      "rhi_wgpu: link needs a program and a ready device");
        return false;
    }
    program_unlink(p);
    int vs = p->vs, fs = p->fs;
    const char *why = "missing or incompatible shader stages";
    WGPUBindGroupLayoutEntry *entries = NULL;
    if (vs <= 0 || fs < 0 || !shaders[vs].module ||
        shaders[vs].stage != (fs ? RHI_STAGE_VERTEX : RHI_STAGE_COMPUTE) ||
        (fs && (!shaders[fs].module || shaders[fs].stage != RHI_STAGE_FRAGMENT)))
        goto fail;
    size_t vn = shaders[vs].map_n, fn = fs ? shaders[fs].map_n : 0;
    size_t n = vn + fn, en = 0;
    if (n) {
        why = "could not allocate the program binding map";
        if (n > SIZE_MAX / sizeof *p->map ||
            n > SIZE_MAX / sizeof *entries / 2)
            goto fail;
        p->map = calloc(n, sizeof *p->map);
        entries = malloc(2 * n * sizeof *entries);
        if (!p->map || !entries) goto fail;
        for (size_t i = 0; i < n; i++) {
            const rw_reflect *entry = i < vn ? &shaders[vs].map[i] :
                                              &shaders[fs].map[i - vn];
            p->map[i].entry = entry;
            size_t added = describe_binding(entry, !fs, entries + en);
            for (size_t j = 0; j < en; j++)
                for (size_t k = 0; k < added; k++)
                    if (entries[j].binding == entries[en + k].binding) {
                        why = "overlapping //ame-reflect bindings";
                        goto fail;
                    }
            en += added;
        }
        p->map_n = n;
    }
    WGPUBindGroupLayoutDescriptor d = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
    d.entries = entries;
    d.entryCount = en;
    p->group = wgpuDeviceCreateBindGroupLayout(g_device, &d);
    why = "wgpuDeviceCreateBindGroupLayout failed";
    if (!p->group) goto fail;
    WGPUPipelineLayoutDescriptor l = WGPU_PIPELINE_LAYOUT_DESCRIPTOR_INIT;
    l.bindGroupLayouts = &p->group;
    l.bindGroupLayoutCount = 1;
    p->layout = wgpuDeviceCreatePipelineLayout(g_device, &l);
    why = "wgpuDeviceCreatePipelineLayout failed";
    if (!p->layout) goto fail;
    /* The render/compute pipeline keys on draw-time state (W3b.2b). */
    free(entries);
    return true;

fail:
    free(entries);
    program_unlink(p);
    p->diag = copy_name(why, strlen(why)); /* rhi_program_log's report */
    ame_set_errorf(AME_ERR_PLATFORM, "rhi_wgpu: program link failed: %s", why);
    return false;
}

bool rhi_program_ok(int program) {
    rw_program *p = get_program(program);
    return p && p->layout;
}

void rhi_program_log(int program, char *buf, size_t cap) {
    /* rhi.h: empty when the backend has none to report - the link
     * failure's reason is the report (pipeline validation is async and
     * lands with W3b.2b's pipelines) */
    rw_program *p = get_program(program);
    if (buf && cap) buf[0] = '\0';
    if (p && p->diag)
        copy_log(buf, cap, p->diag);
}

void rhi_program_destroy(int program) {
    rw_program *p = get_program(program);
    if (!p) return;
    if (g_program == program) g_program = 0;
    program_unlink(p);
    for (size_t i = 0; i < p->attribs_cap; i++)
        free(p->attribs[i]);
    free(p->attribs);
    if (p->vs > 0) shader_release(p->vs);
    if (p->fs > 0) shader_release(p->fs);
    p->used = false;
}

void rhi_use(int program) { g_program = get_program(program) ? program : 0; }

int rhi_uniform_loc(int program, const char *name) {
    rw_program *p = get_program(program);
    if (p && name)
        for (size_t i = 0; i < p->map_n; i++)
            if (strcmp(p->map[i].entry->name, name) == 0)
                return p->map[i].entry->binding;
    /* -1 WITHOUT an error: the core treats a miss as normal - a driver
     * may optimize a uniform away and render.c logs then continues ("a
     * -1 here is NOT fatal") - and a sticky error here would poison its
     * error checks. */
    return -1;
}

static rw_binding *uniform_slot(int loc) {
    rw_program *p = get_program(g_program);
    if (!g_device || !p || !p->layout || loc < 0) {
        ame_set_error(AME_ERR_NOT_INITIALIZED,
                      "rhi_wgpu: uniform write needs a ready device, a linked "
                      "current program and a valid location");
        return NULL;
    }
    for (size_t i = 0; i < p->map_n; i++)
        if (p->map[i].entry->binding == loc)
            return &p->map[i];
    ame_set_errorf(AME_ERR_NOT_FOUND,
                   "rhi_wgpu: binding %d is not in the current program", loc);
    return NULL;
}

static void write_uniform(rw_binding *u, int type, const void *v, size_t bytes) {
    if (!u) return;
    if (u->entry->type != type || !v) {
        ame_set_errorf(AME_ERR_UNSUPPORTED,
                       "rhi_wgpu: invalid uniform value for %s", u->entry->name);
        return;
    }
    /* PER-BINDING SCRATCH (header limit 3): one buffer per binding,
     * written here with wgpuQueueWriteBuffer. Queue writes land before
     * every command buffer submitted after them, so in a frame that
     * DRAWS MORE THAN ONCE with changing uniforms every draw would read
     * the LAST write. These setters therefore define the value of a
     * one-write-per-binding frame and no more; W3b.2b's pass machinery
     * replaces this storage with a per-frame ring (or dynamic offsets)
     * before it records a second draw. */
    if (!u->buf) {
        WGPUBufferDescriptor d = WGPU_BUFFER_DESCRIPTOR_INIT;
        d.usage = WGPUBufferUsage_Uniform | WGPUBufferUsage_CopyDst;
        d.size = uniform_block_size(type);
        u->buf = wgpuDeviceCreateBuffer(g_device, &d);
        if (!u->buf) {
            ame_set_errorf(AME_ERR_PLATFORM,
                           "rhi_wgpu: could not allocate uniform buffer for %s",
                           u->entry->name);
            return;
        }
    }
    wgpuQueueWriteBuffer(g_queue, u->buf, 0, v, bytes);
}

void rhi_uniform_1f(int loc, float v) {
    write_uniform(uniform_slot(loc), RW_FLOAT, &v, 4);
}

void rhi_uniform_2f(int loc, float x, float y) {
    float v[] = { x, y };
    write_uniform(uniform_slot(loc), RW_VEC2, v, 8);
}

void rhi_uniform_1i(int loc, int v) {
    rw_binding *u = uniform_slot(loc);
    if (u && u->entry->type == RW_TEXTURE2D) {
        u->unit = v;
        return;
    }
    int32_t value = v;
    write_uniform(u, RW_INT, &value, 4);
}

static void write_uniform_vector(int loc, int type, const float *v, int count,
                                  size_t bytes) {
    rw_binding *u = uniform_slot(loc);
    if (!u || count == 0) return;
    /* The bake's per-value map does not express std140 arrays. */
    if (count != 1) {
        ame_set_error(AME_ERR_UNSUPPORTED,
                      "rhi_wgpu: uniform writes require a single value");
        return;
    }
    write_uniform(u, type, v, bytes);
}

void rhi_uniform_3fv(int loc, const float *v, int count) {
    write_uniform_vector(loc, RW_VEC3, v, count, 12);
}

void rhi_uniform_m4(int loc, const float *m, int count) {
    write_uniform_vector(loc, RW_MAT4, m, count, 64);
}

int rhi_layout_create(void) { return 0; }
void rhi_layout_destroy(int layout) { (void)layout; }
void rhi_bind_layout(int layout) { (void)layout; }
void rhi_attrib(int layout, int index, int size, int type, bool normalized,
                size_t stride, size_t offset) {
    (void)layout; (void)index; (void)size; (void)type; (void)normalized;
    (void)stride; (void)offset;
}
void rhi_bind_vertex(int stream, int buf, size_t offset, size_t stride) {
    (void)stream; (void)buf; (void)offset; (void)stride;
}
void rhi_bind_index(int buf, int type) { (void)buf; (void)type; }
void rhi_bind_texture(int unit, int tex) {
    if (unit < 0) {
        ame_set_error(AME_ERR_UNSUPPORTED, "rhi_wgpu: negative texture unit");
        return;
    }
    int *q = grow_array(units.tex, &units.cap, (size_t)unit + 1,
                        sizeof *units.tex);
    if (!q) {
        ame_set_error(AME_ERR_PLATFORM, "rhi_wgpu: could not store texture binding");
        return;
    }
    units.tex = q;
    units.active = unit;
    units.tex[unit] = tex;
}
void rhi_active_texture(int unit) {
    if (unit < 0) {
        ame_set_error(AME_ERR_UNSUPPORTED, "rhi_wgpu: negative texture unit");
        return;
    }
    units.active = unit;
}
void rhi_bind_storage(int slot, int buf) { (void)slot; (void)buf; }
void rhi_bind_image(int slot, int tex, bool write, unsigned format) {
    (void)slot; (void)tex; (void)write; (void)format;
}
void rhi_draw_indexed(size_t count, size_t first_index) {
    (void)count; (void)first_index;
    ame_set_error(AME_ERR_UNSUPPORTED, "rhi_wgpu: draws land with the draw pass");
}
void rhi_draw(size_t count, size_t first) { (void)count; (void)first; }
void rhi_draw_fullscreen(void) {
    ame_set_error(AME_ERR_UNSUPPORTED, "rhi_wgpu: draws land with the draw pass");
}
void rhi_dispatch(unsigned gx, unsigned gy, unsigned gz) {
    (void)gx; (void)gy; (void)gz;
}
void rhi_barrier(void) { }

bool rhi_read_pixels(int target, int x, int y, int w, int h, void *out) {
    (void)target; (void)x; (void)y; (void)w; (void)h; (void)out;
    ame_set_error(AME_ERR_UNSUPPORTED,
                  "rhi_wgpu: readback is asynchronous on this backend");
    return false;
}

int rhi_query_int(int what) {
    (void)what;
    return 0; /* the save/restore queries are GL-state; the wgpu backend
               * owns its state and the core's restores are no-ops */
}
bool rhi_query_bool(int what) { (void)what; return false; }
float rhi_query_float(int what) { (void)what; return 0.0f; }
unsigned rhi_error(void) { return 0; }
void rhi_finish(void) {
    if (g_queue)
        (void)wgpuQueueOnSubmittedWorkDone(
            g_queue, WGPU_QUEUE_WORK_DONE_CALLBACK_INFO_INIT);
}
const char *rhi_string(int which) {
    return which == RHI_STR_VERSION ? "WebGPU (rhi_wgpu)"
                                    : "SDLop webgpu bridge";
}
void rhi_set_loader(void *(*getproc)(const char *name)) {
    (void)getproc; /* WebGPU needs no GL proc loader */
}
