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
 * SLICE 2b: offscreen and surface passes, pipelines, draws and nearest
 * blits use slice 2a's programs and reflect map. Each draw snapshots its
 * uniforms into a ring; queue writes to one shared block would give every
 * draw the last value. Target 0 is the window's surface, acquired lazily
 * per frame and presented by rhi_frame_end; reading it back (blit source,
 * read_pixels) is refused. Slice 2b.3 adds COMPUTE: the bake's storage
 * and image2d reflect kinds preserve the kernel's explicit bindings,
 * so dispatch uses the same slots the core binds. texture2d still means
 * a filterable float sample, not a depth sample. GL remains the pixel
 * specification: the viewport y origin and texture row order convert at
 * this backend's boundary, and the bake remaps clip-space z.
 *  - shader status is ASYNC in WebGPU: bad WGSL still returns a module
 *    object (the bridge's createShaderModule cannot fail on it), so
 *    rhi_shader_ok means "created, no error observed yet" - NOT the
 *    compile verdict GL gives - and a Validation error-scope latch feeds
 *    rhi_shader_log when the real verdict lands;
 *  - compute kernels must be baked WGSL: render.c still passes its GLSL
 *    kernels (with a #version header), and rhi_shader_create refuses
 *    those with AME_ERR_UNSUPPORTED rather than create a module whose
 *    failure would only land asynchronously. Serving the bake's WGSL
 *    to the core is W3c wiring.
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
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include <ame/error.h>

#include <SDL3/SDL.h>
#include <SDL3/SDLop_webgpu.h>

/* ---- handle tables (the same shape as rhi_gl.c) --------------------- */
enum { RW_FIRST_CAP = 64, RW_UNIFORM_SLOT = 256 };

static struct { bool used; WGPUBuffer buf; size_t bytes; int usage; } *bufs;
static int bufs_n, bufs_cap;
static struct { bool used; WGPUTexture tex; WGPUTextureView view;
                WGPUSampler samp; int w, h, format; } *texs;
static int texs_n, texs_cap;
static struct { bool used; WGPUTextureView color, depth; int w, h, kind;
                int color_tex; WGPUTextureFormat format; } *tgts;
static int tgts_n, tgts_cap;

typedef struct {
    int index, size, type, buf;
    bool normalized;
    size_t stride, offset;
} rw_attrib;
typedef struct {
    bool used;
    int index_buf;
    size_t n, cap;
    rw_attrib *attribs;
} rw_layout;
static rw_layout *layouts;
static int layouts_n, layouts_cap;
static int g_layout, g_array_binding, g_index_type = RHI_TYPE_U32;

/* the uniform kinds come first: is_uniform() is a range test */
enum { RW_FLOAT, RW_INT, RW_VEC2, RW_VEC3, RW_VEC4, RW_MAT4, RW_TEXTURE2D,
       RW_DEPTH2D, RW_STORAGE, RW_IMAGE2D };
typedef struct {
    char *name;
    int binding, type;
    WGPUTextureFormat format;
    /* UNIFORM placement inside the module's merged std140 block (the bake
     * emits ONE DynamicUniformBuffer per module - WebGPU caps those at 8
     * per pipeline layout, so one block per uniform cannot express a 3D
     * program's 10). Zero for every other kind. */
    unsigned offset, size;     /* byte offset and size inside the block */
    unsigned block;            /* the block's aligned extent, 0 = not a block root */
} rw_reflect;

/* image2d's FORMAT words (the bake's WGSL spellings) and the GL sized
 * format the core passes rhi_bind_image for the same storage format */
static const struct { const char *name; WGPUTextureFormat format; unsigned gl; }
image_formats[] = {
    { "rgba8unorm", WGPUTextureFormat_RGBA8Unorm, 0x8058 },
    { "rgba32float", WGPUTextureFormat_RGBA32Float, 0x8814 },
    { "r32float", WGPUTextureFormat_R32Float, 0x822e },
};
typedef struct {
    const rw_reflect *entry;
    unsigned char data[64];
    size_t len;
    int unit;
} rw_binding;

typedef struct {
    int layout, depth_on, func, mask, blend_on, src, dst, cull_on, face;
    int color_mask, colors, fb_srgb;
    WGPUTextureFormat color, depth;
} rw_pipeline_key;
typedef struct rw_pipeline {
    struct rw_pipeline *next;
    rw_pipeline_key key;
    WGPURenderPipeline pipeline;
    bool owned, pending, failed;
} rw_pipeline;
/* A kernel pipeline is a different type and has no draw state to key on,
 * so it gets its own one-slot entry with the same latch protocol. */
typedef struct {
    WGPUComputePipeline pipeline;
    bool owned, pending, failed;
} rw_compute;
typedef struct rw_group {
    struct rw_group *next;
    WGPUBindGroup group;
    uint64_t generation;
    int textures[];
} rw_group;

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
    rw_pipeline *pipelines;
    rw_compute *compute;
    rw_group *groups;
    WGPUBuffer ring;
    size_t ring_slots, cursor, uniforms;
    /* ONE DYNAMIC UNIFORM BUFFER PER MODULE. WebGPU's default (and the
     * only value adapters actually offer) maxDynamicUniformBuffersPer-
     * PipelineLayout is 8, and a vert/frag pair shares one pipeline
     * layout, so a program cannot have one dynamic uniform per uniform.
     * The bake merges each module's uniforms into one std140 block
     * ("//ame-reflect: block N EXTENT"), so a program needs at most TWO -
     * one for the vertex module, one for the fragment module - and the
     * number is counted in blocks, not in uniforms. Each block is one
     * whole ring SLOT, so the dynamic offsets are slot-aligned and any
     * block size fits without a per-uniform stride. */
    unsigned *block_binding;      /* the block binding of each dynamic buffer */
    size_t *block_bytes;          /* its extent, in the reflect map's order */
    size_t blocks, block_slot;    /* block_slot = per-block ring stride */
    uint64_t generation;
} rw_program;
static rw_program *programs;
static int programs_n, programs_cap;
static int g_program;

/* Texture slots are draw-time inputs; changing a unit does not change
 * a program's sampler-to-unit assignment. */
static struct { int active; int *tex; size_t cap; } units;

/* The compute slot table: rhi_bind_storage/rhi_bind_image's slot IS the
 * kernel's WGSL binding number (the GL contract), so it is indexed by
 * binding. The device requests default limits, whose
 * maxBindingsPerBindGroup is 1000: no valid layout holds a larger
 * binding, so a slot past the table refuses at bind and at link instead
 * of indexing out of bounds. */
enum { RW_COMPUTE_SLOTS = 1000 };
static struct { int buf, tex; unsigned format; } compute_slots[RW_COMPUTE_SLOTS];

static void raster_shutdown(void);
static void set_error_code(unsigned code);
static void capture_reset(void);
static bool configure_surface(void);
static void release_surface_texture(void);
static void submit_before_write(void);
static void forget_texture_groups(int tex);
static void helper_rewind(void);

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
static WGPULimits g_limits; /* the device's own numbers; queries read it */
static bool g_failed;
/* Target 0. GL's default framebuffer carries a depth buffer (the
 * bootstraps ask for 24 bits), so the backbuffer gets the backend's own
 * depth texture, sized with the surface configuration. */
static struct {
    WGPUTexture tex;
    WGPUTextureView view, depth;
    int w, h;
    bool drew;
} surf;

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
    /* a FAILED bring-up must not look ready: the surface half of
     * on_device runs after the device lands, and a failure there used
     * to leave g_device set - the engine then initialized against a
     * backend with no surface (e81b62d review) */
    return g_device != NULL && !g_failed;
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
     * core takes its subdata path. Compute dispatches can write buffers
     * and storage textures; synchronous readback does NOT exist
     * (mapAsync needs the host's event loop - see the file header). */
    g_caps.vbo_storage_mode = 0;
    g_caps.compute = true;
    g_caps.compute_images = true;
    g_caps.buffer_copy = true;
    g_caps.npot = true;
    WGPULimits lim = WGPU_LIMITS_INIT;
    if (wgpuDeviceGetLimits(g_device, &lim) == WGPUStatus_Success) {
        g_caps.max_texture = (int)lim.maxTextureDimension2D;
        g_limits = lim; /* rhi_query_int answers the compute caps from it */
    } else {
        g_caps.max_texture = 2048;
    }
    return configure_surface() ? 1 : 0;
}

void rhi_shutdown(void) {
    raster_shutdown();
    memset(compute_slots, 0, sizeof compute_slots);
    release_surface_texture();
    if (surf.depth) wgpuTextureViewRelease(surf.depth);
    surf.depth = NULL;
    surf.w = surf.h = 0;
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
    /* one-shot state goes too: a re-init after shutdown must not see a
     * stale failure flag, a stale program, or last frame's surface
     * bookkeeping (e81b62d review) */
    g_failed = false;
    g_program = 0;
    surf.drew = false;
    capture_reset();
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
    if (!bufs[h].buf) {
        bufs[h].used = false;
        return 0;
    }
    bufs[h].bytes = bytes;
    bufs[h].usage = usage;
    if (usage & RHI_USAGE_INDEX) {
        if (g_layout) layouts[g_layout].index_buf = h;
    } else if (!(usage & RHI_USAGE_STORAGE)) {
        g_array_binding = h;
    }
    return h;
}

void rhi_buffer_update(int buf, size_t offset, const void *data, size_t bytes) {
    if (!buf || !data) return;
    submit_before_write();
    wgpuQueueWriteBuffer(g_queue, bufs[buf].buf, offset, data, bytes);
}

bool rhi_buffer_copy(int dst, size_t dst_off, int src, size_t src_off,
                     size_t bytes) {
    if (!dst || !src) return false;
    submit_before_write();
    WGPUCommandEncoder e = wgpuDeviceCreateCommandEncoder(g_device, NULL);
    wgpuCommandEncoderCopyBufferToBuffer(e, bufs[src].buf, src_off,
                                         bufs[dst].buf, dst_off, bytes);
    WGPUCommandBuffer cb = wgpuCommandEncoderFinish(e, NULL);
    wgpuQueueSubmit(g_queue, 1, &cb);
    wgpuCommandBufferRelease(cb);
    wgpuCommandEncoderRelease(e);
    return true;
}

bool rhi_buffer_read(int buf, void *out, size_t bytes) {
    /* see the header: mapAsync needs the host's event loop, so a
     * synchronous read cannot exist here today - and the bool says so
     * at the call site instead of the core returning success for it */
    (void)buf; (void)out; (void)bytes;
    ame_set_error(AME_ERR_UNSUPPORTED,
                  "rhi_wgpu: buffer readback is asynchronous on this backend; "
                  "the core's synchronous readback stays GL-side until it is "
                  "made async");
    return false;
}

/* THE VBO BACKING LADDER (rhi.h; docs/compute_geometry.txt (a)). GL
 * climbs from persistent maps to subdata writes; WebGPU has ONE rung -
 * no buffer mapping survives without the host's event loop, so every
 * write is a queue write and the core takes its subdata path. The trio
 * exists so the core's one code path (vbo_write) needs no backend
 * knowledge: init reports the mode, the mapped pointer is NULL, and a
 * flush of nothing is a no-op. These live HERE - a stub in the app
 * bootstrap made the missing entry points invisible to every check
 * (review of e81b62d); web/build.sh --gpu now fails the build if they
 * ever move back out. */
int rhi_vbo_init(int buf, size_t bytes) {
    /* rhi_buffer_create already gave the buffer its store (WebGPU has
     * no separate storage-ladder step); this reports the rung. */
    (void)buf;
    (void)bytes;
    return 0; /* mode 0: subdata writes */
}

void *rhi_vbo_mapped_ptr(int buf) {
    (void)buf;
    return NULL; /* mode 0: nothing is mapped */
}

void rhi_vbo_flush(int buf, size_t offset, size_t bytes) {
    (void)buf;
    (void)offset;
    (void)bytes; /* mode 0: nothing to flush */
}

void rhi_buffer_destroy(int buf) {
    if (!buf) return;
    if (g_array_binding == buf) g_array_binding = 0;
    for (size_t i = 0; i < RW_COMPUTE_SLOTS; i++)
        if (compute_slots[i].buf == buf) compute_slots[i].buf = 0;
    /* A reused buffer slot must not retarget an old VAO capture. */
    for (int l = 1; l <= layouts_n; l++) {
        if (!layouts[l].used) continue;
        if (layouts[l].index_buf == buf) layouts[l].index_buf = 0;
        for (size_t i = 0; i < layouts[l].n; i++)
            if (layouts[l].attribs[i].buf == buf)
                layouts[l].attribs[i].buf = 0;
    }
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
    /* A depth-only target attaches the core's texture, not a renderbuffer. */
    d.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst |
              WGPUTextureUsage_RenderAttachment;
    /* CopySrc is the READBACK contract (rhi.h: rhi_read_pixels reads any
     * target's colour texture) - without it, copyTextureToBuffer is a
     * validation error and the capture reads zeros (the W3c.2c parity
     * gate's real-device run named it exactly). */
    d.usage |= WGPUTextureUsage_CopySrc;
    if (format == RHI_TEX_RGBA8 || format == RHI_TEX_COVERAGE ||
        format == RHI_TEX_RGB8)
        d.usage |= WGPUTextureUsage_StorageBinding;
    texs[t].tex = wgpuDeviceCreateTexture(g_device, &d);
    if (!texs[t].tex) {
        /* a failed create must not leave the slot looking occupied */
        texs[t].used = false;
        return 0;
    }
    texs[t].view = wgpuTextureCreateView(texs[t].tex, NULL);
    /* EVERY sampler enum must be a real member: SDLop's bridge treats a
     * zero enum in a sampler descriptor as a defect (it cannot tell an
     * unset field from memory it does not own) and refuses the create.
     * rhi_texture_params rebuilds this one with the core's settings. */
    WGPUSamplerDescriptor s = WGPU_SAMPLER_DESCRIPTOR_INIT;
    s.addressModeU = s.addressModeV = s.addressModeW =
        WGPUAddressMode_ClampToEdge;
    s.magFilter = s.minFilter = WGPUFilterMode_Nearest;
    s.mipmapFilter = WGPUMipmapFilterMode_Nearest;
    s.maxAnisotropy = 1;
    texs[t].samp = wgpuDeviceCreateSampler(g_device, &s);
    texs[t].w = w;
    texs[t].h = h;
    texs[t].format = format;
    return t;
}

void rhi_texture_upload(int tex, int x, int y, int w, int h,
                        const void *pixels, int comps) {
    if (!tex || !pixels || w <= 0 || h <= 0) return;
    /* COMPS IS A DATA LAYOUT (rhi.h: 1 = RED, 3 = RGB, 4 = RGBA), and the
     * wgpu texture is RGBA8Unorm even where GL stored RGB8 (see
     * tex_format's widening). The staging pass below widens 1 and 3
     * channel rows to RGBA - reading w*4 bytes of a comps=3 row would
     * overrun the caller's buffer (the core uploads 3-channel data and
     * a 1-byte dummy pixel), and compressing 4-byte rows over 3-byte
     * data corrupted every 3-channel texture. */
    if (comps != 1 && comps != 3 && comps != 4) {
        ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                       "rhi_wgpu: texture upload comps %d is not 1, 3 or 4",
                       comps);
        return;
    }
    /* ROW ORDER + ORIGIN. GL samples data row 0 at v = 0 (the engine's
     * lower edge) and measures y from the bottom; WebGPU's row 0 is the
     * image top and its origin y is from the top. Two DIFFERENT flips,
     * one point each: rows reverse inside the region, and the region's
     * origin converts - source row r lands on top-row (H - y - h) + (h-1-r),
     * exactly GL's texSubImage2D(x, y, ...) placement. Shaders and the
     * blit keep GL's UV convention. */
    size_t row = (size_t)w * 4;
    unsigned char *staged = malloc(row * (size_t)h);
    if (!staged) {
        ame_set_error(AME_ERR_OUT_OF_MEMORY,
                      "rhi_wgpu: texture upload staging allocation failed");
        return;
    }
    const unsigned char *src = pixels;
    for (int r = 0; r < h; r++) {
        unsigned char *d = staged + row * (size_t)(h - 1 - r);
        const unsigned char *sl = src + (size_t)w * (size_t)comps * (size_t)r;
        for (int i = 0; i < w; i++) {
            unsigned char *px = d + 4u * (unsigned)i;
            const unsigned char *in = sl + (size_t)comps * (size_t)i;
            if (comps == 4) {
                px[0] = in[0]; px[1] = in[1]; px[2] = in[2]; px[3] = in[3];
            } else if (comps == 3) {
                px[0] = in[0]; px[1] = in[1]; px[2] = in[2]; px[3] = 255;
            } else { /* GL's RED read: .r = v, .g/.b = 0, .a = 1 */
                px[0] = in[0]; px[1] = 0; px[2] = 0; px[3] = 255;
            }
        }
    }
    WGPUTexelCopyBufferLayout l = WGPU_TEXEL_COPY_BUFFER_LAYOUT_INIT;
    l.bytesPerRow = (uint32_t)row;
    WGPUTexelCopyTextureInfo dst = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
    dst.texture = texs[tex].tex;
    dst.origin = (WGPUOrigin3D){ (uint32_t)x,
                                 (uint32_t)(texs[tex].h - y - h), 0 };
    WGPUExtent3D size = { (uint32_t)w, (uint32_t)h, 1 };
    submit_before_write();
    wgpuQueueWriteTexture(g_queue, &dst, staged, row * (size_t)h, &l, &size);
    free(staged);
}

