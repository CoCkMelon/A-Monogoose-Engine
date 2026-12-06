/* ame-next — app platform seam (#134 Phase 2, slice 1).
 *
 * The audio_backend pattern applied to the bootstrap layer: window, GL
 * context, event pump and timer behind ONE backend, chosen like the audio
 * device is. The sdl3 implementation is app_sdl.c's platform code moved
 * verbatim; the dummy runs window-less for tests and headless capture.
 * Games see neither: the SDL boundary gate keeps platform code in src/app_*.
 */
#ifndef AME_APP_PLATFORM_H
#define AME_APP_PLATFORM_H

#include <ame/ame.h>
#include <ame/render.h> /* ame_gl_getproc_fn */

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    AME_APP_BACKEND_SDL3,
    AME_APP_BACKEND_SDLPULL,
    AME_APP_BACKEND_DUMMY  /* headless: no window, no GL; timer + events only */
} ame_app_backend_kind;

typedef struct ame_app_backend ame_app_backend;

/* Lifecycle. title/w/h describe the window the backend should open; the
 * dummy ignores them but still reports them as its size. NULL contract
 * matches ame_audio_backend_*: destroy(NULL) is a no-op, every query
 * tolerates NULL. Creation fails with AME_ERR_UNSUPPORTED naming
 * AME_WITH_APP_BACKEND for a kind this build does not compile. */
ame_app_backend *ame_app_backend_create(ame_app_backend_kind kind,
                                        const char *title, int w, int h);
void ame_app_backend_destroy(ame_app_backend *backend);
ame_app_backend_kind ame_app_backend_active(const ame_app_backend *backend);
const char *ame_app_backend_name(const ame_app_backend *backend);
/* true when a real window + GL context exists (dummy: false) */
bool ame_app_backend_windowed(const ame_app_backend *backend);
/* true when events arrive by PULL (pump_events drains the queue); false
 * for push-driven sdl3, whose events come through the bootstrap's
 * SDL_AppEvent instead. The runtime pumps only what pulls. */
bool ame_app_backend_pulls_events(const ame_app_backend *backend);

/* timer: the loop policy and the audio pump must read ONE clock */
uint64_t ame_app_backend_perf_now(const ame_app_backend *backend);
uint64_t ame_app_backend_perf_freq(const ame_app_backend *backend);
void ame_app_backend_delay_ns(ame_app_backend *backend, uint64_t ns);

/* GL: the loader handed to rp_set_gl_loader (NULL on the dummy) and the
 * per-frame swap */
ame_gl_getproc_fn ame_app_backend_gl_loader(const ame_app_backend *backend);
bool ame_app_backend_swap(ame_app_backend *backend);
bool ame_app_backend_window_size_px(const ame_app_backend *backend,
                                    int *w, int *h); /* false + zeros on failure */
/* pixels per POINT: mouse coordinates are points, hit-testing runs in
 * pixels (fractional HiDPI). 0 when the query fails; dummy reports 1. */
float ame_app_backend_window_scale(const ame_app_backend *backend);

/* Pull-mode event entry: drain the platform queue and return how many
 * events were handled. The pump owns the window-half translation (quit,
 * drop, resize -> rp_viewport/app_resize, focus loss -> clear down state)
 * and routes the input half to the shared adapter (in_on_*). The sdlpull
 * backend drives events through this; the sdl3 backend is PUSH-driven -
 * SDL delivers to SDL_AppEvent in the bootstrap - and its pump_events()
 * therefore drains nothing, by architecture. */
int ame_app_backend_pump_events(ame_app_backend *backend);

#ifdef __cplusplus
}
#endif

#endif /* AME_APP_PLATFORM_H */
