/* ame-next — the shared app runtime (#134 Phase 2).
 *
 * Moved verbatim from app_sdl.c: loop policy (loop.txt), the step
 * machinery, the audio device pump (#134), the capture-mode shots, and
 * the platform/audio/input bring-up. The bootstraps stay thin: app_sdl.c
 * pushes (SDL main callbacks), app_sdlpull.c pulls (its own loop); both
 * call the same frame body, so a capture under either is the same
 * simulation. */
#include <ame/app.h>
#include <ame/audio.h>
#include <ame/audio_backend.h>
#include <ame/error.h>
#include <ame/input.h>
#include <ame/render.h>

#include "internal/app_platform_impl.h"
#include "internal/app_runtime.h"
#include "internal/input_sdl.h"

#include <SDL3/SDL.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(AME_INPUT_ASYNCINPUT)
#include <ame/input.h> /* in_asyncinput_* (input.txt) */
#endif

/* --- runtime state ------------------------------------------------------- */
static ame_app_backend *g_app_be = NULL;
static atomic_int g_run = 1;
static atomic_int g_exit_code = 0;
static int g_argc;
static char **g_argv;
static ame_time g_time;
static int (*g_step_hook)(float dt);
static const char *g_hook_name;
static double g_fixed_dt = 0.0; /* QA capture: exact dt per rendered frame */
static SDL_Thread *g_logic;     /* FIXED policy's step thread (loop.txt) */
static bool g_mouse_scale_set;
static float g_mouse_scale = 1.0f; /* window px per point (HiDPI) */
static bool g_expose_redraw = true; /* offscreen (headless QA) opts out:
                                    * extra presents shift game-frame counters */

static void start_audio(void); /* after app_init: the format it chose */

/* the audio device pump (#134): sdl3's callback pulls (idle here);
 * push backends (miniaudio/dummy) are fed from a wall-clock accumulator */
static ame_audio_backend *g_audio_be = NULL;
static bool   g_audio_pull = false;
static Uint64 g_audio_clock = 0;
static int    g_audio_rate = 48000;
static float  g_audio_buf[1024 * 2];

static void audio_pump_backend(void) {
    if (g_audio_pull || !g_audio_be)
        return;
    const double freq = (double)ame_app_backend_perf_freq(g_app_be);
    Uint64 now = ame_app_backend_perf_now(g_app_be);
    if (!g_audio_clock) {
        g_audio_clock = now;
        return;
    }
    double due = (double)(now - g_audio_clock) / freq * (double)g_audio_rate;
    if (due < 1.0)
        return;
    int want;
    if (due > 8192.0) {
        want = 8192;        /* a stalled frame loses TIME, never tries to */
        g_audio_clock = now; /* catch up the backlog into the device ring */
    } else {
        want = (int)due;
        g_audio_clock += (Uint64)((double)want * freq / (double)g_audio_rate);
    }
    for (int left = want; left > 0;) {
        int n = left > 1024 ? 1024 : left;
        audio_render(g_audio_buf, n);
        (void)ame_audio_backend_submit(g_audio_be, g_audio_buf, n);
        left -= n;
    }
}

/* --- loop policy (loop.txt) ---------------------------------------------- */
int ame_argc(void) { return g_argc; }
const char *ame_argv(int index) {
    return (index >= 0 && index < g_argc) ? g_argv[index] : NULL;
}

void ame_request_quit(void) {
    atomic_store_explicit(&g_run, 0, memory_order_release);
}

void ame_cursor_visible(bool on) {
    if (on)
        SDL_ShowCursor();
    else
        SDL_HideCursor();
}

double ame_time_seconds(void) {
    return (double)ame_app_backend_perf_now(g_app_be)
         / (double)ame_app_backend_perf_freq(g_app_be);
}