void rhi_texture_params(int tex, bool linear, bool clamp) {
    if (!tex) return;
    WGPUSamplerDescriptor s = WGPU_SAMPLER_DESCRIPTOR_INIT;
    s.magFilter = linear ? WGPUFilterMode_Linear : WGPUFilterMode_Nearest;
    s.minFilter = linear ? WGPUFilterMode_Linear : WGPUFilterMode_Nearest;
    s.mipmapFilter = WGPUMipmapFilterMode_Nearest;
    s.addressModeU = clamp ? WGPUAddressMode_ClampToEdge : WGPUAddressMode_Repeat;
    s.addressModeV = clamp ? WGPUAddressMode_ClampToEdge : WGPUAddressMode_Repeat;
    s.addressModeW = clamp ? WGPUAddressMode_ClampToEdge : WGPUAddressMode_Repeat;
    s.maxAnisotropy = 1;
    forget_texture_groups(tex);
    wgpuSamplerRelease(texs[tex].samp);
    texs[tex].samp = wgpuDeviceCreateSampler(g_device, &s);
}

void rhi_texture_destroy(int tex) {
    if (!tex) return;
    forget_texture_groups(tex);
    for (size_t i = 0; i < RW_COMPUTE_SLOTS; i++)
        if (compute_slots[i].tex == tex) compute_slots[i].tex = 0;
    for (size_t i = 0; i < units.cap; i++)
        if (units.tex[i] == tex) units.tex[i] = 0;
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
    /* Own the attachment views separately: destroying a target must not
     * release the texture unit's sampling view. */
    if (kind == RHI_TGT_DEPTH_ONLY) {
        tgts[t].depth = wgpuTextureCreateView(texs[tex].tex, NULL);
    } else {
        tgts[t].color = wgpuTextureCreateView(texs[tex].tex, NULL);
        tgts[t].color_tex = tex;
        tgts[t].format = tex_format(texs[tex].format);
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
    if (!rhi_target_complete(t)) {
        rhi_target_destroy(t);
        ame_set_error(AME_ERR_PLATFORM, "rhi_wgpu: target attachment creation failed");
        return 0;
    }
    return t;
}

void rhi_target_destroy(int t) {
    if (!t) return;
    if (rhi_query_int(RHI_Q_FRAMEBUFFER) == t) rhi_end();
    if (tgts[t].depth) wgpuTextureViewRelease(tgts[t].depth);
    if (tgts[t].color) wgpuTextureViewRelease(tgts[t].color);
    tgts[t].used = false;
}

bool rhi_target_complete(int t) {
    return t > 0 && t <= tgts_n && tgts[t].used &&
           (tgts[t].kind == RHI_TGT_DEPTH_ONLY || tgts[t].color) &&
           (tgts[t].kind == RHI_TGT_COLOR || tgts[t].depth);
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

/* ---- state capture and lazy render passes --------------------------- */
static struct { int depth_on, func, blend_on, src, dst, cull_on, face;
                int mask; int vp[4]; int fb_srgb; int color_mask; } st = {
    .func = 0x0201, .src = 1, .face = 0x0405, .mask = 1, .color_mask = 15,
};
static WGPUColor g_clear_color;
static double g_clear_depth = 1.0;

static WGPUCommandEncoder g_encoder;
static WGPURenderPassEncoder g_pass;
static WGPUComputePassEncoder g_compute_pass;
static struct {
    bool active, pending;
    int target, colors, clear;
    WGPUColor color;
    float depth;
} pass;

static const char *surface_status_name(WGPUSurfaceGetCurrentTextureStatus s) {
    switch (s) {
    case WGPUSurfaceGetCurrentTextureStatus_Timeout: return "Timeout";
    case WGPUSurfaceGetCurrentTextureStatus_Outdated: return "Outdated";
    case WGPUSurfaceGetCurrentTextureStatus_Lost: return "Lost";
    case WGPUSurfaceGetCurrentTextureStatus_Error: return "Error";
    default: return "unknown";
    }
}

/* The canvas backing store follows the window (devicePixelRatio, resize);
 * a configuration or depth texture of another size fails pass validation,
 * so the size is re-read before every acquire, never only at init. Once a
 * frame holds its texture the size is fixed: reconfiguring would swap the
 * depth texture under passes that already attach the old colour view. */
static bool configure_surface(void) {
    if (surf.tex) return true;
    /* on_device publishes the device before it creates the surface, so a
     * failed surface still reads as ready - target 0 must say so here */
    if (!g_surface) {
        ame_set_error(AME_ERR_NOT_INITIALIZED, "rhi_wgpu: the window has no WebGPU surface");
        return false;
    }
    int w = 0, h = 0;
    if (!SDL_GetWindowSizeInPixels((SDL_Window *)g_window, &w, &h) ||
        w <= 0 || h <= 0) {
        ame_set_errorf(AME_ERR_PLATFORM,
                       "rhi_wgpu: the window has no drawable size for its surface: %s",
                       SDL_GetError());
        return false;
    }
    if (w == surf.w && h == surf.h && surf.depth) return true;
    if (g_surface_format == WGPUTextureFormat_Undefined) {
        ame_set_error(AME_ERR_PLATFORM, "rhi_wgpu: no preferred surface format");
        return false;
    }
    WGPUSurfaceConfiguration c = WGPU_SURFACE_CONFIGURATION_INIT;
    c.device = g_device;
    c.format = g_surface_format;
    /* CopySrc: target 0 IS the surface and the readback contract covers
     * it (rhi.h) - the same reason the target textures carry it */
    c.usage = WGPUTextureUsage_RenderAttachment | WGPUTextureUsage_CopySrc;
    c.width = (uint32_t)w;
    c.height = (uint32_t)h;
    c.presentMode = WGPUPresentMode_Fifo;
    c.alphaMode = WGPUCompositeAlphaMode_Opaque;
    wgpuSurfaceConfigure(g_surface, &c);
    WGPUTextureDescriptor d = WGPU_TEXTURE_DESCRIPTOR_INIT;
    d.size.width = (uint32_t)w;
    d.size.height = (uint32_t)h;
    d.format = WGPUTextureFormat_Depth32Float;
    d.usage = WGPUTextureUsage_RenderAttachment;
    WGPUTexture dt = wgpuDeviceCreateTexture(g_device, &d);
    WGPUTextureView depth = dt ? wgpuTextureCreateView(dt, NULL) : NULL;
    if (dt) wgpuTextureRelease(dt);
    if (!depth) {
        ame_set_error(AME_ERR_PLATFORM, "rhi_wgpu: backbuffer depth creation failed");
        return false;
    }
    if (surf.depth) wgpuTextureViewRelease(surf.depth);
    surf.depth = depth;
    surf.w = w;
    surf.h = h;
    return true;
}

/* One surface texture per frame: acquiring again would hand back the same
 * canvas texture under a second handle, and present consumes it. */
static WGPUTextureView surface_view(void) {
    if (surf.view) return surf.view;
    if (!configure_surface()) return NULL;
    WGPUSurfaceTexture got = WGPU_SURFACE_TEXTURE_INIT;
    wgpuSurfaceGetCurrentTexture(g_surface, &got);
    if (got.status != WGPUSurfaceGetCurrentTextureStatus_SuccessOptimal &&
        got.status != WGPUSurfaceGetCurrentTextureStatus_SuccessSuboptimal) {
        if (got.texture) wgpuTextureRelease(got.texture);
        ame_set_errorf(AME_ERR_PLATFORM,
                       "rhi_wgpu: the surface has no current texture (status %s)",
                       surface_status_name(got.status));
        return NULL;
    }
    WGPUTextureView view = got.texture ? wgpuTextureCreateView(got.texture, NULL) : NULL;
    if (!view) {
        if (got.texture) wgpuTextureRelease(got.texture);
        ame_set_error(AME_ERR_PLATFORM, "rhi_wgpu: surface texture view creation failed");
        return NULL;
    }
    surf.tex = got.texture;
    surf.view = view;
    return view;
}

static void release_surface_texture(void) {
    if (surf.view) wgpuTextureViewRelease(surf.view);
    if (surf.tex) wgpuTextureRelease(surf.tex);
    surf.view = NULL;
    surf.tex = NULL;
    surf.drew = false;
}

static bool ensure_encoder(void) {
    if (!g_encoder && g_device)
        g_encoder = wgpuDeviceCreateCommandEncoder(g_device, NULL);
    if (g_encoder) return true;
    ame_set_error(AME_ERR_PLATFORM, "rhi_wgpu: command encoder creation failed");
    return false;
}

/* An encoder holds at most ONE open pass: beginning a render pass or
 * finishing while a compute pass is open invalidates the whole encoder
 * (every pass in the frame), so each of those sites closes it first. */
static void close_compute(void) {
    if (!g_compute_pass) return;
    wgpuComputePassEncoderEnd(g_compute_pass);
    wgpuComputePassEncoderRelease(g_compute_pass);
    g_compute_pass = NULL;
}

/* NO clear-value transform here (W3c.2c's parity gate, measured twice):
 * WebGPU converts a pass's clearValue for an sRGB attachment exactly
 * like GL's ARB_framebuffer_sRGB clear, and render.c's clear_color_srgb
 * already hands the backend the DECODED linear value - the round trip
 * stores the authored display byte. An extra encode here turned every
 * clear into srgb(srgb(x)) (20 -> 80 against GL's 20, and the blend
 * chain over that wrong clear diverged by 60+ units). */
static bool open_pass(void) {
    if (g_pass) return true;
    int t = pass.target;
    if (!pass.active) {
        ame_set_error(AME_ERR_NOT_INITIALIZED, "rhi_wgpu: no pass has begun");
        return false;
    }
    if (t && !rhi_target_complete(t)) {
        ame_set_errorf(AME_ERR_NOT_FOUND, "rhi_wgpu: incomplete offscreen target %d", t);
        return false;
    }
    WGPURenderPassColorAttachment c = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
    c.view = !pass.colors ? NULL : t ? tgts[t].color : surface_view();
    if (!t && pass.colors && !c.view) return false;
    if (!t && !pass.colors && !configure_surface()) return false;
    c.loadOp = pass.clear & RHI_CLEAR_COLOR ? WGPULoadOp_Clear : WGPULoadOp_Load;
    c.storeOp = WGPUStoreOp_Store;
    c.clearValue = pass.color;
    WGPURenderPassDepthStencilAttachment z =
        WGPU_RENDER_PASS_DEPTH_STENCIL_ATTACHMENT_INIT;
    z.view = t ? tgts[t].depth : surf.depth;
    z.depthLoadOp = pass.clear & RHI_CLEAR_DEPTH ? WGPULoadOp_Clear : WGPULoadOp_Load;
    z.depthStoreOp = WGPUStoreOp_Store;
    z.depthClearValue = pass.depth;
    WGPURenderPassDescriptor d = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
    d.colorAttachmentCount = c.view ? 1 : 0;
    d.colorAttachments = c.view ? &c : NULL;
    d.depthStencilAttachment = z.view ? &z : NULL;
    if (!c.view && !z.view) {
        ame_set_error(AME_ERR_UNSUPPORTED,
                      "rhi_wgpu: render pass has no selected attachments");
        return false;
    }
    if (!ensure_encoder()) return false;
    close_compute();
    g_pass = wgpuCommandEncoderBeginRenderPass(g_encoder, &d);
    if (!g_pass) {
        ame_set_error(AME_ERR_PLATFORM, "rhi_wgpu: render pass creation failed");
        return false;
    }
    if (!t && c.view && c.loadOp == WGPULoadOp_Clear) surf.drew = true;
    pass.pending = false;
    pass.clear = 0;
    return true;
}

static void close_pass(void) {
    if (!g_pass) return;
    wgpuRenderPassEncoderEnd(g_pass);
    wgpuRenderPassEncoderRelease(g_pass);
    g_pass = NULL;
}

static bool submit_encoder(void) {
    close_compute();
    if (!g_encoder) return true;
    WGPUCommandBuffer cb = wgpuCommandEncoderFinish(g_encoder, NULL);
    if (cb) {
        wgpuQueueSubmit(g_queue, 1, &cb);
        wgpuCommandBufferRelease(cb);
        /* everything recorded into the helper passes is submitted now, so
         * their uniform slots may be written again: the queue orders the
         * new write after the commands that still read the old contents */
        helper_rewind();
    } else {
        ame_set_error(AME_ERR_PLATFORM, "rhi_wgpu: command encoder finish failed");
    }
    wgpuCommandEncoderRelease(g_encoder);
    g_encoder = NULL;
    return cb != NULL;
}

static void submit_before_write(void) {
    /* The batch can overwrite its VBO before frame end. A queue write
     * must follow the submit of earlier readers, not merely their encoding. */
    if (pass.clear) (void)open_pass();
    close_pass();
    submit_encoder();
}

void rhi_frame_begin(void) {
    if (g_encoder || pass.active || surf.tex) rhi_frame_end();
    /* Queue writes to reused slots follow the previous frame's submit. */
    for (int i = 1; i <= programs_n; i++)
        if (programs[i].used) programs[i].cursor = 0;
}

void rhi_frame_end(void) {
    rhi_end();
    /* drew is set only when a clear, draw or blit was recorded into the
     * acquired texture, and a failed submit dropped what was recorded (its
     * error is already set); presenting either would show a frame that
     * never reached the queue, so the texture is released instead. */
    bool submitted = submit_encoder();
    if (submitted && surf.drew &&
        wgpuSurfacePresent(g_surface) != WGPUStatus_Success)
        ame_set_error(AME_ERR_PLATFORM, "rhi_wgpu: surface present failed");
    release_surface_texture();
}

void rhi_begin(int target) {
    rhi_end();
    pass.active = pass.pending = true;
    pass.target = target;
    pass.colors = 1;
}

void rhi_end(void) {
    /* A bare begin/end on target 0 must not acquire the canvas texture -
     * only a pending clear materializes the backbuffer's empty pass. */
    if (pass.pending && (pass.target || pass.clear)) (void)open_pass();
    close_pass();
    pass.active = pass.pending = false;
    pass.target = pass.clear = 0;
}

void rhi_draw_buffers(int n, int attachment0) {
    (void)attachment0; /* the core's only shapes: none, or attachment 0 */
    int colors = n > 0 ? 1 : 0;
    if (colors == pass.colors) return;
    if (pass.clear) (void)open_pass();
    close_pass();
    pass.colors = colors;
}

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
    st.color_mask = (r ? 1 : 0) | (g ? 2 : 0) | (b ? 4 : 0) | (a ? 8 : 0);
}
void rhi_viewport(int x, int y, int w, int h) {
    st.vp[0] = x; st.vp[1] = y; st.vp[2] = w; st.vp[3] = h;
}

void rhi_clear_color(float r, float g, float b, float a) {
    g_clear_color = (WGPUColor){ r, g, b, a };
}
void rhi_clear_depth(double d) {
    g_clear_depth = d < 0.0 ? 0.0 : d > 1.0 ? 1.0 : d;
}
/* Both backend-internal fullscreen passes rasterize the SAME triangle:
 * one vertex stage means a later change to it cannot fix only one of
 * them. The blit's fragment consumes uv; the clear's ignores it (an
 * unused vertex output is legal, a missing fragment input is not). */
#define TRI_VS_WGSL \
    "struct V { @builtin(position) pos: vec4f, @location(0) uv: vec2f }\n" \
    "@vertex fn vs(@builtin(vertex_index) i: u32) -> V {\n" \
    "  let uv = vec2f(f32((i << 1u) & 2u), f32(i & 2u));\n" \
    "  return V(vec4f(uv * vec2f(2.0, -2.0) + vec2f(-1.0, 1.0), 0.0, 1.0), uv);\n" \
    "}\n"

static const char clear_wgsl[] = TRI_VS_WGSL
    "@group(0) @binding(0) var<uniform> clear_color: vec4f;\n"
    "@fragment fn fs() -> @location(0) vec4f { return clear_color; }\n";

/* The helper passes' GPU objects live until raster_shutdown, not one call.
 * A pipeline is keyed by every descriptor field that changes it: the
 * attachment format, and for the clear the captured write mask (WebGPU has
 * no dynamic write mask). One unkeyed pipeline would either mismatch a
 * later attachment format (a validation error) or silently write the
 * first mask's channels. The uniform slots are a ring, because writes to
 * one shared block would give every recorded draw the LAST value (the
 * draw ring's header note); a slot is reused only after its commands were
 * submitted. */
typedef struct {
    WGPUTextureFormat format;
    unsigned mask;
    WGPURenderPipeline pipeline;
} rw_helper_pipeline;

typedef struct {
    WGPUBuffer uniform;
    WGPUBindGroup group;
    WGPUTextureView view; /* the source view `group` samples (blit) */
} rw_helper_slot;

typedef struct {
    WGPUShaderModule module;
    WGPUBindGroupLayout group_layout;
    WGPUPipelineLayout layout;
    WGPUSampler sampler; /* the blit's immutable nearest/clamp sampler */
    rw_helper_pipeline *pipelines;
    size_t pipelines_n, pipelines_cap;
    rw_helper_slot *slots;
    size_t slots_n, slots_cap, cursor;
} rw_helper_cache;

static rw_helper_cache clear_cache, blit_cache;

static void helper_rewind(void) {
    clear_cache.cursor = blit_cache.cursor = 0;
}

/* Forget every slot bound to a DYING view (the 8c928c0 audit): the
 * slots key on the raw WGPUTextureView pointer, so a view released
 * here and re-allocated at the same address later would match a bind
 * group built on the dead one. The self-blit's snapshot view dies
 * every call - the exact churn that reuses addresses. */
static void helper_forget_view(rw_helper_cache *c, WGPUTextureView v) {
    for (size_t i = 0; i < c->slots_n; i++)
        if (c->slots[i].view == v) {
            if (c->slots[i].group) wgpuBindGroupRelease(c->slots[i].group);
            c->slots[i].group = NULL;
            c->slots[i].view = NULL;
        }
}

static rw_helper_pipeline *helper_variant(rw_helper_cache *c,
                                          WGPUTextureFormat format,
                                          unsigned mask) {
    for (size_t i = 0; i < c->pipelines_n; i++)
        if (c->pipelines[i].format == format && c->pipelines[i].mask == mask)
            return &c->pipelines[i];
    if (c->pipelines_n == c->pipelines_cap) {
        size_t nc = c->pipelines_cap ? c->pipelines_cap * 2 : 4;
        if (nc < c->pipelines_cap || nc > SIZE_MAX / sizeof *c->pipelines)
            return NULL;
        void *q = realloc(c->pipelines, nc * sizeof *c->pipelines);
        if (!q) return NULL;
        c->pipelines = q;
        c->pipelines_cap = nc;
    }
    rw_helper_pipeline *v = &c->pipelines[c->pipelines_n++];
    *v = (rw_helper_pipeline){ .format = format, .mask = mask };
    return v;
}

static rw_helper_slot *helper_slot(rw_helper_cache *c) {
    if (c->cursor == c->slots_n) {
        if (c->slots_n == c->slots_cap) {
            size_t nc = c->slots_cap ? c->slots_cap * 2 : 4;
            if (nc < c->slots_cap || nc > SIZE_MAX / sizeof *c->slots)
                return NULL;
            void *q = realloc(c->slots, nc * sizeof *c->slots);
            if (!q) return NULL;
            memset((char *)q + c->slots_cap * sizeof *c->slots, 0,
                   (nc - c->slots_cap) * sizeof *c->slots);
            c->slots = q;
            c->slots_cap = nc;
        }
        c->slots_n++;
    }
    return &c->slots[c->cursor++];
}

static void helper_cache_release(rw_helper_cache *c) {
    for (size_t i = 0; i < c->pipelines_n; i++)
        if (c->pipelines[i].pipeline)
            wgpuRenderPipelineRelease(c->pipelines[i].pipeline);
    free(c->pipelines);
    for (size_t i = 0; i < c->slots_n; i++) {
        if (c->slots[i].group) wgpuBindGroupRelease(c->slots[i].group);
        if (c->slots[i].uniform) wgpuBufferRelease(c->slots[i].uniform);
    }
    free(c->slots);
    if (c->sampler) wgpuSamplerRelease(c->sampler);
    if (c->layout) wgpuPipelineLayoutRelease(c->layout);
    if (c->group_layout) wgpuBindGroupLayoutRelease(c->group_layout);
    if (c->module) wgpuShaderModuleRelease(c->module);
    memset(c, 0, sizeof *c);
}

static bool clear_ready(void) {
    if (clear_cache.module) return true;
    WGPUShaderSourceWGSL code = WGPU_SHADER_SOURCE_WGSL_INIT;
    code.code = (WGPUStringView){ clear_wgsl, sizeof clear_wgsl - 1 };
    WGPUShaderModuleDescriptor sd = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
    sd.nextInChain = &code.chain;
    WGPUShaderModule module = wgpuDeviceCreateShaderModule(g_device, &sd);
    if (!module) return false;
    WGPUBindGroupLayoutEntry entry = WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT;
    entry.binding = 0;
    entry.visibility = WGPUShaderStage_Fragment;
    entry.buffer.type = WGPUBufferBindingType_Uniform;
    entry.buffer.minBindingSize = 16;
    WGPUBindGroupLayoutDescriptor gd = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
    gd.entryCount = 1;
    gd.entries = &entry;
    WGPUBindGroupLayout group_layout = wgpuDeviceCreateBindGroupLayout(g_device, &gd);
    WGPUPipelineLayoutDescriptor ld = WGPU_PIPELINE_LAYOUT_DESCRIPTOR_INIT;
    ld.bindGroupLayoutCount = 1;
    ld.bindGroupLayouts = &group_layout;
    WGPUPipelineLayout layout = group_layout
        ? wgpuDeviceCreatePipelineLayout(g_device, &ld) : NULL;
    if (!layout) {
        if (group_layout) wgpuBindGroupLayoutRelease(group_layout);
        wgpuShaderModuleRelease(module);
        return false;
    }
    clear_cache.module = module;
    clear_cache.group_layout = group_layout;
    clear_cache.layout = layout;
    return true;
}

static WGPURenderPipeline clear_pipeline(WGPUTextureFormat format, unsigned mask) {
    rw_helper_pipeline *v = helper_variant(&clear_cache, format, mask);
    if (!v) return NULL;
    if (v->pipeline) return v->pipeline;
    WGPUColorTargetState target = WGPU_COLOR_TARGET_STATE_INIT;
    target.format = format;
    target.writeMask = (mask & 1 ? WGPUColorWriteMask_Red : 0) |
                       (mask & 2 ? WGPUColorWriteMask_Green : 0) |
                       (mask & 4 ? WGPUColorWriteMask_Blue : 0) |
                       (mask & 8 ? WGPUColorWriteMask_Alpha : 0);
    WGPUFragmentState fragment = WGPU_FRAGMENT_STATE_INIT;
    fragment.module = clear_cache.module;
    fragment.entryPoint = (WGPUStringView){ "fs", 2 };
    fragment.targetCount = 1;
    fragment.targets = &target;
    WGPURenderPipelineDescriptor pd = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
    pd.layout = clear_cache.layout;
    pd.vertex.module = clear_cache.module;
    pd.vertex.entryPoint = (WGPUStringView){ "vs", 2 };
    pd.primitive.topology = WGPUPrimitiveTopology_TriangleList;
    pd.primitive.frontFace = WGPUFrontFace_CCW;
    pd.primitive.cullMode = WGPUCullMode_None;
    pd.multisample.count = 1;
    pd.multisample.mask = ~0u;
    pd.fragment = &fragment;
    v->pipeline = wgpuDeviceCreateRenderPipeline(g_device, &pd);
    return v->pipeline;
}

static bool masked_clear(WGPUTextureView view, WGPUTextureFormat format,
                         unsigned mask, WGPUColor color, int w, int h) {
    bool ok = false;
    if (!clear_ready()) goto done;
    WGPURenderPipeline pipeline = clear_pipeline(format, mask);
    if (!pipeline) goto done;
    rw_helper_slot *slot = helper_slot(&clear_cache);
    if (!slot) goto done;
    if (!slot->uniform) {
        WGPUBufferDescriptor bd = WGPU_BUFFER_DESCRIPTOR_INIT;
        bd.size = 16;
        bd.usage = WGPUBufferUsage_Uniform | WGPUBufferUsage_CopyDst;
        slot->uniform = wgpuDeviceCreateBuffer(g_device, &bd);
        if (!slot->uniform) goto done;
    }
    if (!slot->group) {
        WGPUBindGroupEntry be = WGPU_BIND_GROUP_ENTRY_INIT;
        be.binding = 0;
        be.buffer = slot->uniform;
        be.size = 16;
        WGPUBindGroupDescriptor bdesc = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
        bdesc.layout = clear_cache.group_layout;
        bdesc.entryCount = 1;
        bdesc.entries = &be;
        slot->group = wgpuDeviceCreateBindGroup(g_device, &bdesc);
        if (!slot->group) goto done;
    }
    if (!ensure_encoder()) goto done;
    float rgba[4] = { (float)color.r, (float)color.g,
                      (float)color.b, (float)color.a };
    wgpuQueueWriteBuffer(g_queue, slot->uniform, 0, rgba, sizeof rgba);
    WGPURenderPassColorAttachment attachment = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
    attachment.view = view;
    attachment.loadOp = WGPULoadOp_Load;
    attachment.storeOp = WGPUStoreOp_Store;
    WGPURenderPassDescriptor desc = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
    desc.colorAttachmentCount = 1;
    desc.colorAttachments = &attachment;
    close_compute();
    WGPURenderPassEncoder clear_pass =
        wgpuCommandEncoderBeginRenderPass(g_encoder, &desc);
    if (clear_pass) {
        wgpuRenderPassEncoderSetViewport(clear_pass, 0, 0, (float)w,
                                         (float)h, 0, 1);
        wgpuRenderPassEncoderSetPipeline(clear_pass, pipeline);
        wgpuRenderPassEncoderSetBindGroup(clear_pass, 0, slot->group, 0, NULL);
        wgpuRenderPassEncoderDraw(clear_pass, 3, 1, 0, 0);
        wgpuRenderPassEncoderEnd(clear_pass);
        wgpuRenderPassEncoderRelease(clear_pass);
        ok = true;
    }
done:
    if (!ok) ame_set_error(AME_ERR_PLATFORM, "rhi_wgpu: masked clear draw failed");
    return ok;
}

void rhi_clear_mask(int mask) {
    mask &= RHI_CLEAR_COLOR | RHI_CLEAR_DEPTH;
    if (!mask) return;
    if (!pass.active) {
        ame_set_error(AME_ERR_NOT_INITIALIZED, "rhi_wgpu: clear needs an active pass");
        return;
    }
    bool partial = (mask & RHI_CLEAR_COLOR) && st.color_mask && st.color_mask != 15;
    if (partial) {
        /* Load preserves the disabled channels only if earlier clears and
         * draws have reached the attachment before the masked pass. */
        int t = pass.target;
        if (!pass.colors) mask &= ~RHI_CLEAR_COLOR;
        if (pass.clear && !open_pass()) return;
        close_pass();
        if (mask & RHI_CLEAR_COLOR) {
            if (t && !rhi_target_complete(t)) {
                ame_set_errorf(AME_ERR_NOT_FOUND,
                               "rhi_wgpu: incomplete offscreen target %d", t);
                return;
            }
            WGPUTextureView view = t ? tgts[t].color : surface_view();
            WGPUTextureFormat format = t ? tgts[t].format : g_surface_format;
            int w = t ? tgts[t].w : surf.w;
            int h = t ? tgts[t].h : surf.h;
            /* a failed colour draw has set its error; the depth half of the
             * clear still folds below, as glClear clears each buffer alone */
            if (view && masked_clear(view, format, (unsigned)st.color_mask,
                                     g_clear_color, w, h) && !t)
                surf.drew = true;
            mask &= ~RHI_CLEAR_COLOR;
        }
        if (!mask) return;
    }
    /* glClear honours the write masks AT THE CALL: a fully masked bit
     * writes nothing. Filtered before folding, so a later clear under
     * other masks cannot cancel a bit an earlier clear already folded. */
    if (st.color_mask == 0) mask &= ~RHI_CLEAR_COLOR;
    if (!st.mask) mask &= ~RHI_CLEAR_DEPTH;
    if (!mask) return;
    /* A load op cannot change once the earlier draws have been encoded. */
    close_pass();
    pass.pending = true;
    pass.clear |= mask;
    if (mask & RHI_CLEAR_COLOR) pass.color = g_clear_color;
    if (mask & RHI_CLEAR_DEPTH) pass.depth = (float)g_clear_depth;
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

/* Unsigned word -> u32, for the merged block's OFFSET/SIZE/STRIDE. */
static bool reflect_u32(rw_word word, unsigned *out) {
    if (!word.n) return false;
    unsigned long long v = 0;
    for (size_t i = 0; i < word.n; i++) {
        int digit = word.p[i] - '0';
        if (digit < 0 || digit > 9) return false;
        v = v * 10u + (unsigned)digit;
        if (v > UINT32_MAX) return false;
    }
    *out = (unsigned)v;
    return true;
}

static int reflect_type(rw_word kind, rw_word type) {
    if (word_is(kind, "texture2d") && !type.n) return RW_TEXTURE2D;
    if (word_is(kind, "depth2d") && !type.n) return RW_DEPTH2D;
    if (word_is(kind, "storage") && !type.n) return RW_STORAGE;
    if (word_is(kind, "image2d") && type.n) return RW_IMAGE2D;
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
        /* The merged-block form carries three numbers after the type:
         * OFFSET SIZE STRIDE. The block's own line is
         * "//ame-reflect: block BINDING EXTENT". */
        rw_word woff = reflect_word(&line, eol);
        rw_word wsize = reflect_word(&line, eol);
        rw_word wstride = reflect_word(&line, eol);
        int binding, t = reflect_type(kind, type);
        /* The BLOCK line comes first: it has no TYPE word
         * ("//ame-reflect: block N EXTENT"), so reflect_type rejects it. */
        if (word_is(name, "block")) {
            unsigned extent = 0;
            /* The line is "block BINDING EXTENT" - three words, so the
             * extent arrives in `kind` (there is no TYPE word). Require
             * exactly that and nothing after it: reflect_word does not
             * treat '\n' as space, so a trailing check here also proves
             * no fourth word was read from the next line. */
            if (!reflect_binding(number, &binding) || !kind.n || type.n ||
                woff.n || reflect_word(&line, eol).n ||
                !reflect_u32(kind, &extent) || !extent)
                return "malformed //ame-reflect block extent";
            /* Stamp the extent on the block's own binding: that entry is
             * the program's one dynamic buffer, and the map lines for its
             * members carry their offsets inside it. */
            bool found = false;
            for (size_t i = 0; i < *n; i++)
                if ((*map)[i].type <= RW_MAT4 && (*map)[i].binding == binding) {
                    (*map)[i].block = extent;
                    found = true;
                }
            if (!found) return "//ame-reflect block precedes its members";
            continue;
        }
        if (!name.n || !reflect_binding(number, &binding) || t < 0 ||
            reflect_word(&line, eol).n)
            return "malformed //ame-reflect entry";
        unsigned off = 0, sz = 0, stride = 0;
        if (t == RW_TEXTURE2D || t == RW_DEPTH2D || t == RW_STORAGE ||
            t == RW_IMAGE2D) {
            if (woff.n || wsize.n || wstride.n)
                return "malformed //ame-reflect entry";
        } else if (!woff.n || !wsize.n || !wstride.n ||
                   !reflect_u32(woff, &off) || !reflect_u32(wsize, &sz) ||
                   !reflect_u32(wstride, &stride) || !stride || !sz ||
                   off % stride)
            /* The OFFSET must be aligned to the member's alignment, but its
             * SIZE need not be a multiple of it: a vec3 is 12 bytes at 16
             * alignment, so sz % stride is legitimately non-zero. */
            return "malformed //ame-reflect uniform offset";
        WGPUTextureFormat format = WGPUTextureFormat_Undefined;
        if (t == RW_IMAGE2D) {
            for (size_t i = 0; i < sizeof image_formats / sizeof *image_formats; i++)
                if (word_is(type, image_formats[i].name))
                    format = image_formats[i].format;
            if (!format) return "unsupported //ame-reflect image2d format";
        }
        rw_reflect *q = grow_array(*map, &cap, *n + 1, sizeof **map);
        if (!q) return "could not allocate the //ame-reflect map";
        *map = q;
        char *s = copy_name(name.p, name.n);
        if (!s) return "could not allocate a //ame-reflect name";
        q[(*n)++] = (rw_reflect){ s, binding, t, format, off, sz, 0 };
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
 * verdict must never poison its successor. The bridge delivers the
 * verdict on the HOST'S event loop - the same thread as the core (rhi.h's
 * one-threaded contract) - so the latch never races renderer reads. */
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
    if (stage < RHI_STAGE_VERTEX || stage > RHI_STAGE_COMPUTE) goto fail;
    why = "the device is not ready";
    if (!g_device) goto fail;
    why = "could not join WGSL source parts";
    src = join_source(nparts, parts, &len);
    if (!src) goto fail;
    /* render.c's kernel path still prepends a GLSL "#version" header
     * (W3c serves the bake's WGSL); WGSL has no preprocessor, so the
     * header identifies GLSL exactly. Refused NOW, by name: a module made
     * from it would report ok until the async verdict lands, and the
     * core's compute probe would advertise a kernel that cannot run. */
    if (stage == RHI_STAGE_COMPUTE &&
        strncmp(src + strspn(src, " \t\r\n"), "#version", sizeof "#version" - 1) == 0) {
        free(src);
        ame_set_error(AME_ERR_UNSUPPORTED,
                      "rhi_wgpu: compute shader needs baked WGSL, not GLSL");
        return 0;
    }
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
    /* LIVENESS, NOT OK-NESS (the 8c928c0 audit): a shader that failed
     * async validation is exactly the one callers destroy (render.c's
     * compile-failure paths) - gating on rhi_shader_ok() made destroy a
     * no-op there and leaked the slot, module, reflection map and diag
     * (and again at rhi_shutdown, which destroys every slot). */
    if (!shaders || shader < 0 || shader >= shaders_n || !shaders[shader].used)
        return;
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

/* The program owns its pipelines; layout edits and destruction evict
 * the dependent entries before that handle can describe other attribs. */
static void forget_pipelines(rw_program *p, int layout) {
    rw_pipeline **link = &p->pipelines;
    while (*link) {
        rw_pipeline *q = *link;
        if (layout && q->key.layout != layout) {
            link = &q->next;
            continue;
        }
        *link = q->next;
        if (q->pipeline) wgpuRenderPipelineRelease(q->pipeline);
        q->owned = false;
        if (!q->pending) free(q);
    }
}

static void forget_groups(rw_program *p, int tex) {
    rw_group **link = &p->groups;
    while (*link) {
        rw_group *q = *link;
        bool match = !tex;
        for (size_t i = 0; !match && i < p->map_n; i++)
            match = q->textures[i] == tex;
        if (!match) {
            link = &q->next;
            continue;
        }
        *link = q->next;
        wgpuBindGroupRelease(q->group);
        free(q);
    }
}

static void forget_texture_groups(int tex) {
    /* A sampler replacement or a reused texture handle must miss the cache. */
    for (int i = 1; i <= programs_n; i++)
        if (programs[i].used) forget_groups(&programs[i], tex);
}

/* The kernel pipeline is keyed by the program ALONE (there is no draw
 * state to key on), so it is one entry rather than a cache - and it is
 * evicted by the same protocol as the raster entries: a relink or a
 * destruction releases it, and an entry whose validation verdict has not
 * landed is left for the callback to free (the callback writes into it).
 * Awaiting the verdict inside the program would be the stale write. */
static void forget_compute(rw_program *p) {
    rw_compute *q = p->compute;
    if (!q) return;
    p->compute = NULL;
    if (q->pipeline) wgpuComputePipelineRelease(q->pipeline);
    q->pipeline = NULL;
    q->owned = false;
    if (!q->pending) free(q);
}

static void program_unlink(rw_program *p) {
    forget_pipelines(p, 0);
    forget_compute(p);
    forget_groups(p, 0);
    if (p->ring) wgpuBufferRelease(p->ring);
    if (p->layout) wgpuPipelineLayoutRelease(p->layout);
    if (p->group) wgpuBindGroupLayoutRelease(p->group);
    free(p->map);
    free(p->diag);
    p->ring = NULL;
    free(p->block_binding);
    free(p->block_bytes);
    p->block_binding = NULL;
    p->block_bytes = NULL;
    p->ring_slots = p->cursor = p->uniforms = 0;
    p->blocks = p->block_slot = 0;
    p->layout = NULL;
    p->group = NULL;
    p->map = NULL;
    p->map_n = 0;
    p->diag = NULL;
}

static bool is_uniform(int type) {
    return type <= RW_MAT4;
}

static size_t uniform_block_size(int type) {
    return type == RW_MAT4 ? 64 : 16;
}

/* Is this block binding already in the program's dynamic-buffer list? */
static bool block_seen(const rw_program *p, int binding) {
    for (size_t i = 0; i < p->blocks; i++)
        if (p->block_binding[i] == (unsigned)binding) return true;
    return false;
}

static size_t describe_binding(const rw_reflect *entry, bool compute,
                                WGPUBindGroupLayoutEntry *out) {
    WGPUBindGroupLayoutEntry e = WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT;
    e.binding = (uint32_t)entry->binding;
    /* The bake's fragment base is 32; declaration order is not visibility. */
    e.visibility = compute ? WGPUShaderStage_Compute :
                   e.binding < 32 ? WGPUShaderStage_Vertex : WGPUShaderStage_Fragment;
    if (entry->type == RW_TEXTURE2D || entry->type == RW_DEPTH2D) {
        /* depth2d is textureLoad-fetched (the bake collapses its sampler
         * pair away): Depth sample type, and NO sampler at BINDING+1 */
        e.texture.sampleType = entry->type == RW_DEPTH2D
                                   ? WGPUTextureSampleType_Depth
                                   : WGPUTextureSampleType_Float;
        e.texture.viewDimension = WGPUTextureViewDimension_2D;
        out[0] = e;
        if (entry->type == RW_DEPTH2D) return 1;
        WGPUBindGroupLayoutEntry s = WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT;
        s.binding = e.binding + 1;
        s.visibility = e.visibility;
        s.sampler.type = WGPUSamplerBindingType_Filtering;
        out[1] = s;
        return 2;
    }
    if (entry->type == RW_STORAGE) {
        e.buffer.type = WGPUBufferBindingType_Storage;
    } else if (entry->type == RW_IMAGE2D) {
        e.storageTexture.access = WGPUStorageTextureAccess_WriteOnly;
        e.storageTexture.format = entry->format;
        e.storageTexture.viewDimension = WGPUTextureViewDimension_2D;
    } else {
        e.buffer.type = WGPUBufferBindingType_Uniform;
        /* one DYNAMIC buffer per module's merged block (see rw_program) */
        e.buffer.hasDynamicOffset = entry->block != 0;
        e.buffer.minBindingSize = entry->block ? entry->block
                                               : uniform_block_size(entry->type);
    }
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
        /* set BEFORE the loop: a fail path here calls program_unlink, whose
         * forget_groups walks map_n entries, so it must never exceed the
         * entries actually filled. */
        p->map_n = n;
        for (size_t i = 0; i < n; i++) {
            const rw_reflect *entry = i < vn ? &shaders[vs].map[i] :
                                              &shaders[fs].map[i - vn];
            /* Storage and image entries are fed by the global slot table,
             * which only rhi_dispatch reads; a raster program holding one
             * would draw with that binding never set. Sampled textures in
             * a kernel have no dispatch-side unit lookup yet, so that
             * shape is refused here rather than at every dispatch. */
            why = "storage/image2d bindings need a compute program and a "
                  "binding below the slot table's size";
            if ((entry->type == RW_STORAGE || entry->type == RW_IMAGE2D) &&
                (fs || entry->binding >= RW_COMPUTE_SLOTS))
                goto fail;
            why = "sampled-texture bindings in a compute program are unsupported";
            if (!fs && (entry->type == RW_TEXTURE2D ||
                        entry->type == RW_DEPTH2D)) goto fail;
            p->map[i].entry = entry;
            /* Count DYNAMIC BUFFERS, i.e. merged blocks, not uniforms. The
             * WebGPU cap the old per-uniform shape blew is per pipeline
             * layout, so this is the number that matters. */
            if (is_uniform(entry->type)) {
                p->uniforms++;
                if (!entry->block) {
                    why = "a uniform has no merged std140 block in the bake";
                    goto fail;
                }
                /* ONE LAYOUT ENTRY PER BLOCK, not per uniform: every uniform
                 * of a module shares that module's single merged block, so
                 * the second and later uniforms of a block reuse its binding
                 * entry instead of declaring a duplicate one. */
                if (block_seen(p, entry->binding)) continue;
                why = "could not allocate the program's block list";
                {
                    unsigned *nb = realloc(p->block_binding,
                                           (p->blocks + 1) * sizeof *nb);
                    if (nb) p->block_binding = nb;
                    size_t *ns = realloc(p->block_bytes,
                                         (p->blocks + 1) * sizeof *ns);
                    if (ns) p->block_bytes = ns;
                    if (!nb || !ns) goto fail;
                }
                p->block_binding[p->blocks] = (unsigned)entry->binding;
                p->block_bytes[p->blocks] = entry->block;
                p->blocks++;
                if (entry->block > p->block_slot) p->block_slot = entry->block;
            }
            size_t added = describe_binding(entry, !fs, entries + en);
            for (size_t j = 0; j < en; j++)
                for (size_t k = 0; k < added; k++)
                    if (entries[j].binding == entries[en + k].binding) {
                        why = "overlapping //ame-reflect bindings";
                        goto fail;
                    }
            en += added;
        }
        /* WebGPU consumes dynamic offsets in binding order, so the list
         * must be sorted for write_uniform_ring's offsets[] to line up. */
        for (size_t i = 1; i < p->blocks; i++)
            for (size_t j = i; j > 0 && p->block_binding[j - 1] >
                                        p->block_binding[j]; j--) {
                unsigned tmp_b = p->block_binding[j];
                p->block_binding[j] = p->block_binding[j - 1];
                p->block_binding[j - 1] = tmp_b;
                size_t tmp_s = p->block_bytes[j];
                p->block_bytes[j] = p->block_bytes[j - 1];
                p->block_bytes[j - 1] = tmp_s;
            }
        /* A dynamic uniform offset must be a multiple of
         * minUniformBufferOffsetAlignment (WebGPU's baseline, and every
         * adapter's value, is 256). Each block owns a whole ring slot, so
         * pad the slot stride up to that - a 224-byte block gets a 256-byte
         * slot and the offset stays legal, and the padding is simply never
         * read (the layout's minBindingSize is the exact extent). */
        if (p->block_slot) {
            const size_t align = 256;
            p->block_slot = (p->block_slot + align - 1) / align * align;
            if (p->block_slot < align) p->block_slot = align;
        }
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
     * failure's reason is the report, not a draw-time pipeline verdict. */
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
                /* THE MAP INDEX, NOT THE BINDING. Since a module's uniforms
                 * all share its ONE merged block, the binding no longer
                 * identifies a uniform - returning it made every uniform of
                 * a module answer 32 and every write land in the first one
                 * (u_vig and u_dst_srgb were silently overwriting u_tint).
                 * The index is unique per reflected entry, which is what a
                 * location has to be; 0 is a valid index and -1 stays the
                 * only "not found". */
                return (int)i;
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
    /* `loc` is the map index rhi_uniform_loc returned (see it for why the
     * binding cannot be the key any more). */
    if ((size_t)loc < p->map_n && p->map[loc].entry)
        return &p->map[loc];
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
    memcpy(u->data, v, bytes);
    u->len = bytes;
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
    /* THE ENTRY DECIDES, not a type inferred from the binding. A texture's
     * unit used to be recognised by scanning for an entry with the same
     * binding - and since a module's uniforms now all share its merged
     * block's binding, that scan found the TEXTURE instead and an integer
     * uniform was silently recorded as a texture unit. rhi_uniform_loc
     * returns a map index, so the entry here is exactly what was asked
     * for. */
    if (u && (u->entry->type == RW_TEXTURE2D ||
              u->entry->type == RW_DEPTH2D)) {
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

/* ---- vertex layouts ------------------------------------------------- */
static rw_layout *get_layout(int l) {
    return l > 0 && l <= layouts_n && layouts[l].used ? &layouts[l] : NULL;
}

static void forget_layout_pipelines(int layout) {
    for (int i = 1; i <= programs_n; i++)
        if (programs[i].used) forget_pipelines(&programs[i], layout);
}

int rhi_layout_create(void) {
    int l = alloc_slot((void **)&layouts, &layouts_cap, &layouts_n, sizeof *layouts);
    if (!l) {
        ame_set_error(AME_ERR_PLATFORM, "rhi_wgpu: could not allocate a vertex layout");
        return 0;
    }
    g_layout = l;
    return l;
}

void rhi_layout_destroy(int layout) {
    rw_layout *l = get_layout(layout);
    if (!l) return;
    if (g_layout == layout) g_layout = 0;
    forget_layout_pipelines(layout);
    free(l->attribs);
    l->used = false;
}

void rhi_bind_layout(int layout) { g_layout = get_layout(layout) ? layout : 0; }

void rhi_attrib(int layout, int index, int size, int type, bool normalized,
                size_t stride, size_t offset) {
    rw_layout *l = get_layout(layout);
    if (!l || index < 0) return;
    size_t i = 0;
    while (i < l->n && l->attribs[i].index != index) i++;
    if (i == l->n) {
        rw_attrib *q = grow_array(l->attribs, &l->cap, l->n + 1, sizeof *q);
        if (!q) {
            ame_set_error(AME_ERR_PLATFORM, "rhi_wgpu: could not store vertex attrib");
            return;
        }
        l->attribs = q;
        l->n++;
    }
    /* The layout handle keys these fields until the next attrib edit. */
    forget_layout_pipelines(layout);
    l->attribs[i] = (rw_attrib){ index, size, type, g_array_binding,
                                normalized, stride, offset };
    g_layout = layout;
}

void rhi_bind_vertex(int stream, int buf, size_t offset, size_t stride) {
    (void)stream; (void)offset; (void)stride;
    g_array_binding = buf;
}

void rhi_bind_index(int buf, int type) {
    g_index_type = type;
    if (g_layout) layouts[g_layout].index_buf = buf;
    if (buf && type != RHI_TYPE_U16 && type != RHI_TYPE_U32)
        ame_set_errorf(AME_ERR_UNSUPPORTED,
                       "rhi_wgpu: index type %d is unsupported (need U16 or U32)", type);
}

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
    units.tex[unit] = tex;
}

void rhi_active_texture(int unit) {
    if (unit < 0) {
        ame_set_error(AME_ERR_UNSUPPORTED, "rhi_wgpu: negative texture unit");
        return;
    }
    units.active = unit;
}

/* ---- draw-time pipelines -------------------------------------------- */
static WGPUVertexFormat vertex_format(const rw_attrib *a, size_t *bytes) {
    static const WGPUVertexFormat formats[][4] = {
        [RHI_TYPE_F32] = { WGPUVertexFormat_Float32, WGPUVertexFormat_Float32x2,
                          WGPUVertexFormat_Float32x3, WGPUVertexFormat_Float32x4 },
        [RHI_TYPE_U8] = { WGPUVertexFormat_Uint8, WGPUVertexFormat_Uint8x2,
                         0, WGPUVertexFormat_Uint8x4 },
        [RHI_TYPE_U16] = { WGPUVertexFormat_Uint16, WGPUVertexFormat_Uint16x2,
                          0, WGPUVertexFormat_Uint16x4 },
        [RHI_TYPE_U32] = { WGPUVertexFormat_Uint32, WGPUVertexFormat_Uint32x2,
                          WGPUVertexFormat_Uint32x3, WGPUVertexFormat_Uint32x4 },
        [RHI_TYPE_I32] = { WGPUVertexFormat_Sint32, WGPUVertexFormat_Sint32x2,
                          WGPUVertexFormat_Sint32x3, WGPUVertexFormat_Sint32x4 },
        [RHI_TYPE_I8] = { WGPUVertexFormat_Sint8, WGPUVertexFormat_Sint8x2,
                         0, WGPUVertexFormat_Sint8x4 },
    };
    static const WGPUVertexFormat norm[][4] = {
        [RHI_TYPE_F32] = { WGPUVertexFormat_Float32, WGPUVertexFormat_Float32x2,
                          WGPUVertexFormat_Float32x3, WGPUVertexFormat_Float32x4 },
        [RHI_TYPE_U8] = { WGPUVertexFormat_Unorm8, WGPUVertexFormat_Unorm8x2,
                         0, WGPUVertexFormat_Unorm8x4 },
        [RHI_TYPE_U16] = { WGPUVertexFormat_Unorm16, WGPUVertexFormat_Unorm16x2,
                          0, WGPUVertexFormat_Unorm16x4 },
        [RHI_TYPE_I8] = { WGPUVertexFormat_Snorm8, WGPUVertexFormat_Snorm8x2,
                         0, WGPUVertexFormat_Snorm8x4 },
    };
    static const size_t width[] = { 4, 1, 2, 4, 4, 1 };
    if (a->type < RHI_TYPE_F32 || a->type > RHI_TYPE_I8 ||
        a->size < 1 || a->size > 4)
        return 0;
    *bytes = width[a->type] * (size_t)a->size;
    return a->normalized ? norm[a->type][a->size - 1] :
                           formats[a->type][a->size - 1];
}

static WGPUCompareFunction depth_compare(int func) {
    static const WGPUCompareFunction funcs[] = {
        WGPUCompareFunction_Never, WGPUCompareFunction_Less,
        WGPUCompareFunction_Equal, WGPUCompareFunction_LessEqual,
        WGPUCompareFunction_Greater, WGPUCompareFunction_NotEqual,
        WGPUCompareFunction_GreaterEqual, WGPUCompareFunction_Always,
    };
    return func >= 0x0200 && func <= 0x0207 ? funcs[func - 0x0200] :
                                            WGPUCompareFunction_Undefined;
}

static WGPUBlendFactor blend_factor(int factor) {
    switch (factor) {
    case 0: return WGPUBlendFactor_Zero;
    case 1: return WGPUBlendFactor_One;
    case 0x0300: return WGPUBlendFactor_Src;
    case 0x0301: return WGPUBlendFactor_OneMinusSrc;
    case 0x0302: return WGPUBlendFactor_SrcAlpha;
    case 0x0303: return WGPUBlendFactor_OneMinusSrcAlpha;
    case 0x0304: return WGPUBlendFactor_DstAlpha;
    case 0x0305: return WGPUBlendFactor_OneMinusDstAlpha;
    case 0x0306: return WGPUBlendFactor_Dst;
    case 0x0307: return WGPUBlendFactor_OneMinusDst;
    case 0x0308: return WGPUBlendFactor_SrcAlphaSaturated;
    case 0x8001:
    case 0x8003: return WGPUBlendFactor_Constant;
    case 0x8002:
    case 0x8004: return WGPUBlendFactor_OneMinusConstant;
    default: return WGPUBlendFactor_Undefined;
    }
}

static bool pipeline_key_is(const rw_pipeline_key *a, const rw_pipeline_key *b) {
    return a->layout == b->layout && a->depth_on == b->depth_on &&
           a->func == b->func && a->mask == b->mask &&
           a->blend_on == b->blend_on && a->src == b->src && a->dst == b->dst &&
           a->cull_on == b->cull_on && a->face == b->face &&
           a->color_mask == b->color_mask && a->colors == b->colors &&
           a->fb_srgb == b->fb_srgb && a->color == b->color && a->depth == b->depth;
}

/* The bake enters at main (glslang -e main, and naga keeps the name). */
static const WGPUStringView baked_entry = { "main", sizeof "main" - 1 };

static void on_pipeline_scope(WGPUPopErrorScopeStatus status, WGPUErrorType type,
                              WGPUStringView msg, void *u1, void *u2) {
    (void)u2;
    rw_pipeline *q = u1;
    q->pending = false;
    if (!q->owned) {
        free(q);
        return;
    }
    if (status != WGPUPopErrorScopeStatus_Success || type != WGPUErrorType_NoError) {
        q->failed = true;
        set_error_code(0x0502 /* GL_INVALID_OPERATION */);
        ame_set_errorf(AME_ERR_PLATFORM, "rhi_wgpu: render pipeline validation failed: %.*s",
                       msg.data ? (int)(msg.length > 1024 ? 1024 : msg.length) : 0,
                       msg.data ? msg.data : "");
        /* LOG IT NOW: the next draw's cache miss overwrites the sticky
         * error with a name-only message, and the driver's actual
         * complaint (the one that says WHAT was invalid) would never
         * reach the log - a diagnostic black hole (W3c.2c's real-browser
         * run found a pipeline the mock accepted silently) */
        ame_log_last_error();
    }
}

static WGPURenderPipeline draw_pipeline(rw_program *p, const rw_layout *l) {
    int t = pass.target;
    rw_pipeline_key key = {
        .layout = g_layout, .depth_on = st.depth_on,
        .func = st.func, .mask = st.mask,
        .blend_on = st.blend_on, .src = st.src, .dst = st.dst,
        .cull_on = st.cull_on, .face = st.face, .color_mask = st.color_mask,
        .colors = pass.colors,
        /* WebGPU encodes sRGB by attachment format, even with this bit off. */
        .fb_srgb = st.fb_srgb,
        .color = pass.colors ? (t ? tgts[t].format : g_surface_format) :
                               WGPUTextureFormat_Undefined,
        .depth = (t ? tgts[t].depth : surf.depth) ? WGPUTextureFormat_Depth32Float :
                                                    WGPUTextureFormat_Undefined,
    };
    for (rw_pipeline *q = p->pipelines; q; q = q->next)
        if (pipeline_key_is(&q->key, &key)) {
            if (!q->failed) return q->pipeline;
            ame_set_errorf(AME_ERR_PLATFORM,
                           "rhi_wgpu: render pipeline failed for program %d layout %d",
                           g_program, g_layout);
            return NULL;
        }

    /* ONE VERTEX SLOT PER CAPTURED BUFFER. GL's per-attrib pointers may
     * name different buffers; a single slot would silently read every
     * attrib from the first one. Slots are assigned in first-use order
     * (attrib index ascending); the draw binds them the same way. */
    WGPUVertexBufferLayout *verts = NULL;
    WGPUVertexAttribute *attrs = NULL;
    int *slot_bufs = NULL;
    size_t *slot_base = NULL, *slot_cnt = NULL;
    size_t slot_n = 0;
    const char *why = "could not allocate vertex attributes";
    if (l && l->n) {
        verts = calloc(l->n, sizeof *verts);
        attrs = calloc(l->n, sizeof *attrs);
        slot_bufs = calloc(l->n, sizeof *slot_bufs);
        slot_base = calloc(l->n, sizeof *slot_base);
        slot_cnt = calloc(l->n, sizeof *slot_cnt);
        if (!verts || !attrs || !slot_bufs || !slot_base || !slot_cnt)
            goto fail;
    }
    if (attrs) {
        for (size_t i = 0; i < l->n; i++) {
            const rw_attrib *a = &l->attribs[i];
            size_t bytes = 0;
            WGPUVertexFormat fmt = vertex_format(a, &bytes);
            size_t stride = a->stride ? a->stride : bytes;
            why = "unsupported vertex format, offset or per-slot stride";
            if (!fmt || stride % 4 || a->offset % (bytes < 4 ? bytes : 4) ||
                a->offset > stride || bytes > stride - a->offset)
                goto fail;
            size_t slot = 0;
            while (slot < slot_n && slot_bufs[slot] != a->buf) slot++;
            if (slot == slot_n) {
                slot_bufs[slot_n] = a->buf;
                verts[slot_n].stepMode = WGPUVertexStepMode_Vertex;
                verts[slot_n].arrayStride = stride;
                slot_n++;
            } else if (verts[slot].arrayStride != stride) {
                goto fail; /* one slot cannot carry two strides */
            }
            slot_cnt[slot]++;
        }
        for (size_t slot = 0; slot < slot_n; slot++)
            slot_base[slot] = slot ? slot_base[slot - 1] + slot_cnt[slot - 1] : 0;
        memset(slot_cnt, 0, slot_n * sizeof *slot_cnt);
        for (size_t i = 0; i < l->n; i++) {
            const rw_attrib *a = &l->attribs[i];
            size_t bytes = 0;
            WGPUVertexFormat fmt = vertex_format(a, &bytes);
            (void)bytes;
            size_t slot = 0;
            while (slot < slot_n && slot_bufs[slot] != a->buf) slot++;
            attrs[slot_base[slot] + slot_cnt[slot]++] = (WGPUVertexAttribute){
                .format = fmt, .offset = a->offset,
                .shaderLocation = (uint32_t)a->index,
            };
        }
        for (size_t slot = 0; slot < slot_n; slot++) {
            verts[slot].attributes = attrs + slot_base[slot];
            verts[slot].attributeCount = slot_cnt[slot];
        }
    }

    WGPUBlendComponent component = {
        .operation = WGPUBlendOperation_Add,
        .srcFactor = blend_factor(key.src), .dstFactor = blend_factor(key.dst),
    };
    WGPUBlendState blend = { .color = component, .alpha = component };
    WGPUColorTargetState c = WGPU_COLOR_TARGET_STATE_INIT;
    c.format = key.color;
    c.blend = key.blend_on ? &blend : NULL;
    c.writeMask = (key.color_mask & 1 ? WGPUColorWriteMask_Red : 0) |
                  (key.color_mask & 2 ? WGPUColorWriteMask_Green : 0) |
                  (key.color_mask & 4 ? WGPUColorWriteMask_Blue : 0) |
                  (key.color_mask & 8 ? WGPUColorWriteMask_Alpha : 0);
    why = "unsupported blend factor";
    if (c.format && c.blend && (!component.srcFactor || !component.dstFactor))
        goto fail;

    WGPUDepthStencilState z = WGPU_DEPTH_STENCIL_STATE_INIT;
    z.format = key.depth;
    /* GL: a disabled depth test is "always passes" AND stops depth writes
     * whatever depthMask says - the enable bit belongs in the key */
    z.depthCompare = key.depth_on ? depth_compare(key.func)
                                  : WGPUCompareFunction_Always;
    z.depthWriteEnabled = key.depth_on && key.mask ? WGPUOptionalBool_True
                                                   : WGPUOptionalBool_False;
    why = "unsupported depth comparison";
    if (z.format && !z.depthCompare) goto fail;

    WGPUFragmentState f = WGPU_FRAGMENT_STATE_INIT;
    f.module = shaders[p->fs].module;
    f.entryPoint = baked_entry;
    f.targetCount = c.format ? 1 : 0;
    f.targets = c.format ? &c : NULL;
    WGPURenderPipelineDescriptor d = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
    d.layout = p->layout;
    d.vertex.module = shaders[p->vs].module;
    d.vertex.entryPoint = baked_entry;
    d.vertex.bufferCount = slot_n;
    d.vertex.buffers = slot_n ? verts : NULL;
    d.primitive.topology = WGPUPrimitiveTopology_TriangleList;
    d.primitive.frontFace = WGPUFrontFace_CCW;
    d.primitive.cullMode = WGPUCullMode_None;
    if (key.cull_on) {
        why = "unsupported cull face";
        if (key.face == 0x0404) d.primitive.cullMode = WGPUCullMode_Front;
        else if (key.face == 0x0405) d.primitive.cullMode = WGPUCullMode_Back;
        else goto fail;
    }
    d.multisample.count = 1;
    d.multisample.mask = ~0u;
    d.fragment = &f;
    d.depthStencil = z.format ? &z : NULL;

    why = "could not allocate a pipeline cache entry";
    rw_pipeline *q = calloc(1, sizeof *q);
    if (!q) goto fail;
    q->key = key;
    q->owned = q->pending = true;
    q->next = p->pipelines;
    p->pipelines = q;
    free(slot_cnt); slot_cnt = NULL;
    free(slot_base); slot_base = NULL;
    /* A browser can return an error object before its verdict arrives.
     * The latch outlives cache eviction and refuses later uses of that key.
     * THE FRAME A BAD PIPELINE IS FIRST BOUND IN IS ALREADY LOST: binding
     * an error pipeline invalidates the encoder and its other passes, and
     * WebGPU cannot resolve validation synchronously (create* always hands
     * back an object; the verdict is one event-loop turn away at best).
     * Deferring the draw would silently drop it - the honest sequence is
     * bind, lose the frame, refuse every later draw with the verdict. */
    wgpuDevicePushErrorScope(g_device, WGPUErrorFilter_Validation);
    q->pipeline = wgpuDeviceCreateRenderPipeline(g_device, &d);
    if (!q->pipeline) q->failed = true;
    WGPUPopErrorScopeCallbackInfo cb = WGPU_POP_ERROR_SCOPE_CALLBACK_INFO_INIT;
    cb.mode = WGPUCallbackMode_AllowSpontaneous;
    cb.callback = on_pipeline_scope;
    cb.userdata1 = q;
    (void)wgpuDevicePopErrorScope(g_device, cb);
    if (!q->failed) {
        free(attrs);
        free(verts);
        free(slot_bufs);
        return q->pipeline;
    }
    why = "wgpuDeviceCreateRenderPipeline failed";

fail:
    free(attrs);
    free(verts);
    free(slot_bufs);
    free(slot_base);
    free(slot_cnt);
    ame_set_errorf(AME_ERR_PLATFORM,
                   "rhi_wgpu: pipeline creation failed for program %d layout %d: %s",
                   g_program, g_layout, why);
    return NULL;
}

/* ---- draw-time bind groups and uniform ring -------------------------- */
static bool ensure_ring(rw_program *p) {
    if (!p->blocks) return true;
    /* Each ring SLOT is one whole uniform BLOCK (the bake's merged std140
     * block), so a slot is block_slot bytes and a block's dynamic offset
     * is always slot-aligned. p->cursor counts RECORDS, not uniforms. */
    if (!p->block_slot) {
        ame_set_error(AME_ERR_PLATFORM, "rhi_wgpu: uniform ring has no block extent");
        return false;
    }
    const size_t max_slots = UINT32_MAX / p->block_slot;
    if (p->cursor >= max_slots) {
        ame_set_error(AME_ERR_PLATFORM, "rhi_wgpu: uniform ring offset overflow");
        return false;
    }
    /* one slot PER BLOCK per record: the blocks of one record must not
     * share an offset, or the second write lands on the first block's data. */
    if (p->blocks > SIZE_MAX / (p->cursor + 1)) {
        ame_set_error(AME_ERR_PLATFORM, "rhi_wgpu: uniform ring offset overflow");
        return false;
    }
    size_t need = (p->cursor + 1) * p->blocks;
    if (need <= p->ring_slots) return true;
    size_t slots = p->ring_slots ? p->ring_slots : 1;
    while (slots < need) slots *= 2;
    WGPUBufferDescriptor d = WGPU_BUFFER_DESCRIPTOR_INIT;
    d.usage = WGPUBufferUsage_Uniform | WGPUBufferUsage_CopyDst;
    d.size = (uint64_t)slots * p->block_slot;
    WGPUBuffer ring = wgpuDeviceCreateBuffer(g_device, &d);
    if (!ring) {
        set_error_code(0x0505 /* GL_OUT_OF_MEMORY */);
        ame_set_error(AME_ERR_PLATFORM, "rhi_wgpu: uniform ring allocation failed");
        return false;
    }
    /* Recorded draws retain the old bind groups and their buffer. Writes
     * for the new generation need not copy the already recorded slots. */
    forget_groups(p, 0);
    if (p->ring) wgpuBufferRelease(p->ring);
    p->ring = ring;
    p->ring_slots = slots;
    p->generation++;
    return true;
}

static WGPUBindGroup draw_group(rw_program *p) {
    size_t n = p->map_n;
    int *textures = n ? calloc(n, sizeof *textures) : NULL;
    WGPUBindGroupEntry *entries = NULL;
    WGPUBindGroup group = NULL;
    if (n && !textures) goto fail;
    for (size_t i = 0; i < n; i++) {
        rw_binding *u = &p->map[i];
        if (u->entry->type != RW_TEXTURE2D &&
            u->entry->type != RW_DEPTH2D) continue;
        int unit = u->unit;
        int t = unit >= 0 && (size_t)unit < units.cap ? units.tex[unit] : 0;
        if (t <= 0 || t > texs_n || !texs[t].used || !texs[t].view || !texs[t].samp) {
            ame_set_errorf(AME_ERR_NOT_FOUND,
                           "rhi_wgpu: texture %s is unbound on unit %d", u->entry->name, unit);
            goto done;
        }
        /* the map's kind and the texture's real format must agree: a
         * depth texture cannot back a texture2d binding (WebGPU rejects
         * it), and a colour texture cannot back a depth2d one */
        if ((u->entry->type == RW_DEPTH2D) !=
            (texs[t].format == RHI_TEX_DEPTH24)) {
            ame_set_errorf(AME_ERR_UNSUPPORTED,
                           "rhi_wgpu: binding %s: the map declares %s but "
                           "the bound texture is %s", u->entry->name,
                           u->entry->type == RW_DEPTH2D ? "depth2d"
                                                        : "texture2d",
                           texs[t].format == RHI_TEX_DEPTH24 ? "a depth texture"
                                                             : "a colour texture");
            goto done;
        }
        textures[i] = t;
    }
    if (!ensure_ring(p)) goto done;
    for (rw_group *q = p->groups; q; q = q->next)
        if (q->generation == p->generation &&
            (!n || memcmp(q->textures, textures, n * sizeof *textures) == 0)) {
            group = q->group;
            goto done;
        }
    if (n > SIZE_MAX / sizeof *entries / 2 ||
        n > (SIZE_MAX - sizeof(rw_group)) / sizeof *textures)
        goto fail;
    entries = n ? calloc(2 * n, sizeof *entries) : NULL;
    if (n && !entries) goto fail;
    size_t en = 0;
    for (size_t i = 0; i < n; i++) {
        const rw_reflect *r = p->map[i].entry;
        uint32_t binding = (uint32_t)r->binding;
        int t = textures[i];
        /* ONE ENTRY PER BLOCK: every uniform of a module shares the module's
         * single merged block, so only its FIRST map entry declares the
         * binding. A second entry for the same binding is a WebGPU
         * validation error ("binding index N already used"). */
        if (!t && is_uniform(r->type)) {
            bool dup = false;
            for (size_t k = 0; k < en && !dup; k++)
                dup = entries[k].binding == binding && entries[k].buffer;
            if (dup) continue;
        }
        if (t) {
            entries[en++] = (WGPUBindGroupEntry){ .binding = binding,
                                                 .textureView = texs[t].view };
            /* A depth2d binding has NO sampler at BINDING+1: the bake
             * collapses its sampler pair away (describe_binding returns one
             * entry for it), so declaring one here is a bind group the
             * layout does not have - "binding index N not present in the
             * bind group layout". */
            if (r->type != RW_DEPTH2D)
                entries[en++] = (WGPUBindGroupEntry){ .binding = binding + 1,
                                                     .sampler = texs[t].samp };
        } else {
            entries[en++] = (WGPUBindGroupEntry){ .binding = binding,
                                                 .buffer = p->ring,
                                                 .size = r->block ? r->block
                                                     : uniform_block_size(r->type) };
        }
    }
    rw_group *q = malloc(sizeof *q + n * sizeof *textures);
    if (!q) goto fail;
    WGPUBindGroupDescriptor d = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
    d.layout = p->group;
    d.entryCount = en;
    d.entries = entries;
    group = wgpuDeviceCreateBindGroup(g_device, &d);
    if (!group) {
        free(q);
        goto fail;
    }
    q->group = group;
    q->generation = p->generation;
    if (n) memcpy(q->textures, textures, n * sizeof *textures);
    q->next = p->groups;
    p->groups = q;
    goto done;

fail:
    ame_set_errorf(AME_ERR_PLATFORM, "rhi_wgpu: bind group creation failed for program %d",
                   g_program);
done:
    free(entries);
    free(textures);
    return group;
}

static void write_uniform_ring(rw_program *p, uint32_t *offsets) {
    /* One record per draw/dispatch: every block gets a fresh slot, and the
     * block's uniforms go into that slot at their std140 offsets. The
     * uniform kinds are disjoint stack slots in the map, so the zeroed
     * block also supplies the std140 padding the bake left between them. */
    size_t slot = p->cursor * p->blocks;
    if (p->blocks > SIZE_MAX / sizeof(unsigned char) / p->block_slot) return;
    unsigned char *block = calloc(1, p->block_slot);
    if (!block) {
        ame_set_error(AME_ERR_PLATFORM, "rhi_wgpu: could not stage a uniform block");
        return;
    }
    /* block_binding[] is kept in ascending BINDING order by the link, which
     * is the order WebGPU consumes dynamic offsets in. */
    for (size_t k = 0; k < p->blocks; k++) {
        unsigned binding = p->block_binding[k];
        /* block k owns slot+k: consecutive slots, so the vertex block and
         * the fragment block of one record never alias each other. */
        uint32_t offset = (uint32_t)((slot + k) * p->block_slot);
        offsets[k] = offset;
        memset(block, 0, p->block_slot);
        for (size_t i = 0; i < p->map_n; i++) {
            const rw_binding *u = &p->map[i];
            const rw_reflect *r = u->entry;
            if (!is_uniform(r->type) || r->binding != (int)binding) continue;
            if (r->offset + u->len > p->block_slot) continue;
            memcpy(block + r->offset, u->data, u->len);
        }
        wgpuQueueWriteBuffer(g_queue, p->ring, offset, block, p->block_slot);
    }
    free(block);
    if (p->blocks) p->cursor++;
}

/* ---- draws ---------------------------------------------------------- */
static bool live_buffer(int buf) {
    return buf > 0 && buf <= bufs_n && bufs[buf].used && bufs[buf].buf;
}

static void draw(size_t count, size_t first, bool indexed) {
    if (!pass.active) {
        ame_set_error(AME_ERR_NOT_INITIALIZED, "rhi_wgpu: draw needs an active pass");
        return;
    }
    if (pass.target && !rhi_target_complete(pass.target)) {
        ame_set_errorf(AME_ERR_NOT_FOUND, "rhi_wgpu: incomplete offscreen target %d",
                       pass.target);
        return;
    }
    rw_program *p = get_program(g_program);
    if (!p || !p->layout || p->fs <= 0) {
        ame_set_error(AME_ERR_NOT_INITIALIZED,
                      "rhi_wgpu: draw needs a linked raster program");
        return;
    }
    if (shaders[p->vs].diag || shaders[p->fs].diag) {
        ame_set_errorf(AME_ERR_PLATFORM,
                       "rhi_wgpu: draw refused after shader validation for program %d",
                       g_program);
        return;
    }
    if (count > UINT32_MAX || first > UINT32_MAX) {
        ame_set_error(AME_ERR_UNSUPPORTED, "rhi_wgpu: draw range exceeds uint32_t");
        return;
    }

    const rw_layout *l = get_layout(g_layout);
    /* Every captured buffer must be live: a missing capture is a named
     * refusal, never a draw reading buffer 0 like GL's disabled attrib */
    if (l && l->n) {
        for (size_t i = 0; i < l->n; i++) {
            int vbuf = l->attribs[i].buf;
            if (!live_buffer(vbuf) ||
                (bufs[vbuf].usage & (RHI_USAGE_INDEX | RHI_USAGE_STORAGE))) {
                ame_set_error(AME_ERR_NOT_FOUND,
                              "rhi_wgpu: layout has an uncaptured vertex attrib");
                return;
            }
        }
    }

    int ibuf = l ? l->index_buf : 0;
    WGPUIndexFormat index_format = WGPUIndexFormat_Undefined;
    if (indexed) {
        if (g_index_type == RHI_TYPE_U16) index_format = WGPUIndexFormat_Uint16;
        else if (g_index_type == RHI_TYPE_U32) index_format = WGPUIndexFormat_Uint32;
        else {
            ame_set_errorf(AME_ERR_UNSUPPORTED,
                           "rhi_wgpu: index type %d is unsupported (need U16 or U32)",
                           g_index_type);
            return;
        }
        if (!live_buffer(ibuf) || !(bufs[ibuf].usage & RHI_USAGE_INDEX)) {
            ame_set_error(AME_ERR_NOT_FOUND, "rhi_wgpu: layout has no captured index buffer");
            return;
        }
        size_t limit = bufs[ibuf].bytes / (g_index_type == RHI_TYPE_U16 ? 2u : 4u);
        if (first > limit || count > limit - first) {
            ame_set_error(AME_ERR_UNSUPPORTED, "rhi_wgpu: indexed draw exceeds its buffer");
            return;
        }
    }

    /* The key below records the DEPTH attachment, so the backbuffer's must
     * exist before the pipeline is chosen - a pipeline built without it
     * cannot be used in a pass that has it. */
    if (!pass.target && !configure_surface()) return;
    /* WebGPU has no FrontAndBack cull mode; triangle draws emit nothing. */
    if (st.cull_on && st.face == 0x0408) return;
    WGPURenderPipeline pipeline = draw_pipeline(p, l);
    if (!pipeline) return;
    WGPUBindGroup group = draw_group(p);
    if (!group) return;
    uint32_t *offsets = p->blocks ? calloc(p->blocks, sizeof *offsets) : NULL;
    if (p->blocks && !offsets) {
        ame_set_error(AME_ERR_PLATFORM, "rhi_wgpu: could not allocate uniform offsets");
        return;
    }
    if (open_pass()) {
        /* Viewport y origin: glViewport counts from the framebuffer BOTTOM,
         * SetViewport from the TOP. Convert at this outermost boundary
         * against the CURRENT pass target's height; st.vp stays
         * GL-convention because rhi.h's state queries are GL-shaped. */
        int th = pass.target ? tgts[pass.target].h : surf.h;
        int tw = pass.target ? tgts[pass.target].w : surf.w;
        /* VALIDATE + CLAMP (the 8c928c0 audit): WebGPU validates the
         * viewport rect against the attachment where GL clamps, and a
         * GL-shaped st.vp can be degenerate or out of bounds - an
         * unclamped rect here was a device-side validation error for
         * the whole pass. Clamp like the GL drivers do; a rect that
         * clamps to nothing draws nothing, which is also what GL does
         * with a zero-sized viewport. */
        float vx = st.vp[0], vy = (float)th - st.vp[1] - st.vp[3];
        float vw = st.vp[2], vh = st.vp[3];
        if (vx < 0) { vw += vx; vx = 0; }
        if (vy < 0) { vh += vy; vy = 0; }
        if (vx + vw > (float)tw) vw = (float)tw - vx;
        if (vy + vh > (float)th) vh = (float)th - vy;
        if (vw > 0 && vh > 0) {
            wgpuRenderPassEncoderSetViewport(g_pass, vx, vy, vw, vh, 0, 1);
            wgpuRenderPassEncoderSetPipeline(g_pass, pipeline);
            write_uniform_ring(p, offsets);
            wgpuRenderPassEncoderSetBindGroup(g_pass, 0, group, p->blocks, offsets);
            /* Slots follow the pipeline's first-use order over the captures:
             * the slot index of a buffer is the number of DISTINCT buffers
             * first captured before it; a buffer seen earlier is already bound. */
            for (size_t i = 0; l && i < l->n; i++) {
                int vbuf = l->attribs[i].buf;
                size_t slot = 0;
                bool dup = false;
                for (size_t k = 0; k < i; k++) {
                    if (l->attribs[k].buf == vbuf) { dup = true; break; }
                    bool first = true;
                    for (size_t m = 0; m < k; m++)
                        if (l->attribs[m].buf == l->attribs[k].buf) {
                            first = false;
                            break;
                        }
                    if (first) slot++;
                }
                if (dup) continue;
                wgpuRenderPassEncoderSetVertexBuffer(g_pass, (uint32_t)slot,
                                                     bufs[vbuf].buf, 0,
                                                     bufs[vbuf].bytes);
            }
            if (indexed) {
                wgpuRenderPassEncoderSetIndexBuffer(g_pass, bufs[ibuf].buf, index_format,
                                                    0, bufs[ibuf].bytes);
                wgpuRenderPassEncoderDrawIndexed(g_pass, (uint32_t)count, 1,
                                                  (uint32_t)first, 0, 0);
            } else {
                wgpuRenderPassEncoderDraw(g_pass, (uint32_t)count, 1, (uint32_t)first, 0);
            }
        if (!pass.target && pass.colors && count) surf.drew = true;
        }
    }
    free(offsets);
}

void rhi_draw_indexed(size_t count, size_t first_index) {
    draw(count, first_index, true);
}
void rhi_draw(size_t count, size_t first) { draw(count, first, false); }
void rhi_draw_fullscreen(void) { rhi_draw(3, 0); }

/* ---- offscreen colour blit ------------------------------------------ */
static const char blit_wgsl[] = TRI_VS_WGSL
    "@group(0) @binding(0) var src: texture_2d<f32>;\n"
    "@group(0) @binding(1) var nearest: sampler;\n"
    "@group(0) @binding(2) var<uniform> rect: vec4f;\n"
    "@fragment fn fs(v: V) -> @location(0) vec4f {\n"
    "  let uv = rect.xy + rect.zw * v.uv;\n"
    "  if (any(uv < vec2f(0.0)) || any(uv >= vec2f(1.0))) { discard; }\n"
    "  return textureSampleLevel(src, nearest, uv, 0.0);\n"
    "}\n";

static bool blit_ready(void) {
    if (blit_cache.module) return true;
    WGPUShaderSourceWGSL wgsl = WGPU_SHADER_SOURCE_WGSL_INIT;
    wgsl.code = (WGPUStringView){ blit_wgsl, sizeof blit_wgsl - 1 };
    WGPUShaderModuleDescriptor sd = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
    sd.nextInChain = &wgsl.chain;
    WGPUShaderModule module = wgpuDeviceCreateShaderModule(g_device, &sd);
    if (!module) return false;
    WGPUBindGroupLayoutEntry bindings[3] = {
        WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT, WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT,
        WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT,
    };
    for (uint32_t i = 0; i < 3; i++) {
        bindings[i].binding = i;
        bindings[i].visibility = WGPUShaderStage_Fragment;
    }
    bindings[0].texture.sampleType = WGPUTextureSampleType_Float;
    bindings[0].texture.viewDimension = WGPUTextureViewDimension_2D;
    bindings[1].sampler.type = WGPUSamplerBindingType_NonFiltering;
    bindings[2].buffer.type = WGPUBufferBindingType_Uniform;
    bindings[2].buffer.minBindingSize = 16;
    WGPUBindGroupLayoutDescriptor gd = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
    gd.entryCount = 3;
    gd.entries = bindings;
    WGPUBindGroupLayout group_layout = wgpuDeviceCreateBindGroupLayout(g_device, &gd);
    WGPUPipelineLayoutDescriptor ld = WGPU_PIPELINE_LAYOUT_DESCRIPTOR_INIT;
    ld.bindGroupLayoutCount = 1;
    ld.bindGroupLayouts = &group_layout;
    WGPUPipelineLayout layout = group_layout
        ? wgpuDeviceCreatePipelineLayout(g_device, &ld) : NULL;
    WGPUSamplerDescriptor ss = WGPU_SAMPLER_DESCRIPTOR_INIT;
    ss.magFilter = ss.minFilter = WGPUFilterMode_Nearest;
    ss.mipmapFilter = WGPUMipmapFilterMode_Nearest;
    ss.addressModeU = ss.addressModeV = ss.addressModeW =
        WGPUAddressMode_ClampToEdge;
    ss.maxAnisotropy = 1;
    WGPUSampler sampler = layout ? wgpuDeviceCreateSampler(g_device, &ss) : NULL;
    if (!sampler) {
        if (layout) wgpuPipelineLayoutRelease(layout);
        if (group_layout) wgpuBindGroupLayoutRelease(group_layout);
        wgpuShaderModuleRelease(module);
        return false;
    }
    blit_cache.module = module;
    blit_cache.group_layout = group_layout;
    blit_cache.layout = layout;
    blit_cache.sampler = sampler;
    return true;
}

static WGPURenderPipeline blit_pipeline(WGPUTextureFormat format) {
    rw_helper_pipeline *v = helper_variant(&blit_cache, format, 0);
    if (!v) return NULL;
    if (v->pipeline) return v->pipeline;
    WGPUColorTargetState c = WGPU_COLOR_TARGET_STATE_INIT;
    c.format = format;
    c.writeMask = WGPUColorWriteMask_All;
    WGPUFragmentState f = WGPU_FRAGMENT_STATE_INIT;
    f.module = blit_cache.module;
    f.entryPoint = (WGPUStringView){ "fs", 2 };
    f.targetCount = 1;
    f.targets = &c;
    WGPURenderPipelineDescriptor pd = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
    pd.layout = blit_cache.layout;
    pd.vertex.module = blit_cache.module;
    pd.vertex.entryPoint = (WGPUStringView){ "vs", 2 };
    pd.primitive.topology = WGPUPrimitiveTopology_TriangleList;
    pd.primitive.frontFace = WGPUFrontFace_CCW;
    pd.primitive.cullMode = WGPUCullMode_None;
    pd.multisample.count = 1;
    pd.multisample.mask = ~0u;
    pd.fragment = &f;
    v->pipeline = wgpuDeviceCreateRenderPipeline(g_device, &pd);
    return v->pipeline;
}

static bool record_blit(WGPUTextureView src, WGPUTextureView dst,
                        WGPUTextureFormat format, const float vp[4],
                        const float uv[4], bool preserve) {
    bool ok = false;
    if (!blit_ready()) goto done;
    WGPURenderPipeline pipeline = blit_pipeline(format);
    if (!pipeline) goto done;
    rw_helper_slot *slot = helper_slot(&blit_cache);
    if (!slot) goto done;
    if (!slot->uniform) {
        WGPUBufferDescriptor bd = WGPU_BUFFER_DESCRIPTOR_INIT;
        bd.usage = WGPUBufferUsage_Uniform | WGPUBufferUsage_CopyDst;
        bd.size = 16;
        slot->uniform = wgpuDeviceCreateBuffer(g_device, &bd);
        if (!slot->uniform) goto done;
    }
    /* A slot's bind group samples one source view; a different source (or
     * a slot's first use) must replace it, never keep the old texture. */
    if (!slot->group || slot->view != src) {
        if (slot->group) wgpuBindGroupRelease(slot->group);
        slot->group = NULL;
        slot->view = src;
        WGPUBindGroupEntry entries[] = {
            { .binding = 0, .textureView = src },
            { .binding = 1, .sampler = blit_cache.sampler },
            { .binding = 2, .buffer = slot->uniform, .size = 16 },
        };
        WGPUBindGroupDescriptor g = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
        g.layout = blit_cache.group_layout;
        g.entryCount = 3;
        g.entries = entries;
        slot->group = wgpuDeviceCreateBindGroup(g_device, &g);
        if (!slot->group) goto done;
    }
    if (!ensure_encoder()) goto done;
    wgpuQueueWriteBuffer(g_queue, slot->uniform, 0, uv, 16);

    WGPURenderPassColorAttachment a = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
    a.view = dst;
    a.loadOp = preserve ? WGPULoadOp_Load : WGPULoadOp_Clear;
    a.storeOp = WGPUStoreOp_Store;
    WGPURenderPassDescriptor d = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
    d.colorAttachmentCount = 1;
    d.colorAttachments = &a;
    close_compute();
    WGPURenderPassEncoder e = wgpuCommandEncoderBeginRenderPass(g_encoder, &d);
    if (!e) goto done;
    wgpuRenderPassEncoderSetViewport(e, vp[0], vp[1], vp[2], vp[3], 0, 1);
    wgpuRenderPassEncoderSetPipeline(e, pipeline);
    wgpuRenderPassEncoderSetBindGroup(e, 0, slot->group, 0, NULL);
    wgpuRenderPassEncoderDraw(e, 3, 1, 0, 0);
    wgpuRenderPassEncoderEnd(e);
    wgpuRenderPassEncoderRelease(e);
    ok = true;

done:
    if (!ok)
        ame_set_error(AME_ERR_PLATFORM, "rhi_wgpu: blit setup failed");
    return ok;
}

static bool blit_axis(int s, int sw, int extent, int d, int dw, int limit,
                      float *pos, float *size, float *base, float *scale) {
    if (!sw || !dw || extent <= 0 || limit <= 0) return false;
    int64_t end = (int64_t)d + dw;
    int64_t lo = d < end ? d : end, hi = d > end ? d : end;
    if (lo < 0) lo = 0;
    if (hi > limit) hi = limit;
    if (hi <= lo) return false;
    /* Clipping the destination viewport must not stretch the source rect.
     * Signed extents keep the same endpoint mapping as glBlitFramebuffer. */
    *pos = (float)lo;
    *size = (float)(hi - lo);
    *base = (float)((s + ((double)lo - d) * sw / dw) / extent);
    *scale = (float)(((double)(hi - lo) * sw / dw) / extent);
    return true;
}

void rhi_blit(int src, int dst, int sx, int sy, int sw, int sh,
              int dx, int dy, int dw, int dh) {
    rhi_end();
    if (!src) {
        ame_set_error(AME_ERR_UNSUPPORTED,
                      "rhi_wgpu: blit from the surface is unsupported");
        return;
    }
    if (!rhi_target_complete(src) || !tgts[src].color ||
        (dst && (!rhi_target_complete(dst) || !tgts[dst].color))) {
        ame_set_error(AME_ERR_UNSUPPORTED,
                      "rhi_wgpu: blit needs an offscreen colour source and colour destination");
        return;
    }
    /* glBlitFramebuffer's rects are GL convention (y from the bottom).
     * Flip 1 mirrors the destination viewport, flip 2 leaves the source
     * texture stored top-down, so the outermost conversion is
     *   vp_y' = dst_h - vp_y - vp_h,   uv_y' = 1 - uv_y
     * (base' = 1 - base - scale, scale' = scale). The composed map then
     * matches GL exactly: y-up rect in, y-up rect out, same src->dst. */
    float vp[4], uv[4];
    if (!dst && !configure_surface()) return;
    int dst_w = dst ? tgts[dst].w : surf.w;
    int dst_h = dst ? tgts[dst].h : surf.h;
    if (!blit_axis(sx, sw, tgts[src].w, dx, dw, dst_w,
                   &vp[0], &vp[2], &uv[0], &uv[2]) ||
        !blit_axis(sy, sh, tgts[src].h, dy, dh, dst_h,
                   &vp[1], &vp[3], &uv[1], &uv[3])) {
        /* a degenerate or fully clipped rect: glBlitFramebuffer raises
         * INVALID_OPERATION for zero extents - say so rather than
         * silently preserving the dst */
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "rhi_wgpu: blit rect is degenerate or fully clipped");
        return;
    }
    vp[1] = (float)dst_h - vp[1] - vp[3];
    uv[1] = 1.0f - uv[1] - uv[3];

    WGPUTextureView view = tgts[src].color;
    WGPUTextureView scratch = NULL;
    if (dst && tgts[src].color_tex == tgts[dst].color_tex) {
        /* Even disjoint rects on one texture cannot sample an attachment
         * in its own pass. Snapshot the source in a separate pass. */
        WGPUTextureDescriptor d = WGPU_TEXTURE_DESCRIPTOR_INIT;
        d.size.width = (uint32_t)tgts[src].w;
        d.size.height = (uint32_t)tgts[src].h;
        d.format = tgts[src].format;
        d.usage = WGPUTextureUsage_RenderAttachment | WGPUTextureUsage_TextureBinding;
        WGPUTexture tex = wgpuDeviceCreateTexture(g_device, &d);
        if (tex) {
            scratch = wgpuTextureCreateView(tex, NULL);
            wgpuTextureRelease(tex);
        }
        if (!scratch) {
            ame_set_error(AME_ERR_PLATFORM, "rhi_wgpu: self-blit snapshot allocation failed");
            return;
        }
        float full[] = { 0, 0, (float)tgts[src].w, (float)tgts[src].h };
        float identity[] = { 0, 0, 1, 1 };
        if (!record_blit(view, scratch, tgts[src].format, full, identity, false)) {
            helper_forget_view(&blit_cache, scratch);
            wgpuTextureViewRelease(scratch);
            return;
        }
        view = scratch;
    }
    WGPUTextureView destination = dst ? tgts[dst].color : surface_view();
    WGPUTextureFormat format = dst ? tgts[dst].format : g_surface_format;
    if (destination && record_blit(view, destination, format, vp, uv, true) && !dst)
        surf.drew = true;
    if (scratch) {
        helper_forget_view(&blit_cache, scratch);
        wgpuTextureViewRelease(scratch);
    }
}

static void raster_shutdown(void) {
    close_pass();
    close_compute();
    if (g_encoder) wgpuCommandEncoderRelease(g_encoder);
    g_encoder = NULL;
    pass.active = pass.pending = false;
    pass.target = pass.clear = 0;
    helper_cache_release(&clear_cache);
    helper_cache_release(&blit_cache);
    for (int i = 1; i <= layouts_n; i++)
        if (layouts[i].used) free(layouts[i].attribs);
    free(layouts); layouts = NULL; layouts_n = layouts_cap = 0;
    g_layout = g_array_binding = 0;
    g_index_type = RHI_TYPE_U32;
}

/* ---- compute ------------------------------------------------------- */
static const char *texture_format_name(WGPUTextureFormat format) {
    for (size_t i = 0; i < sizeof image_formats / sizeof *image_formats; i++)
        if (image_formats[i].format == format) return image_formats[i].name;
    if (format == WGPUTextureFormat_RGBA8UnormSrgb) return "rgba8unorm-srgb";
    if (format == WGPUTextureFormat_Depth32Float) return "depth32float";
    return "an unmapped format";
}

static bool compute_slot(int slot, const char *what) {
    if (slot >= 0 && slot < RW_COMPUTE_SLOTS) return true;
    ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                   "rhi_wgpu: %s slot %d is outside 0..%d", what, slot,
                   RW_COMPUTE_SLOTS - 1);
    return false;
}

/* glBindBufferBase(GL_SHADER_STORAGE_BUFFER, slot, ...): the slot is the
 * kernel's binding number. The buffer is checked at dispatch, which is
 * where GL would read it too. */
void rhi_bind_storage(int slot, int buf) {
    if (compute_slot(slot, "storage")) compute_slots[slot].buf = buf;
}

void rhi_bind_image(int slot, int tex, bool write, unsigned format) {
    if (!compute_slot(slot, "image")) return;
    /* The layout declares every image WriteOnly (the bake emits image2d
     * only for writeonly image2D): a read binding is a kernel this
     * backend cannot express. Unbinding (tex 0) is always allowed. */
    if (tex && !write) {
        /* the slot is CLEARED, not left on its previous texture: a later
         * dispatch must refuse "no texture bound", never write the stale
         * one the core believes it replaced */
        compute_slots[slot].tex = 0;
        ame_set_errorf(AME_ERR_UNSUPPORTED,
                       "rhi_wgpu: image slot %d: storage textures are write-only "
                       "on this backend", slot);
        return;
    }
    compute_slots[slot].tex = tex;
    compute_slots[slot].format = format;
}

static void on_compute_scope(WGPUPopErrorScopeStatus status, WGPUErrorType type,
                             WGPUStringView msg, void *u1, void *u2) {
    (void)u2;
    rw_compute *q = u1;
    q->pending = false;
    if (!q->owned) {
        free(q);
        return;
    }
    if (status != WGPUPopErrorScopeStatus_Success || type != WGPUErrorType_NoError) {
        q->failed = true;
        set_error_code(0x0502 /* GL_INVALID_OPERATION */);
        ame_set_errorf(AME_ERR_PLATFORM, "rhi_wgpu: compute pipeline validation failed: %.*s",
                       msg.data ? (int)(msg.length > 1024 ? 1024 : msg.length) : 0,
                       msg.data ? msg.data : "");
    }
}

/* Lazy, one per program, under the raster pipelines' latch: the first
 * dispatch with a bad pipeline loses its frame (the verdict is at best
 * one event-loop turn away), every later dispatch refuses with it. */
static WGPUComputePipeline compute_pipeline(rw_program *p) {
    rw_compute *q = p->compute;
    if (q) {
        if (!q->failed) return q->pipeline;
        ame_set_errorf(AME_ERR_PLATFORM,
                       "rhi_wgpu: compute pipeline failed for program %d", g_program);
        return NULL;
    }
    q = calloc(1, sizeof *q);
    if (!q) {
        ame_set_error(AME_ERR_PLATFORM,
                      "rhi_wgpu: could not allocate a compute pipeline entry");
        return NULL;
    }
    q->owned = q->pending = true;
    p->compute = q;
    WGPUComputePipelineDescriptor d = WGPU_COMPUTE_PIPELINE_DESCRIPTOR_INIT;
    d.layout = p->layout;
    d.compute.module = shaders[p->vs].module;
    d.compute.entryPoint = baked_entry;
    wgpuDevicePushErrorScope(g_device, WGPUErrorFilter_Validation);
    q->pipeline = wgpuDeviceCreateComputePipeline(g_device, &d);
    if (!q->pipeline) q->failed = true;
    WGPUPopErrorScopeCallbackInfo cb = WGPU_POP_ERROR_SCOPE_CALLBACK_INFO_INIT;
    cb.mode = WGPUCallbackMode_AllowSpontaneous;
    cb.callback = on_compute_scope;
    cb.userdata1 = q;
    (void)wgpuDevicePopErrorScope(g_device, cb);
    if (!q->failed) return q->pipeline;
    ame_set_errorf(AME_ERR_PLATFORM,
                   "rhi_wgpu: wgpuDeviceCreateComputePipeline failed for program %d",
                   g_program);
    return NULL;
}

/* NOT CACHED, unlike the raster groups: the slot table is global and
 * rebinds per dispatch, and a cached group would outlive a destroyed
 * buffer whose handle is then reused - the hit would bind freed memory.
 * One group per dispatch, released once recorded (the pass retains it). */
static WGPUBindGroup compute_group(rw_program *p) {
    size_t n = p->map_n;
    WGPUBindGroupEntry *entries = n ? calloc(n, sizeof *entries) : NULL;
    WGPUBindGroup group = NULL;
    if (n && !entries) {
        ame_set_error(AME_ERR_PLATFORM, "rhi_wgpu: could not allocate compute bindings");
        return NULL;
    }
    for (size_t i = 0; i < n; i++) {
        const rw_reflect *r = p->map[i].entry;
        uint32_t binding = (uint32_t)r->binding;
        if (r->type == RW_STORAGE) {
            int b = compute_slots[binding].buf;
            if (!live_buffer(b) || !(bufs[b].usage & RHI_USAGE_STORAGE)) {
                ame_set_errorf(AME_ERR_NOT_FOUND,
                               "rhi_wgpu: storage binding %s (slot %u) has no storage "
                               "buffer bound", r->name, binding);
                goto done;
            }
            entries[i] = (WGPUBindGroupEntry){ .binding = binding,
                                               .buffer = bufs[b].buf,
                                               .size = WGPU_WHOLE_SIZE };
        } else if (r->type == RW_IMAGE2D) {
            int t = compute_slots[binding].tex;
            if (t <= 0 || t > texs_n || !texs[t].used || !texs[t].view) {
                ame_set_errorf(AME_ERR_NOT_FOUND,
                               "rhi_wgpu: image binding %s (slot %u) has no texture bound",
                               r->name, binding);
                goto done;
            }
            /* The core passes GL's sized format; GL rejects a bind whose
             * format disagrees with the kernel's, so this backend does too. */
            WGPUTextureFormat bound = WGPUTextureFormat_Undefined;
            for (size_t k = 0; k < sizeof image_formats / sizeof *image_formats; k++)
                if (image_formats[k].gl == compute_slots[binding].format)
                    bound = image_formats[k].format;
            if (bound != r->format) {
                ame_set_errorf(AME_ERR_UNSUPPORTED,
                               "rhi_wgpu: image binding %s declares %s but was bound "
                               "with GL format 0x%04x", r->name,
                               texture_format_name(r->format), compute_slots[binding].format);
                goto done;
            }
            WGPUTextureFormat real = tex_format(texs[t].format);
            if (!(wgpuTextureGetUsage(texs[t].tex) & WGPUTextureUsage_StorageBinding)) {
                ame_set_errorf(AME_ERR_UNSUPPORTED,
                               "rhi_wgpu: texture %d (%s) has no storage-binding "
                               "usage for image binding %s declared %s", t,
                               texture_format_name(real), r->name,
                               texture_format_name(r->format));
                goto done;
            }
            if (real != r->format) {
                ame_set_errorf(AME_ERR_UNSUPPORTED,
                               "rhi_wgpu: texture %d is %s and cannot back image binding "
                               "%s declared %s", t, texture_format_name(real), r->name,
                               texture_format_name(r->format));
                goto done;
            }
            entries[i] = (WGPUBindGroupEntry){ .binding = binding,
                                               .textureView = texs[t].view };
        } else {
            entries[i] = (WGPUBindGroupEntry){ .binding = binding,
                                               .buffer = p->ring,
                                               .size = r->block ? r->block
                                                     : uniform_block_size(r->type) };
        }
    }
    WGPUBindGroupDescriptor d = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
    d.layout = p->group;
    d.entryCount = n;
    d.entries = entries;
    group = wgpuDeviceCreateBindGroup(g_device, &d);
    if (!group)
        ame_set_errorf(AME_ERR_PLATFORM,
                       "rhi_wgpu: compute bind group creation failed for program %d",
                       g_program);
done:
    free(entries);
    return group;
}

void rhi_dispatch(unsigned gx, unsigned gy, unsigned gz) {
    rw_program *p = get_program(g_program);
    if (!g_device || !p || !p->layout) {
        ame_set_error(AME_ERR_NOT_INITIALIZED,
                      "rhi_wgpu: dispatch needs a ready device and a linked "
                      "current program");
        return;
    }
    if (p->fs) {
        ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                       "rhi_wgpu: dispatch refused: program %d is a raster program",
                       g_program);
        return;
    }
    if (shaders[p->vs].diag) {
        ame_set_errorf(AME_ERR_PLATFORM,
                       "rhi_wgpu: dispatch refused after shader validation for program %d",
                       g_program);
        return;
    }
    WGPUComputePipeline pipeline = compute_pipeline(p);
    if (!pipeline || !ensure_ring(p)) return;
    WGPUBindGroup group = compute_group(p);
    if (!group) return;
    uint32_t *offsets = p->blocks ? calloc(p->blocks, sizeof *offsets) : NULL;
    if (p->blocks && !offsets) {
        ame_set_error(AME_ERR_PLATFORM, "rhi_wgpu: could not allocate uniform offsets");
        wgpuBindGroupRelease(group);
        return;
    }
    /* A pending clear must reach its attachment before the render pass
     * closes; the next draw reopens it with Load. */
    if (pass.clear) (void)open_pass();
    close_pass();
    if (!g_compute_pass && ensure_encoder()) {
        g_compute_pass = wgpuCommandEncoderBeginComputePass(g_encoder, NULL);
        if (!g_compute_pass)
            ame_set_error(AME_ERR_PLATFORM, "rhi_wgpu: compute pass creation failed");
    }
    if (g_compute_pass) {
        write_uniform_ring(p, offsets);
        wgpuComputePassEncoderSetPipeline(g_compute_pass, pipeline);
        wgpuComputePassEncoderSetBindGroup(g_compute_pass, 0, group, p->blocks,
                                           offsets);
        wgpuComputePassEncoderDispatchWorkgroups(g_compute_pass, gx, gy, gz);
    }
    wgpuBindGroupRelease(group);
    free(offsets);
}

