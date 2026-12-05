/* ame-next — desktop SDL3 bootstrap + split threads (loop.txt).
 *
 * The engine owns the platform layer so games never duplicate it:
 *   SDL_AppInit  : window + GL context + subsystems + game app_init
 *                  + spawns the LOGIC thread (1000 Hz fixed step)
 *   SDL_AppEvent : window events; input backend writes atomics only
 *   SDL_AppIterate: game app_render + present (main thread, display rate)
 *   SDL_AppQuit  : stop logic thread, teardown, game app_quit
 *
 * On web (later stage) the same app_* hooks run under the Emscripten main
 * loop shim; this file is desktop-only and NOT compiled for AME_HEADLESS
 * test targets (tests drive the hooks directly).
 */
#ifndef AME_HEADLESS

/* SDL3 app-callback entry: SDL_main.h generates main() for this TU and runs
 * the SDL_AppInit/Event/Iterate/Quit loop below (loop.txt rule 1). */
#define SDL_MAIN_USE_CALLBACKS
#include <SDL3/SDL_main.h>
#include "ame/fs.h"
#include <stdio.h>

/* MSVC's UCRT deprecates bare fopen in favour of fopen_s, which under the
 * project's -Werror is a hard error on the windows clang job. SDL3 has no
 * FILE*-returning wrapper to lean on here (SDL_IOFromFile returns an
 * SDL_IOStream, and the PPM writer below needs fprintf/fputc on a real FILE*),
 * so this file gets the same thin shim src/fs.c uses. Not
 * _CRT_SECURE_NO_WARNINGS: defining that globally would hide every genuinely
 * unsafe use the deprecation exists to flag. */
#ifdef _WIN32
static FILE *ame_shot_fopen(const char *path, const char *mode) {
    FILE *f = NULL;
    return fopen_s(&f, path, mode) == 0 ? f : NULL;
}
#define AME_SHOT_FOPEN(p, m) ame_shot_fopen((p), (m))
#else
#define AME_SHOT_FOPEN(p, m) fopen((p), (m))
#endif
#include <string.h>
#include <stdlib.h> /* generates main() -> SDL_App* callbacks */

#include <ame/app.h>
#include <ame/audio.h>
#include <ame/audio_backend.h>
#include <ame/app_platform.h>
#include <ame/camera.h>
#include <ame/input.h>
#include <ame/render.h>

#include <SDL3/SDL.h>
#include <stdatomic.h>

static ame_app_backend *g_app_be = NULL; /* the platform seam (#134 P2):
                                          * window + GL + timer live behind it */

/* --- audio device pump (#134). The sdl3 backend is CALLBACK-DRIVEN: the
 * device pulls audio_render from its own thread, byte-identical to the old
 * path, and pays NOTHING here - the pump is one never-taken branch per
 * frame. Push-mode backends (miniaudio, dummy) have no pulling callback, so
 * the frame loop feeds them from a wall-clock accumulator. Cost audit: the
 * sample loop has zero abstraction (audio_render is untouched); the only
 * dispatch is one indirect call per <=1024-frame chunk through the backend
 * ops table, i.e. once per ~21 ms of audio, not per sample. */
static ame_audio_backend *g_audio_be = NULL;
static bool   g_audio_pull = false; /* sdl3: callback pulls, pump is idle */
static Uint64 g_audio_clock = 0;    /* perf counter of the next frame due */
static int    g_audio_rate = 48000; /* mixer rate at backend creation */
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

/* --- device abstraction backend (input.h): gamepads + motion sensors.
 * Touch rides the SDL finger events in the input switch below. All of it
 * only feeds the platform-neutral core (in_on_*); no gameplay here. */
static SDL_Gamepad *g_gp[AME_GAMEPAD_MAX];
static SDL_Sensor  *g_sens[AME_SENSOR_COUNT];

static void gp_close_slot(int slot) {
    if (slot < 0 || !g_gp[slot])
        return;
    SDL_CloseGamepad(g_gp[slot]);
    g_gp[slot] = NULL;
    in_on_device_remove(AME_DEV_GAMEPAD, slot);
}

#if defined(AME_INPUT_SDL) || !defined(AME_INPUT_ASYNCINPUT)
static bool         g_touch_dev_registered;

