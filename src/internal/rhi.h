/* src/internal/rhi.h - the renderer's GPU backend interface (W3 of the
 * WebGPU pivot, #241).
 *
 * THE RULING (operator, 2026-12-07): no runtime GL->WebGPU conversion -
 * ANOTHER RENDERER FOR ANOTHER API. The renderer splits into a shared
 * core (passes, the quad batch and its sort keys, camera, matrix math,
 * shader composition) and two GPU backends behind THIS interface:
 *
 *   rhi_gl.c    - today's GL code paths moved behind the interface,
 *                 verbatim (pure code motion; capture parity is the
 *                 proof - the #134 Phase-2 discipline). The
 *                 AME_GL_FUNCS loader table lives INSIDE this backend;
 *                 src/internal/rp_gl_funcs.h stays its list and
 *                 tools/gl_abi_check.sh its guard.
 *   rhi_wgpu.c  - native WebGPU over SDLop's bridge (#28): WGSL shader
 *                 modules from tools/shader_wgsl_bake.py, pipelines
 *                 keyed by pass state (no GL state emulation), bind
 *                 groups from the bake's //ame-reflect map.
 *
 * WHY ENGINE GRANULARITY, NOT 566 GL CALLS. The renderer submits ONE
 * indexed draw per batch flush (the shared quad batch) and one
 * fullscreen triangle (the present blit), plus one compute dispatch -
 * the rest of the GL surface is state juggling around them. This
 * interface is the vocabulary render.c already speaks (targets,
 * passes, samplers, the batch), so the core moves over it without
 * being rewritten around a foreign model.
 *
 * HANDLE MODEL: int handles, 0 = none, exactly like the rp_* pass and
 * target handles the engine already passes around. A backend owns what
 * a handle points at; the core never sees backend objects.
 *
 * SHADER CONTENT IS API-SPECIFIC (the W2 ruling: translated at build
 * time, never at runtime). rhi_shader() takes the source FOR THIS
 * BACKEND - the baked WGSL here, the GLSL flavour there. The core's
 * shader table (generated/shaders_gen) carries both columns per module
 * and the core passes the one its build targets; rp_pass_create's
 * CUSTOM passes carry API-specific source fields the same way.
 *
 * Everything here is one-threaded (the web target has no pthreads and
 * the desktop renderer runs on the GL thread). No call re-enters the
 * core. */
#ifndef rhi_h_
#define rhi_h_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* --- capabilities (queried once after rhi_init; the core adapts) ------- */
typedef struct {
    int vbo_storage_mode; /* 0 = subdata, 1 = mapped coherent, 2 = mapped
                           * explicit flush - rp_vbo_storage_mode()'s
                           * contract; the core picks its VBO path from it */
    bool compute;         /* compute dispatches available (false = every
                           * rp_compute_* call refuses, exactly as today) */
    bool compute_images;  /* image load/store for kernels (out_tex); the
                           * entry point is resolved on its own so a driver
                           * without it refuses this specific call */
    bool buffer_copy;     /* device-side buffer-to-buffer copy */
    int max_texture;      /* GL_MAX_TEXTURE_SIZE equivalent */
    bool npot;            /* non-power-of-two textures, full wrap/filter */
} rhi_caps;

/* --- resources -------------------------------------------------------- */
/* RHI_USAGE_VBO: create the NAME only, no data store - rhi_vbo_init
 * owns the store (a glBufferData in between would make the ladder's
 * glBufferStorage an INVALID_OPERATION: one store per buffer) */
enum { RHI_USAGE_STATIC = 1, RHI_USAGE_DYNAMIC = 2, RHI_USAGE_INDEX = 4,
       RHI_USAGE_STORAGE = 8, RHI_USAGE_VBO = 16 };

int rhi_buffer_create(size_t bytes, int usage);
void rhi_buffer_update(int buf, size_t offset, const void *data, size_t bytes);
/* GPU-side copy (the geometry compute path copies its expanded quads
 * into the batch VBO); false when the backend has no copy */
bool rhi_buffer_copy(int dst, size_t dst_off, int src, size_t src_off,
                     size_t bytes);
/* CPU readback of a storage buffer (the compute readback path). bool:
 * the core REPORTS the outcome - a refusal must not read as success
 * (the GL error channel is rhi_error()'s; this is the direct answer) */