void ame_sleep_seconds(double seconds) {
    if (seconds <= 0.0)
        return;
    if (seconds > 10.0)
        seconds = 10.0;
    ame_app_backend_delay_ns(g_app_be, (uint64_t)(seconds * 1000000000.0));
}

/* The optional game hooks' DEFAULTS live in src/app_hook_defaults/ (one
 * hook per archive member): a game's own definition always wins over an
 * archive member on ELF and COFF alike, while __attribute__((weak))
 * functions do not link on x86_64 MinGW at all (the #251 review proved
 * it). Nothing to do here - the references below resolve to either. */
double ame_loop_fixed_dt(void) { return g_time.variable ? 0.0 : g_time.step; }
uint64_t ame_loop_dropped_steps(void) { return g_time.dropped; }
double ame_sim_time(void) { return g_time.time; }
void ame_loop_set_scale(float scale) { ame_time_set_scale(&g_time, scale); }

static void resolve_loop(void) {
    ame_loop_desc d = app_loop();
    const char *forced = NULL;
    const char *vz = SDL_getenv("AME_LOOP_VARIABLE");
    const char *hz = SDL_getenv("AME_LOOP_HZ");
    const char *ms = SDL_getenv("AME_LOOP_MAX_STEPS");
    if (vz || hz || ms) {
        forced = "QA override";
        if (vz)
            d.mode = (vz[0] && vz[0] != '0') ? AME_LOOP_VARIABLE
                                             : AME_LOOP_FIXED;
        if (hz)
            d.hz = SDL_strtod(hz, NULL);
        if (ms)
            d.max_steps = (int)SDL_strtol(ms, NULL, 10);
    }
    ame_time_configure(&g_time, &d);
    g_step_hook = g_time.variable ? app_step : app_fixed;
    g_hook_name = g_time.variable ? "app_step" : "app_fixed";
    if (g_time.variable)
        ame_log(AME_LOG_INFO,
                "loop: VARIABLE%s  hook=%s  dt clamp=%.3f s  (per frame, no "
                "logic thread)", forced ? " [QA override]" : "", g_hook_name,
                g_time.hitch_max);
    else
        ame_log(AME_LOG_INFO,
                "loop: FIXED%s  hz=%.3f  hook=%s  gate=%d steps  dt clamp=%.3f s",
                forced ? " [QA override]" : "", 1.0 / g_time.step, g_hook_name,
                g_time.max_steps, g_time.hitch_max);
}

static int run_one_step(void) {
    in_begin_step(); /* input.txt: edges computed once per step */
    if (g_step_hook((float)g_time.delta) != 0)
        return 1;
    ame_time_commit(&g_time);
    return 0;
}

static int logic_thread(void *ud) {
    (void)ud;
    const double step = g_time.step;
    const double freq = (double)ame_app_backend_perf_freq(g_app_be);
    const Uint64 one = (Uint64)(freq * step);
    Uint64 next = ame_app_backend_perf_now(g_app_be);
    Uint64 last = next;
    while (atomic_load_explicit(&g_run, memory_order_relaxed)) {
        Uint64 now = ame_app_backend_perf_now(g_app_be);
        int n = ame_time_plan(&g_time, (double)(now - last) / freq);
        last = now;
        for (int i = 0; i < n; i++) {
            if (run_one_step() != 0) {
                atomic_store(&g_exit_code, 1);
                atomic_store(&g_run, 0);
                ame_request_quit();
                return 0;
            }
        }
        next += one;
        now = ame_app_backend_perf_now(g_app_be);
        if (now < next) {
            double wait_s = (double)(next - now) / freq;
            ame_app_backend_delay_ns(g_app_be, (uint64_t)(wait_s * 1e9));
        } else {
            next = now; /* woke late: do not add extra wakes on top */
        }
    }
    return 0;
}