static int gp_slot_of_instance(SDL_JoystickID inst) {
    for (int i = 0; i < AME_GAMEPAD_MAX; i++)
        if (g_gp[i] && SDL_GetGamepadID(g_gp[i]) == inst)
            return i;
    return -1;
}

static void gp_open(SDL_JoystickID inst) {
    if (gp_slot_of_instance(inst) >= 0)
        return;
    int slot = -1;
    for (int i = 0; i < AME_GAMEPAD_MAX; i++)
        if (!g_gp[i]) { slot = i; break; }
    if (slot < 0)
        return;
    SDL_Gamepad *g = SDL_OpenGamepad(inst);
    if (!g)
        return;
    g_gp[slot] = g;
    in_on_device_add(AME_DEV_GAMEPAD, slot, SDL_GetGamepadName(g));
}

static int gp_map_button(SDL_GamepadButton b) {
    switch (b) {
    case SDL_GAMEPAD_BUTTON_SOUTH:         return AME_GP_A;
    case SDL_GAMEPAD_BUTTON_EAST:          return AME_GP_B;
    case SDL_GAMEPAD_BUTTON_WEST:          return AME_GP_X;
    case SDL_GAMEPAD_BUTTON_NORTH:         return AME_GP_Y;
    case SDL_GAMEPAD_BUTTON_BACK:          return AME_GP_BACK;
    case SDL_GAMEPAD_BUTTON_START:         return AME_GP_START;
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: return AME_GP_LSHOULDER;
    case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER:return AME_GP_RSHOULDER;
    case SDL_GAMEPAD_BUTTON_DPAD_UP:       return AME_GP_DPAD_UP;
    case SDL_GAMEPAD_BUTTON_DPAD_DOWN:     return AME_GP_DPAD_DOWN;
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT:     return AME_GP_DPAD_LEFT;
    case SDL_GAMEPAD_BUTTON_DPAD_RIGHT:    return AME_GP_DPAD_RIGHT;
    default:                               return -1;
    }
}

static int gp_map_axis(SDL_GamepadAxis a) {
    switch (a) {
    case SDL_GAMEPAD_AXIS_LEFTX:        return AME_GP_AXIS_LX;
    case SDL_GAMEPAD_AXIS_LEFTY:        return AME_GP_AXIS_LY;
    case SDL_GAMEPAD_AXIS_RIGHTX:       return AME_GP_AXIS_RX;
    case SDL_GAMEPAD_AXIS_RIGHTY:       return AME_GP_AXIS_RY;
    case SDL_GAMEPAD_AXIS_LEFT_TRIGGER: return AME_GP_AXIS_LT;
    case SDL_GAMEPAD_AXIS_RIGHT_TRIGGER:return AME_GP_AXIS_RT;
    default:                            return -1;
    }
}
#endif

static bool sdl_sensor_enable(int sensor) {
    if (g_sens[sensor])
        return true;
    SDL_SensorType want = sensor == AME_SENSOR_ACCEL ? SDL_SENSOR_ACCEL
                                                     : SDL_SENSOR_GYRO;
    int n = 0;
    SDL_SensorID *ids = SDL_GetSensors(&n);
    if (!ids)
        return false;
    bool ok = false;
    for (int i = 0; i < n && !ok; i++) {
        if (SDL_GetSensorTypeForID(ids[i]) != want)
            continue;
        SDL_Sensor *sn = SDL_OpenSensor(ids[i]);
        if (!sn)
            continue;
        g_sens[sensor] = sn;
        in_on_device_add(AME_DEV_SENSOR_ACCEL + sensor, 0,
                         SDL_GetSensorName(sn));
        ok = true;
    }
    SDL_free(ids);
    return ok;
}

static void sdl_sensor_disable(int sensor) {
    if (!g_sens[sensor])
        return;
    SDL_CloseSensor(g_sens[sensor]);
    g_sens[sensor] = NULL;
    in_on_device_remove(AME_DEV_SENSOR_ACCEL + sensor, 0);
}

static bool sdl_gamepad_rumble(int slot, float low, float high, int ms) {
    if (slot < 0 || slot >= AME_GAMEPAD_MAX || !g_gp[slot])
        return false;
    if (ms < 0 || low != low || high != high)
        return false;
    if (low < 0.0f) low = 0.0f; else if (low > 1.0f) low = 1.0f;
    if (high < 0.0f) high = 0.0f; else if (high > 1.0f) high = 1.0f;
    return SDL_RumbleGamepad(g_gp[slot], (Uint16)(low * 65535.0f + 0.5f),
                             (Uint16)(high * 65535.0f + 0.5f), (Uint32)ms);
}