bool rhi_buffer_read(int buf, void *out, size_t bytes);
void rhi_buffer_destroy(int buf);

/* The VBO backing ladder (rp_vbo_storage_mode's contract). The GL
 * rung logic - storage flags vs map flags, the immutable-retry rules,
 * the error-ladder - is GL semantics and lives in the BACKEND: the
 * core asks for the best backing the context offers and learns which
 * it got. Returns the mode (0 = subdata writes, 1 = persistent
 * coherent map, 2 = persistent map + explicit flush); the mapped ptr
 * is NULL in mode 0 and lives as long as the buffer. */
int rhi_vbo_init(int buf, size_t bytes);
void *rhi_vbo_mapped_ptr(int buf);
void rhi_vbo_flush(int buf, size_t offset, size_t bytes); /* mode 2 */

/* Texture FORMATS are the engine's, not GL's: coverage (comps 1, the
 * unsized internal form GL expands to RGBA - text/masks, and changing
 * it would alter text rendering), sized colour, and the SRGB pair the
 * sRGB pipeline picks at creation (docs/color.txt / #276: colour
 * uploads decode to linear on sample, hardware-side). DEPTH24 matches
 * the engine's shadow/depth attachments exactly. */
enum { RHI_TEX_COVERAGE = 0, RHI_TEX_RGB8, RHI_TEX_SRGB8, RHI_TEX_RGBA8,
       RHI_TEX_SRGB8_ALPHA8, RHI_TEX_DEPTH24 };
int rhi_texture_create(int w, int h, int format);
/* comps selects the data layout (1 = RED, 3 = RGB, 4 = RGBA); the
 * internal format came from create */
void rhi_texture_upload(int tex, int x, int y, int w, int h,
                        const void *pixels, int comps);
void rhi_texture_params(int tex, bool linear, bool clamp);
void rhi_texture_destroy(int tex);

/* Targets are what the core ASSEMBLES: one of its own textures, an
 * optional depth renderbuffer, and a kind. The FBO/renderbuffer/
 * draw-buffers machinery is the backend's (GL builds exactly the
 * attachments the code built by hand; wgpu keeps the view pair).
 * DEPTH_ONLY targets draw to no colour attachment (the glDrawBuffers
 * NONE case - incomplete FBOs on desktop GL without it). */
enum { RHI_TGT_COLOR = 0, RHI_TGT_DEPTH_ONLY = 1, RHI_TGT_COLOR_DEPTH = 2 };
int rhi_target_create(int w, int h, int tex, int kind);
void rhi_target_destroy(int t);
bool rhi_target_complete(int t); /* the checkFramebufferStatus contract */
/* the active texture UNIT is core-visible state (save/restore sites
 * move it); a bind is (unit, texture) atomically */
void rhi_active_texture(int unit);

/* --- shaders/programs -------------------------------------------------- */
enum { RHI_STAGE_VERTEX = 0, RHI_STAGE_FRAGMENT = 1, RHI_STAGE_COMPUTE = 2 };
/* source is API-specific (W2): WGSL on wgpu, the GLSL flavour on GL.
 * nparts/parts mirror glShaderSource's concatenation (the core composes
 * version + defines + body as parts); a backend joins them its own way */
int rhi_shader_create(int stage, int nparts, const char *const *parts);
void rhi_shader_destroy(int s);
/* TWO-PHASE on purpose (GL's own model): create+attach, then the
 * attrib binds, then link. Linking inside create made the binds land
 * after the link - silently ignored, attribs auto-assigned, geometry
 * garbled (found by test_render_micro's full-frame-quad case). */
int rhi_program_create(int vs, int fs); /* fs 0 = compute-only program */
bool rhi_program_link(int program);
void rhi_program_destroy(int p);
/* the shared vertex layout names (a_pos 0, a_nrm 1, a_lit 4, a_uv 2,
 * a_col 3 - render.h's CUSTOM contract). GL binds them pre-link; a
 * backend whose shader carries its own locations (the baked WGSL's
 * declaration order) accepts and ignores the names */
void rhi_program_bind_attrib(int program, int index, const char *name);
/* compile/link status + diagnostics ("refusals say why"): the log is
 * copied in, NUL-terminated, empty when the backend has none to report */