/* --- capture-mode shots (Stage 0 exit for EVERY app) --------------------- */
static int g_shot_left = -1;
static char g_shot_path[256];
#ifdef _WIN32
static FILE *ame_shot_fopen(const char *path, const char *mode) {
    FILE *f = NULL;
    return fopen_s(&f, path, mode) == 0 ? f : NULL;
}
#define AME_SHOT_FOPEN(p, m) ame_shot_fopen((p), (m))
#else
#define AME_SHOT_FOPEN(p, m) fopen((p), (m))
#endif

static bool capture_shot_if_due(int w, int h);

void app_runtime_present(void) {
    audio_pump_backend(); /* keep the device fed across WM resize/expose */
    if (app_render() == 0)
        ame_app_backend_swap(g_app_be);
}

/* --- bring-up ------------------------------------------------------------ */
/* Whether app_resize's DEFAULT ran (src/app_hook_defaults/resize.c calls
 * the note below): the runtime must know the game has no resize hook, so
 * it can apply the aspect sync itself - and a camera app without one
 * fails loudly at boot instead of rendering stretched. The flag-based
 * detection replaced BOTH earlier spellings (the ELF weak-alias pointer
 * compare and the non-ELF weak def): the default is an archive member on
 * every platform now (README.txt in that directory). */
static bool g_resize_stub_ran = false;

void app_runtime_note_default_resize(void) {
    g_resize_stub_ran = true;
}

static bool app_resize_is_stub(void) {
    return g_resize_stub_ran;
}

int app_runtime_boot(int argc, char **argv,
                     const ame_app_backend_kind *chain, int chain_len) {
    g_argc = argc;
    g_argv = argv;
    const char *log_path = SDL_getenv("AME_LOG_FILE");
    if (log_path && log_path[0] && !ame_log_open(log_path))
        ame_log(AME_LOG_WARN, "could not open AME_LOG_FILE '%s'", log_path);

    int win_w = 1280, win_h = 720;
    const char *ew = SDL_getenv("AME_WINDOW_W");
    const char *eh = SDL_getenv("AME_WINDOW_H");
    if (ew && eh) {
        int w = atoi(ew), h = atoi(eh);
        if (w > 0 && h > 0) {
            win_w = w; win_h = h;
            /* an override that is not logged is hidden state (docs/env.txt) */
            ame_log(AME_LOG_INFO, "window: AME_WINDOW_W/H=%dx%d replaces the "
                    "app default 1280x720", w, h);
        }
    }
    const char *title = SDL_getenv("AME_WINDOW_TITLE");
    if (!title || !title[0])
        title = "ame app";
    else
        ame_log(AME_LOG_INFO, "window: AME_WINDOW_TITLE=\"%s\"", title);

    /* #134 P2: window + GL + timer come from the platform backend.
     * AME_APP_BACKEND picks it; unset = sdl3 then dummy (the audio
     * selection's shape). */
    const char *abk = SDL_getenv("AME_APP_BACKEND");
    if (abk && abk[0]) {
        ame_app_backend_kind appkind;
        if (SDL_strcasecmp(abk, "sdl3") == 0)
            appkind = AME_APP_BACKEND_SDL3;
        else if (SDL_strcasecmp(abk, "sdlpull") == 0)
            appkind = AME_APP_BACKEND_SDLPULL;
        else if (SDL_strcasecmp(abk, "dummy") == 0)
            appkind = AME_APP_BACKEND_DUMMY;
        else {
            ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                           "AME_APP_BACKEND=%s: expected sdl3, sdlpull or dummy",
                           abk);
            ame_log_last_error();
            return -1;
        }
        g_app_be = ame_app_backend_create(appkind, title, win_w, win_h);
    } else {
        /* the bootstrap's own preference chain (each glue names the
         * kinds its drive model can use); the last entry is always the
         * headless fallback. A kind this build lacks reports
         * AME_ERR_UNSUPPORTED and the chain moves on - logged, because a
         * silent fallback is hidden state (docs/env.txt rule). */
        for (int i = 0; i < chain_len && !g_app_be; i++) {
            g_app_be = ame_app_backend_create(chain[i], title, win_w, win_h);
            if (!g_app_be)
                ame_log(AME_LOG_WARN,
                        "AME_APP_BACKEND: kind %d unavailable (%s) - trying "
                        "the next in chain", (int)chain[i], ame_last_error());
        }
    }
    if (!g_app_be) {
        ame_log_last_error();
        return -1;
    }
    ame_log(AME_LOG_INFO, "AME_APP_BACKEND: platform path %s",
            ame_app_backend_name(g_app_be));
    rp_set_gl_loader(ame_app_backend_gl_loader(g_app_be));

    ame_time_init(&g_time); /* arithmetic defaults; resolve_loop decides */
    in_reset();
    in_set_backend(in_sdl_backend()); /* sensor opens ride the backend */