static const ame_input_backend g_sdl_input_backend = {
    .enable = sdl_sensor_enable,
    .disable = sdl_sensor_disable,
    .rumble = sdl_gamepad_rumble,
};
static float g_mouse_scale = 1.0f; /* window px per point (HiDPI) */
static bool g_expose_redraw = true; /* offscreen (headless QA) opts out:
                                    * extra presents shift game-frame counters */
/* (the GL context is owned by the app platform backend) */
static SDL_Thread *g_logic = NULL;
static _Atomic int g_run;       /* 1 = running, 0 = stop requested */
static _Atomic int g_exit_code;
static int g_argc;
static char **g_argv;

void ame_request_quit(void) {
    atomic_store_explicit(&g_run, 0, memory_order_release);
}

int ame_argc(void) {
    return g_argc;
}

const char *ame_argv(int index) {
    return (index >= 0 && index < g_argc && g_argv) ? g_argv[index] : NULL;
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
/* --- loop state (time.h, loop.txt) -------------------------------------
 * The MODE is not runtime state: app_loop() is read ONCE at startup, the
 * hook it names is resolved into g_step_hook, and the whole thing is
 * logged. Nothing can change the mode afterwards. */
static ame_time g_time;
static int (*g_step_hook)(float);   /* app_fixed or app_step, chosen once */
static const char *g_hook_name = "?";

/* Weak fallbacks: a mode/hook mismatch fails loudly at the first step
 * instead of silently running an empty loop. */
#if defined(__GNUC__) || defined(__clang__)
#define AME_WEAK __attribute__((weak))
#else
#define AME_WEAK
#endif

AME_WEAK int app_fixed(float dt) {
    (void)dt;
    ame_set_error(AME_ERR_PLATFORM,
                  "app_loop() declared AME_LOOP_FIXED but app_fixed() is not "
                  "implemented - did you write app_step() instead? (app.h)");
    ame_log_last_error();
    return 1;
}

AME_WEAK int app_step(float dt) {
    (void)dt;
    ame_set_error(AME_ERR_PLATFORM,
                  "app_loop() declared AME_LOOP_VARIABLE but app_step() is not "
                  "implemented - did you write app_fixed() instead? (app.h)");
    ame_log_last_error();
    return 1;
}

AME_WEAK int app_event(const ame_ev *event) {
    (void)event;
    return 0;
}

AME_WEAK void app_quit(void) {
}

#if defined(__ELF__) || defined(__EMSCRIPTEN__)
static void ame_weak_app_resize(int w, int h) {
    (void)w;
    (void)h;
}

void app_resize(int w, int h)
    __attribute__((weak, alias("ame_weak_app_resize")));

static bool app_resize_is_stub(void) {
    void (*hook)(int, int) = app_resize;
    void (*stub)(int, int) = ame_weak_app_resize;
    return hook == stub;
}
#else
static bool g_resize_stub_ran = false;

AME_WEAK void app_resize(int w, int h) {
    (void)w;
    (void)h;
    g_resize_stub_ran = true;
}

static bool app_resize_is_stub(void) {
    return g_resize_stub_ran;
}
#endif

double ame_loop_fixed_dt(void) { return g_time.variable ? 0.0 : g_time.step; }
uint64_t ame_loop_dropped_steps(void) { return g_time.dropped; }
double ame_sim_time(void) { return g_time.time; }
void ame_loop_set_scale(float scale) { ame_time_set_scale(&g_time, scale); }

/* Resolve app_loop() into state + hook, then say so in the log. QA knobs
 * (AME_LOOP_HZ / AME_LOOP_VARIABLE / AME_LOOP_MAX_STEPS) override the
 * declaration and are logged as overrides, so the line is never a lie. */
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

/* QA/headless: AME_FIXED_FRAME_DT=seconds runs the logic INLINE in the
 * render iterate (exactly dt per rendered frame, no logic thread), so
 * frame N always sees sim time N*dt - byte-deterministic captures of
 * mid-game animation (with e.g. AME_AUTOPLAY). Unset = the app's policy
 * (default: split-thread 1 kHz loop, loop.txt). */
static double g_fixed_dt = 0.0;

/* one step of the declared mode: input edges, the resolved hook, commit */
static int run_one_step(void) {
    in_begin_step(); /* input.txt: edges computed once per step */
    if (g_step_hook((float)g_time.delta) != 0)
        return 1;
    ame_time_commit(&g_time);
    return 0;
}

/* FIXED-policy logic thread: wake every `step`, hand the MEASURED elapsed
 * time to ame_time_plan(), run what it asks for. A late wake therefore asks
 * for several steps; past max_steps the gate drops the excess, so the sim
 * slows instead of spiralling (time.h). */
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

SDL_AppResult SDL_AppInit(void **appstate, int argc, char **argv) {
    g_argc = argc;
    g_argv = argv;
    *appstate = NULL;
    const char *log_path = SDL_getenv("AME_LOG_FILE");
    if (log_path && log_path[0] && !ame_log_open(log_path))
        ame_log(AME_LOG_WARN, "could not open AME_LOG_FILE '%s'", log_path);
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO)) {
        ame_set_errorf(AME_ERR_PLATFORM, "SDL_Init failed: %s", SDL_GetError());
        ame_log_last_error();
        return SDL_APP_FAILURE;
    }
    if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD))
        ame_log(AME_LOG_WARN, "SDL_INIT_GAMEPAD failed: %s", SDL_GetError());
    if (!SDL_InitSubSystem(SDL_INIT_SENSOR))
        ame_log(AME_LOG_WARN, "SDL_INIT_SENSOR failed: %s", SDL_GetError());
    /* GL attributes moved with the window into the platform backend
     * (#134 P2): the sdl3 TU carries app_sdl.c's recipe verbatim. */
    int win_w = 1280, win_h = 720;
    const char *ew = SDL_getenv("AME_WINDOW_W");
    const char *eh = SDL_getenv("AME_WINDOW_H");
    if (ew && eh) {
        int w = atoi(ew), h = atoi(eh);
        if (w > 0 && h > 0) {
            win_w = w; win_h = h;
            /* an override that is not logged is hidden state (docs/env.txt):
             * say what replaced the default, every time */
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
        else if (SDL_strcasecmp(abk, "sdlop") == 0)
            appkind = AME_APP_BACKEND_SDLOP;
        else if (SDL_strcasecmp(abk, "dummy") == 0)
            appkind = AME_APP_BACKEND_DUMMY;
        else {
            ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                           "AME_APP_BACKEND=%s: expected sdl3, sdlop or dummy",
                           abk);
            ame_log_last_error();
            return SDL_APP_FAILURE;
        }
        g_app_be = ame_app_backend_create(appkind, title, win_w, win_h);
    } else {
        g_app_be = ame_app_backend_create(AME_APP_BACKEND_SDL3, title, win_w,
                                          win_h);
        if (!g_app_be)
            g_app_be = ame_app_backend_create(AME_APP_BACKEND_DUMMY, title,
                                              win_w, win_h);
    }
    if (!g_app_be) {
        ame_log_last_error();
        return SDL_APP_FAILURE;
    }
    ame_log(AME_LOG_INFO, "AME_APP_BACKEND: platform path %s",
            ame_app_backend_name(g_app_be));
    rp_set_gl_loader(ame_app_backend_gl_loader(g_app_be));

    ame_time_init(&g_time); /* arithmetic defaults; app_loop() decides the mode */
    in_reset();
    in_set_backend(&g_sdl_input_backend); /* sensor opens ride the backend */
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
        return SDL_APP_FAILURE;
    }

    /* #134: create the device backend AFTER app_init(), on purpose. Two
     * reasons, both fatal if ignored:
     *  - apps call audio_init[_cap]() in app_init(), and init_cap() memsets
     *    the mixer state; a device callback already running would race it.
     *  - the device must open against the mixer's ACTUAL format: an app that
     *    calls audio_init(44100, 2) must get a 44100 Hz device and pump, not
     *    a hardcoded 48000.
     * AME_AUDIO_BACKEND=sdl3|miniaudio|dummy picks the device path (unset =
     * first compiled kind, sdl3 first - the CMake default). An EXPLICIT choice
     * this build does not compile fails loudly (the dispatcher's
     * AME_ERR_UNSUPPORTED names AME_WITH_AUDIO_BACKEND). */
    {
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
                return SDL_APP_FAILURE;
            }
            g_audio_be = ame_audio_backend_create(want, rate, ch, 0);
        } else {
            for (int i = 0; i < 3 && !g_audio_be; i++)
                g_audio_be = ame_audio_backend_create(chain[i], rate, ch, 0);
        }
    }
    if (!g_audio_be) {
        ame_log_last_error();
        return SDL_APP_FAILURE;
    }
    g_audio_pull =
        ame_audio_backend_active(g_audio_be) == AME_AUDIO_BACKEND_SDL3;
    ame_log(AME_LOG_INFO, "AME_AUDIO_BACKEND: device path %s",
            ame_audio_backend_name(g_audio_be));

