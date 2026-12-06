/* ame-next — app platform dispatcher (#134 Phase 2, slice 1).
 *
 * The audio_backend.c shape: one place that answers "which platform
 * backends exist in THIS build" (AME_WITH_APP_BACKEND: sdl3 | sdlpull |
 * dummy). A kind whose TU is absent fails with AME_ERR_UNSUPPORTED
 * naming the option - absence, not a stub. */
#include <ame/app_platform.h>
#include <ame/error.h>

#include "internal/app_platform_impl.h"

ame_app_backend *ame_app_backend_create(ame_app_backend_kind kind,
                                        const char *title, int w, int h) {
    if (w <= 0 || h <= 0) {
        ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                       "ame_app_backend_create: %dx%d is not a window", w, h);
        return NULL;
    }
    if (!title)
        title = "ame-next";
    /* if/else, not switch: the cases are #ifdef'd (audio_backend.c) */
#ifdef AME_APP_HAVE_SDL3
    if (kind == AME_APP_BACKEND_SDL3)
        return ame_app_backend_sdl3_create(title, w, h);
#endif
#ifdef AME_APP_HAVE_SDLPULL
    if (kind == AME_APP_BACKEND_SDLPULL)
        return ame_app_backend_sdlpull_create(title, w, h);
#endif
    if (kind == AME_APP_BACKEND_DUMMY)
        return ame_app_backend_dummy_create(title, w, h);
    ame_set_errorf(AME_ERR_UNSUPPORTED,
                   "ame_app_backend_create: backend %d is not compiled into "
                   "this build (AME_WITH_APP_BACKEND selects sdl3, sdlpull "
                   "or dummy)", (int)kind);
    return NULL;
}

void ame_app_backend_destroy(ame_app_backend *backend) {
    if (backend)
        backend->ops->destroy(backend);
}

ame_app_backend_kind ame_app_backend_active(const ame_app_backend *backend) {
    return backend ? backend->kind : AME_APP_BACKEND_DUMMY;
}

const char *ame_app_backend_name(const ame_app_backend *backend) {
    return backend ? backend->name : "none";
}

bool ame_app_backend_windowed(const ame_app_backend *backend) {
    return backend ? backend->windowed : false;
}

bool ame_app_backend_pulls_events(const ame_app_backend *backend) {
    return backend ? backend->pulls_events : false;
}

uint64_t ame_app_backend_perf_now(const ame_app_backend *backend) {
    return backend ? backend->ops->perf_now(backend) : 0;
}

uint64_t ame_app_backend_perf_freq(const ame_app_backend *backend) {
    return backend ? backend->ops->perf_freq(backend) : 1;
}

void ame_app_backend_delay_ns(ame_app_backend *backend, uint64_t ns) {
    if (backend)
        backend->ops->delay_ns(backend, ns);
}

ame_gl_getproc_fn ame_app_backend_gl_loader(const ame_app_backend *backend) {
    return backend ? backend->ops->gl_loader(backend) : NULL;
}

bool ame_app_backend_swap(ame_app_backend *backend) {
    return backend ? backend->ops->swap(backend) : false;
}

bool ame_app_backend_window_size_px(const ame_app_backend *backend, int *w,
                                    int *h) {
    if (backend)
        return backend->ops->window_size_px(backend, w, h);
    if (w) *w = 0;
    if (h) *h = 0;
    return false;
}

int ame_app_backend_pump_events(ame_app_backend *backend) {
    return backend ? backend->ops->pump_events(backend) : 0;
}

float ame_app_backend_window_scale(const ame_app_backend *backend) {
    return backend ? backend->ops->window_scale(backend) : 0.0f;
}
