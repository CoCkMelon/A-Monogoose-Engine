/* tools/web_rhi_wgpu_check_main.c - W3b.1's gate probe (#241): drive
 * the rhi_wgpu backend's RESOURCE layer under the node mock.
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
 *   - honest refusals: readback and draws report AME_ERR_UNSUPPORTED
 *     (an absent feature must be ABSENT, not a stub that lies). */
#include <SDL3/SDL.h>
#define SDL_MAIN_USE_CALLBACKS
#include <SDL3/SDL_main.h>

#include <ame/error.h>

#include "internal/rhi.h"

#include <stdio.h>
#include <string.h>

static SDL_Window *window;
static int checks, failed, done;
static char report[2048];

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

    /* honest refusals: the readback cannot be synchronous on this
     * backend and the draws land with W3b.2 - both must SAY so */
    ame_clear_error();
    rhi_buffer_read(vbo, px, sizeof data);
    ok("readback refuses with AME_ERR_UNSUPPORTED",
       ame_last_error_code() == AME_ERR_UNSUPPORTED);
    ame_clear_error();
    rhi_draw_fullscreen();
    ok("draw refuses with AME_ERR_UNSUPPORTED",
       ame_last_error_code() == AME_ERR_UNSUPPORTED);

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
    ok("rhi_init after ready", 1);
    run_checks();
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