#if defined(AME_INPUT_ASYNCINPUT)
    if (!in_asyncinput_init())
        ame_log(AME_LOG_WARN, "asyncinput unavailable (device permissions?) - "
                "no raw keyboard/mouse; SDL does windowing only");
#endif
    audio_init(48000, 2); /* default mixer format; app_init() may re-init */

    if (app_init() != 0) {
        if (ame_last_error_code() == AME_ERR_OK)
            ame_set_error(AME_ERR_PLATFORM, "app_init returned failure");
        ame_log_last_error();
        return -1;
    }
    start_audio(); /* AFTER app_init: opens against the mixer's real format */

    /* The resize-hook probe (every platform now): the hook defaults are
     * archive members, so "is the hook the default?" can only be answered
     * by running it once and seeing whether the default's note fires (the
     * ELF weak-alias pointer compare is gone with the weak defs - they
     * never linked on COFF). A real app_resize gets one extra idempotent
     * call with the actual size at boot, which is its contract anyway. */
    if (rp_has_camera()) {
        int pw = 0, ph = 0;
        ame_app_backend_window_size_px(g_app_be, &pw, &ph);
        g_resize_stub_ran = false;
        if (pw > 0 && ph > 0)
            app_resize(pw, ph);
    }
    if (rp_has_camera() && app_resize_is_stub()) {
        ame_set_error(AME_ERR_PLATFORM,
                      "camera installed (rp_init desc or rp_set_camera) but "
                      "app_resize() is not implemented - implement "
                      "app_resize(int w, int h) to rebuild your camera on "
                      "window resize (app.h)");
        ame_log_last_error();
        return -1;
    }

    /* The game sets up for a DEFAULT size; sync it to the window's REAL
     * pixel size now (WM may have opened it larger/smaller or scaled it),
     * so the aspect is correct from the FIRST frame, not after a resize. */
    {
        int pw = 0, ph = 0;
        if (ame_app_backend_window_size_px(g_app_be, &pw, &ph) && pw > 0
            && ph > 0 && (pw != 1280 || ph != 720)) {
            rp_viewport(pw, ph);
            app_resize(pw, ph);
        }
    }
    {
        float scale = ame_app_backend_window_scale(g_app_be);
        if (scale > 0.0f) {
            g_mouse_scale = scale;
            g_mouse_scale_set = true;
        }
    }
    /* headless QA driver: extra presents shift game-level frame
     * counters (goldens count renders); real WMs need them */
    const char *drv = SDL_GetCurrentVideoDriver();
    if (drv && strcmp(drv, "offscreen") == 0)
        g_expose_redraw = false;
    atomic_store(&g_run, 1);
    atomic_store(&g_exit_code, 0);
    resolve_loop(); /* app_loop() -> state + hook + one log line */
    {
        /* QA/headless: AME_FIXED_FRAME_DT=seconds runs the logic INLINE in
         * the frame (exactly dt per rendered frame, no logic thread), so
         * frame N always sees sim time N*dt - byte-deterministic captures.
         * Logged as an override because threading is the audit's worst
         * case of silent state - a capture run and a normal run must not
         * differ with nothing in the log. */
        const char *ffd = SDL_getenv("AME_FIXED_FRAME_DT");
        if (ffd && ffd[0]) {
            g_fixed_dt = SDL_strtod(ffd, NULL);
            if (g_fixed_dt > 0.0)
                ame_log(AME_LOG_WARN, "loop: AME_FIXED_FRAME_DT=%.6f REPLACES "
                        "the declared %s policy: logic runs INLINE, %.3f s of "
                        "sim per rendered frame, NO logic thread (capture "
                        "mode)",
                        g_fixed_dt, g_time.variable ? "VARIABLE" : "FIXED",
                        g_fixed_dt);
        }
    }
    /* FIXED policy: the split-thread loop (loop.txt). A VARIABLE app has
     * no logic thread: its frame IS the step, so the measured frame dt is
     * the dt the app sees (time.h). */
    if (g_fixed_dt <= 0.0 && !g_time.variable)
        g_logic = SDL_CreateThread(logic_thread, "ame-logic", NULL);
    if (g_fixed_dt <= 0.0 && !g_time.variable && !g_logic) {
        ame_set_error(AME_ERR_PLATFORM, "could not create the logic thread");
        ame_log_last_error();
        return -1;
    }
    {
        const char *p = SDL_getenv("AME_SHOT_PPM");
        if (p && p[0]) {
            snprintf(g_shot_path, sizeof g_shot_path, "%s", p);
            const char *fr = SDL_getenv("AME_SHOT_FRAMES");
            g_shot_left = fr ? (int)SDL_strtol(fr, NULL, 0) : 5;
            if (g_shot_left < 1)
                g_shot_left = 1;
        } else {
            g_shot_left = 1000 * 1000; /* never */
        }
    }
    return 0;
}

