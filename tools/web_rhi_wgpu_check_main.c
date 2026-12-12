/* tools/web_rhi_wgpu_check_main.c - the rhi_wgpu backend's gate probe
 * (#241): drive its RESOURCE layer (W3b.1) and its RASTER layer
 * (W3b.2b) under the node mock.
 *
 * The shape IS the bootstrap's future bring-up (app_web.c, W3c):
 * SDL_MAIN_USE_CALLBACKS, kick rhi_start(window) in AppInit, poll
 * rhi_ready() across iterations (a WebGPU device only exists after the
 * host's event loop has turned - a C busy-wait can never see it), then
 * run the engine-side work once the backend is up.
 *
 * Asserted here, all through rhi.h's vocabulary (never raw wgpu):
 *   - bring-up: start -> ready -> init, caps sane;
 *   - buffers: create (vertex/index/storage shapes), update, copy;
 *   - textures: RGBA8 / sRGB / DEPTH24 create + upload + params;
 *   - targets: COLOR / COLOR_DEPTH / DEPTH_ONLY assembly + complete;
 *   - fences: the token cycle is harmless;
 *   - shaders/programs: WGSL modules, the two-phase link, the
 *     //ame-reflect uniform map (bindings, not declaration order), an
 *     empty log on success;
 *   - the raster layer: create-time vertex capture, offscreen draws
 *     (lazy pass + pipeline + bind group + uniform ring), a mid-pass
 *     clear, a partial-mask clear draw, the pipeline cache's miss and
 *     hit paths, the offscreen blit;
 *   - the surface: a target-0 draw and a blit to target 0, each
 *     presented (the runner counts configure/acquire/pass/submit);
 *   - compute: a storage buffer and image2d in the //ame-reflect map,
 *     linked as a compute-only program, bound by GL slot number, and
 *     dispatched through a compute pass; raster dispatch is refused;
 *   - orientation deltas: a GL-convention viewport and a sub-rect
 *     upload with distinguishable rows are driven here; the runner
 *     asserts the mock's mapped SetViewport values and REVERSED rows;
 *   - honest refusals: readback and a blit FROM the surface report
 *     AME_ERR_UNSUPPORTED (an absent feature must be ABSENT, not a
 *     stub that lies). */
#include <SDL3/SDL.h>
#define SDL_MAIN_USE_CALLBACKS
#include <SDL3/SDL_main.h>

#include <ame/error.h>

#include "internal/rhi.h"

#include <stdio.h>
#include <string.h>

static SDL_Window *window;
static int checks, failed, done;
static int rb_target, rb_phase;          /* the two-phase readback */
static unsigned char rb_shot[8 * 8 * 4];
static char report[4096];

static void ok(const char *name, int cond) {
    checks += 1;
    if (cond) {
        snprintf(report + strlen(report), sizeof report - strlen(report),
                 "ok  %s\n", name);
    } else {
        failed += 1;
        snprintf(report + strlen(report), sizeof report - strlen(report),
                 "FAIL %s\n", name);
    }
}

