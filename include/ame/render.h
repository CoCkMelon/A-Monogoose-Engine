/* ame-next — render pipeline (render.txt): ONE renderer, modular passes.
 *
 * rp_init creates exactly ONE pass: the default TEXTURED pass (handle 0)
 * - a single branchless textured program (one fetch, one multiply, no
 * lighting/shadow/DSDF/post in the shader at all). Applications that need
 * more create render passes themselves with rp_pass_create (lit, shadow,
 * DSDF text, post, custom GLSL). Quads are pushed into the CURRENT pass
 * (rp_pass_begin selects it); rp_end_frame draws every non-empty pass in
 * draw-order over the one shared batch.
 *
 * API SHAPE: every function takes exactly ONE pass-by-struct-pointer (or
 * nothing) - no multi-argument lists. Push, light, shadow and post
 * parameters are all structs; zero-init gives the defaults.
 *
 * Setup layer: fill an ame_rp_desc (struct-literal) and pass it once to
 * rp_init. It is the only thing rp_init takes, and it is consumed there.
 * Hot layer: the per-frame vertex buffer is ONE owned buffer rewritten in
 * place each frame — never reallocated, never wrapped in objects.
 *
 * GL function pointers are loaded through an injected proc-address getter:
 * SDL_GL_GetProcAddress on desktop/Android, eglGetProcAddress in headless
 * tests, resolved by Emscripten on web. The GLSL lives in SEPARATE FILES
 * (shader vert/frag files + common include modules, composed with
 * #include) baked at build time - one source compiled per context flavor
 * (desktop GL vs GLES) — no second renderer.
 */
#ifndef AME_RENDER_H
#define AME_RENDER_H

#include <ame/ame.h>
#include <ame/camera.h>
#include <ame/mesh.h>