bool rhi_shader_ok(int shader);
bool rhi_program_ok(int program);
void rhi_shader_log(int shader, char *buf, size_t cap);
void rhi_program_log(int program, char *buf, size_t cap);
/* uniform lookup by NAME; the location is the backend's token (GL: the
 * location, wgpu: the //ame-reflect binding), opaque to the core. The
 * setters are typed functions because the core's call sites are - a
 * kind-enum blob setter cannot tell a mat4 from a vec4 pair.
 *
 * NOTE the two orders do not match and only one is declaration order:
 * attrib LOCATIONS are the bake's declaration order (the layout
 * comment above), uniform BINDINGS are the bake's assignment numbers
 * (they interleave) - the //ame-reflect map is the only authority, and
 * rhi_wgpu.c reads it, never the file order. */
int rhi_uniform_loc(int program, const char *name);
void rhi_uniform_1f(int loc, float v);
void rhi_uniform_2f(int loc, float x, float y);
void rhi_uniform_1i(int loc, int v);
/* count > 1 is the array form; the per-value binding map covers the
 * single-value case exactly (a vec3 is one 12-byte block at offset 0) */
void rhi_uniform_3fv(int loc, const float *v, int count);
void rhi_uniform_m4(int loc, const float *m, int count);

/* --- frame ------------------------------------------------------------ */
int rhi_init(void);
void rhi_shutdown(void);
const rhi_caps *rhi_get_caps(void);

void rhi_frame_begin(void);
void rhi_frame_end(void); /* submit + present */

void rhi_begin(int target); /* 0 = the backbuffer */
void rhi_end(void);
/* present-blit a target into another (0 = backbuffer); the engine's
 * glBlitFramebuffer sites (render-target present, scene composite) */
void rhi_blit(int src, int dst, int sx, int sy, int sw, int sh,
              int dx, int dy, int dw, int dh);
/* colour attachment selection: n = 0 draws to none (the depth-only
 * pass's glDrawBuffers(1, {GL_NONE})), n = 1 attachment 0 */
void rhi_draw_buffers(int n, int attachment0);

/* STATE IS GRANULAR because the call sites are: pass state sets depth/
 * blend/cull together, but the restore paths and the shadow/present
 * code toggle one piece at a time - and the tests pin the resulting
 * state (GL_DEPTH_WRITEMASK, GL_DEPTH_FUNC queries round-trip). The
 * wgpu backend captures this state and folds it into its pipeline key
 * at draw time. func/src/dst/face keep the GL spellings today (the
 * same precedent as rhi_bind_image's format); the wgpu backend maps. */
enum { RHI_DEPTH_TEST = 0, RHI_BLEND, RHI_CULL_FACE,
       RHI_FRAMEBUFFER_SRGB };
void rhi_enable(int cap);
void rhi_disable(int cap);
void rhi_depth_func(int func);
void rhi_depth_mask(bool write);
void rhi_blend_fn(int src, int dst);
void rhi_cull_face(int face);
void rhi_color_mask(bool r, bool g, bool b, bool a);
void rhi_viewport(int x, int y, int w, int h);

/* the clear is three calls in the core (value, value, mask) and stays
 * three here; the depth-value op carries the EGL glClearDepthf trap
 * workaround verbatim */
enum { RHI_CLEAR_COLOR = 1, RHI_CLEAR_DEPTH = 2 };
void rhi_clear_color(float r, float g, float b, float a);
void rhi_clear_depth(double d);
void rhi_clear_mask(int mask);

/* --- binding + draws -------------------------------------------------- */
void rhi_use(int program);
void rhi_bind_texture(int unit, int tex); /* atomic: sets the unit + binds */
/* Vertex LAYOUTS: the core keeps three simultaneous layouts (the post
 * triangle, the pr triangle, the batch) - attrib state is PER LAYOUT,
 * never global (a single implicit layout let the last setup overwrite
 * the others; caught by render_micro's vertex path). GL's VAOs are the
 * natural mapping; the wgpu backend folds the bound layout into its
 * pipeline key. attrib index == the shader's input location (the
 * bake's declaration order). */
int rhi_layout_create(void);
void rhi_layout_destroy(int l);
void rhi_bind_layout(int l); /* 0 = none */
void rhi_attrib(int layout, int index, int size, int type, bool normalized,
                size_t stride, size_t offset);