static void run_checks(void) {
    const rhi_caps *c = rhi_get_caps();
    ok("caps: no persistent maps (the core takes its subdata path)",
       c->vbo_storage_mode == 0);
    ok("caps: compute", c->compute);
    ok("caps: image load/store", c->compute_images);
    ok("caps: buffer copy", c->buffer_copy);
    ok("caps: max texture sane", c->max_texture >= 256);

    int vbo = rhi_buffer_create(4096, RHI_USAGE_STATIC);
    int ibo = rhi_buffer_create(256, RHI_USAGE_INDEX);
    int ssbo = rhi_buffer_create(1024, RHI_USAGE_STORAGE | RHI_USAGE_DYNAMIC);
    ok("buffers create (vertex/index/storage)", vbo && ibo && ssbo);
    static const float data[4] = { 1, 2, 3, 4 };
    rhi_buffer_update(vbo, 0, data, sizeof data);
    rhi_buffer_update(ssbo, 0, data, sizeof data);
    ok("buffer copy device-side", rhi_buffer_copy(vbo, 64, ssbo, 0, sizeof data));

    int rgba = rhi_texture_create(8, 8, RHI_TEX_RGBA8);
    int srgb = rhi_texture_create(8, 8, RHI_TEX_SRGB8_ALPHA8);
    int depth = rhi_texture_create(8, 8, RHI_TEX_DEPTH24);
    ok("textures create (rgba8/srgb/depth)", rgba && srgb && depth);
    unsigned char px[8 * 8 * 4];
    memset(px, 128, sizeof px);
    rhi_texture_upload(rgba, 0, 0, 8, 8, px, 4);
    rhi_texture_upload(srgb, 0, 0, 8, 8, px, 4);
    /* ROW ORDER: GL row 0 is the v=0 edge, WebGPU row 0 is the image top,
     * so the backend flips rows at the upload. The rows here are
     * distinguishable; the runner asserts the mock saw them REVERSED and
     * that the sub-rectangle's origin survived. */
    ame_clear_error();
    unsigned char rows[4 * 4];
    for (int r = 0; r < 4; r++)
        memset(rows + r * 4, (r + 1) * 0x11, 4);
    rhi_texture_upload(rgba, 1, 2, 1, 4, rows, 4);
    ok("a sub-rect upload with distinguishable rows records without error",
       ame_last_error_code() == AME_ERR_OK);
    rhi_texture_params(rgba, true, true);
    rhi_texture_params(depth, false, true);

    int tc = rhi_target_create(8, 8, rgba, RHI_TGT_COLOR);
    int td = rhi_target_create(8, 8, srgb, RHI_TGT_COLOR_DEPTH);
    int tz = rhi_target_create(8, 8, depth, RHI_TGT_DEPTH_ONLY);
    ok("targets assemble (color/depth/depth-only)",
       rhi_target_complete(tc) && rhi_target_complete(td) &&
       rhi_target_complete(tz));

    int f = rhi_fence();
    ok("fence token cycle", f != 0 && rhi_wait(f));
    rhi_fence_destroy(f);

    /* honest refusal: the readback cannot be synchronous on this
     * backend - it must SAY so */
    ame_clear_error();
    rhi_buffer_read(vbo, px, sizeof data);
    ok("readback refuses with AME_ERR_UNSUPPORTED",
       ame_last_error_code() == AME_ERR_UNSUPPORTED);

    /* --- the raster layer ---------------------------------------------
     * Set up EXACTLY as the engine's sites do: rhi_layout_create binds
     * the new layout, rhi_buffer_create binds the new buffer (the
     * element target for RHI_USAGE_INDEX while a layout is bound), and
     * rhi_attrib snapshots the currently bound ARRAY buffer. That order
     * is the create-time capture under test. */
    int layout = rhi_layout_create();
    int tvbo = rhi_buffer_create(6 * sizeof(float), RHI_USAGE_STATIC);
    static const float tri[6] = { -1, -1, 3, -1, -1, 3 };
    rhi_buffer_update(tvbo, 0, tri, sizeof tri);
    int tibo = rhi_buffer_create(3 * sizeof(uint32_t), RHI_USAGE_INDEX);
    static const uint32_t tri_idx[3] = { 0, 1, 2 };
    rhi_buffer_update(tibo, 0, tri_idx, sizeof tri_idx);
    rhi_attrib(layout, 0, 2, RHI_TYPE_F32, false, 8, 0);
    rhi_bind_layout(0);

    /* Hand-written WGSL carrying the bake's //ame-reflect format. The
     * mock compiles no WGSL: the map parsing and the call sequence are
     * what this gate tests. */
    static const char vs_src[] =
        "@group(0) @binding(0) var<uniform> globals: ame_u_globals;\n"
        "@vertex fn main(@location(0) pos: vec2f) -> @builtin(position) vec4f\n"
        "{ return vec4f(pos * globals.u_scale, 0.0, 1.0); }\n"
        "//ame-reflect: u_scale 0 uniform float 0 4 4\n"
        "//ame-reflect: block 0 4\n";
    static const char fs_src[] =
        "@group(0) @binding(32) var<uniform> globals: ame_u_globals;\n"
        "@group(0) @binding(33) var tex: texture_2d<f32>;\n"
        "@group(0) @binding(34) var smp: sampler;\n"
        "@group(0) @binding(35) var u_shadow_img: texture_depth_2d;\n"
        "@fragment fn main() -> @location(0) vec4f\n"
        "{ return textureSampleLevel(tex, smp, vec2f(0.5), 0.0) * u_mix\n"
        "         + vec4f(textureLoad(u_shadow_img, vec2i(0), 0)); }\n"
        "//ame-reflect: u_mix 32 uniform float 0 4 4\n"
        "//ame-reflect: block 32 4\n"
        "//ame-reflect: tex 33 texture2d\n"
        "//ame-reflect: u_shadow 35 depth2d\n";

    ame_clear_error();
    const char *const vs_parts[1] = { vs_src };
    const char *const fs_parts[1] = { fs_src };
    int vs = rhi_shader_create(RHI_STAGE_VERTEX, 1, vs_parts);
    int fs = rhi_shader_create(RHI_STAGE_FRAGMENT, 1, fs_parts);
    ok("vertex and fragment WGSL modules create and report ok",
       vs != 0 && fs != 0 && rhi_shader_ok(vs) && rhi_shader_ok(fs) &&
       ame_last_error_code() == AME_ERR_OK);

    /* two-phase on purpose: create+attach, the attrib binds, then link */
    int prog = rhi_program_create(vs, fs);
    rhi_program_bind_attrib(prog, 0, "pos");
    bool linked = rhi_program_link(prog);
    char plog[256] = { 0 };
    rhi_program_log(prog, plog, sizeof plog);
    ok("program links with the a_pos attribute and reports an empty log",
       prog != 0 && linked && rhi_program_ok(prog) && strlen(plog) == 0);

    int loc_scale = rhi_uniform_loc(prog, "u_scale");
    int loc_mix = rhi_uniform_loc(prog, "u_mix");
    int loc_tex = rhi_uniform_loc(prog, "tex");
    int loc_shadow = rhi_uniform_loc(prog, "u_shadow");
    /* MAP INDICES, in reflect order: vs u_scale is entry 0, fs u_mix 1,
     * tex 2, u_shadow 3. The bindings are 0/32/33/35 and are NOT locations
     * - a module's uniforms share one merged block, so a binding cannot
     * name a uniform. */
    ok("uniform locations come from the //ame-reflect map (0, 1, 2, 3)",
       loc_scale == 0 && loc_mix == 1 && loc_tex == 2 && loc_shadow == 3);
    /* the GL contract: a miss is -1 AND no error */
    ame_clear_error();
    int loc_unknown = rhi_uniform_loc(prog, "u_nowhere");
    ok("an unknown uniform name returns -1 and leaves the error state clean",
       loc_unknown == -1 && ame_last_error_code() == AME_ERR_OK);

    ame_clear_error();
    rhi_use(prog);
    rhi_uniform_1f(loc_scale, 1.0f);
    rhi_uniform_1f(loc_mix, 1.0f);
    rhi_uniform_1i(loc_tex, 1);
    rhi_bind_texture(1, rgba);
    /* the depth2d slot takes a DEPTH texture on its unit */
    rhi_uniform_1i(loc_shadow, 2);
    rhi_bind_texture(2, depth);
    ok("uniform writes and the texture binds record no error",
       ame_last_error_code() == AME_ERR_OK);

    /* This is the baked kernel's map shape: binding numbers in the
     * comments are also the slots the GL contract binds, not map order. */
    /* Stored output of shader_wgsl_bake.py on a minimal kernel with one
     * std430 buffer, one rgba8 writeonly image, and one integer uniform.
     * Keeping this baked output here makes the reflect-number check
     * runnable without glslang/naga: backend link, location, and dispatch
     * below consume these exact lines. */
    static const char compute_src[] =
        "struct Params {\n"
        "    p: array<i32>,\n"
        "}\n"
        "struct ame_u_globals {\n"
        "    SCALE: i32,\n"
        "}\n"
        "@group(0) @binding(1)\n"
        "var OUT: texture_storage_2d<rgba8unorm,write>;\n"
        "@group(0) @binding(0)\n"
        "var<storage, read_write> unnamed: Params;\n"
        "@group(0) @binding(2)\n"
        "var<uniform> unnamed_1: ame_u_globals;\n"
        "fn main_1() {\n"
        "    textureStore(OUT, vec2i(0), vec4f(f32(unnamed.p[0] * unnamed_1.SCALE)));\n"
        "}\n"
        "@compute @workgroup_size(8, 8, 1)\n"
        "fn main() { main_1(); }\n"
        "//ame-reflect: Params 0 storage\n"
        "//ame-reflect: OUT 1 image2d rgba8unorm\n"
        "//ame-reflect: SCALE 2 uniform int 0 4 4\n"
        "//ame-reflect: block 2 4\n";
    const char *const compute_parts[1] = { compute_src };
    ame_clear_error();
    int cs = rhi_shader_create(RHI_STAGE_COMPUTE, 1, compute_parts);
    int cp = rhi_program_create(cs, 0);
    bool compute_linked = cp && rhi_program_link(cp);
    ok("compute WGSL module and storage/image reflect map link",
       cs && cp && rhi_shader_ok(cs) && compute_linked && rhi_program_ok(cp) &&
       ame_last_error_code() == AME_ERR_OK);
    /* the uniform's LOCATION is its map index (0 = the first reflected
     * entry: the storage buffer), never its binding: a module's uniforms
     * all share the merged block's binding now. */
    int loc_count = rhi_uniform_loc(cp, "SCALE");
    ok("stored baked reflect lines round-trip through the backend map", loc_count >= 0);
    ok("a uniform location is its map index, not the block's binding",
       loc_count == 2 && rhi_uniform_loc(cp, "Params") == 0 &&
       rhi_uniform_loc(cp, "OUT") == 1);
    ame_clear_error();
    rhi_use(cp);
    rhi_uniform_1i(loc_count, 4);
    rhi_bind_storage(0, ssbo);
    rhi_bind_image(1, rgba, true, 0x8058u);
    rhi_dispatch(2, 3, 1);
    rhi_barrier();
    ok("storage buffer + rgba8 image dispatch records without error",
       ame_last_error_code() == AME_ERR_OK);
    ame_clear_error();
    rhi_use(prog);
    rhi_dispatch(1, 1, 1);
    ok("dispatch refuses a raster program with a named error",
       ame_last_error_code() == AME_ERR_INVALID_ARGUMENT &&
       strstr(ame_last_error_detail(), "raster program") != NULL);
    rhi_bind_storage(0, 0);
    rhi_bind_image(1, 0, true, 0x8814u);
    /* the raster checks below draw with prog current, as they did before */
    rhi_use(prog);

    ame_clear_error();
    rhi_frame_begin();
    rhi_begin(tc);
    rhi_draw_buffers(1, 0);
    rhi_clear_color(0.1f, 0.2f, 0.3f, 1.0f);
    rhi_clear_depth(1.0);
    rhi_clear_mask(RHI_CLEAR_COLOR | RHI_CLEAR_DEPTH);
    rhi_bind_layout(layout);
    rhi_draw_indexed(3, 0);
    rhi_end();
    rhi_frame_end();
    ok("draw to an offscreen target records through the encoder",
       ame_last_error_code() == AME_ERR_OK);

    /* the map's kind and the texture's real format must agree */
    ame_clear_error();
    rhi_bind_texture(2, rgba); /* a colour texture at the depth2d slot */
    rhi_frame_begin();
    rhi_begin(tc);
    rhi_draw_buffers(1, 0);
    rhi_bind_layout(layout);
    rhi_draw_indexed(3, 0);
    rhi_end();
    rhi_frame_end();
    ok("a colour texture at a depth2d slot refuses with AME_ERR_UNSUPPORTED",
       ame_last_error_code() == AME_ERR_UNSUPPORTED);
    rhi_bind_texture(2, depth);

    ame_clear_error();
    rhi_frame_begin();
    rhi_begin(td);
    rhi_viewport(0, 0, 8, 8);
    rhi_clear_color(0.5f, 0.25f, 0.125f, 1.0f);
    rhi_clear_mask(RHI_CLEAR_COLOR);
    rhi_color_mask(false, false, false, false);
    rhi_clear_depth(0.75);
    rhi_clear_mask(RHI_CLEAR_COLOR | RHI_CLEAR_DEPTH);
    rhi_color_mask(true, true, true, true);
    rhi_depth_mask(false);
    rhi_clear_mask(RHI_CLEAR_COLOR);
    rhi_depth_mask(true);
    rhi_use(prog);
    rhi_uniform_1f(loc_scale, 2.0f); /* a DIFFERENT ring slice */
    rhi_draw_indexed(3, 0);
    rhi_color_mask(true, false, true, false);
    rhi_clear_mask(RHI_CLEAR_COLOR); /* a separate masked clear draw */
    rhi_color_mask(true, true, true, true);
    rhi_clear_mask(RHI_CLEAR_COLOR); /* a clear INSIDE an open pass */
    rhi_draw_fullscreen();
    rhi_end();
    rhi_frame_end();
    ok("a new uniform value, a masked clear and a mid-pass clear record without error",
       ame_last_error_code() == AME_ERR_OK);

    ame_clear_error();
    rhi_blit(tc, td, 0, 0, 8, 8, 0, 0, 8, 8);
    ok("a blit between two offscreen colour targets records no error",
       ame_last_error_code() == AME_ERR_OK);

    /* 0x0205 = GL_NOTEQUAL: a new pipeline key, then the same key again */
    ame_clear_error();
    rhi_depth_func(0x0205);
    rhi_frame_begin();
    rhi_begin(tc);
    rhi_clear_mask(RHI_CLEAR_COLOR | RHI_CLEAR_DEPTH);
    rhi_bind_layout(layout);
    rhi_draw_indexed(3, 0); /* cache miss: builds the second pipeline */
    rhi_draw_indexed(3, 0); /* cache hit: the identical key */
    rhi_end();
    rhi_frame_end();
    ok("a changed depth func builds a new pipeline and the next draw reuses it",
       ame_last_error_code() == AME_ERR_OK);

    ame_clear_error();
    rhi_frame_begin();
    /* Binding the backbuffer without writing must not acquire a texture. */
    rhi_begin(0);
    rhi_color_mask(false, false, false, false);
    rhi_clear_mask(RHI_CLEAR_COLOR);
    rhi_color_mask(true, true, true, true);
    rhi_frame_end();

    rhi_frame_begin();
    rhi_begin(0);
    rhi_bind_layout(layout);
    rhi_viewport(0, 0, 64, 64);
    rhi_draw_fullscreen();
    rhi_end();
    rhi_frame_end();
    ok("target-0 draw and present record without error",
       ame_last_error_code() == AME_ERR_OK);

    ame_clear_error();
    rhi_frame_begin();
    rhi_blit(tc, 0, 0, 0, 8, 8, 0, 0, 64, 64);
    rhi_frame_end();
    ok("blit to the surface records and presents without error",
       ame_last_error_code() == AME_ERR_OK);

    /* the surface is configured RenderAttachment-only: nothing can
     * sample it, so reading it back stays a named refusal */
    ame_clear_error();
    rhi_blit(0, tc, 0, 0, 8, 8, 0, 0, 8, 8);
    ok("a blit from the surface refuses with AME_ERR_UNSUPPORTED",
       ame_last_error_code() == AME_ERR_UNSUPPORTED);

    /* VIEWPORT Y ORIGIN: rhi_viewport keeps GL convention (y from the
     * bottom); the backend converts at SetViewport against this 8x8
     * target. The runner asserts the mock recorded (1, 8-2-3, 4, 3). */
    ame_clear_error();
    rhi_frame_begin();
    rhi_begin(td);
    rhi_viewport(1, 2, 4, 3);
    rhi_bind_layout(layout);
    rhi_use(prog);
    rhi_draw_indexed(3, 0);
    rhi_end();
    rhi_frame_end();
    ok("a GL-convention viewport on the 8x8 target records without error",
       ame_last_error_code() == AME_ERR_OK);

    rhi_program_destroy(cp);
    rhi_shader_destroy(cs);
    rhi_program_destroy(prog);
    rhi_shader_destroy(vs);
    rhi_shader_destroy(fs);
    rhi_layout_destroy(layout);
    rhi_buffer_destroy(tvbo);
    rhi_buffer_destroy(tibo);

    /* THE READBACK'S REFUSALS (the 8c928c0 audit): a rect outside the
     * source and a handle past the table are refused by name - not read
     * out of bounds and not a stale slot's fbo. */
    ame_clear_error();
    ok("a readback rect outside the target is refused",
       !rhi_read_pixels(tc, 0, 4, 8, 8, rb_shot) &&
       ame_last_error_code() == AME_ERR_INVALID_ARGUMENT);
    ame_clear_error();
    ok("a readback target past the table is refused",
       !rhi_read_pixels(9999, 0, 0, 8, 8, rb_shot) &&
       ame_last_error_code() == AME_ERR_INVALID_ARGUMENT);

    /* THE TWO-PHASE READBACK (rhi.h's contract): the first call encodes
     * the copy and answers AME_ERR_ASYNC_PENDING; the completion lands
     * on a LATER iterate (the map resolves when the host's loop turns).
     * Rows are handed through AS STORED (the texture's row 0 is the
     * image bottom - the viewport flip's GL convention), so the mock's
     * row pattern (source row r = byte r+1) reads back in order.
     * THE REQUEST IS A SUB-RECT on purpose (0,2 8x4): the rect's GL y
     * must reach the copy's ORIGIN unflipped - the pair (direct origin,
     * straight rows) is what keeps a sub-rect consistent with the full
     * capture, and the mock pins the origin value it received. */
    rb_target = tc;
    ame_clear_error();
    ok("the readback request answers AME_ERR_ASYNC_PENDING",
       !rhi_read_pixels(tc, 0, 2, 8, 4, rb_shot) &&
       ame_last_error_code() == AME_ERR_ASYNC_PENDING);
    rb_phase = 1;
    /* the frame carrying the copy must CLOSE (submit) here - exactly
     * what app_web.c's frame does; a map can only bind to submitted
     * work */
    rhi_frame_end();

    rhi_target_destroy(tc);
    rhi_target_destroy(td);
    rhi_target_destroy(tz);
    rhi_texture_destroy(rgba);
    rhi_texture_destroy(srgb);
    rhi_texture_destroy(depth);
    rhi_buffer_destroy(vbo);
    rhi_buffer_destroy(ibo);
    rhi_buffer_destroy(ssbo);
}

