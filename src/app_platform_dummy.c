/* ame-next — dummy app platform backend (#134 Phase 2, slice 1).
 *
 * Window-less operation for tests and headless capture: no window, no GL,
 * no platform events - but a REAL timer, so loop policies and the audio
 * pump keep their cadence without any platform dependency. Compiled into
 * EVERY build (the CI fallback must never be absent, like dummy audio). */
#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L /* nanosleep under strict C2x; must
                                 * precede EVERY include */
#endif

#include <ame/error.h>

#include "internal/app_platform_impl.h"

#include <stdlib.h>
#include <time.h>
#if defined(_WIN32)
#include <windows.h> /* Sleep: the fs.c-style _WIN32 shim price */
#endif

typedef struct {
    ame_app_backend base; /* MUST be first: destroy casts back through it */
    int w, h;
} dummy_app_backend;

static bool dummy_swap(ame_app_backend *base) {
    (void)base;
    return true; /* nothing to present */
}

static bool dummy_window_size_px(const ame_app_backend *base, int *w, int *h) {
    const dummy_app_backend *be = (const dummy_app_backend *)base;
    if (w) *w = be->w;
    if (h) *h = be->h;
    return true; /* the recorded size always exists */
}

static int dummy_pump_events(ame_app_backend *base) {
    (void)base;
    return 0; /* no platform events exist */
}

static float dummy_window_scale(const ame_app_backend *base) {
    (void)base;
    return 1.0f; /* no windowing: points and pixels are the same space */
}

static uint64_t dummy_perf_now(const ame_app_backend *base) {
    (void)base;
    /* timespec_get is C11-optional: bionic (Android) and MinGW do not
     * ship it (#266 review). The clock is the platform pair instead -
     * the same two-spelling shim as the sleep above. */
#if defined(_WIN32)
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (uint64_t)c.QuadPart;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
#endif
}

static uint64_t dummy_perf_freq(const ame_app_backend *base) {
    (void)base;
#if defined(_WIN32)
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return (uint64_t)f.QuadPart;
#else
    return 1000000000u; /* the clock above is nanoseconds */
#endif
}

static void dummy_delay_ns(ame_app_backend *base, uint64_t ns) {
    (void)base;
    /* C11 threads.h is not portable (Apple Clang ships no such header),
     * so the sleep is the two-spelling shim every platform-agnostic TU
     * here carries - best-effort either way (#251 review fallout). */
#if defined(_WIN32)
    Sleep((DWORD)((ns + 999999u) / 1000000u));
#else
    struct timespec ts = { (time_t)(ns / 1000000000u),
                           (long)(ns % 1000000000u) };
    (void)nanosleep(&ts, NULL);
#endif
}

static ame_gl_getproc_fn dummy_gl_loader(const ame_app_backend *base) {
    (void)base;
    return NULL; /* no GL here */
}

static void dummy_destroy(ame_app_backend *base) {
    free(base);
}

static const ame_app_backend_ops DUMMY_APP_OPS = {
    .swap = dummy_swap,
    .window_size_px = dummy_window_size_px,
    .window_scale = dummy_window_scale,
    .pump_events = dummy_pump_events,
    .perf_now = dummy_perf_now,
    .perf_freq = dummy_perf_freq,
    .delay_ns = dummy_delay_ns,
    .gl_loader = dummy_gl_loader,
    .destroy = dummy_destroy,
};

ame_app_backend *ame_app_backend_dummy_create(const char *title, int w,
                                              int h) {
    (void)title;
    dummy_app_backend *be = calloc(1, sizeof *be);
    if (!be) {
        ame_set_errorf(AME_ERR_OUT_OF_MEMORY,
                       "app platform (dummy): no memory for the handle");
        return NULL;
    }
    be->base.ops = &DUMMY_APP_OPS;
    be->base.kind = AME_APP_BACKEND_DUMMY;
    be->base.name = "dummy";
    be->base.windowed = false;
    be->base.pulls_events = true; /* its pump is a no-op drain */
    be->w = w;
    be->h = h;
    return &be->base;
}