#if !defined(__ELF__) && !defined(__EMSCRIPTEN__)
    if (rp_has_camera()) {
        int pw = 0, ph = 0;
        ame_app_backend_window_size_px(g_app_be, &pw, &ph);
        g_resize_stub_ran = false;
        if (pw > 0 && ph > 0)
            app_resize(pw, ph);
    }
#endif
    if (rp_has_camera() && app_resize_is_stub()) {
        ame_set_error(AME_ERR_PLATFORM,
                      "camera installed (rp_init desc or rp_set_camera) but "
                      "app_resize() is not implemented - implement "
                      "app_resize(int w, int h) to rebuild your camera on "
                      "window resize (app.h)");
        ame_log_last_error();
        return SDL_APP_FAILURE;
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
        if (scale > 0.0f)
            g_mouse_scale = scale;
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
        /* Read AFTER the policy line so the log reads cause-then-effect: the
         * variable below does not tweak the declared policy, it REPLACES it
         * and removes the logic thread (docs/env.txt, MODEL column). That
         * was the audit's worst case of silent state - a capture run and a
         * normal run differed in threading with nothing in the log. */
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

    /* a VARIABLE app has no logic thread: its frame IS the step, so the
     * measured frame dt is the dt the app sees (time.h) */
    if (g_fixed_dt <= 0.0 && !g_time.variable)
        g_logic = SDL_CreateThread(logic_thread, "ame-logic", NULL);
    if (g_fixed_dt <= 0.0 && !g_time.variable && !g_logic) {
        ame_set_error(AME_ERR_PLATFORM,
                      "could not create the logic thread");
        ame_log_last_error();
        return SDL_APP_FAILURE;
    }
    return SDL_APP_CONTINUE;
}