/* --- the frame body (identical for every bootstrap) ---------------------- */
int app_runtime_frame(void) {
    if (!atomic_load_explicit(&g_run, memory_order_relaxed))
        return 0;
    /* pull-driven backends drain here; push-driven sdl3 has its events
     * delivered to the bootstrap's SDL_AppEvent instead (draining here
     * would steal them) */
    if (ame_app_backend_pulls_events(g_app_be))
        ame_app_backend_pump_events(g_app_be);
    audio_pump_backend();
    if (g_fixed_dt > 0.0) {
        /* fixed-frame QA mode: step logic inline, exact dt per frame,
         * bypassing the policy so captures stay byte-deterministic */
        in_begin_step();
        if (g_step_hook((float)g_fixed_dt) != 0)
            return 0;
    } else if (g_time.variable) {
        /* VARIABLE policy: no logic thread - the frame IS the step, with the
         * measured dt (time.h; tools/menus/calculators live here) */
        static Uint64 last;
        Uint64 now = ame_app_backend_perf_now(g_app_be);
        double freq = (double)ame_app_backend_perf_freq(g_app_be);
        double real = last ? (double)(now - last) / freq : 0.0;
        last = now;
        int n = ame_time_plan(&g_time, real);
        for (int i = 0; i < n; i++) {
            if (run_one_step() != 0)
                return 0;
        }
    }
    /* the logic thread cannot log its own failures into the reporting
     * thread's slot, so the inbox is drained once per frame (error.h). */
    (void)ame_error_drain();
    if (app_render() != 0)
        return 0;
    {
        int w = 0, h = 0;
        ame_app_backend_window_size_px(g_app_be, &w, &h);
        if (capture_shot_if_due(w, h))
            return 0; /* capture done: the app's job is over */
    }
    ame_app_backend_swap(g_app_be);
    return 1;
}

