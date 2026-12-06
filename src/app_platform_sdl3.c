/* ame-next — sdl3 app platform backend (#134 Phase 2).
 *
 * The platform primitives behind the bootstrap: window + GL context
 * lifecycle, the swap, the size query, the timer. The GL attribute
 * recipe is app_sdl.c's, verbatim (Android speaks GLES only).
 *
 * EVENTS are deliberately NOT translated here: SDL3 is PUSH-driven -
 * SDL_AppEvent in the bootstrap feeds the input and window callbacks
 * (in_on_* and app_resize) alongside the IME adapter and the input
 * producers. pump_events() is the PULL entry
 * for backends without a push loop (sdlpull); on sdl3 it drains nothing
 * because nothing is queued for it. Slice 2 moves app_sdl.c onto these
 * primitives; the event policy stays at the app layer where its state
 * (redraw policy, IME, gamepad slots) already lives. */
#include <ame/app_platform.h>
#include <ame/error.h>

#include "internal/app_platform_impl.h"
#include "internal/input_sdl.h"

#include <ame/app.h>
#include <ame/input.h>
#include <ame/render.h>

#include <SDL3/SDL.h>
#include <stdlib.h>

typedef struct {
    ame_app_backend base; /* MUST be first: ops cast back through it */
    SDL_Window *window;
    SDL_GLContext gl;
} sdl3_app_backend;

static bool sdl3_swap(ame_app_backend *base) {
    sdl3_app_backend *be = (sdl3_app_backend *)base;
    if (!be->window)
        return false;
    SDL_GL_SwapWindow(be->window);
    return true;
}

static bool sdl3_window_size_px(const ame_app_backend *base, int *w, int *h) {
    const sdl3_app_backend *be = (const sdl3_app_backend *)base;
    int pw = 0, ph = 0;
    bool ok = be->window
              && SDL_GetWindowSizeInPixels(be->window, &pw, &ph);
    if (w) *w = pw;
    if (h) *h = ph;
    return ok;
}

static float sdl3_window_scale(const ame_app_backend *base) {
    const sdl3_app_backend *be = (const sdl3_app_backend *)base;
    int iw = 0, ih = 0, pw = 0, ph = 0;
    if (!be->window
        || !SDL_GetWindowSize(be->window, &iw, &ih) || iw <= 0 || ih <= 0
        || !SDL_GetWindowSizeInPixels(be->window, &pw, &ph) || pw <= 0)
        return 0.0f;
    return (float)pw / (float)iw;
}

static int sdl3_pump_events(ame_app_backend *base) {
    (void)base;
    return 0; /* push-driven: SDL delivers to SDL_AppEvent (see above) */
}

static uint64_t sdl3_perf_now(const ame_app_backend *base) {
    (void)base;
    return SDL_GetPerformanceCounter();
}

static uint64_t sdl3_perf_freq(const ame_app_backend *base) {
    (void)base;
    return SDL_GetPerformanceFrequency();
}

static void sdl3_delay_ns(ame_app_backend *base, uint64_t ns) {
    (void)base;
    SDL_DelayPrecise((Uint64)ns);
}

static ame_gl_getproc_fn sdl3_gl_loader(const ame_app_backend *base) {
    (void)base;
    return (ame_gl_getproc_fn)SDL_GL_GetProcAddress;
}

static void sdl3_destroy(ame_app_backend *base) {
    sdl3_app_backend *be = (sdl3_app_backend *)base;
    if (be->gl)
        SDL_GL_DestroyContext(be->gl);
    if (be->window)
        SDL_DestroyWindow(be->window);
    /* the create-failure paths quit the subsystem; so does success - the
     * refcount must balance across create/destroy churn (tests churn).
     * One backend per process is the contract, so no other window can be
     * using the subsystem. NOTE: this does NOT fix the LSan report this
     * test sees - that is a one-time 2696-byte SDL3 video-bootstrap
     * allocation (libSDL3.so only, zero engine frames; A/B measured) that
     * no teardown path frees - suppressed per-test in tests/lsan.supp. */
    SDL_QuitSubSystem(SDL_INIT_VIDEO);
    free(be);
}

static const ame_app_backend_ops SDL3_APP_OPS = {
    .swap = sdl3_swap,
    .window_size_px = sdl3_window_size_px,
    .window_scale = sdl3_window_scale,
    .pump_events = sdl3_pump_events,
    .perf_now = sdl3_perf_now,
    .perf_freq = sdl3_perf_freq,
    .delay_ns = sdl3_delay_ns,
    .gl_loader = sdl3_gl_loader,
    .destroy = sdl3_destroy,
};