/* WHICH SDL PRODUCER IS TALKING, AND THEREFORE WHAT ITS UNITS ARE.
 *
 * SDL does NOT expose the active text-input backend, so this is derived
 * from what the platform actually implies, verified against SDL 3.4.16:
 *
 *   Windows   SDL_windowskeyboard.c:811, :900-935 - the IMM32 path. The
 *             cursor is GCS_CURSORPOS, a WCHAR index, and the text is
 *             delivered as UTF-8. -> UTF-16 CODE UNIT index. The ONLY
 *             producer in the whole set that disagrees with the others.
 *   macOS     SDL_cocoakeyboard.m:139-144 - NSRange is UTF-16 and SDL
 *             converts to a UTF-32 code-unit count. -> CODEPOINT index.
 *   Linux     Three producers can be in play - the Wayland text-input
 *             protocol, X11/XIM, IBus and Fcitx (SDL_ime.c:57-81 picks
 *             between IBus and Fcitx; both are driven from the Wayland
 *             backend when the protocol is absent) - and all four report
 *             a CODEPOINT index.
 *
 *   Android   SDL_androidkeyboard.c NEVER calls SDL_SendEditingText.
 *             SDL 3.4.16's Android backend produces NO editing text at
 *             all - and the same is true of the Emscripten and UIKit
 *             backends. So the label the branch below returns is a
 *             PLACEHOLDER there: the event it labels never arrives.
 *             It is not a claim that Android runs the Wayland protocol.
 *
 * So the UNIT CONVENTION is decided by the OS family: Windows is UTF-16,
 * every other platform is codepoint. Within the Linux family SDL's
 * public API cannot say which of the four is active, and it does not
 * matter, because all four share one convention - naming one of them
 * here is a label for diagnostics, not a behavioural choice.
 *
 * The enum still names all six producers, so a platform whose convention
 * differs can be selected without changing the adapter. */