/* WebGPU already orders dispatches and their storage writes within one
 * compute pass, so no barrier is recorded. What the core's barrier-after-
 * dispatch idiom needs is the PASS BOUNDARY: its next consumer (a draw, a
 * blit, a buffer copy) is recorded outside the compute pass, and closing
 * the pass here ends the kernel's usage scope at the call the core makes. */
void rhi_barrier(void) { close_compute(); }

/* ---- readback and state queries -------------------------------------- */
/* THE ASYNC READBACK (rhi.h's two-phase contract). WebGPU maps with
 * mapAsync, which needs the host's event loop - a synchronous read
 * cannot exist in wasm, and a spin inside the call can never resolve it
 * (the earlier refusal existed for exactly that reason). The contract:
 * the FIRST call encodes the copy and answers false with
 * AME_ERR_ASYNC_PENDING; the caller polls THE SAME CALL with the SAME
 * buffer until it answers true. Rows land BOTTOM-UP like glReadPixels
 * (WebGPU copies top-down rows - the flip pairs with the upload's: one
 * flip per boundary, never two). The staging buffer carries a 256-byte
 * aligned pitch because copyTextureToBuffer requires it; the copy-out
 * walks rows at the REAL width. */
typedef struct {
    WGPUBuffer buf;
    size_t pitch;   /* 256-aligned bytes per row */
    int w, h;
    bool bgra;      /* source is BGRA: swap R/B at the copy-out */
    bool inflight;  /* the copy is encoded in the frame's encoder */
    bool map_issued;/* mapAsync started - only AFTER that encoder was
                     * submitted (see the poll path: a map requested
                     * before the submit is not bound to it and may
                     * resolve first - the copy-out then reads zeros) */
    bool ready;     /* the map landed */
    bool failed;    /* the map was refused */
} rw_capture;
static rw_capture g_capture;
/* STALE-CAPTURE GUARD (the 8c928c0 audit): a map's callback outlives
 * rhi_shutdown/rhi_init and would otherwise write its verdict into a
 * LATER capture's state. Every reset moves the generation; the map
 * carries it as userdata and a callback that does not match is a
 * no-op. */