#ifdef __cplusplus
extern "C" {
#endif

/* --- setup: the descriptor (rp_init's ONE argument) ----------------------- */
/* ame_rp_desc.sort_mode */
#define RP_SORT_CPU       0   /* C counting sort in the draw path (default) */
#define RP_SORT_PIPELINE  1   /* phases split: COUNT on the GPU when present */

typedef struct {
    bool  depth_test;
    bool  blend;
    bool  gles;          /* GLSL 300 es vs 330 core (context flavor) */
    /* THE NAIVE sRGB PIPELINE (docs/color.txt). False (the zero default)
     * is byte-identical to the engine without the pipeline: same formats,
     * same shaders, same pixels. True:
     *   - authored colours (vertex/tint/clear/text/light uniforms) are
     *     sRGB-encoded; the engine decodes them to linear light - clears
     *     too (glClearColor takes LINEAR components per spec and the
     *     clear encodes them into the sRGB store);
     *   - rp_load_texture / rp_load_texture_file colour uploads are
     *     sRGB-encoded and sample decoded to linear (hardware);
     *   - ALL blending and shader math happen in linear light (the frame
     *     composites into an sRGB compose target even with no POST pass);
     *   - the frame is stored and read back in sRGB (rp_read_pixels
     *     returns display-space bytes).
     * "Naive" names the coverage - fixed conversion points, LDR RGBA8,
     * no HDR, no tone mapping, no colour management - never the curve
     * (the transfer function is exact piecewise sRGB). Data textures
     * (distance fields, masks) use rp_load_texture_linear and are never
     * decoded. Alpha is linear coverage everywhere. */
    bool  srgb;
    float clear[4];
    int   max_quads;     /* batch capacity */
    /* CAPS THE APP OWNS. Zero means "use the documented default", so an
     * all-zero descriptor allocates exactly what it always did.
     *
     * These were compile-time constants (AME_RP_PASS_MAX 8, RP_TEX_MAX 32,
     * RP_LAYERS 256) and an app that needed a 9th pass had to recompile the
     * engine. They are setup-time numbers, not correctness invariants: the
     * batch workspace is sized from them once, in rp_init, and never grows.
     *
     * Costs are paid at init and are linear in the value:
     *   .max_passes   RP_PASS_MAX * pages * layers * 3 uint32  (sort workspace)
     *   .max_textures .max_textures * 4 ints                   (the registry)
     *   .max_layers   RP_PASS_MAX * pages * layers * 3 uint32  (same workspace
     *                 as .max_passes - they multiply, so raising both is not
     *                 free: 8 passes x 32 tex x 256 layers is ~660 KB today)
     * .max_layers is additionally limited to 256 because a layer is packed
     * into a byte of the sort key; asking for more is refused at rp_init
     * rather than silently truncated, because a silently merged layer means
     * sprites drawn in the wrong order with no error anywhere. */
    int   max_passes;    /* passes creatable at once; default 8, max 64 */
    int   max_textures;  /* texture registry size; default 32 */
    int   max_layers;    /* distinct sort layers; default 256, max 256 */
    /* WHICH SORT THE BATCH USES.
     *
     * RP_SORT_CPU (0, the zero default): the counting sort the draw path has
     * always run, written in C in render.c's end-of-frame. Nothing changes for
     * an all-zero descriptor.
     *
     * RP_SORT_PIPELINE: the same three phases through rp_sort_batch_*(), with
     * COUNT on a kernel where compute exists and SCAN/SCATTER on the CPU. The
     * ORDER MUST BE IDENTICAL - the pipeline is not a different sort, it is the
     * same sort with one phase on another processor - and the golden gate is
     * what proves it.
     *
     * RP_SORT_AUTO is deliberately absent. "Pick the faster one at runtime"
     * would need a measurement to decide, and a decision that varies by machine
     * makes the draw order vary by machine. The app states what it wants.
     *
     * REFUSED LOUDLY at rp_init when the pipeline is asked for and cannot be
     * honoured: no compute, or a batch larger than the workspace cap. A silent
     * fallback to the CPU would make the mode meaningless - the app would
     * believe it was testing the GPU path while drawing through C. */
    int   sort_mode;     /* 0 = RP_SORT_CPU, 1 = RP_SORT_PIPELINE */
    int   width, height; /* viewport px (required: rp_init fails on <= 0) */
    ame_camera cam;      /* initial camera (rp_set_camera updates later) */
} ame_rp_desc;

/* NO builder functions. Fill the struct - designated initialisers make the
 * same statement the builder chain did, in one place, and a field you omit
 * keeps a documented default instead of the seed a constructor happened to
 * write:
 *
 *     ame_rp_desc d = {
 *         .width = 1280, .height = 720,   // REQUIRED, both > 0
 *         .max_quads = 8192,              // REQUIRED, > 0
 *         .cam = cam,                     // optional; all-zero = no camera
 *         .clear = { 0.07f, 0.08f, 0.12f, 1.0f },
 *     };
 *     if (rp_init(&d) != AME_ERR_OK) { ame_log_last_error(); ... }
 *
 * Zeroed .depth_test/.blend/.gles mean OFF/FALSE, which is what a zeroed
 * descriptor has always meant; apps that want them on set them explicitly.
 * The one default that CANNOT be inferred from zero is a clear colour, so an
 * all-zero .clear is treated as opaque black by the caller, not by rp_init:
 * rp_init never rewrites the descriptor you gave it.
 */

typedef void *(*ame_gl_getproc_fn)(const char *name);
/* call before rp_init. rp_init resolves every GL entry point through this
 * loader, so installing it later cannot take effect: that call is REFUSED
 * with AME_ERR_GL_LOADER and the installed loader is kept (a context restart
 * installs the new one between rp_shutdown and the next rp_init). */
void rp_set_gl_loader(ame_gl_getproc_fn get_proc);

/* Returns AME_ERR_OK on success (the default textured pass is handle 0).
 * A rejected descriptor is refused BEFORE any GL work, so a malformed
 * ame_rp_desc costs no pass, no shader and no loader latch. */
ame_error_code rp_init(const ame_rp_desc *desc);
void rp_shutdown(void);
void rp_viewport(int w, int h);
void rp_set_camera(const ame_camera *cam);
bool rp_has_camera(void);
const char *rp_gl_renderer(void);

/* What the batch vertex buffer is backed by (docs/compute_geometry.txt (a)):
 *   0  glBufferSubData on a DYNAMIC_DRAW buffer (GLES3/WebGL2, GL < 4.4)
 *   1  immutable storage, mapped persistently and coherently (desktop GL 4.4+)
 *   2  immutable storage, mapped persistently with explicit flushes
 *
 * Same code path either way - vbo_write() hides which - so this exists to let a
 * test assert the fast path ENGAGED rather than assume it, and to let an app log
 * what it got. */
int rp_vbo_storage_mode(void);

/* --- render passes: applications create their own --------------------------
 * Kinds (engine modules; shader sources under shaders/):
 *   TEXTURED: branchless texture*tint (the default pass 0; more may exist).
 *   LIT:      forward-lit (dir + point + ambient) with shadow receive.
 *   SHADOW:   depth-only caster pre-pass over a SOURCE pass's batch
 *             (at most one; owns no batch itself).
 *   DSDF:     DSDF text reconstruction (experimental; DSDF quality is
 *             another agent's task - the module is untouched, relocated).
 *   POST:     offscreen scene target + fullscreen-triangle compose
 *             (tint * vignette; at most one; owns no batch).
 *   CUSTOM:   app GLSL over the shared vertex layout (attribs a_pos 0,
 *             a_nrm 1, a_uv 2, a_col 3, a_lit 4; uniforms u_vp/u_tex set
 *             when present; #include resolves engine modules too).
 * Draw order is ascending `order` (creation sequence breaks ties); pass 0
 * uses AME_RP_ORDER_DEFAULT so scene passes draw first and UI last unless
 * the app says otherwise. Empty passes cost nothing (no draw calls). */
enum {
    AME_RP_PASS_TEXTURED = 0,
    AME_RP_PASS_LIT      = 1,
    AME_RP_PASS_SHADOW   = 2,
    AME_RP_PASS_DSDF     = 3,
    AME_RP_PASS_POST     = 4,
    AME_RP_PASS_CUSTOM   = 5,
};
#define AME_RP_PASS_MAX 8        /* the DEFAULT; desc.max_passes overrides it */
#define AME_RP_PASS_MAX_HARD 64  /* an absolute ceiling: pass handles are
                                  * indexed in one byte of the draw sequence */
#define AME_RP_ORDER_DEFAULT 1000 /* draw order of pass 0 (the UI pass) */

/* blend modes an app can ask a pass for. ADDITIVE and MULTIPLY are the two
 * that make an app-authored pass possible at all without a custom shader. */
typedef enum {
    AME_RP_BLEND_INHERIT = 0,   /* use ame_rp_desc.blend (the pre-existing path) */
    AME_RP_BLEND_NONE    = 1,   /* no blending: overwrite */
    AME_RP_BLEND_ALPHA   = 2,   /* src*a + dst*(1-a) - the default look */
    AME_RP_BLEND_ADD     = 3,   /* src*src_a + dst: glows, sparks, light shafts */
    AME_RP_BLEND_MULT    = 4,   /* src*dst: shadows, tint layers */
} ame_rp_blend;

/* depth behaviour, per pass. INHERIT keeps ame_rp_desc.depth_test. */
typedef enum {
    AME_RP_DEPTH_INHERIT = 0,
    AME_RP_DEPTH_OFF     = 1,   /* no depth test: UI, overlays, transparent */
    AME_RP_DEPTH_TEST    = 2,   /* test, and WRITE depth */
    AME_RP_DEPTH_READ    = 3,   /* test, but do NOT write: the transparent pass,
                                 * so a sorted blend layer stops occluding itself */
} ame_rp_depth;

/* DEPTH COMPARE, per pass. INHERIT keeps the frame's compare, which is
 * GL_LEQUAL everywhere in this engine.
 *
 * Why it is a field and not a constant: the engine could assume LEQUAL only
 * while nothing but the engine ever wrote depth. Two things broke that
 * assumption - per-pass depth state (#27) and app-owned DEPTH_ONLY targets
 * (#38), where an app writes a depth map for its own light and may need a
 * caster pass with GL_LESS (two casters at the same depth must not each
 * write). The shadow branch also used to set the compare and never restore
 * it, relying on "it is always LEQUAL" with no owner; that invariant is now
 * explicit here and restored symmetrically there.
 *
 *   AME_RP_DEPTHFUNC_INHERIT keep whatever the frame set (LEQUAL)
 *   AME_RP_DEPTHFUNC_LESS    depth <  stored  (a caster that must not tie)
 *   AME_RP_DEPTHFUNC_LEQUAL  depth <= stored  (the engine default)
 *   AME_RP_DEPTHFUNC_GREATER depth >  stored  (reverse-Z style work)
 *   AME_RP_DEPTHFUNC_ALWAYS  writes depth unconditionally, still tested off
 *
 * Only the four the engine can honour on every target it supports are
 * offered; GL_NEVER/EQUAL/NOTEQUAL/GEQUAL buy nothing here and each one is
 * another value to get wrong in a restore path. */
typedef enum {
    AME_RP_DEPTHFUNC_INHERIT = 0,
    AME_RP_DEPTHFUNC_LESS    = 1,
    AME_RP_DEPTHFUNC_LEQUAL  = 2,
    AME_RP_DEPTHFUNC_GREATER = 3,
    AME_RP_DEPTHFUNC_ALWAYS  = 4,
} ame_rp_depthfunc;

/* CLEARS, per pass, and they are EXPLICIT and OPTIONAL.
 *
 * INHERIT (0) is what every pass does today: the pass clears NOTHING. The
 * frame's own target is still cleared once by rp_begin_frame, exactly as
 * before, so a zeroed descriptor - and therefore every app that predates this
 * field - behaves identically.
 *
 * The reason a pass needs to say so: rp_begin_frame clears ONE framebuffer,
 * the frame's own. A render target (rp_render_target) is never cleared by
 * anyone, so a target drawn every frame accumulated over the previous frame's
 * pixels (measured: an 8x8 quad over three frames left 960 px of the previous
 * content untouched). And "keep what is there" is a legitimate mode too - a
 * decal layer, a tracer buffer, a paint surface - so the answer is not
 * "always clear" but a per-pass choice.
 *
 * Clear happens when the pass BINDS its target, not at frame begin: that is
 * the first moment the viewport is the target's size, and it makes "clear
 * then draw" one instruction with no ordering rule to remember. A pass that
 * clears and then draws nothing still clears. */
typedef enum {
    AME_RP_CLEAR_INHERIT = 0, /* pre-existing: this pass clears nothing */
    AME_RP_CLEAR_NONE    = 1, /* explicit alias for INHERIT, reads better in
                               * a long descriptor where all six are written */
    AME_RP_CLEAR_COLOR   = 2, /* colour -> .clear_color */
    AME_RP_CLEAR_DEPTH   = 3, /* depth -> .clear_depth */
    AME_RP_CLEAR_ALL     = 4, /* both */
} ame_rp_clear;

typedef struct {
    int kind;            /* AME_RP_PASS_* (required) */
    int order;           /* draw order, ascending (default 0) */
    int src;             /* SHADOW: source pass handle (the lit pass) */
    const char *vs_src;  /* CUSTOM: app vertex shader (version added) */
    const char *fs_src;  /* CUSTOM: app fragment shader (version added) */
    /* .view : the matrix this pass projects world space with. NULL - the
     * default, and what every pass created before this field gets - means
     * "use the camera", which is what rp_end_frame has always armed.
     *
     * The field exists because pass_arm armed u_vp from the CAMERA for every
     * pass kind, unconditionally. A HUD that must not move with the world
     * camera was therefore not expressible at all: "passes are assembled by
     * apps" was true of the batch and false of the projection. A UI pass that
     * supplies its own ortho matrix now draws px-space content over a
     * perspective scene without the camera entering into it.
     *
     * Column-major, 16 floats, COPIED at create time so the caller's array
     * need not outlive the call. Re-set it with rp_pass_view on resize. */
    const float *view;
    /* Per-pass GL state. All three default to INHERIT (== 0), which is the
     * behaviour every pass had before these fields: the app-wide
     * ame_rp_desc.blend/depth_test, applied once at init.
     *
     * The reason they exist: rp_end_frame called pass_arm(h) and draw_span()
     * with NO per-pass state at all, so blending and depth were global. An
     * ADDITIVE glow pass - the single most common "compose it yourself" case
     * - was not expressible, and neither was the transparent pass that reads
     * depth without writing it. Both now are, and neither needs a custom
     * shader: they are fields on the pass descriptor.
     *
     * State is applied around the pass's draw and RESTORED afterwards, so a
     * pass cannot leak blending into its neighbours. */
    ame_rp_blend blend;      /* AME_RP_BLEND_*   (0 == inherit) */
    ame_rp_depth depth;      /* AME_RP_DEPTH_*   (0 == inherit) */
    
/* cull: 0 == inherit (the engine never culls today, so inherit is "off"),
     * 1 == cull back faces, 2 == cull front faces. Mirrored geometry and
     * single-sided decals both need it. */
    int     cull;
    /* <= 0 == "the window" (the pre-existing behaviour: the swapchain, or the
     * app's own FBO when embedded) - so a ZEROED descriptor draws to the
     * window, and -1 (what the field meant before handle 0 was reserved) still
     * works. > 0 == a handle from rp_render_target: this pass draws there
     * instead, and everything it pushes lands there.
     *
     * Draw order is unchanged - the pass runs at its .order, so a target
     * pass with a low order is finished before a later pass samples it. */
    int     target;
    /* see ame_rp_clear. 0 (a zeroed descriptor) == INHERIT == clears nothing,
     * so this field is additive and the compat argument holds by value.
     * INHERIT is also what a pass that draws to the WINDOW wants: any other mode
     * there is REFUSED by rp_pass_create(), because a pass clear is applied on
     * the target bind and the window is already cleared by rp_begin_frame - so
     * the fields would be stored and never read. For the window use
     * rp_frame_clear() / rp_frame_clear_mode(), or ame_rp_desc.clear at init;
     * rp_pass_clear() has refused the same combination since #43. */
    ame_rp_clear clear;
    /* read ONLY when clear is COLOR or ALL. RGBA, 0..1. The default for a
     * zeroed descriptor is transparent black, which is the right clearing for
     * a target that is composited, and unusual for a scene - so a scene pass
     * should say its colour rather than rely on the zero. */
    float   clear_color[4];
    /* read ONLY when clear is DEPTH or ALL; 0..1. ZERO MEANS THE DOCUMENTED
     * DEFAULT, 1.0 - the same ruling as .max_passes/.max_textures/.max_layers
     * above, and the value rp_pass_create() seeds before reading this field.
     *
     * That ruling is load-bearing rather than cosmetic. A designated initialiser
     * that names .clear but not .clear_depth leaves 0.0, and clearing a depth
     * buffer to 0.0 with the default GL_LEQUAL means nothing depth-tested ever
     * draws again: measured, a DEPTH_TEST pass into a COLOR_DEPTH target drew
     * 0 of 40960 px with .clear_depth omitted and 23660 with 1.0, with no error
     * and no log either way. To clear to EXACTLY 0.0 (reversed-Z) use the door
     * that can express it: rp_pass_clear(pass, AME_RP_CLEAR_DEPTH, NULL, 0.0f). */
    float   clear_depth;
    /* the depth COMPARE for this pass (see ame_rp_depthfunc). 0 == inherit ==
     * GL_LEQUAL, so a zeroed descriptor is unchanged. Meaningless with
     * .depth == DEPTH_OFF (there is no test to configure). */
    ame_rp_depthfunc depthfunc;
} ame_rp_pass_desc;

/* --- THE FRAME'S OWN SETTINGS, SETTABLE PER FRAME (audit #9) ---------------
 * ame_rp_desc used to be the ONLY place a frame's clear colour, depth mode and
 * blend mode could be chosen: one frame, one clear, one depth configuration,
 * fixed for the life of the process. Passes have disagreed about
 * blend/depth/cull/view/target/clear/depthfunc since #26/#27/#31/#34/#38; the
 * frame could not. The audit put the fork plainly - make the descriptor a LIST
 * of things, or shrink it to "what must exist before pass 0" and let the frame
 * be configured like a pass.
 *
 * This is the second answer, and the code had already voted for it: the fields
 * below are exactly the ones the descriptor still owned that a pass cannot
 * express, and every one of them is already live state the engine applies the
 * same way a pass field is applied. A LIST would have meant two mechanisms for
 * the same decision - a per-frame entry AND a per-pass field - with a
 * precedence rule nothing else in this renderer has.
 *
 * LIFETIME: rp_frame_clear is ONE FRAME ONLY — rp_begin_frame resets the clear
 * colour to the descriptor's value after using it, so a frame never inherits a
 * stale clear colour (docs/state-audit.txt #1). By contrast,
 * rp_frame_clear_mode, rp_frame_depth_clear and rp_frame_depth are session
 * state like rp_set_camera, because resetting the clear mode every frame would
 * make "never clear" impossible to express (see docs/render.txt).
 *
 * Everything here is applied to the FRAME, not to a pass: a pass's own
 * .blend/.depth/.clear field still wins inside that pass, unchanged.
 */

/* The frame's clear colour, RGBA 0..1, used by the NEXT rp_begin_frame and
 * then put back to the descriptor's value. ONE FRAME, deliberately: a fade to
 * black changes it every frame anyway, and a value that silently persisted
 * would make a frame depend on the frames before it - the exact defect
 * docs/state-audit.txt #1 was about. What was missing was the ability to move
 * it at all: it used to be fixed at rp_init for the life of the process, and
 * changing it meant re-initing the renderer and losing every pass, target and
 * texture. */
void rp_frame_clear(const float rgba[4]);

/* Does the FRAME clear its depth buffer? Default: yes (rp_begin_frame has
 * always cleared colour+depth). Turning it off is what makes "accumulate
 * across frames" expressible - a paint surface, a tracer, a decal layer that
 * survives frames - which previously needed the app to keep its own target and
 * never call rp_begin_frame's clear. The clear mode as a whole is set by
 * rp_frame_clear_mode below (and the clear colour by rp_frame_clear above). */
void rp_frame_depth_clear(bool on);

/* Which buffers the FRAME clears at rp_begin_frame. Default AME_RP_CLEAR_ALL
 * (colour + depth), i.e. unchanged behaviour. Accepts AME_RP_CLEAR_NONE,
 * AME_RP_CLEAR_COLOR, AME_RP_CLEAR_DEPTH, or AME_RP_CLEAR_ALL; refuses
 * AME_RP_CLEAR_INHERIT with AME_ERR_INVALID_ARGUMENT because the frame has no
 * outer state to inherit from. */
void rp_frame_clear_mode(int clear);

/* The frame's depth test (on/off) - what ame_rp_desc.depth_test chose at init.
 * A pass's .depth field overrides it for that pass, exactly as before. */
void rp_frame_depth(bool on);

/* --- WHERE THE FRAME GOES -------------------------------------------------
 * By default a frame lands wherever the host had bound when rp_begin_frame
 * ran: the swapchain's default framebuffer with the SDL runner, an embedding
 * host's FBO in a test. rp_present_target() says "no - the frame's own pixels
 * live in a target I own, put them on the drawable".
 *
 * This is the app-side end of the platform question (audit #8). The point of
 * keeping it in the renderer is that the PLATFORM LAYER DOES NOT CHANGE: a
 * runner still binds the window before rp_begin_frame and swaps after
 * rp_end_frame, and it never learns what a render target is. One blit sits
 * between those two calls.
 *
 *   AME_RP_PRESENT_DIRECT      (0) blit at the end of every frame
 *   AME_RP_PRESENT_EVERY_FRAME (1) same, spelled out; the DEFAULT
 *   AME_RP_PRESENT_MANUAL      (2) never blit - the app does it itself, in
 *                                  whatever way it likes (a scaled composite,
 *                                  a screenshot later in the frame, two
 *                                  windows from one render)
 *
 * THE SIZES MUST MATCH. The blit is 1:1 in pixels and the call refuses a
 * target whose size differs from the frame's, instead of scaling: a scaled
 * present is a composite, which a POST pass already does properly (with
 * filtering and an app-chosen look), and a silently-scaled blit would be a
 * third mechanism with its own edge behaviour. Presenting a DEPTH_ONLY target
 * is refused for the same kind of reason - it has no colour.
 *
 * RESIZE IS THE APP'S BUSINESS, deliberately: the frame's vw/vh and the
 * target's size are two numbers that the app resizes in app_resize(), in that
 * order (rp_viewport then a new target, or rp_render_target after
 * rp_viewport). If they disagree, EVERY FRAME reports it loudly rather
 * than presenting a torn or stretched image - a wrong frame is much cheaper
 * to notice than to debug.
 *
 * rp_present_target(0, ...) goes back to drawing straight to the window. */
typedef enum {
    AME_RP_PRESENT_DIRECT      = 0,
    AME_RP_PRESENT_EVERY_FRAME = 1,   /* the default when a target is set */
    AME_RP_PRESENT_MANUAL      = 2,   /* the app blits/presents it itself */
} ame_rp_present;
void rp_present_target(int target, int mode);

/* Did the LAST frame's present blit run? 1 or 0, reset by rp_begin_frame -
 * 0 in MANUAL, and 0 while no target is set. Per-frame rather than a running
 * total, because the question worth being able to answer is "was the frame I
 * just built actually shown", and an app that wants a total can add one.
 * From the outside, "presented" and "rendered and quietly not shown" look
 * identical, which is exactly why this exists. */
int rp_presented_frames(void);

/* --- app-owned render targets ---------------------------------------------
 * A target is an offscreen color buffer the APP owns: it creates one, draws
 * the passes that name it into it, and then samples it as a texture - either
 * in a LATER pass of the same frame (a reflection, a mini-map, a captured
 * painter's surface, a distortion feedback) or in the next frame.
 *
 * Why this had to exist: the engine owned exactly one offscreen target
 * (S.scene_tex, created by the POST pass), so "render to X then sample X" was
 * not expressible by an app at all. Passes could already be assembled by the
 * app, but where their pixels LANDED was fixed. Compute needs the same
 * primitive one size larger (a target whose texture is bound as an image),
 * so this is also the foundation for that.
 *
 * Semantics, all of them deliberate:
 *   - A pass draws into its target WHENEVER it runs, interleaved with the
 *     other passes in draw order, so a target drawn by an early pass is
 *     complete and sampleable by a later one IN THE SAME FRAME.
 *   - Switching target takes a glViewport of the target's size; the frame's
 *     own viewport comes back before the next camera pass. Targets need not
 *     match the window size, so a 256x256 reflection map works in a 960x540
 *     window.
 *   - No depth attachment unless you ask (.depth). A target with no depth is
 *     exactly the 2D/painter case, and it makes the FBO complete on every
 *     driver that matters.
 *   - The target is registered in the texture registry, so rp_push_sprite
 *     takes its id as .tex directly and rp_texture_size works on it. It is
 *     freed with rp_free_render_target, NOT rp_free_texture (which would
 *     delete the texture and leave the FBO dangling).
 *   - The app does not have to flip anything. rp_push_sprite already swaps v
 *     for world y-up, so the ordinary .u0/.v0 = 0, .u1/.v1 = 1 samples a
 *     target upright; an app that ALSO flips gets the image upside down (a
 *     live trap in testing - the bar was in the wrong quarter).
 *   - A target bound while ITS OWN texture is sampled by the pass drawing into
 *     it is a feedback loop: undefined on desktop GL, an error on WebGL. It
 *     cannot be refused at CREATION (whether a pass samples its own target
 *     depends on what the app pushes, not on the descriptor), so the refusal
 *     happens at draw time: the pass draws to the window instead and reports
 *     AME_ERR_GL_FRAMEBUFFER once per (pass, target) pairing - not once per
 *     session, so a second distinct loop is not swallowed - and LOGS it,
 *     since the error slot is one deep and any later refusal overwrites it.
 *     The report re-arms when the pass is retargeted or the target is
 *     freed. */
/* What a target can hold. DEPTH_ONLY is the newest and it exists for a
 * specific reason: the engine's shadow map is a depth-only 2048x2048 buffer
 * that an app can neither create nor sample, so an app could not write a
 * second shadow-casting light - or any of the other things a depth map is for
 * (height fog, depth-based outlines, a mini-map of occlusion).
 *
 *   AME_RP_TARGET_COLOR       colour only. The painter/2D case, and the one
 *                             that is complete on every driver.
 *   AME_RP_TARGET_COLOR_DEPTH colour + depth. 3D content that needs depth
 *                             testing while it renders.
 *   AME_RP_TARGET_DEPTH_ONLY  depth only, sampled as a DEPTH texture (the
 *                             same plain-sampler2D + manual compare the engine
 *                             shadow uses, because shadow samplers poison
 *                             fragments on llvmpipe even when never sampled).
 *                             Its handle is still registered so that
 *                             rp_texture_size agrees, but pushing a sprite
 *                             with it is refused: there is no colour to
 *                             sample, and a driver would return garbage. */
typedef enum {
    AME_RP_TARGET_COLOR       = 0, /* zero == the pre-existing behaviour */
    AME_RP_TARGET_COLOR_DEPTH = 1,
    AME_RP_TARGET_DEPTH_ONLY  = 2,
} ame_rp_target_kind;

typedef struct {
    int   width, height;  /* px; both must be > 0 */
    /* .depth is kept for compatibility and means "also attach a depth
     * buffer"; .kind == COLOR + .depth == true is the same as COLOR_DEPTH.
     * A zeroed descriptor is COLOR with no depth, exactly as before. */
    bool  depth;          /* attach a depth buffer (3D content) */
    bool  nearest;        /* GL_NEAREST sampling; default (false) is LINEAR */
    ame_rp_target_kind kind; /* see above; 0 == COLOR */
} ame_rp_target_desc;

/* returns the target handle (> 0, ALSO its texture id) or -1. Handle 0 is
 * RESERVED for the window: an app resource never carries it, which is what
 * lets a zeroed pass descriptor mean "draw to the window" with no sentinel
 * constant (see .target below). -1 covers:
 * no rp_init, non-positive size, a size above RP_TARGET_MAX_PX on either
 * axis, the registry being full (AME_ERR_TEXTURE_LIMIT), or an incomplete
 * framebuffer (AME_ERR_GL_FRAMEBUFFER). */
int rp_render_target(const ame_rp_target_desc *desc);

/* free a target and its texture. Safe to call twice; any pass that named it
 * falls back to the window (rp_pass_target docs). */
void rp_free_render_target(int target);

/* true + size if `target` is a live render target. Lets an app check before
 * it pushes a sprite whose .tex came from app state. */
bool rp_render_target_size(int target, int *w, int *h);

/* the target's kind, or AME_RP_TARGET_KIND_NONE (-1) if `target` is not a
 * live target. An app that keeps one handle list needs this to know whether it
 * may push the handle as a sprite (.tex) or only bind it as a sampler in a
 * custom shader. */
#define AME_RP_TARGET_KIND_NONE (-1)
int rp_render_target_kind(int target);

/* change a pass's blend/depth/cull after creation (a fade to additive at
 * runtime, a UI that turns depth off when a panel opens). Each -1 leaves
 * that field unchanged; see ame_rp_pass_desc for the values. */
void rp_pass_state(int pass, int blend, int depth, int cull);

/* change a pass's depth COMPARE after creation. Same -1-means-unchanged rule
 * as rp_pass_state, and for the same reason: adding a field to a void setter
 * would silently change every existing call. */
void rp_pass_depthfunc(int pass, int func);

/* returns the pass handle (>= 0) or -1 (bad kind, second SHADOW/POST,
 * CUSTOM without sources, SHADOW with no/invalid src, shader failure). */
int rp_pass_create(const ame_rp_pass_desc *desc);

/* replace a pass's view matrix after creation (window resize, a HUD whose
 * px-space changes with the backbuffer). NULL restores "use the camera". */
void rp_pass_view(int pass, const float *view);

/* Bind a texture or render target to a sampler unit for THIS pass, so a
 * CUSTOM pass's own `uniform sampler2D` can read it.
 *
 * Without this an app-authored target could be created and drawn into but
 * never SAMPLED by a shader: the engine binds unit 0 (the batch texture) and,
 * when a SHADOW pass exists, keeps unit 1 for its own depth texture for the
 * life of the pass, and every other sampler uniform defaults to 0 - so an
 * app's `uniform sampler2D u_my_map;` silently read the sprite sheet.
 *
 * UNITS: 0 is the batch texture and is re-bound every pass; 1 is the engine
 * shadow (a pass that samples it gets what it always got); APP SAMPLERS START
 * AT 2. Binding below 2 is refused rather than silently overwritten, because
 * a sampler that changes what it points at mid-frame is a debugging session
 * with no error message.
 *
 * Survives frames: the binding is per PASS, re-applied on every draw of that
 * pass, so a target that is rebuilt must be re-bound by the app.
 * rp_pass_sampler(pass, -1, ...) clears a unit. */
void rp_pass_sampler(int pass, int unit, int tex);

/* What rp_pass_sampler last stored on that unit: a texture/target handle,
 * or -1 when unbound (also for a dead pass or an out-of-range unit). */
int rp_pass_sampler_ref(int pass, int unit);

/* change where a pass draws after creation. 0 or -1 restores the window.
 * Repeating
 * a pass's OWN target is allowed (it just keeps drawing there). A target that
 * was freed while a pass still names it RESETS that pass to the window and
 * logs once, because the alternative - a stale GL name - is a driver-defined
 * draw into a deleted framebuffer. */
void rp_pass_target(int pass, int target);

/* change a pass's clear mode after creation. `clear` takes an ame_rp_clear;
 * color is NULL to leave the colour unchanged, and depth < 0 to leave depth
 * unchanged. Same values as the descriptor.
 * ONLY MEANINGFUL FOR A PASS WITH A TARGET: a pass clear is applied on the
 * bind, and the bind clears app targets only - rp_begin_frame already cleared
 * the window. On a pass that draws to the window this is REFUSED with
 * AME_ERR_INVALID_ARGUMENT rather than stored where nothing reads it, because
 * accepting it returned err 0 and cleared nothing. INHERIT with color NULL and
 * depth < 0 asks for no change and is still accepted. The WINDOW's clear
 * the frame's: rp_frame_clear() / rp_frame_clear_mode() /
 * rp_frame_depth_clear(), or ame_rp_desc at init. */
void rp_pass_clear(int pass, int clear, const float *color, float depth);

/* select the pass subsequent pushes target (default: pass 0). Pushes to
 * SHADOW/POST or invalid handles are ignored (current pass kept). */
typedef struct {
    int pass;
} ame_rp_pass_frame;
void rp_pass_begin(const ame_rp_pass_frame *sel);

/* --- hot: one frame --------------------------------------------------------
 * rp_begin_frame: clear, reset the batch, and RESET THE FRAME MODE STATE:
 * the current pass goes back to pass 0, the lit stamp to 0, the stamped
 * normal to (0,0,1). Those are per-frame, so a frame is reproducible from
 * its own calls - select passes and set lit/normal INSIDE the frame, after
 * rp_begin_frame (state-audit.txt #1).
 * push sprites/quads into the current pass (z/layer order stable within
 * a texture page, per pass).
 * rp_end_frame: upload once, draw every pass in draw order (ranges grouped
 * by texture: few draw calls).
 */
void rp_begin_frame(void);
void rp_end_frame(void);

/* Set the frame-wide blending while a frame is being built. rp_init owns the
 * starting value (ame_rp_desc.blend); this lets an app flip to additive for
 * the particle burst and back for the sprites, INSIDE one frame, without a
 * second pass. -1 leaves it unchanged. Takes effect for the rest of the
 * frame's passes that inherit, so a pass with its own .blend is unaffected.
 *
 * Reset to the descriptor's value by rp_begin_frame, because a frame has to
 * be reproducible from its own calls (state-audit.txt #1): a blend left set
 * by one frame must not silently change the next. */
void rp_frame_blend(int blend); /* AME_RP_BLEND_* ; -1 == no change */

/* A rect in WORLD space. WORLD IS world_y_up (coords.txt): x,y is the
 * rect's LOWER-LEFT corner and w,h extend +x/+y. UVs stay in the image's own
 * (top-down) order - the sprite push maps them so textures render upright.
 * Screen-space (px_y_down) drawing uses rp_push_sprite_screen instead.
 *
 * THIS IS NOT A 2D-ONLY TYPE. It emits a world-space quad, which is exactly
 * what a 3D camera projects - the only 2D-specific things in the path are the
 * ortho camera and the px_y_down flip in rp_push_sprite_screen. Mixed 2D/3D
 * is therefore the normal case, not a special one: 2D content ignores z (or
 * uses it as depth), and 3D content can push sprites as billboards.
 *
 * .z depth in world units. Default 0 == "use layer only". A non-zero z is
 * how a sprite belongs to 3D geometry instead of floating in front of it: the
 * quad is placed at that depth and depth-tested against the world. Keeping it
 * separate from .layer matters because layer is a SORT KEY (0.001 world units
 * per layer, used to make draw order stable) and z is a POSITION - conflating
 * them means a UI sprite at layer 30 sits 3 cm from the camera and clips
 * through anything closer.
 *
 * .rot radians, counter-clockwise, about the rect's CENTRE. 0 == the
 * axis-aligned rect above, bit for bit: the sin/cos path is not taken at all,
 * so every existing call site renders exactly as before. Rotation exists
 * because a game needs spinning sprites, and because rotated UI (a tilted
 * panel, a knob) is a UI requirement, not a game one - text has it too, via
 * ame_text_draw_arg.angle.
 *
 * .w may be NEGATIVE (or .h), which mirrors the rect: this is the sprite-flip
 * without a second texture, and it works with rotation. */
typedef struct {
    int tex;
    float x, y, w, h;
    float u0, v0, u1, v1;
    float tint[4];
    float layer;
    float z;            /* world depth; 0 == layer-driven (unchanged) */
    float rot;          /* radians CCW about the centre; 0 == axis-aligned */
} ame_rp_sprite;
void rp_push_sprite(const ame_rp_sprite *s);
/* Bulk sprite push for a homogeneous run: ONE texture and ONE sort layer
 * for the whole run (tilemaps, glyph rows, sprite sheets). rects[i] uses
 * x, y, w, h, u0, v0, u1, v1, tint and (optionally) z exactly as
 * rp_push_sprite would; its tex, layer and rot fields are ignored (the
 * run never rotates). The batch result is BYTE-IDENTICAL to n calls of
 * rp_push_sprite with those fields filled in, in the same order - the
 * per-sprite validation, texture lookup and sort-key computation happen
 * once for the run instead of n times.
 * Returns the number of quads actually pushed (0..n): if the batch fills
 * mid-run, the tail is dropped, AME_ERR_BATCH_FULL is set ONCE, and the
 * return counts what landed. */
int rp_push_sprite_run(int tex, float layer, const ame_rp_sprite *rects,
                       int n);
/* Same struct, but x,y is the px_y_down TOP-LEFT in WINDOW pixels (the
 * natural authoring space for HUD/editor/UI): converted to world_y_up
 * here, once, through the current camera. */
void rp_push_sprite_screen(const ame_rp_sprite *s);
/* single triangle (batched; emitted as a quad with a degenerate 2nd tri) */
typedef struct {
    int tex;
    float p0[3], p1[3], p2[3];
    float u0, v0, u1, v1;
    float tint[4];
    float layer;
} ame_rp_tri;
void rp_push_tri(const ame_rp_tri *t);
/* 3D/general: explicit corners in world space (column order: p0..p3 CCW) */
typedef struct {
    int tex;
    float p0[3], p1[3], p2[3], p3[3];
    float u0, v0, u1, v1;
    float tint[4];
    float layer;
} ame_rp_quad;
void rp_push_quad(const ame_rp_quad *q);
/* DSDF text glyph quad (text module only): stamps the nrm.y marker.
 * Meaningful only in a DSDF pass (pushes target the current pass). */
void rp_push_text_quad(const ame_rp_quad *q);

/* textures: small integer ids into a static registry. Ids are allocated from
 * the LOWEST FREE SLOT, so a freed id is handed out again by a later
 * rp_load_texture or rp_render_target: what bounds an app is how many textures
 * it holds at once, not how many it has ever loaded. The corollary is that an
 * id kept across a free can name a LATER resource instead of being refused -
 * re-read ids after freeing. Slot 0 is the engine's white texture and is never
 * an app id. rp_caps()->live_textures reports how many slots are in use.
 * comps == 1 uploads as COVERAGE (white RGB + coverage alpha,
 * CPU-expanded; WebGL2 has no swizzle) - the hires text path;
 * comps 3/4 are plain RGB/RGBA. */
int  rp_load_texture(const uint8_t *pixels, int w, int h, int comps,
                     bool nearest_sampling);
/* DATA, not colour: distance fields, coverage masks, lookup tables. The
 * bytes are never sRGB-decoded whatever .srgb says (docs/text.txt and
 * docs/color.txt: the DSDF/pixel atlases are data). The engine's own
 * text atlases go through this; an app with normal maps or other data
 * textures must too when .srgb is on. Same signature as
 * rp_load_texture on purpose - one call site, one flipped meaning. */
int  rp_load_texture_linear(const uint8_t *pixels, int w, int h, int comps,
                            bool nearest_sampling);
/* Iteration path: decode an image file with the vendored stb_image decoder,
 * force RGBA8, upload, and free the CPU pixels. Returns a texture id or -1;
 * the shipping bake-to-C path still uses rp_load_texture directly. */
int  rp_load_texture_file(const char *path, bool nearest_sampling);
/* Delete the texture and RETURN ITS REGISTRY SLOT: the id can be handed out
 * again by the next load. id 0 (the engine's white texture) and any id that is
 * not live are ignored. A render target may be freed here too - it delegates to
 * rp_free_render_target, which also resets any pass still naming it. */
void rp_free_texture(int id);
bool rp_texture_size(int id, int *w, int *h);
/* DSDF (densely sampled distance field) text atlas parameters - call
 * once after loading the DSDF font texture (see text_init_dsdf). */
typedef struct {
    float range;
    int w, h;
} ame_rp_dsdf_atlas;
void rp_set_dsdf_atlas(const ame_rp_dsdf_atlas *a);
/* Update an existing texture in place (same id/dims/format) - the
 * dynamic-texture path for software-shaded content (a CPU raymarcher
 * uploading each frame, video frames later). false on mismatch. */
bool rp_update_texture(int id, const uint8_t *pixels, int w, int h, int comps);
/* 1x1 white, always id 0. Handle 0 is RESERVED: it is the engine's, it is
 * never an app texture or render target, and rp_free_texture(0) is ignored. */
int  rp_white_texture(void);

/* world_y_up px of the current view's TOP-LEFT corner (ortho camera only).
 * The _y_up suffix matters: the world's lower-left is a different point
 * (camera_world_origin_y_up), and screen space is y-DOWN (coords.h). */
void rp_screen_origin_y_up(float *ox, float *oy);

/* --- forward lighting (the LIT pass; single pass per pass) -----------------
 * Geometry is lit only when pushed between rp_set_lit(1) and
 * rp_set_lit(0); UI/text/billboards stay unlit and byte-identical.
 * rp_set_normal stamps the normal used by the Lambert term (per-push,
 * like a tint). Defaults (lit=0, no lights) reproduce the unlit look
 * exactly. dir = the direction the light TRAVELS. range <= 0 disables
 * the point light. Lighting uniforms only affect the LIT pass. */
void rp_set_lit(int on);
void rp_set_normal(const float n[3]);
typedef struct {
    float dir[3];
    float col[3];
    float amb[3];
} ame_rp_light;
void rp_lighting(const ame_rp_light *l);
typedef struct {
    float pos[3];
    float col[3];
    float range;
} ame_rp_point_light;
void rp_point_light(const ame_rp_point_light *l);
void rp_lighting_off(void);

/* --- Cooked / imported geometry in the batch -------------------------------
 * ONE mesh type, TWO sources (levels.txt "STATIC GEOMETRY - TWO PATHS,
 * ONE MESH TYPE"): tools/assimp2c.c bakes models to C arrays at BUILD
 * time (ship/CI/web), and ame_obj_load_file parses a .obj at runtime
 * (dev iteration + hot reload). Both fill ame_mesh_vert + an unsigned
 * index list, so both arrive here unchanged. verts are interleaved
 * pos xyz / nrm xyz /
 * uv (matches ame_mesh_vert). xform = optional column-major 4x4
 * (ame_m4) applied to positions; normals rotate by the upper 3x3.
 * Per-vertex normals pair with rp_set_lit(1). Returns tris pushed.
 * ame_mesh_vert and the index list live in ame/mesh.h so the loaders
 * (obj, assimp2c) and this entry point share one type. */
typedef struct {
    int tex;
    const ame_mesh_vert *verts;
    int vert_count;
    const unsigned int *idx;
    int idx_count;
    const float *xform; /* optional column-major 4x4, NULL = identity */
    float tint[4];
    float layer;
} ame_rp_mesh;
int rp_push_mesh(const ame_rp_mesh *m);

/* --- directional shadow map (the SHADOW pass module) -----------------------
 * rp_pass_create(SHADOW) with src = the lit pass; rp_shadow() arms it
 * for THIS frame: the source pass's batch is drawn once more,
 * depth-only, through an ortho light camera (dir = the direction the
 * light TRAVELS - same convention as rp_lighting; ortho box side
 * 2*extent centered at center). CASTERS are the lit geometry
 * (rp_set_lit); unlit UI/text never casts and never receives. The lit
 * pass removes only the DIFFUSE direct term inside shadow (3x3 PCF,
 * slope-scaled bias); ambient/point light stay. With shadows off - or
 * on unlit pixels - output is BIT-IDENTICAL to the no-shadow path
 * (the shader subtracts v_diff*(1-shadow), i.e. zero). NULL (or
 * extent <= 0) disarms. */
typedef struct {
    float dir[3];
    float center[3];
    float extent;
} ame_rp_shadow;
void rp_shadow(const ame_rp_shadow *s);
void rp_shadow_off(void);

/* --- post pass (the POST pass module) --------------------------------------
 * The frame renders into an offscreen RGBA8 scene target (same clear,
 * same depth config) and a tiny compose program (one fullscreen
 * triangle, no depth, no blend) draws it into the default framebuffer
 * with: tint multiply + radial vignette (+ later effects chained
 * here). Identity settings (tint 1, vignette 0) are PIXEL-EXACT with
 * the direct path (test-proven). Effects are cheap uniforms, so they
 * may be set per frame. */
typedef struct {
    float tint[3];
    float vignette; /* 0 = off .. ~0.5 strong */
} ame_rp_post;
void rp_post(const ame_rp_post *p);

/* screenshot for golden tests: RGBA8 bottom-up rows flipped to top-down */
/* Display-space bytes: with .srgb on, the store holds sRGB-encoded
 * values and this returns them unchanged (docs/color.txt). */
bool rp_read_pixels(uint8_t *rgba_out, int w, int h);

/* diagnostics */
/* The caps this session actually runs with - resolved once by rp_init, never
 * changing afterwards, EXCEPT live_textures, which is live state and changes
 * with every load and free. Zero fields before the first rp_init. Useful for an
 * app that lets the user pick quality at startup and wants to report what it
 * got, and for telling "the registry is full" apart from "the registry is full
 * of slots I already freed". */
typedef struct {
    int passes;     /* usable pass slots (desc.max_passes, or 8) */
    int textures;   /* texture registry size (desc.max_textures, or 32) */
    int layers;     /* distinct sort layers (desc.max_layers, or 256) */
    int live_textures; /* registry slots holding a live texture or render target
                        * RIGHT NOW, including slot 0 (the engine's white
                        * texture). rp_load_texture and rp_render_target refuse
                        * with AME_ERR_TEXTURE_LIMIT once this reaches
                        * .textures, and freeing brings it back down. */
    /* --- compute (docs/compute.txt) ------------------------------------
     * DESKTOP-ONLY. true only when the live context both exports the compute
     * entry points and reports a usable SSBO/work-group ceiling; never
     * assumed from a version string, because drivers cannot lie about a
     * symbol they fail to export. false on WebGL2 (capped at GLES 3.0 by
     * spec), on macOS (Apple caps at GL 4.1) and on GLES 3.0 devices.
     *
     * An app that wants compute on every platform keeps its CPU path and
     * branches on this flag - which is the intended shape, because the CPU
     * implementation already exists and is the reference the GPU one must
     * agree with. Nothing is emulated. */
    bool compute_available;
    int  compute_gl_major;      /* what the driver actually gave, not what
                                 * rp_init asked for (a 3.3 request commonly
                                 * resolves to 4.5) */
    int  compute_gl_minor;
    int  compute_ssbo_bindings; /* usable SSBO binding points; 0 when absent */
    int  compute_max_work_groups; /* smallest of the three work-group-count
                                   * limits; 0 when absent */

    /* DEPTH-STATE TRAFFIC, cumulative since rp_init, counted in EVERY build
     * (issue #3). The renderer shadows the driver's depth mask and compare so
     * it never has to ASK for them (glGetBooleanv(GL_DEPTH_WRITEMASK) ~13 ms
     * and glGetIntegerv(GL_DEPTH_FUNC) ~62 ms, measured on a browser WebGL
     * context). The shadow was originally worth only the queries it replaced:
     * every write went to the driver anyway, so it avoided zero calls.
     *
     * depth_state_calls counts requests, depth_state_skips counts the ones the
     * shadow answered without touching the driver. They exist so that a TEST
     * can assert the skip: tests/test_render.c drives a pass twice with
     * identical depth state and requires the second to cost nothing, which
     * fails if the compare is ever removed. Before these were exposed the only
     * evidence was a manual run under -DAME_RP_STATE_STATS, i.e. a number
     * nobody could reproduce - the reason they are unconditional now. */
    unsigned long depth_state_calls;
    unsigned long depth_state_skips;
} ame_rp_caps;
const ame_rp_caps *rp_caps(void);

int  rp_draw_calls_last_frame(void);
int  rp_quads_last_frame(void);

/* --- compute passes (docs/compute.txt) -----------------------------------
 * DESKTOP-ONLY, and gated on rp_caps()->compute_available. Nothing here is
 * emulated: on a platform without compute every call below refuses with
 * AME_ERR_UNSUPPORTED and the app keeps its CPU path. The intended shape is
 * DUAL IMPLEMENTATION - the CPU version already exists and is the reference,
 * so the GPU one is only trusted where the two agree (see the golden gate).
 *
 * WHAT A COMPUTE PASS IS FOR HERE: object transform and other per-object
 * state mutation that would otherwise be a CPU loop. It reads and writes
 * STORAGE BUFFERS, not the quad batch - the batch is the draw path and is
 * unchanged by any of this.
 *
 * INTEGER STATE IS THE RECOMMENDED REPRESENTATION for anything that has to
 * stay reproducible. Integer arithmetic in a shader is exact: the same
 * integers in give the same integers out on every driver, which floating
 * point does not guarantee (a driver may fuse, reorder or use different
 * intermediate precision). The engine's determinism contract therefore holds
 * for GPU logic that is written in fixed point; it does not hold for raw
 * shader floats, and no amount of testing will make it.
 *
 * TRACKING GPU STATE: rp_compute_read_back() is the observation point.
 * Between dispatches the CPU can read the whole buffer - the state is not
 * trapped on the GPU. Dumping it next to a CPU reference run is what makes a
 * GPU logic divergence a diff instead of a mystery. */

typedef struct {
    int    count;        /* elements to process; must be <= the buffer's */
    /* The transform is applied per element by the app's own shader. The
     * engine does not interpret it - it only owns the buffer and the
     * dispatch - so a compute pass can carry any per-object state, not just
     * a matrix. */
    /* 1-D DISPATCH ONLY. rp_compute_run dispatches (groups, 1, 1), so a kernel
     * that wants a 2-D domain must index 1-D: `x = i % W; y = i / W` with
     * local_size_x only. A kernel declaring `local_size_x = 16, local_size_y =
     * 16` and a group_count of 16 therefore covers 16 groups x 16 invocations =
     * 256 work items, NOT 16x16 pixels - measured, which is why a 64x64 image
     * fill wrote only its first row band while reporting success. Making the
     * dispatch 2-D is a descriptor change, not a kernel change; until then this
     * field and `count` describe X only. */
    unsigned block_x;    /* workgroup size; 0 => 64 (a sane default that is
                          * a divisor of the common maxima) */
    /* OPTIONAL SECOND DIMENSION. 0 (the default) leaves the dispatch exactly as
     * it was - (group_count or count-derived, 1, 1) - so every kernel written
     * before this field behaves identically.
     *
     * Nonzero says "this is a 2-D dispatch" and gives the WORKGROUP HEIGHT. The
     * grid is then (group_count, group_count_y, 1) and the kernel declares
     * local_size_x AND local_size_y, reading gl_GlobalInvocationID.xy.
     *
     * THE GRID IS STATED, NOT DERIVED, and that is the whole point. `count` is a
     * total, so the old API could only flatten a 2-D kernel (x = i % W; y = i/W).
     * Written the natural way instead - local_size 16x16, group_count 16 - the
     * dispatch covered 16 groups x 16 invocations = 256 work items, which is
     * 16x16 PIXELS only if you assume one pixel per invocation and the grid
     * happens to be square. Measured, a 64x64 image fill wrote its first row
     * band and nothing else, and reported SUCCESS, because a half-covered grid
     * was never an error.
     *
     * Deriving the grid from `count` cannot fix that: a total does not say how
     * wide the data is. So the caller states both axes, exactly as
     * glDispatchCompute does, and nothing is inferred:
     *
     *     block_x x block_y      invocations per workgroup
     *     group_count            workgroups along X
     *     group_count_y          workgroups along Y  (requires block_y != 0)
     *
     * A shape past the device's workgroup limit is REFUSED rather than clamped:
     * a partially-covered grid is the same silent-empty-output failure this
     * field exists to prevent. group_count_y MAY exceed the per-axis group
     * limit - the engine refuses it with the limit named rather than quietly
     * dropping the overflow. */
    unsigned block_y;
    unsigned group_count;/* dispatch exactly this many groups; 0 => derive from
                          * count and block_x. Stating it is how an app keeps
                          * the dispatch INDEPENDENT of any timing decision,
                          * which is what makes the result reproducible.
                          * With block_y != 0 this is the X axis of the grid. */
    unsigned group_count_y; /* 2-D only: workgroups along Y. Read ONLY when
                             * block_y != 0; a nonzero value with block_y == 0
                             * is refused rather than ignored, because a caller
                             * that set it meant to get a 2-D dispatch. */
    /* OPTIONAL TEXTURE OUTPUT. 0 = none (every pre-existing kernel). Otherwise
     * the texture `out_tex` is bound as an IMAGE at binding point 1, so a
     * kernel can generate image data where a sampler reads it:
     *
     *     layout(rgba8, binding = 1) uniform image2D Dst;
     *     ... imageStore(Dst, ivec2(x, y), value);
     *
     * Without this a kernel could only fill a BUFFER, which is why "generate
     * the texture on the GPU" was not possible before it existed. Binding 1
     * and not 0 keeps every existing kernel working: binding 0 stays the
     * state buffer they already assume.
     *
     * image_format is GL_RGBA32F (0x8814) or GL_RGBA8 (0x8058) and must match
     * the texture's internal format or the driver refuses the bind. */
    int      out_tex;
    int      image_format;
    /* OPTIONAL INT UNIFORMS, set as u0, u1, u2... in order.
     *
     * A kernel that processes "W by H" or "N elements" has to be TOLD those
     * numbers, and before this existed there was no way to tell it: a declared
     * `uniform int W;` was simply 0, every invocation returned early, and the
     * dispatch reported success. (Measured: a 64x64 image-fill kernel wrote
     * nothing for exactly that reason.) Zero is a legal loop bound, so this is
     * not a mistake a test catches by looking for an error - it produces a
     * correctly-sized, silently empty result.
     *
     * Ints only, deliberately: every dispatch shape so far is a count, a size or
     * an index, and a float uniform would reintroduce the vendor-dependent
     * rounding that the integer state format exists to avoid. */
    int      uniforms[6];
    int      uniform_count;   /* how many of `uniforms` to set; 0 = none */

    /* OPTIONAL SECOND BUFFER, bound at SSBO binding 2. 0 = none.
     *
     * `buf` (binding 0) is the state a kernel READS AND WRITES. A kernel that
     * PRODUCES geometry needs a buffer it only writes - the packed-quad stream
     * the draw path then takes - while still reading simulation state from
     * binding 0. Without a second binding the only ways to do that were to
     * trample the state buffer or to stage the output through the CPU, and the
     * second is exactly the per-frame readback this descriptor exists to avoid.
     *
     *     layout(std430, binding = 2) buffer Out { uint v[]; };
     *
     * Must differ from `buf`: two names for one buffer at two binding points is
     * refused, because the GLSL program sees two distinct objects and an
     * in-place read-modify-write through both is undefined.
     *
     * Binding 2 (not 1) because 1 is already the optional image (see out_tex),
     * and shifting that would silently rebind every existing image kernel. */
    int      out_buf;
} ame_rp_compute_desc;

/* Create a storage buffer holding `bytes`. Returns a handle > 0 or -1.
 * The handle is independent of the texture registry: a storage buffer is not
 * a texture and must never be sampled. */
int  rp_compute_buffer(size_t bytes);
/* Upload/replace CPU data. Fails loudly on a size mismatch. */
bool rp_compute_write(int buf, const void *data, size_t bytes);
/* Read the buffer back to the CPU. THIS is the tracking hook: it is a full
 * pipeline sync, so it is for debugging, golden comparison and one-off
 * initialisation - not for per-frame feedback, which would cost more than
 * the CPU loop being replaced. */
bool rp_compute_read_back(int buf, void *out, size_t bytes);
bool rp_compute_buffer_size(int buf, size_t *bytes);
void rp_compute_buffer_free(int buf);

/* Run `program` over the buffer. `program` is GLSL compute source; the
 * engine prepends the version line the live context needs and binds `buf` at
 * binding point 0 as a std430 SSBO, so a kernel starts
 *
 *     layout(local_size_x = 64) in;
 *     layout(std430, binding = 0) buffer State { int v[]; };
 *     void main() { ... }
 *
 * Returns AME_ERR_UNSUPPORTED when compute is not available (the CPU path
 * stays the answer), AME_ERR_INVALID_ARGUMENT on a bad descriptor, or the
 * shader compile/link error. The program is compiled once per distinct
 * source pointer and cached. */
/* `buf` is the state buffer bound at SSBO 0. It may be 0 WHEN .out_tex names a
 * live texture: a kernel that only produces pixels has no state to hold, and
 * requiring a dummy buffer would make every texture generator allocate, bind
 * and free one that is never read. With no image output `buf` is mandatory. */
ame_error_code rp_compute_run(const ame_rp_compute_desc *desc,
                              const char *program, int buf);

/* --- compute-side geometry (docs/compute_geometry.txt) -------------------
 * Expand quads into vertices ON THE GPU. This is the smallest useful version
 * of "geometry from a compute pass": the app owns the output buffer and the
 * draw path is untouched, so nothing about frame ordering changes.
 *
 * DESKTOP-ONLY, same capability as rp_compute_run: refuses with
 * AME_ERR_UNSUPPORTED where compute does not exist, and the C expansion stays
 * the answer there. The engine's own quad expansion is the reference this must
 * agree with, which is how the test is written.
 *
 * INTEGER POSITIONS. .pos and .half are in 1/256 px and .ang indexes a 64-step
 * 16.16 sin/cos table, because a driver's sinf/cosf is allowed to differ in the
 * last bits between vendors. Fixed point is what makes "the GPU result equals
 * the C result" an exact comparison instead of a tolerance, which is the whole
 * reason this is testable at all.
 *
 * The kernel is baked with the engine (shaders/geom_expand.comp), so the
 * four-corner rule and the vertex layout exist once, not once per app. */
typedef struct {
    int32_t pos[2];   /* centre, 1/256 px units */
    int32_t half[2];  /* half extents, 1/256 px units, non-negative */
    int32_t ang;      /* rotation index, 0..63 (1/64 turn steps) */
    int32_t layer;    /* sort layer */
    int32_t lit;      /* 0 unlit, 1 lit */
    int32_t col[4];   /* 0..255 per channel */
    float   uv[4];    /* u0, v0, u1, v1 */
} ame_rp_compute_quad;

/* Expand `count` quads into `out_buf`. The buffer must hold count*4 vertices
 * at the kernel's stride of 7 floats (pos.xyz, uv.xy, layer, lit) - checked
 * here, so an undersized buffer is refused rather than silently overflowed.
 * `block_x` must be 0 or 64 and 0 means 64: the kernel is compiled with
 * local_size_x = 64, so any other value is REFUSED rather than approximated.
 * (The first version divided the dispatch by block_x anyway, which silently
 * under-dispatched - a 200-quad batch with block_x = 128 expanded 128 quads and
 * returned AME_ERR_OK.) Returns AME_ERR_OK, AME_ERR_UNSUPPORTED when compute is
 * absent, or AME_ERR_INVALID_ARGUMENT for a bad descriptor/handle/size. */
ame_error_code rp_compute_geometry_quad(const ame_rp_compute_quad *quads,
                                        int count, int out_buf,
                                        unsigned block_x);

/* The same expansion, written in the BATCH'S OWN vertex layout: 11 four-byte
 * slots per vertex, 44 bytes, exactly sizeof(rp_vertex) minus nothing - the
 * colour is packed r|g<<8|b<<16|a<<24 into slot 8, layer and lit are slots 9
 * and 10. Use this when the result is going to be DRAWN.
 *
 * TWO OUTPUT LAYOUTS, ON PURPOSE. The 14-float form above exists so a test can
 * compare the kernel to a C reference field by field and read it back for
 * debugging. It is NOT drawable: 56 bytes per vertex is not the batch stride,
 * and no push path accepts it. Before this packed form existed the pass ended
 * at the buffer - geometry ON the GPU in the sense of bytes sitting there, with
 * nothing able to draw them - which is the gap this function closes.
 *
 * out_buf must hold count * 4 * 44 bytes. Feed the result to
 * rp_push_gpu_geometry(), which copies it into the batch on the device. */
ame_error_code rp_compute_geometry_quad_packed(const ame_rp_compute_quad *quads,
                                               int count, int out_buf);

/* Push `quad_count` quads' worth of ALREADY-EXPANDED, ALREADY-PACKED geometry
 * from a compute buffer into the batch, on the GPU.
 *
 * This is the consumer the geometry pass was missing: the buffer it fills is the
 * first kernel output the engine can DRAW. The expansion AND the packing happen
 * on the GPU; the finished vertices then enter the batch.
 *
 * IT IS NOT A ZERO-COPY PATH, and the reason is recorded here rather than
 * discovered later: rp_end_frame gathers the whole batch into a CPU staging
 * array and re-uploads the VBO every frame, because the sorted draw order is
 * decided on the CPU. A device-side copy into the VBO would be overwritten
 * before it was drawn - measured, the first version of this function did exactly
 * that and drew nothing. Making the path zero-copy means teaching the sort about
 * GPU-resident slots first (docs/compute_geometry.txt, item 2). Until then this
 * entry point costs one transfer and saves the expansion and packing, which is
 * the part that is genuinely on the GPU.
 *
 * The buffer must be one filled by rp_compute_geometry_quad_packed - a 14-float
 * buffer is refused by size, because reading it as batch vertices would shear
 * every vertex after the first.
 *
 * The sort keys are per quad and come from here, not from the kernel: `tex` and
 * `layer` are draw decisions, and a compute pass has no business deciding render
 * order. Returns quads queued, or 0 with the error set (no room in the batch is
 * AME_ERR_BATCH_FULL and queues NOTHING, so a truncated mesh cannot be drawn
 * under a success return). */
int rp_push_gpu_geometry(int quad_buf, int quad_count, int tex, float layer);

/* The same, but taking quads [first_quad, first_quad + quad_count) from the
 * buffer, so ONE kernel-written stream can be pushed as SEVERAL draws with a
 * different texture each.
 *
 * This is not a convenience. A texture is a property of the PUSH, not of a quad:
 * rp_push_gpu_geometry binds one texture for everything it copies, so a kernel
 * that writes nine textured bodies into one buffer could otherwise only draw them
 * with a single texture - and per-quad texture indices are exactly what the
 * packed vertex layout does NOT carry (the batch stores the texture per QUAD, and
 * a GPU-pushed range is one batch run). Pushing sub-ranges keeps the device-side
 * copy while letting each body keep its own image.
 *
 * rp_push_gpu_geometry(b, n, t, l) == rp_push_gpu_geometry_at(b, 0, n, t, l). */
int rp_push_gpu_geometry_at(int quad_buf, int first_quad, int quad_count,
                            int tex, float layer);

/* --- the batch sort, expressed as a pipeline --------------------------------
 * docs/compute_geometry.txt prerequisite (b): "the sort moves, or the kernel
 * learns it." rp_sort_batch_run() is the sort as a SEQUENCE OF PASSES rather
 * than a single opaque favour the draw path does privately at present time.
 *
 * WHY THIS IS A PIPELINE AND NOT A FUNCTION. A counting sort is separable:
 *
 *     phase 1  COUNT    histogram keys into buckets            (order-free)
 *     phase 2  SCAN     exclusive prefix sum over the buckets      (a SCAN)
 *     phase 3  SCATTER  place each key at starts[key]++            (sequential)
 *
 * Phase 1 has no ordering dependency at all, so it is memory-bound and moves to
 * a kernel unambiguously. Phase 2 is a scan, the classic GPU primitive. Phase 3
 * is SEQUENTIAL BY CONSTRUCTION: several keys in one bucket must take distinct
 * slots in ARRIVAL order, and that arrival order is what makes the sort stable.
 * Any parallel scatter with unordered writes silently shuffles quads that share
 * a key.
 *
 * That last point is not theoretical, and it is why this module exists in this
 * shape: WITHIN A BUCKET, ORDER CHANGES THE PIXELS. Two translucent quads that
 * share a texture and a layer differ only in arrival order, and swapping them
 * changes what the blend produces. The sort is therefore required to be STABLE,
 * and a GPU scatter that is not ordered is not a sort here - it is a shuffle
 * that looks correct on opaque geometry and fails on the frame that adds
 * transparency.
 *
 * So the pipeline is exposed one phase at a time. The engine runs whichever
 * phases the capability allows and the CPU runs the rest; correctness does not
 * depend on how many of them moved. rp_sort_batch_caps() reports that split, so
 * an app can log it rather than guess.
 *
 * IT IS ALSO SIZED BY THE APP. Nothing here allocates from a compiled-in
 * number: the workspace is rp_sort_batch_prepare(count, bucket_count), so an app
 * that only ever sorts 200 quads into 40 buckets does not pay for 65 537.
 */
typedef struct {
    bool count_on_gpu;   /* phase 1 runs as a kernel */
    bool scan_on_gpu;    /* phase 2 runs as a kernel */
    bool scatter_on_gpu; /* phase 3 runs as a kernel - ALWAYS false for now */
    int  workspace_bytes;/* what prepare() allocated; 0 before it runs */
    /* The element ceiling this build was compiled with, so an app can size its
     * batches against the REAL number instead of a documented guess. A cap you
     * cannot read is a cap you discover by being refused. */
    int  max_elements;
} ame_rp_sort_caps;

/* Report what the sort can do on this device. Before prepare() everything is
 * false and the bytes are 0 - the honest answer for "nothing is allocated". */
ame_rp_sort_caps rp_sort_batch_caps(void);

/* Allocate the sort workspace for `count` elements over `bucket_count` buckets.
 * Returns AME_ERR_OK, AME_ERR_INVALID_ARGUMENT on a nonsense size, or
 * AME_ERR_OUT_OF_MEMORY. Calling it again with the same sizes is a no-op, so it
 * is safe to call every frame; a LARGER request grows the workspace.
 *
 * The workspace cap is the app's: RP_SORT_MAX_ELEMENTS bounds it and is
 * overridable at compile time, so an app that needs more states it rather than
 * hoping. A request past the cap is refused with the cap named - a sort that
 * quietly processed the first half of the batch would be the same class of
 * silent-empty-result bug the 2-D dispatch work removed. */
ame_error_code rp_sort_batch_prepare(int count, int bucket_count);

/* Release the workspace. Safe to call at any time, and required before
 * rp_shutdown() for a clean leak report. */
void rp_sort_batch_release(void);

/* Run phases 1-2 and write the bucket STARTS, so a caller can scatter without
 * running them again: starts[key] is the first output slot for `key`, and
 * `buckets` receives how many buckets were non-empty.
 *
 * The scatter itself is deliberately NOT here. It is the one phase whose
 * ordering requirement a kernel cannot honour today (see above), so exposing it
 * as a GPU call would be exposing a wrong answer with a green light next to it.
 */
ame_error_code rp_sort_batch_count(const uint32_t *keys, int count,
                                   uint32_t *starts, int bucket_count);

/* PHASE 2 ON ITS OWN: turn the counts from rp_sort_batch_count() into offsets,
 * in place. Afterwards starts[k] is the first output slot for bucket k and
 * starts[bucket_count - 1] + counts[last] == count.
 *
 * WHY IT IS A SEPARATE CALL. rp_sort_batch_count() leaves counts, not offsets,
 * and that split is deliberate: a caller that wants a histogram wants counts,
 * and a caller that wants to scatter wants offsets. Folding the scan in would
 * take the count away and force every histogram user to subtract.
 *
 * It runs as THREE dispatches where compute exists (see the kernels), and as one
 * ascending loop where it does not - the same arithmetic, so the two agree bit
 * for bit. ame_rp_sort_caps.scan_on_gpu reports which one happened.
 *
 * The three-dispatch shape is not an accident of convenience: GLSL has no
 * global barrier, so a single dispatch cannot order "everyone writes their block
 * total" before "one workgroup reads all the block totals" - detailed above the
 * kernel sources. */
ame_error_code rp_sort_batch_scan(uint32_t *starts, int bucket_count);

#ifdef __cplusplus
}
#endif

#endif /* AME_RENDER_H */