SDL_AppResult SDL_AppInit(void **appstate, int argc, char **argv) {
    (void)appstate; (void)argc; (void)argv;
    if (!SDL_Init(SDL_INIT_VIDEO))
        return SDL_APP_FAILURE;
    window = SDL_CreateWindow("ame rhi wgpu check", 64, 64, 0);
    if (!window)
        return SDL_APP_FAILURE;
    rhi_start(window); /* kick the async chain; ready comes later */
    return SDL_APP_CONTINUE;
}

SDL_AppResult SDL_AppIterate(void *appstate) {
    (void)appstate;
    if (done)
        return SDL_APP_SUCCESS;
    if (!rhi_ready())
        return SDL_APP_CONTINUE; /* the host's loop turns; the chain lands */
    if (!rhi_init()) {
        ok("rhi_init after ready", 0);
        done = 1;
        return SDL_APP_FAILURE;
    }
    if (rb_phase == 0) {
        if (!rhi_init()) {
            ok("rhi_init after ready", 0);
            done = 1;
            return SDL_APP_FAILURE;
        }
        ok("rhi_init after ready", 1);
        run_checks(); /* ends with the readback REQUEST and rb_phase = 1 */
        return SDL_APP_CONTINUE;
    }
    if (rb_phase == 1) {
        /* the map-issuing poll: the request's copy was submitted at the
         * previous frame's end and the map starts NOW, bound to it - a
         * map started at request time raced the submit (read zeros on a
         * real device) and this check is what keeps that bug out */
        ame_clear_error();
        ok("the poll that starts the map answers AME_ERR_ASYNC_PENDING",
           !rhi_read_pixels(rb_target, 0, 2, 8, 4, rb_shot) &&
           ame_last_error_code() == AME_ERR_ASYNC_PENDING);
        rb_phase = 2;
        return SDL_APP_CONTINUE;
    }
    /* rb_phase == 2: the readback COMPLETION poll. The map lands between
     * iterates - that is the whole two-phase contract - so this must be
     * a later iterate than the request, not the same one. Rows come
     * through AS STORED (texture row 0 = the image bottom, the viewport
     * flip's convention): the mock paints source row r with byte r+1,
     * so row 0 of the answer carries byte 1. */
    ame_clear_error();
    ok("the readback lands later with bottom-up rows",
       rhi_read_pixels(rb_target, 0, 2, 8, 4, rb_shot) &&
       ame_last_error_code() == AME_ERR_OK &&
       rb_shot[0] == 1 && rb_shot[3 * 8 * 4] == 4);
    done = 1;
    printf("%s", report);
    printf("checks: %d  failed: %d\n", checks, failed);
    return failed ? SDL_APP_FAILURE : SDL_APP_SUCCESS;
}

SDL_AppResult SDL_AppEvent(void *appstate, SDL_Event *event) {
    (void)appstate;
    return event->type == SDL_EVENT_QUIT ? SDL_APP_SUCCESS : SDL_APP_CONTINUE;
}

void SDL_AppQuit(void *appstate, SDL_AppResult result) {
    (void)appstate; (void)result;
    rhi_shutdown();
    SDL_Quit();
}