static unsigned g_capture_gen;

static void on_capture_map(WGPUMapAsyncStatus status,
                         WGPUStringView msg, void *u1, void *u2) {
    (void)u2;
    if ((unsigned)(uintptr_t)u1 != g_capture_gen)
        return; /* a stale capture's map (shutdown/reinit raced it) */
    if (status != WGPUMapAsyncStatus_Success) {
        g_capture.failed = true;
        ame_set_errorf(AME_ERR_PLATFORM,
                       "rhi_wgpu: readback map refused: %.*s",
                       (int)msg.length, msg.data ? msg.data : "");
        return;
    }
    g_capture.ready = true;
}

static void capture_reset(void) {
    g_capture_gen++;
    if (g_capture.buf) {
        /* unmap only what mapped (or is mapping): on a never-mapped
         * buffer the call is a no-op the API does not need, and on a
         * PENDING map it cancels - the cancellation callback is exactly
         * the stale-write case the generation eats */
        if (g_capture.map_issued)
            wgpuBufferUnmap(g_capture.buf);
        wgpuBufferRelease(g_capture.buf);
    }
    g_capture = (rw_capture){0};
}

bool rhi_read_pixels(int target, int x, int y, int w, int h, void *out) {
    if (!out || w <= 0 || h <= 0) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "rhi_wgpu: readback needs a buffer and positive size");
        return false;
    }
    if (g_capture.inflight) {
        if (g_capture.failed) {
            capture_reset();
            return false; /* the refused-map error is already set */
        }
        if (!g_capture.map_issued) {
            /* THIS CALL IS ON A LATER FRAME: the encoder carrying the
             * copy was submitted at the previous frame's end. Only now
             * does mapAsync bind to the copy - a map requested before
             * the submit only waits for what was ALREADY enqueued and
             * may resolve first, leaving the copy-out reading zeros
             * (measured on a real device; the W3b mock painted the
             * staging buffer at ENCODE time and hid the race). */
            WGPUBufferMapCallbackInfo cb = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
            cb.mode = WGPUCallbackMode_AllowSpontaneous;
            cb.callback = on_capture_map;
            cb.userdata1 = (void *)(uintptr_t)g_capture_gen;
            (void)wgpuBufferMapAsync(g_capture.buf, WGPUMapMode_Read, 0,
                                     (size_t)g_capture.pitch * (size_t)g_capture.h,
                                     cb);
            g_capture.map_issued = true;
        }
        if (!g_capture.ready) {
            /* not landed yet: the honest answer is the STATUS, not a
             * failure and not a lucky guess (rhi.h's contract) */
            ame_set_error(AME_ERR_ASYNC_PENDING,
                          "rhi_wgpu: readback map has not landed yet");
            return false;
        }
        /* landed: copy out rows AS STORED, real width per row. The map
         * is WGPUMapMode_Read, so this MUST be the const range: the
         * writable variant refuses a read-only mapping.
         *
         * ROWS GO THROUGH STRAIGHT (rhi.h: rows BOTTOM-UP like
         * glReadPixels). The texture rows are GL-convention already -
         * the viewport flip (W3b.2b.6's one flip point) puts the image
         * bottom at row 0, exactly like a GL render target - so texture
         * row 0 IS the readback's row 0. Reversing here double-flipped
         * every capture (measured: W3c.2c's parity gate found the wgpu
         * frame vertically mirrored against GL's; flip+encode matched
         * 480000/480000 pixels). */
        const unsigned char *src = (const unsigned char *)
            wgpuBufferGetConstMappedRange(g_capture.buf, 0,
                                          (size_t)g_capture.pitch * (size_t)g_capture.h);
        if (!src) {
            ame_set_error(AME_ERR_PLATFORM,
                          "rhi_wgpu: mapped range unavailable");
            capture_reset();
            return false;
        }
        unsigned char *dst = out;
        for (int r = 0; r < g_capture.h; r++) {
            const unsigned char *row = src + g_capture.pitch * (size_t)r;
            memcpy(dst + (size_t)r * (size_t)g_capture.w * 4, row,
                   (size_t)g_capture.w * 4);
        }
        /* rhi.h's contract is RGBA rows (glReadPixels); a BGRA surface
         * stores the channels the other way round. The swap happens HERE
         * - the copy-out is the readback's one channel flip point, paired
         * with the row order above (W3c.2c's parity gate reads the surface
         * on both backends and compares). */
        if (g_capture.bgra) {
            unsigned char *p = (unsigned char *)out;
            size_t n = (size_t)g_capture.w * (size_t)g_capture.h;
            for (size_t i = 0; i < n; i++) {
                unsigned char t = p[i * 4];
                p[i * 4] = p[i * 4 + 2];
                p[i * 4 + 2] = t;
            }
        }
        capture_reset();
        return true;
    }
    /* TARGET 0 IS THE SURFACE (rhi.h): the frame's acquired canvas
     * texture, read inside its own frame before the present consumes it
     * - exactly the shot flow's request shape (W3c.2c found this path
     * refusing: the offscreen probe never asked for target 0). */
    WGPUTexture src_handle;
    WGPUTextureFormat src_fmt;
    int src_w, src_h;
    if (target == 0) {
        if (!surf.tex) {
            ame_set_error(AME_ERR_INVALID_ARGUMENT,
                          "rhi_wgpu: no surface texture in flight to read");
            return false;
        }
        src_handle = surf.tex;
        src_fmt = g_surface_format;
        src_w = surf.w;
        src_h = surf.h;
    } else {
        /* BOUNDS AND LIVENESS FIRST (the 8c928c0 audit): the handle is
         * 1..tgts_n and USED - an unchecked index reads tgts[0] or a
         * NULL table (the capture after rp_end_frame produced exactly
         * that handle) */
        if (!tgts || target < 0 || target > tgts_n ||
            !tgts[target].used || !tgts[target].color_tex) {
            ame_set_error(AME_ERR_INVALID_ARGUMENT,
                          "rhi_wgpu: readback target has no colour attachment");
            return false;
        }
        src_handle = texs[tgts[target].color_tex].tex;
        src_fmt = tgts[target].format;
        src_w = tgts[target].w;
        src_h = tgts[target].h;
    }
    if (x < 0 || y < 0 || w > src_w || h > src_h ||
        x > src_w - w || y > src_h - h) {
        ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                       "rhi_wgpu: readback rect %d,%d %dx%d is outside the "
                       "%dx%d source", x, y, w, h, src_w, src_h);
        return false;
    }
    if (src_fmt != WGPUTextureFormat_RGBA8Unorm &&
        src_fmt != WGPUTextureFormat_RGBA8UnormSrgb &&
        src_fmt != WGPUTextureFormat_BGRA8Unorm &&
        src_fmt != WGPUTextureFormat_BGRA8UnormSrgb) {
        ame_set_error(AME_ERR_UNSUPPORTED,
                      "rhi_wgpu: readback needs an 8-bit RGBA/BGRA colour "
                      "attachment");
        return false;
    }
    /* the copy runs in the frame's encoder - ordered after the draws
     * that produced the pixels - and the map resolves once it executes */
    size_t pitch = ((size_t)w * 4 + 255u) & ~(size_t)255;
    WGPUBufferDescriptor d = WGPU_BUFFER_DESCRIPTOR_INIT;
    d.size = pitch * (size_t)h;
    d.usage = WGPUBufferUsage_CopyDst | WGPUBufferUsage_MapRead;
    g_capture.buf = wgpuDeviceCreateBuffer(g_device, &d);
    if (!g_capture.buf) {
        ame_set_error(AME_ERR_OUT_OF_MEMORY,
                      "rhi_wgpu: readback staging buffer allocation failed");
        return false;
    }
    g_capture.pitch = pitch;
    g_capture.w = w;
    g_capture.h = h;
    g_capture.bgra = (src_fmt == WGPUTextureFormat_BGRA8Unorm ||
                      src_fmt == WGPUTextureFormat_BGRA8UnormSrgb);
    WGPUTexelCopyBufferLayout l = WGPU_TEXEL_COPY_BUFFER_LAYOUT_INIT;
    l.bytesPerRow = (uint32_t)pitch;
    WGPUTexelCopyTextureInfo src_tex = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
    src_tex.texture = src_handle;
    /* ORIGIN STAYS GL-DIRECT, paired with the straight copy-out below:
     * buffer row r must be image row y+r (glReadPixels' rect), and the
     * copy hands back texture rows in order - so origin.y = y. The
     * UPLOAD's region origin is the flipped one (H - y - h) because its
     * staging flips rows too (two flips, one pair); flipping this
     * origin without flipping the copy-out would unpair the readback
     * and mirror every sub-rect against the full capture (the 8c928c0
     * audit proposed exactly that; the full-rect parity measurement
     * cannot distinguish y from H-y-h - both are 0 there - so the
     * pairing is what decides). */
    src_tex.origin = (WGPUOrigin3D){ (uint32_t)x, (uint32_t)y, 0 };
    WGPUExtent3D size = { (uint32_t)w, (uint32_t)h, 1 };
    if (!ensure_encoder()) {
        capture_reset();
        return false;
    }
    /* THE COPY IS NOT A PASS: an encoder holds at most ONE open pass,
     * so whatever the frame left open closes first (the audit's
     * ordering rule). The raster pass reopens on the next draw with
     * LoadOp_Load - open_pass consumes pass.clear at its end, so the
     * reopen cannot re-clear. */
    close_compute();
    close_pass();
    WGPUTexelCopyBufferInfo dst = WGPU_TEXEL_COPY_BUFFER_INFO_INIT;
    dst.layout = l;
    dst.buffer = g_capture.buf;
    wgpuCommandEncoderCopyTextureToBuffer(g_encoder, &src_tex, &dst, &size);
    /* NO mapAsync yet: this encoder is submitted at the frame's end, and
     * a map started now is not bound to that submit (the poll path
     * starts it on the next call - see map_issued) */
    g_capture.inflight = true;
    ame_set_error(AME_ERR_ASYNC_PENDING,
                  "rhi_wgpu: readback copy is in flight - poll again on a "
                  "later frame");
    return false;
}