/* --- sdlpull: the same SDL window/GL, PULLED events (#134 P2) ------------- *
 * SDL stays for the GL window only; the event queue is drained here
 * instead of pushed through SDL_AppEvent. The window half of the
 * translation is this pump's policy (quit/drop/resize/focus), the input
 * half is the shared adapter (in_sdl_event). A pull loop redraws every
 * frame by construction, so the WM-expose synchronous redraw that the
 * push bootstrap needs does not apply here. */
static int sdlpull_pump_events(ame_app_backend *base) {
    SDL_Event event;
    int n = 0;
    while (SDL_PollEvent(&event)) {
        n++;
        switch (event.type) {
        case SDL_EVENT_QUIT: {
            const ame_ev ev = { .kind = AME_EV_QUIT };
            (void)app_event(&ev);
            ame_request_quit();
            break;
        }
        case SDL_EVENT_DROP_FILE: {
            const ame_ev ev = { .kind = AME_EV_DROP_FILE,
                                .x = event.drop.x, .y = event.drop.y,
                                .path = event.drop.data };
            (void)app_event(&ev);
            break;
        }
        case SDL_EVENT_WINDOW_RESIZED:
        case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED: {
            int pw = 0, ph = 0;
            if (sdl3_window_size_px(base, &pw, &ph) && pw > 0 && ph > 0) {
                rp_viewport(pw, ph);
                app_resize(pw, ph);
            }
            break;
        }
        case SDL_EVENT_WINDOW_FOCUS_LOST:
        case SDL_EVENT_WINDOW_MINIMIZED:
        case SDL_EVENT_WINDOW_HIDDEN:
            /* the OS drops key-up/button-up on focus loss: clear state
             * instead of leaving stuck movement (#29), and end the IME
             * composition with it */
            in_clear_down();
            in_on_ime_focus_lost();
            break;
        default:
            in_sdl_event(&event, sdl3_window_scale(base));
            break;
        }
    }
    return n;
}

static const ame_app_backend_ops SDLPULL_APP_OPS = {
    .swap = sdl3_swap,
    .window_size_px = sdl3_window_size_px,
    .window_scale = sdl3_window_scale,
    .pump_events = sdlpull_pump_events,
    .perf_now = sdl3_perf_now,
    .perf_freq = sdl3_perf_freq,
    .delay_ns = sdl3_delay_ns,
    .gl_loader = sdl3_gl_loader,
    .destroy = sdl3_destroy,
};

ame_app_backend *ame_app_backend_sdl3_create(const char *title, int w, int h) {
    sdl3_app_backend *be = calloc(1, sizeof *be);
    if (!be) {
        ame_set_errorf(AME_ERR_OUT_OF_MEMORY,
                       "app platform (sdl3): no memory for the handle");
        return NULL;
    }
    be->base.ops = &SDL3_APP_OPS;
    be->base.kind = AME_APP_BACKEND_SDL3;
    be->base.name = "sdl3";

    if (!SDL_InitSubSystem(SDL_INIT_VIDEO)) {
        /* headless runner without a video driver: same contract as the
         * audio backends' silent handle - say so and let the caller fall
         * back to the dummy (tests and capture do exactly that) */
        ame_set_errorf(AME_ERR_PLATFORM,
                       "app platform (sdl3): SDL video init failed: %s",
                       SDL_GetError());
        free(be);
        return NULL;
    }
    /* GL attributes: app_sdl.c's recipe, verbatim */
#ifdef __ANDROID__
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
#else
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
#endif
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24);

    be->window = SDL_CreateWindow(title, w, h,
                                  SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE);
    if (!be->window) {
        ame_set_errorf(AME_ERR_PLATFORM,
                       "app platform (sdl3): window creation failed: %s",
                       SDL_GetError());
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
        free(be);
        return NULL;
    }
    be->gl = SDL_GL_CreateContext(be->window);
    if (!be->gl) {
        ame_set_errorf(AME_ERR_PLATFORM,
                       "app platform (sdl3): GL context creation failed: %s",
                       SDL_GetError());
        SDL_DestroyWindow(be->window);
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
        free(be);
        return NULL;
    }
    SDL_GL_SetSwapInterval(1);
    be->base.windowed = true;
    be->base.pulls_events = false; /* SDL pushes via SDL_AppEvent */
    return &be->base;
}

ame_app_backend *ame_app_backend_sdlpull_create(const char *title, int w, int h) {
    /* same window/GL construction; the ops table swaps the event drive */
    sdl3_app_backend *be =
        (sdl3_app_backend *)ame_app_backend_sdl3_create(title, w, h);
    if (!be)
        return NULL;
    be->base.ops = &SDLPULL_APP_OPS;
    be->base.kind = AME_APP_BACKEND_SDLPULL;
    be->base.name = "sdlpull";
    be->base.pulls_events = true; /* its pump_events is the real drainer */
    return &be->base;
}
