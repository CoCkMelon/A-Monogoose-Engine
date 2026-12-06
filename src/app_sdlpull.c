/* ame-next — the sdlpull pull bootstrap (#134 Phase 2).
 *
 * The thin per-target bootstrap (build.txt rule 7) for the PULL loop:
 * SDL brings up the GL window and the input devices (the sdlpull platform
 * backend), and this main() drives the shared runtime itself - no
 * SDL_App* callbacks, no push delivery. app_runtime_frame() drains
 * pump_events() internally, so the loop is literally "run frames".
 *
 * Capture parity is the contract: the same runtime frame body runs
 * under both bootstraps, so an AME_SHOT_PPM capture here must match
 * app_sdl.c's byte for byte. */
#ifndef AME_HEADLESS

#include <ame/app.h>
#include <ame/error.h>

#include "internal/app_runtime.h"

#include <SDL3/SDL.h>

int main(int argc, char *argv[]) {
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO)) {
        ame_set_errorf(AME_ERR_PLATFORM, "SDL_Init failed: %s", SDL_GetError());
        ame_log_last_error();
        return 1;
    }
    if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD))
        ame_log(AME_LOG_WARN, "SDL_INIT_GAMEPAD failed: %s", SDL_GetError());
    if (!SDL_InitSubSystem(SDL_INIT_SENSOR))
        ame_log(AME_LOG_WARN, "SDL_INIT_SENSOR failed: %s", SDL_GetError());

    /* the pull glue needs a PULL-event backend: sdl3 pushes to an
     * SDL_AppEvent this bootstrap does not have */
    const ame_app_backend_kind chain[] = {
        AME_APP_BACKEND_SDLPULL, AME_APP_BACKEND_DUMMY,
    };
    if (app_runtime_boot(argc, argv, chain, 2) != 0) {
        app_runtime_shutdown(); /* the teardown contract holds either way */
        SDL_Quit();
        ame_log_close();
        return 1;
    }
    while (app_runtime_frame()) {
        /* the frame body owns the cadence: pump, steps, render, swap */
    }
    app_runtime_shutdown();
    SDL_Quit();
    ame_log_close();
    return 0;
}

#endif /* !AME_HEADLESS */