static ame_ime_backend sdl_ime_backend(void) {
#if defined(_WIN32)
    return AME_IME_BACKEND_WINDOWS;
#elif defined(__APPLE__)
    return AME_IME_BACKEND_COCOA;
#else
    /* Linux and the BSDs: Wayland, X11/XIM, IBus or Fcitx. They all report
     * a codepoint index, so the label is informational. The video driver
     * is the only thing SDL will tell us here, and it narrows the choice
     * to the Wayland family or the X11 family. */
    const char *drv = SDL_GetCurrentVideoDriver();
    if (drv && SDL_strcasecmp(drv, "x11") == 0)
        return AME_IME_BACKEND_X11_XIM;
    return AME_IME_BACKEND_WAYLAND;
#endif
}

static void present_frame(void);

SDL_AppResult SDL_AppEvent(void *appstate, SDL_Event *event) {
    (void)appstate;
    /* window layer first */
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
                            .x = event->drop.x * g_mouse_scale,
                            .y = event->drop.y * g_mouse_scale,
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
            && ame_app_backend_window_size_px(g_app_be, &pw, &ph) && pw > 0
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
        float scale = ame_app_backend_window_scale(g_app_be);
        if (scale > 0.0f)
            g_mouse_scale = scale;
        /* WM resize/expose: present a fresh full-viewport frame NOW so
         * the drag never shows a stale or bottom-left-anchored buffer */
        if (changed && g_expose_redraw)
            present_frame(); /* re-render at the NEW size immediately */
        else if (g_expose_redraw
                 && (event->type == SDL_EVENT_WINDOW_EXPOSED
                     || event->type == SDL_EVENT_WINDOW_RESTORED
                     || event->type == SDL_EVENT_WINDOW_MAXIMIZED))
            present_frame(); /* damage/restore: fresh frame NOW */
        return SDL_APP_CONTINUE;
    }
    case SDL_EVENT_WINDOW_FOCUS_LOST:
    case SDL_EVENT_WINDOW_MINIMIZED:
    case SDL_EVENT_WINDOW_HIDDEN:
        /* Alt-Tab / minimize / hide drops key-up / button-up events from the
         * OS, so clear all down state instead of leaving stuck movement (#29). */
        in_clear_down();
        /* Focus loss also ends the IME composition: the OS drops the
         * composing text, so the preedit must go with it. */
        in_on_ime_focus_lost();
        return SDL_APP_CONTINUE;
    default:
        break;
    }