int rhi_query_int(int what) {
    switch (what) {
    case RHI_Q_FRAMEBUFFER: return pass.target;
    case RHI_Q_ACTIVE_TEXTURE: return units.active;
    case RHI_Q_TEXTURE_BINDING:
        return (size_t)units.active < units.cap ? units.tex[units.active] : 0;
    case RHI_Q_DEPTH_WRITEMASK: return st.mask;
    case RHI_Q_DEPTH_FUNC: return st.func;
    case RHI_Q_MAX_TEXTURE: return g_caps.max_texture;
    /* the compute caps the core's probe reads (load_compute_gl): the
     * GL name of the query is just its vocabulary - WebGPU exposes the
     * same numbers as device limits, and answering 0 here made the
     * core conclude "no SSBOs, no compute" on a backend that has both
     * (review of e81b62d) */
    case RHI_Q_SSBO_MAX: return (int)g_limits.maxStorageBuffersPerShaderStage;
    case RHI_Q_WORKGROUP_MAX:
        return (int)g_limits.maxComputeInvocationsPerWorkgroup;
    case RHI_Q_WORKGROUP_COUNT_X:
    case RHI_Q_WORKGROUP_COUNT_Y:
    case RHI_Q_WORKGROUP_COUNT_Z:
        return (int)g_limits.maxComputeWorkgroupsPerDimension;
    default: return 0;
    }
}
bool rhi_query_bool(int what) { return what == RHI_Q_DEPTH_WRITEMASK && st.mask; }
float rhi_query_float(int what) {
    return what == RHI_Q_DEPTH_CLEAR ? (float)g_clear_depth : 0.0f;
}
/* GL ERROR SEMANTICS (rhi.h: 0 = GL_NO_ERROR). WebGPU has no error
 * flag to poll - validation verdicts arrive asynchronously - so the
 * backend keeps the one sticky code the core's drain/verify idioms
 * read: set where GPU work is refused or a validation verdict lands,
 * returned ONCE, then cleared (the core's `while (rhi_error() != 0) {}`
 * drain keeps working). The numeric space is GL's: 0x0502
 * INVALID_OPERATION for refusals/verdicts, 0x0505 OUT_OF_MEMORY for
 * allocation failures. */
static unsigned g_sticky_error;

static void set_error_code(unsigned code) {
    if (!g_sticky_error) g_sticky_error = code;
}

unsigned rhi_error(void) {
    unsigned e = g_sticky_error;
    g_sticky_error = 0;
    return e;
}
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
