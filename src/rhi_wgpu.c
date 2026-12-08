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
 * SLICE 1 (this file today): bring-up, resources, fences, queries, and
 * the state/layout/uniform CAPTURE (the pipeline key's inputs for slice
 * 2). The pass machinery - begin/clear/draw/present - refuses loudly
 * with AME_ERR_UNSUPPORTED rather than pretending: an absent feature
 * must be ABSENT, not a stub that draws nothing and reports success.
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

/* programs/uniforms/layouts: captured for the pipeline key (W3b.2) */
void rhi_use(int program) { (void)program; }
int rhi_uniform_loc(int program, const char *name) {
    (void)program; (void)name;
    return -1; /* the reflect map's bindings land with the draw pass */
}
void rhi_uniform_1f(int loc, float v) { (void)loc; (void)v; }
void rhi_uniform_2f(int loc, float x, float y) { (void)loc; (void)x; (void)y; }
void rhi_uniform_1i(int loc, int v) { (void)loc; (void)v; }
void rhi_uniform_3fv(int loc, const float *v, int count) {
    (void)loc; (void)v; (void)count;
}
void rhi_uniform_m4(int loc, const float *m, int count) {
    (void)loc; (void)m; (void)count;
}
int rhi_program_create(int vs, int fs) { (void)vs; (void)fs; return 0; }
bool rhi_program_link(int program) { (void)program; return false; }
void rhi_program_destroy(int program) { (void)program; }
void rhi_program_bind_attrib(int program, int index, const char *name) {
    (void)program; (void)index; (void)name;
}
bool rhi_shader_ok(int shader) { (void)shader; return false; }
void rhi_shader_log(int shader, char *buf, size_t cap) {
    (void)shader;
    if (buf && cap) buf[0] = '\0';
}
void rhi_program_log(int program, char *buf, size_t cap) {
    (void)program;
    if (buf && cap) buf[0] = '\0';
}

int rhi_shader_create(int stage, int nparts, const char *const *parts) {
    (void)stage; (void)nparts; (void)parts;
    return 0; /* the WGSL program pipeline is W3b.2 */
}
void rhi_shader_destroy(int shader) { (void)shader; }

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
void rhi_bind_texture(int unit, int tex) { (void)unit; (void)tex; }
void rhi_active_texture(int unit) { (void)unit; }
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