#if defined(AME_INPUT_SDL) || !defined(AME_INPUT_ASYNCINPUT)
    /* SDL input backend (input.txt): write shared atomics ONLY — the logic
     * thread turns them into actions at the fixed step. */
    switch (event->type) {
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP:
        if (!event->key.repeat)
            in_on_key(event->key.scancode, event->type == SDL_EVENT_KEY_DOWN);
        break;
    case SDL_EVENT_MOUSE_MOTION:
        in_on_mouse_move(event->motion.x * g_mouse_scale,
                         event->motion.y * g_mouse_scale);
        break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP: {
        float x = event->button.x * g_mouse_scale;
        float y = event->button.y * g_mouse_scale;
        in_on_mouse_button_at(event->button.button - 1,
                              event->type == SDL_EVENT_MOUSE_BUTTON_DOWN,
                              x, y);
        break;
    }
    case SDL_EVENT_MOUSE_WHEEL:
        in_on_wheel(event->wheel.y);
        break;
    case SDL_EVENT_TEXT_EDITING:
        /* The preedit (the composing text) and its cursor. SDL does NOT
         * state the units of edit.start / edit.length in the header, and the
         * six SDL producers disagree: five report a CODEPOINT index and
         * Windows reports a UTF-16 CODE UNIT index. The adapter converts;
         * the platform layer only says which producer it is talking to.
         *
         * The event's text pointer is SDL's temporary string, released at
         * the top of the next SDL_PumpEventsInternal, so the adapter COPIES
         * it during this callback - that is the whole reason the copy is
         * taken here and not at poll time. */
        in_on_ime_preedit(event->edit.text ? event->edit.text : "",
                          (int)event->edit.start,
                          (int)event->edit.length,
                          sdl_ime_backend());
        break;
    case SDL_EVENT_TEXT_INPUT:
        /* Committed (final) text. SDL limits this event to 32 bytes for
         * SDL2 compatibility, so a paste arrives in several events - which
         * is exactly why the adapter queues committed text instead of
         * replacing it. */
        /* NB: the committed text lives in event->text.text (SDL_TextInputEvent),
         * NOT event->edit.text (SDL_TextEditingEvent) - the two events have
         * different payload structs and only the editing one has the
         * start/length cursor fields. */
        in_on_ime_commit(event->text.text ? event->text.text : "");
        break;
    case SDL_EVENT_FINGER_DOWN:
    case SDL_EVENT_FINGER_UP:
    case SDL_EVENT_FINGER_MOTION:
        if (!g_touch_dev_registered) {
            g_touch_dev_registered = true;
            in_on_device_add(AME_DEV_TOUCH, 0, "touchscreen");
        }
        in_on_touch((long)event->tfinger.fingerID, event->tfinger.x,
                    event->tfinger.y, event->type != SDL_EVENT_FINGER_UP);
        break;
    case SDL_EVENT_GAMEPAD_ADDED:
        gp_open(event->gdevice.which);
        break;
    case SDL_EVENT_GAMEPAD_REMOVED:
        gp_close_slot(gp_slot_of_instance(event->gdevice.which));
        break;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
    case SDL_EVENT_GAMEPAD_BUTTON_UP: {
        int slot = gp_slot_of_instance(event->gbutton.which);
        int btn = gp_map_button(event->gbutton.button);
        if (slot >= 0 && btn >= 0)
            in_on_gamepad_button(slot, btn,
                                 event->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN);
        break;
    }
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: {
        int slot = gp_slot_of_instance(event->gaxis.which);
        int axis = gp_map_axis(event->gaxis.axis);
        if (slot >= 0 && axis >= 0) {
            Sint16 v = event->gaxis.value;
            float norm = v < 0 ? (float)v / 32768.0f : (float)v / 32767.0f;
            in_on_gamepad_axis(slot, axis, norm);
        }
        break;
    }
    case SDL_EVENT_SENSOR_UPDATE:
        for (int sn = 0; sn < AME_SENSOR_COUNT; sn++)
            if (g_sens[sn]
                && SDL_GetSensorID(g_sens[sn]) == event->sensor.which)
                in_on_sensor(sn, event->sensor.data,
                             event->sensor.sensor_timestamp / 1000ull);
        break;
    default:
        break;
    }
#endif
    /* The notification is independent of the selected low-level input
     * backend; asyncinput may own the button state, but apps still receive
     * the same platform-neutral click contract. */
    if (event->type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
        const ame_ev ev = {
            .kind = AME_EV_CLICK,
            .x = event->button.x * g_mouse_scale,
            .y = event->button.y * g_mouse_scale,
            .button = event->button.button - 1
        };
        (void)app_event(&ev);
    }
    return SDL_APP_CONTINUE;
}

/* engine-level headless verification shot (Stage 0 exit for EVERY
 * app): AME_SHOT_PPM=path.ppm writes a zero-dependency P6 PPM after
 * AME_SHOT_FRAMES frames (default 5). Games with fancier needs (the
 * memory game's stb PNG path) keep their own AME_SCREENSHOT hook. */
static int g_shot_left = -1;
static char g_shot_path[256];

/* one render+present, callable from the EVENT path too: WM-driven
 * resize/expose needs a fresh frame SYNCHRONOUSLY or the user sees a
 * stale bottom-left-anchored buffer while dragging (resize glitch:
 * "content moves with the drag / doesn't update when enlarged"). */
static void present_frame(void) {
    audio_pump_backend(); /* keep the device fed across WM resize/expose */
    if (app_render() == 0)
        ame_app_backend_swap(g_app_be);
}

