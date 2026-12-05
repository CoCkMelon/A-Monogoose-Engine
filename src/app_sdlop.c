/* ame-next — the sdlop (pull) bootstrap (#134 Phase 2).
 *
 * The thin per-target bootstrap rule, literally: own main(), own loop,
 * everything else shared. SDL provides the GL window only (the platform
 * backend's sdlop kind); events are PULLED through pump_events inside
 * app_runtime_frame(), input devices ride in_sdl_backend. The frame body
 * is app_sdl.c's - one C implementation (build.txt rule 7). */
#include <ame/error.h>

#include "internal/app_runtime.h"
#include "internal/input_sdl.h"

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

    /* this glue's drive model: the pull backend, then the silent
     * fallback (sdl3 is push-driven - not this bootstrap's to drive) */
    const ame_app_backend_kind chain[2] = {
        AME_APP_BACKEND_SDLOP, AME_APP_BACKEND_DUMMY,
    };
    if (app_runtime_boot(argc, argv, chain, 2) != 0) {
        app_runtime_shutdown();
        SDL_Quit();
        ame_log_close();
        return 1;
    }
    while (app_runtime_frame()) {
        /* the pull loop: pump_events + steps + render + swap per frame */
    }
    app_runtime_shutdown();
    SDL_Quit();
    ame_log_close();
    return 0;
}