void rhi_bind_vertex(int stream, int buf, size_t offset, size_t stride);
enum { RHI_TYPE_F32 = 0, RHI_TYPE_U8 = 1, RHI_TYPE_U16 = 2, RHI_TYPE_U32 = 3,
       RHI_TYPE_I32 = 4, RHI_TYPE_I8 = 5 };
void rhi_bind_index(int buf, int type);
void rhi_draw_indexed(size_t count, size_t first_index);
void rhi_draw(size_t count, size_t first);
void rhi_draw_fullscreen(void); /* the present/triangle blit */

/* compute (all-or-nothing capability, exactly as today) */
void rhi_bind_storage(int slot, int buf);
/* `format` is the SIZED internal format the texture was created with
 * (the binding format must match it or the kernel silently writes
 * nowhere - the load_texture_inner lesson); GL passes its enum through,
 * wgpu maps from the rhi format vocabulary */
void rhi_bind_image(int slot, int tex, bool write, unsigned format);
void rhi_dispatch(unsigned gx, unsigned gy, unsigned gz);
void rhi_barrier(void);

/* --- readback + sync -------------------------------------------------- */
/* the capture path (AME_SHOT_PPM): RGBA8 rows, BOTTOM-UP like
 * glReadPixels. TWO-PHASE where the backend's readback is asynchronous
 * (WebGPU maps with mapAsync, which needs the host's event loop): the
 * first call encodes the copy and returns false with
 * AME_ERR_ASYNC_PENDING; the caller polls THE SAME CALL with the SAME
 * buffer on later frames until it returns true (rows land flipped to
 * the contract). false with any other error is a failure. GL reads
 * synchronously and returns true on the first call. */
bool rhi_read_pixels(int target, int x, int y, int w, int h, void *out);
/* the vbo fence: rhi_wait loops until the signal lands and returns
 * false ONLY on the failure case (the core then drains synchronously -
 * the glClientWaitSync contract, with the timeout loop inside) */
int rhi_fence(void);
bool rhi_wait(int fence);
void rhi_fence_destroy(int fence);

/* --- state queries + errors ------------------------------------------- */
/* The core's save/restore idioms query state around its target work
 * (GL_FRAMEBUFFER_BINDING, GL_ACTIVE_TEXTURE, ...). W3a keeps those
 * idioms verbatim - the backends answer the queries. A later cleanup
 * may drop them once both backends own their state model; until then
 * "zero behavior change" means the questions stay askable. */
enum { RHI_Q_FRAMEBUFFER = 0, RHI_Q_ACTIVE_TEXTURE, RHI_Q_TEXTURE_BINDING,
       RHI_Q_RENDERBUFFER_BINDING, RHI_Q_DEPTH_WRITEMASK, RHI_Q_DEPTH_CLEAR,
       RHI_Q_DEPTH_FUNC, RHI_Q_GL_MAJOR, RHI_Q_GL_MINOR, RHI_Q_MAX_TEXTURE,
       RHI_Q_SSBO_MAX, RHI_Q_WORKGROUP_MAX,
       RHI_Q_WORKGROUP_COUNT_X, RHI_Q_WORKGROUP_COUNT_Y,
       RHI_Q_WORKGROUP_COUNT_Z };
int rhi_query_int(int what);
bool rhi_query_bool(int what);
float rhi_query_float(int what);
/* GL error semantics: 0 = GL_NO_ERROR; the core's drain/verify paths
 * keep working unchanged */
unsigned rhi_error(void);
void rhi_finish(void);
enum { RHI_STR_VERSION = 0, RHI_STR_RENDERER = 1 };
const char *rhi_string(int which);

/* --- loader injection (GL backends only) ------------------------------ */
/* rp_set_gl_loader() is the public entry; render.c forwards here. A
 * backend that needs no external proc source ignores it. */
void rhi_set_loader(void *(*getproc)(const char *name));

/* --- async bring-up + surface window --------------------------------- */
/* The bootstrap starts the backend BEFORE the engine inits and waits
 * for it: a WebGPU device only exists after the host's event loop has
 * turned (the requestAdapter/requestDevice callbacks), while GL comes
 * up synchronously. rhi_start(window) begins bring-up and records the
 * window the backend draws into (the canvas hangs off it - the N-games-
 * one-page case names its canvas through the window); rhi_ready() says
 * resource creation can begin (rhi_init follows). GL: start stores the
 * window, ready is immediately true. */
void rhi_start(void *window);
bool rhi_ready(void);

#endif /* rhi_h_ */