/* THE CAPTURE IS TWO-PHASE where the backend's readback is (the WebGPU
 * map lands on a later frame): the due frame REQUESTS, later frames
 * POLL THE SAME BUFFERS until rp_read_pixels answers true, and only
 * then does the PPM write happen and the app's job end. A one-frame-
 * late read is wrong for goldens (scenes animate; frame K-1 is not
 * frame K), so the request is pinned to its frame and the loop simply
 * lives one frame longer (the e81b62d review's demand: no capture
 * parity claim without real pixels - these are the real pixels). */
static uint8_t *g_shot_rgba, *g_shot_row;
static int g_shot_wait;

static void capture_shot_release(void) {
    free(g_shot_rgba);
    free(g_shot_row);
    g_shot_rgba = NULL;
    g_shot_row = NULL;
    g_shot_wait = 0;
}

static bool capture_shot_if_due(int w, int h) {
    if (g_shot_left <= 0 || !g_shot_path[0])
        return false;
    if (g_shot_left > 1) {
        g_shot_left--;
        return false;
    }
    if (w <= 0 || h <= 0) {
        g_shot_left = 0;
        return false;
    }
    /* RGBA8 read + flip to top-down RGB rows = P6 PPM */
    if (!g_shot_rgba) {
        g_shot_rgba = (uint8_t *)malloc((size_t)w * h * 4);
        g_shot_row = (uint8_t *)malloc((size_t)w * 3);
        if (!g_shot_rgba || !g_shot_row) {
            ame_set_error(AME_ERR_OUT_OF_MEMORY, "engine shot: out of memory");
            ame_log_last_error();
            capture_shot_release();
            g_shot_left = 0;
            return true;
        }
    }
    if (!rp_read_pixels(g_shot_rgba, w, h)) {
        if (ame_last_error_code() == AME_ERR_ASYNC_PENDING) {
            /* the map lands between frames: wait, bounded and named */
            if (++g_shot_wait > 240) {
                ame_set_error(AME_ERR_PLATFORM,
                              "engine shot: the readback never completed "
                              "(240 frames)");
                ame_log_last_error();
                capture_shot_release();
                g_shot_left = 0;
                return true;
            }
            return false; /* NOT done: the app stays alive to poll */
        }
        ame_log_last_error();
        capture_shot_release();
        g_shot_left = 0;
        return true;
    }
    uint8_t *rgba = g_shot_rgba;
    uint8_t *row = g_shot_row;
    g_shot_left = 0;
    {
        FILE *f = AME_SHOT_FOPEN(g_shot_path, "wb");
        if (f) {
            fprintf(f, "P6\n%d %d\n255\n", w, h);
            /* default: flip GL bottom-origin rows to top-down.
             * AME_SHOT_NOFLIP=1 cancels it for TOP-LEFT-origin offscreen
             * pbuffers, whose reads already come back top-down. */
            int noflip = SDL_getenv("AME_SHOT_NOFLIP") != NULL;
            for (int y = noflip ? 0 : h - 1;
                 noflip ? y < h : y >= 0;
                 noflip ? y++ : y--) {
                for (int x = 0; x < w; x++) {
                    const uint8_t *px = rgba + ((size_t)y * w + x) * 4;
                    row[x * 3 + 0] = px[0];
                    row[x * 3 + 1] = px[1];
                    row[x * 3 + 2] = px[2];
                }
                fwrite(row, 3, (size_t)w, f);
            }
            fclose(f);
            ame_log(AME_LOG_INFO, "engine shot -> %s", g_shot_path);
        } else {
            /* a capture that silently fails is the audit's worst case:
             * the run looked done and the artifact was never there */
            ame_set_errorf(AME_ERR_FILE_OPEN,
                           "engine shot: cannot open '%s' for writing",
                           g_shot_path);
            ame_log_last_error();
        }
    } else {
        /* the readback failing must report exactly like the open failure
         * above: a capture that silently fails is the audit's worst case -
         * the run looked done and the artifact was never there. Keep the
         * diagnosis rp_read_pixels already set in the message. */
        if (!rgba || !row)
            ame_set_error(AME_ERR_PLATFORM,
                          "engine shot: buffer allocation failed");
        ame_log(AME_LOG_ERROR, "engine shot: capture of '%s' failed: %s",
                g_shot_path, ame_last_error_detail());
    }
    capture_shot_release();
    return true;
}

