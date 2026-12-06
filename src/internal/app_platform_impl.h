/* internal — the app platform backend contract (not installed).
 *
 * The audio_backend_impl.h shape, verbatim: a wrapper struct whose FIRST
 * member is `ame_app_backend base`, ops forwarding, and one constructor
 * per backend TU. A TU not compiled into the build is absent - the
 * dispatcher reports AME_ERR_UNSUPPORTED, never a stub. */
#ifndef AME_APP_PLATFORM_IMPL_H
#define AME_APP_PLATFORM_IMPL_H

#include <ame/app_platform.h>

typedef struct {
    bool (*swap)(ame_app_backend *b);
    bool (*window_size_px)(const ame_app_backend *b, int *w, int *h);
    float (*window_scale)(const ame_app_backend *b);
    int (*pump_events)(ame_app_backend *b);
    uint64_t (*perf_now)(const ame_app_backend *b);
    uint64_t (*perf_freq)(const ame_app_backend *b);
    void (*delay_ns)(ame_app_backend *b, uint64_t ns);
    ame_gl_getproc_fn (*gl_loader)(const ame_app_backend *b);
    void (*destroy)(ame_app_backend *b); /* frees the wrapper too */
} ame_app_backend_ops;

struct ame_app_backend {
    const ame_app_backend_ops *ops; /* static, one per backend kind */
    ame_app_backend_kind kind;
    const char *name;               /* static string */
    bool windowed;                  /* real window + GL context */
    bool pulls_events;              /* pump_events drains; else push */
};

/* one constructor per backend TU (title/w/h: the window to open) */
ame_app_backend *ame_app_backend_sdl3_create(const char *title, int w, int h);
ame_app_backend *ame_app_backend_sdlpull_create(const char *title, int w, int h);
ame_app_backend *ame_app_backend_dummy_create(const char *title, int w, int h);

#endif /* AME_APP_PLATFORM_IMPL_H */
