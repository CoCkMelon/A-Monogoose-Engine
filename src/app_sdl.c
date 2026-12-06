/* ame-next — the SDL desktop bootstrap (#134 Phase 2).
 *
 * THIN by rule (build.txt): the loop policy, the audio pump, the capture
 * shots and the platform/audio/input bring-up live in app_runtime.c (the
 * ONE C implementation, shared with the sdlpull bootstrap); this file is
 * the SDL main-callback glue and the window-layer event policy.
 *
 *   SDL_AppInit   : SDL subsystems + app_runtime_boot()
 *   SDL_AppEvent  : window policy (quit/drop/resize/expose/focus) + the
 *                   click contract; input rides in_sdl_event via the
 *                   runtime's frame or the shared adapter
 *   SDL_AppIterate: app_runtime_frame()
 *   SDL_AppQuit   : app_runtime_shutdown() + SDL teardown
 *
 * This file is desktop-only and NOT compiled for AME_HEADLESS (tests use
 * app_services_stub.c / their own mains there).
 */
#ifndef AME_HEADLESS

/* SDL3 app-callback entry: SDL_main.h generates main() for this TU and runs
 * the SDL_App* callbacks. Debian SDL3's SDL.h does NOT pull SDL_main.h, so
 * the bootstrap defines SDL_MAIN_USE_CALLBACKS and includes it explicitly
 * in ONE TU. */
#define SDL_MAIN_USE_CALLBACKS
#include <SDL3/SDL_main.h>

#include <ame/app.h>
#include <ame/error.h>
#include <ame/input.h>
#include <ame/render.h>

#include "internal/app_runtime.h"
#include "internal/input_sdl.h"

#include <SDL3/SDL.h>

SDL_AppResult SDL_AppInit(void **appstate, int argc, char **argv) {
    *appstate = NULL;
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO)) {
        ame_set_errorf(AME_ERR_PLATFORM, "SDL_Init failed: %s", SDL_GetError());
        ame_log_last_error();
        return SDL_APP_FAILURE;
    }
    if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD))
        ame_log(AME_LOG_WARN, "SDL_INIT_GAMEPAD failed: %s", SDL_GetError());
    if (!SDL_InitSubSystem(SDL_INIT_SENSOR))
        ame_log(AME_LOG_WARN, "SDL_INIT_SENSOR failed: %s", SDL_GetError());
    /* SDL3 contract: AppInit returns SDL_APP_CONTINUE to enter the loop;
     * SDL_APP_SUCCESS means "done, quit cleanly" (that mistake ended the
     * app after one frame - found by the capture-parity check). */
    /* the push glue drives BOTH window kinds: the sdlpull backend drains
     * its own events even here (frame() pumps what pulls) */
    const ame_app_backend_kind chain[] = {
        AME_APP_BACKEND_SDL3, AME_APP_BACKEND_SDLPULL, AME_APP_BACKEND_DUMMY,
    };
    return app_runtime_boot(argc, argv, chain, 3) == 0
               ? SDL_APP_CONTINUE : SDL_APP_FAILURE;
}

SDL_AppResult SDL_AppEvent(void *appstate, SDL_Event *event) {
    (void)appstate;
    /* window layer first (the input half rides the shared adapter) */
    switch (event->type) {
    case SDL_EVENT_QUIT: {
        const ame_ev ev = { .kind = AME_EV_QUIT };
        (void)app_event(&ev);
        ame_request_quit();
        return SDL_APP_SUCCESS;
    }
    case SDL_EVENT_DROP_FILE: {
        /* SDL reports the drop position in WINDOW POINTS, like every other
         * SDL position, and the engine's contract (ame/app.h) is WINDOW
         * PIXELS - so it is scaled like the mouse positions above and
         * below. Without this a drop on a 2x display landed at half the
         * position the game was told about. */
        const ame_ev ev = { .kind = AME_EV_DROP_FILE,
                            .x = event->drop.x * app_runtime_mouse_scale(),
                            .y = event->drop.y * app_runtime_mouse_scale(),
                            .path = event->drop.data };
        (void)app_event(&ev);
        return SDL_APP_CONTINUE;
    }
    case SDL_EVENT_WINDOW_RESIZED:
    case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
    case SDL_EVENT_WINDOW_EXPOSED:
    case SDL_EVENT_WINDOW_RESTORED:
    case SDL_EVENT_WINDOW_MAXIMIZED: {
        /* data1/data2 can be POINTS (scaled Wayland/macOS); the GL drawable
         * only ever matches PIXELS. Always re-query. */
        int pw = 0, ph = 0;
        static int last_w, last_h;
        bool changed = false;
        if ((event->type == SDL_EVENT_WINDOW_RESIZED
             || event->type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED)
            && app_runtime_window_size_px(&pw, &ph) && pw > 0
            && ph > 0 && (pw != last_w || ph != last_h)) {
            last_w = pw;
            last_h = ph;
            rp_viewport(pw, ph);
            app_resize(pw, ph);
            changed = true;
        }
        /* mouse coordinates are POINTS; hit-testing runs in PIXELS -
         * track the scale (fractional HiDPI made every click land at
         * points*w instead of the clicked pixel) */
        app_runtime_set_mouse_scale(app_runtime_window_scale());
        /* WM resize/expose: present a fresh full-viewport frame NOW so
         * the drag never shows a stale or bottom-left-anchored buffer */
        if (changed && app_runtime_expose_redraw())
            app_runtime_present(); /* re-render at the NEW size immediately */
        else if (app_runtime_expose_redraw()
                 && (event->type == SDL_EVENT_WINDOW_EXPOSED
                     || event->type == SDL_EVENT_WINDOW_RESTORED
                     || event->type == SDL_EVENT_WINDOW_MAXIMIZED))
            app_runtime_present(); /* damage/restore: fresh frame NOW */
        return SDL_APP_CONTINUE;
    }
    case SDL_EVENT_WINDOW_FOCUS_LOST:
    case SDL_EVENT_WINDOW_MINIMIZED:
    case SDL_EVENT_WINDOW_HIDDEN:
        /* Alt-Tab / minimize / hide drops key-up / button-up events from the
         * OS, so clear all down state instead of leaving stuck movement (#29).
         * Focus loss also ends the IME composition. */
        in_clear_down();
        in_on_ime_focus_lost();
        return SDL_APP_CONTINUE;
    default:
        break;
    }
    /* The input half goes to the shared adapter, and the click
     * notification is independent of the selected low-level input
     * backend (asyncinput may own the button state, but apps still
     * receive the same platform-neutral click contract). */
    in_sdl_event(event, app_runtime_mouse_scale());
    if (event->type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
        const ame_ev ev = {
            .kind = AME_EV_CLICK,
            .x = event->button.x * app_runtime_mouse_scale(),
            .y = event->button.y * app_runtime_mouse_scale(),
            .button = event->button.button - 1
        };
        (void)app_event(&ev);
    }
    return SDL_APP_CONTINUE;
}

SDL_AppResult SDL_AppIterate(void *appstate) {
    (void)appstate;
    return app_runtime_frame() ? SDL_APP_CONTINUE : SDL_APP_SUCCESS;
}

void SDL_AppQuit(void *appstate, SDL_AppResult result) {
    (void)appstate; (void)result;
    app_runtime_shutdown();
    SDL_Quit();
    ame_log_close();
}

#endif /* !AME_HEADLESS */