/* --- teardown ------------------------------------------------------------ */
void app_runtime_shutdown(void) {
    atomic_store_explicit(&g_run, 0, memory_order_relaxed);
    if (g_logic) { /* stop the step thread before reporting its counters */
        SDL_WaitThread(g_logic, NULL);
        g_logic = NULL;
    }
    ame_log(AME_LOG_INFO, "loop summary: %llu steps, %llu dropped, "
            "sim %.3f s, wall %.3f s",
            (unsigned long long)g_time.frame,
            (unsigned long long)g_time.dropped, g_time.time,
            g_time.unscaled_time);
    app_quit();
    /* the device stops BEFORE the mixer's rings go away (audio.h) */
    ame_audio_backend_destroy(g_audio_be);
    g_audio_be = NULL;
    audio_shutdown();
#if defined(AME_INPUT_ASYNCINPUT)
    in_asyncinput_shutdown();
#endif
    in_sdl_shutdown();
    rp_shutdown();
    ame_app_backend_destroy(g_app_be); /* window + GL + timer go together */
    g_app_be = NULL;
}

/* the audio bring-up needs the mixer format app_init may have chosen, so
 * it runs after app_init (the #134 audit rule). */
static void start_audio(void) {
    const char *ab = SDL_getenv("AME_AUDIO_BACKEND");
    const ame_audio_backend_kind chain[3] = {
        AME_AUDIO_BACKEND_SDL3, AME_AUDIO_BACKEND_MINIAUDIO,
        AME_AUDIO_BACKEND_DUMMY,
    };
    const int rate = audio_sample_rate();
    const int ch = audio_channel_count();
    g_audio_rate = rate;
    if (ab && ab[0]) {
        ame_audio_backend_kind want = AME_AUDIO_BACKEND_SDL3;
        if (SDL_strcasecmp(ab, "sdl3") == 0)
            want = AME_AUDIO_BACKEND_SDL3;
        else if (SDL_strcasecmp(ab, "miniaudio") == 0)
            want = AME_AUDIO_BACKEND_MINIAUDIO;
        else if (SDL_strcasecmp(ab, "dummy") == 0)
            want = AME_AUDIO_BACKEND_DUMMY;
        else {
            ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                           "AME_AUDIO_BACKEND=%s: expected sdl3, "
                           "miniaudio or dummy", ab);
            ame_log_last_error();
            return;
        }
        g_audio_be = ame_audio_backend_create(want, rate, ch, 0);
    } else {
        for (int i = 0; i < 3 && !g_audio_be; i++)
            g_audio_be = ame_audio_backend_create(chain[i], rate, ch, 0);
    }
    if (!g_audio_be) {
        ame_log_last_error();
        return;
    }
    g_audio_pull =
        ame_audio_backend_active(g_audio_be) == AME_AUDIO_BACKEND_SDL3;
    ame_log(AME_LOG_INFO, "AME_AUDIO_BACKEND: device path %s",
            ame_audio_backend_name(g_audio_be));
}

/* the event layer's read-only view */
float app_runtime_mouse_scale(void) {
    return g_mouse_scale_set ? g_mouse_scale : 1.0f;
}
bool app_runtime_expose_redraw(void) {
    return g_expose_redraw;
}
bool app_runtime_window_size_px(int *w, int *h) {
    return ame_app_backend_window_size_px(g_app_be, w, h);
}
float app_runtime_window_scale(void) {
    return ame_app_backend_window_scale(g_app_be);
}
void app_runtime_set_mouse_scale(float scale) {
    if (scale > 0.0f) {
        g_mouse_scale = scale;
        g_mouse_scale_set = true;
    }
}