SDL_AppResult SDL_AppIterate(void *appstate) {
    (void)appstate;
    if (!atomic_load_explicit(&g_run, memory_order_relaxed))
        return SDL_APP_SUCCESS;
    audio_pump_backend();
    if (g_shot_left < 0) {
        /* SDL_getenv, not getenv: this file already reads every other AME_*
         * variable through SDL_getenv (the loop policy, log path, window
         * geometry, fixed-dt), and MSVC's UCRT deprecates bare getenv in
         * favour of _dupenv_s, which under the project's -Werror is a hard
         * error on the windows clang job. Using the SDL wrapper keeps this
         * file consistent and needs no shim of its own - app_sdl.c is the one
         * place SDL symbols are allowed, so leaning on SDL here costs nothing,
         * unlike in src/fs.c or src/render.c where a _WIN32 shim is the price
         * of staying platform-agnostic. */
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
    if (g_fixed_dt > 0.0) {
        /* fixed-frame QA mode: step logic inline, exact dt per frame,
         * bypassing the policy so captures stay byte-deterministic */
        in_begin_step();
        if (g_step_hook((float)g_fixed_dt) != 0)
            return SDL_APP_SUCCESS;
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
                return SDL_APP_SUCCESS;
        }
    }
    /* the logic thread cannot log its own failures into the reporting
     * thread's slot, so the inbox is drained once per frame: a step-thread
     * error surfaces in the log with its origin, instead of the app running
     * a broken simulation with an empty error slot (error.h, audit #3).
     * Returns immediately when nothing is pending - the common case. */
    (void)ame_error_drain();
    if (app_render() != 0)
        return SDL_APP_SUCCESS;
    /* AME_SHOT_PPM IS an exit: the capture is requested by CI and by every
     * headless check, and the app must STOP once it has written one. Without
     * this the frame was written and the app then ran forever - measured on a
     * default Release build, 19913 steps in a 20 s timeout - so every caller
     * depended on `timeout` to end it, and exit code 124 was the "success".
     * That masked the real question (did the app shut down CLEANLY?) behind a
     * kill, and it is what made the #134 audio-backend jobs fail: their step
     * runs two apps under one timeout budget and never got to the second. */
    if (g_shot_left > 0 && --g_shot_left == 0 && g_shot_path[0]) {
        int w = 0, h = 0;
        ame_app_backend_window_size_px(g_app_be, &w, &h);
        if (w > 0 && h > 0) {
            /* RGBA8 read + flip to top-down RGB rows = P6 PPM */
            uint8_t *rgba = (uint8_t *)malloc((size_t)w * h * 4);
            uint8_t *row = (uint8_t *)malloc((size_t)w * 3);
            if (rgba && row && rp_read_pixels(rgba, w, h)) {
                FILE *f = AME_SHOT_FOPEN(g_shot_path, "wb");
                if (f) {
                    fprintf(f, "P6\n%d %d\n255\n", w, h);
                    /* default: flip GL bottom-origin rows to top-down.
                     * AME_SHOT_NOFLIP=1 cancels it for TOP-LEFT-origin
                     * offscreen pbuffers (SDL offscreen + EGL pbuffer),
                     * whose reads already come back top-down. */
                    int noflip = SDL_getenv("AME_SHOT_NOFLIP") != NULL;
                    for (int y = noflip ? 0 : h - 1;
                         noflip ? y < h : y >= 0;
                         noflip ? y++ : y--) {
                        for (int x = 0; x < w; x++) {
                            const uint8_t *px =
                                rgba + ((size_t)y * w + x) * 4;
                            row[x * 3 + 0] = px[0];
                            row[x * 3 + 1] = px[1];
                            row[x * 3 + 2] = px[2];
                        }
                        fwrite(row, 3, (size_t)w, f);
                    }
                    fclose(f);
                    ame_log(AME_LOG_INFO, "engine shot -> %s", g_shot_path);
                }
            }
            free(rgba);
            free(row);
        }
        ame_app_backend_swap(g_app_be);
        return SDL_APP_SUCCESS;  /* capture done: the app's job is over */
    }
    ame_app_backend_swap(g_app_be);
    return SDL_APP_CONTINUE;
}

void SDL_AppQuit(void *appstate, SDL_AppResult result) {
    (void)appstate; (void)result;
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
    /* #134: the device stops BEFORE the mixer's rings go away - a live
     * callback may be inside au_pop() holding the command ring (audio.h) */
    ame_audio_backend_destroy(g_audio_be);
    g_audio_be = NULL;
    audio_shutdown();
#if defined(AME_INPUT_ASYNCINPUT)
    in_asyncinput_shutdown();
#endif
    for (int sn = 0; sn < AME_SENSOR_COUNT; sn++)
        sdl_sensor_disable(sn);
    for (int g = 0; g < AME_GAMEPAD_MAX; g++)
        gp_close_slot(g);
    in_set_backend(NULL);
    rp_shutdown();
    ame_app_backend_destroy(g_app_be); /* window + GL + timer go together */
    g_app_be = NULL;
    SDL_Quit();
    ame_log_close();
}

#endif /* !AME_HEADLESS */
