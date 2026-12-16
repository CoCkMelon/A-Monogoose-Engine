/* ame-next — web bootstrap for the SDLop web backend (build.txt rule 1:
 * thin per-target entry; the SAME app hooks as desktop, no forked game
 * logic). wasm32-wasi, NO Emscripten: the host runtime is web/sdlop.mjs
 * (SDLop's), the C<->JS contract is sdlop_web_host.h's, and the frame
 * loop is the host's requestAnimationFrame calling sdlop_web_frame().
 *
 * The entry shape is SDL_MAIN_USE_CALLBACKS, exactly like src/app_sdl.c
 * (the golden contract this file's semantics mirror): SDLop's
 * SDLOP_MainEntry runs main() once - which here means SDL's callback
 * bridge takes over and RETURNS, because main() must not block - and
 * SDLOP_MainFrame pumps events (SDL_AppEvent per event) and calls
 * SDL_AppIterate once per rAF. SDL_APP_CONTINUE keeps the loop;
 * SDL_APP_SUCCESS/FAILURE end it and SDL_AppQuit runs the teardown.
 *
 * SINGLE-THREADED by necessity: static hosts (GitHub Pages) send no
 * COOP/COEP headers, so there is no SharedArrayBuffer and no pthreads.
 * Each iteration runs fixed 1 ms logic substeps through an accumulator
 * (in_begin_step per substep, exactly like the desktop logic thread, so
 * pressed-edge semantics match), renders, and swaps. A 100-substep cap
 * turns extreme hitches into slow-motion instead of a spiral of death.
 *
 * Window/input go through SDL3-on-SDLop (canvas = the page's #canvas,
 * DOM events = SDL events). AUDIO DOES NOT GO THROUGH SDL: SDLop
 * implements no audio by design - the engine's audio is the wasm web
 * sink (src/audio_backend_web.c), and the PAGE keeps it fed by draining
 * ame_web_audio_drain() through web/ame_audio.mjs (attachAudio). That is
 * why this file does not ask SDL for SDL_INIT_AUDIO.
 *
 * Built by web/build.sh, NOT by the desktop CMake (see that script).
 * Required linker exports for the page shell and the audio glue:
 *   --export=ame_set_running --export=ame_audio_resume
 *   --export=ame_web_audio_drain --export=ame_web_audio_channels
 *   --export=malloc --export=free
 */
#include <ame/app.h>
#include <ame/audio.h>
#include <ame/input.h>
#include <ame/render.h>

#include <limits.h>
#include <math.h>

/* rhi_start/rhi_ready: the backend bring-up contract (src/internal/rhi.h).
 * Internal on purpose - the bootstrap is engine code, and the PUBLIC headers
 * do not grow a GPU-backend concept for one target's wiring. */
#include "internal/audio_backend_impl.h"
#include "internal/capture_shot.h"
#include "internal/rhi.h"

#define SDL_MAIN_USE_CALLBACKS
/* SDL_main.h is NOT pulled in by SDL.h (its own docs say so): it is the
 * single-header glue that GENERATES main() for this TU and runs the
 * SDL_App* callbacks - exactly as src/app_sdl.c includes it explicitly.
 * Without it, SDLOP_MainEntry's __main_void() call finds an undefined
 * weak main and traps at start-up (caught by the boot check). */
#include <SDL3/SDL_main.h>
#include <SDL3/SDL.h>


#ifndef AME_WEB_TITLE
#define AME_WEB_TITLE "ame-next"
#endif
#ifndef AME_WEB_W
#define AME_WEB_W 1280
#endif
#ifndef AME_WEB_H
#define AME_WEB_H 720
#endif

/* loop state (time.h): the same contract as the desktop bootstrap - app_loop()
 * is read once, its hook is resolved once, and the result is logged. */
static ame_time g_time;
static int (*g_step_hook)(float);
static const char *g_hook_name = "?";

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

/* The weak-alias hook-default trick (one shape now: this file builds only
 * for wasm32-wasi, and wasm-ld resolves weak aliases exactly like ELF -
 * the old split keyed on __ELF__/__EMSCRIPTEN__ and the flag-probe variant
 * existed for toolchains that cannot weak-alias at all). An app that
 * implements app_resize() overrides this default at link time. */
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

double ame_loop_fixed_dt(void) { return g_time.variable ? 0.0 : g_time.step; }
uint64_t ame_loop_dropped_steps(void) { return g_time.dropped; }
double ame_sim_time(void) { return g_time.time; }
void ame_loop_set_scale(float scale) { ame_time_set_scale(&g_time, scale); }

/* The web frame IS the only wake (there is no logic thread here - see the
 * file header), so the per-wake gate has to cover a whole FRAME of real time
 * or the sim silently runs slow. On the desktop the 1 kHz logic thread wakes
 * ~1000x/s, so `max_steps` 4 is generous; here the same 4 gates the sim to
 * 4 ms per frame, i.e. 4 ms x 60 Hz = 24% speed for an app that renders at
 * 60 Hz. Measured on the site (raymarch, headless Chromium): sim advanced
 * 0.21-0.22 s per wall second on BOTH stacks - SDL3/Emscripten at 58 wakes/s
 * and SDLop at 53 - with `dropped` climbing by ~6000 steps every 8 s. The
 * discard tracks the wake rate exactly, which is why the two builds felt
 * different without disagreeing about the clock: the wall clock was always
 * right (unscaled_time advanced 1.0000 s/s), only the conversion to steps
 * was losing time.
 *
 * So the cap is widened to cover one whole frame (ame_time_cap_for_frame():
 * a frame at 30 Hz or better never gates). Something still has to gate, or a
 * stalled frame becomes a catch-up storm: hitch_max caps real_dt at 0.25 s
 * before the plan, and the cap itself stays finite, so a frame worse than
 * 30 Hz runs the sim slow - as it should, because it IS slow - instead of
 * bursting. Web-only on purpose: dt stays exactly 1/hz and steps stay whole,
 * so the step policy, determinism and replays are untouched. */
/* AME_WEB_MIN_FRAME_HZ lives in internal/audio_backend_impl.h: the number is
 * one side of THE audio capacity relation (ring_seconds > 2/min_frame_hz),
 * and a constant asserted between two TUs must have ONE home. */

static void resolve_loop(void) {
    ame_loop_desc d = app_loop();
    if (d.mode != AME_LOOP_VARIABLE) { /* FIXED: the cap must cover a frame */
        int cap = ame_time_cap_for_frame(d.hz, AME_WEB_MIN_FRAME_HZ);
        if (cap > d.max_steps)
            d.max_steps = cap;
    }
    ame_time_configure(&g_time, &d);
    g_step_hook = g_time.variable ? app_step : app_fixed;
    g_hook_name = g_time.variable ? "app_step" : "app_fixed";
    if (g_time.variable)
        ame_log(AME_LOG_INFO, "loop: VARIABLE  hook=%s  dt clamp=%.3f s",
                g_hook_name, g_time.hitch_max);
    else
        ame_log(AME_LOG_INFO,
                "loop: FIXED  hz=%.3f  hook=%s  gate=%d steps  dt clamp=%.3f s",
                1.0 / g_time.step, g_hook_name, g_time.max_steps,
                g_time.hitch_max);
}

static SDL_Window *g_window;
static SDL_GLContext g_gl;
static float g_mouse_scale = 1.0f;
static int g_running = 1;
static int g_paused; /* page-shell PARKED state (ame_set_running): the loop
                      * stays alive and does nothing - the loader pauses
                      * off-screen games "so one rAF loop runs at a time"
                      * and must be able to resume them, and the profile
                      * test parks the app while it queues imports. This is
                      * NOT a quit: g_running is the quit channel. */
static int g_quit_called;
static double g_last_time;
static int g_argc;
static char **g_argv;

/* The VBO trio (rhi_vbo_init/mapped_ptr/flush) is a BACKEND entry point
 * and lives in src/rhi_wgpu.c. web/build.sh --gpu refuses the build if a
 * shim for it reappears here: a backend entry point in the bootstrap
 * hides the real one's absence from every link trace and gate (the
 * e81b62d review caught exactly that). */

static void web_shutdown(void);

/* TWO-PHASE BACKEND BRING-UP (rhi.h: rhi_start/rhi_ready).
 *
 * rhi_start(window) kicks the backend right after the window exists. GL comes
 * up synchronously, so on that backend the engine init below still runs inside
 * SDL_AppInit exactly as it always did. A WebGPU device only exists after the
 * host's event loop has turned (requestAdapter/requestDevice callbacks), so on
 * that backend SDL_AppInit returns and SDL_AppIterate polls rhi_ready() before
 * the FIRST render init (rp_init -> rhi_init) - the shape the W3b probe
 * (tools/web_rhi_wgpu_check_main.c) proved. g_engine_inited is the once gate:
 * the init runs exactly once, whichever callback got there first. */
static int g_engine_inited;
static int g_ready_polls;
#if defined(AME_RHI_WGPU)
static int g_rhi_started;   /* rhi_start ran: the backend owns resources
                             * even if the device never arrived - the
                             * wgpu teardown's guard (GL's backend dies
                             * with its context below) */
#endif
static int g_engine_live;   /* set only after app_init succeeds: the app-
                             * dependent teardown must not run against a
                             * half-built engine (e81b62d review) */

void ame_request_quit(void) {
    /* the host's loop ends at the NEXT iteration (SDLOP_MainFrame sees a
     * non-CONTINUE result and hands the exit code on); there is no
     * main-loop cancel API to call and nothing to tear down here -
     * teardown is SDL_AppQuit's, exactly once. */
    g_running = 0;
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
    return (double)SDL_GetPerformanceCounter()
         / (double)SDL_GetPerformanceFrequency();
}

void ame_sleep_seconds(double seconds) {
    if (seconds > 0.0)
        SDL_Delay((Uint32)(seconds * 1000.0));
}

static void sync_mouse_scale(void) {
    int iw = 0, ih = 0, pw = 0, ph = 0;
    if (SDL_GetWindowSize(g_window, &iw, &ih) && iw > 0
        && SDL_GetWindowSizeInPixels(g_window, &pw, &ph) && pw > 0)
        g_mouse_scale = (float)pw / (float)iw;
}

/* page shell controls (kept minimal; the names are the contract the
 * loader page has called since the first web ship). Exported by the
 * LINKER (--export=ame_set_running --export=ame_audio_resume in
 * web/build.sh), not by a toolchain attribute: the source stays free of
 * any one toolchain's export spelling. */
void ame_set_running(int r) {
    int was = g_paused;
    g_paused = r ? 0 : 1;
    /* ONE LOG LINE PER TRANSITION: a game that goes quiet must say so
     * ("web: paused" - the page asked) - silence is indistinguishable
     * from a hung engine otherwise, and the site smoke asserts the
     * pause never fires behind the visitor's back. */
    if (was != g_paused)
        ame_log(AME_LOG_INFO, g_paused ? "web: paused (the page asked)"
                                       : "web: resumed");
}
void ame_audio_resume(void) {
    /* idempotent: covers attach-before-gesture. On this target the audio
     * device is the wasm web sink; the UNLOCK gesture is the page's
     * AudioContext.resume() in web/ame_audio.mjs (handle.resume()), which
     * the loader calls from the same user event that calls this.
     * RESUME IS A NO-OP UNTIL THE MIXER EXISTS: the WebGPU boot defers
     * engine init past the page's first resume call, and an attach
     * before audio_init latches AME_ERR_NOT_INITIALIZED - which the
     * bring-up poll then read as "the backend failed" and killed the
     * boot (found by the site loader smoke on the WebGPU flavor). */
    if (audio_sample_rate() > 0)
        audio_attach_sdl();
}

/* gamepad slots for the browser backend (same contract as native SDL:
 * hot-plug order slots, canonical buttons/axes; input.txt DEVICES) */
static SDL_Gamepad *g_gp[AME_GAMEPAD_MAX];
static bool g_touch_dev_registered;

static int web_gp_slot(SDL_JoystickID inst) {
    for (int i = 0; i < AME_GAMEPAD_MAX; i++)
        if (g_gp[i] && SDL_GetGamepadID(g_gp[i]) == inst)
            return i;
    return -1;
}

static void web_gp_open(SDL_JoystickID inst) {
    if (web_gp_slot(inst) >= 0)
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

static void web_gp_close(int slot) {
    if (slot < 0 || !g_gp[slot])
        return;
    SDL_CloseGamepad(g_gp[slot]);
    g_gp[slot] = NULL;
    in_on_device_remove(AME_DEV_GAMEPAD, slot);
}

static int web_gp_button(SDL_GamepadButton b) {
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

static int web_gp_axis(SDL_GamepadAxis a) {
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

static SDL_AppResult on_event(SDL_Event *e) {
    switch (e->type) {
    case SDL_EVENT_QUIT: {
        const ame_ev ev = { .kind = AME_EV_QUIT };
        (void)app_event(&ev);
        ame_request_quit();
        return SDL_APP_SUCCESS;
    }
    case SDL_EVENT_DROP_FILE: {
        /* SDL reports the drop position in WINDOW POINTS (in the browser:
         * CSS pixels), like every other SDL position, and the engine's
         * contract (ame/app.h) is WINDOW PIXELS - so it is scaled like the
         * mouse positions below. Without this a drop on a 2x display
         * landed at half the position the game was told about. */
        const ame_ev ev = { .kind = AME_EV_DROP_FILE,
                            .x = e->drop.x * g_mouse_scale,
                            .y = e->drop.y * g_mouse_scale,
                            .path = e->drop.data };
        (void)app_event(&ev);
        return SDL_APP_CONTINUE;
    }
    case SDL_EVENT_WINDOW_RESIZED:
    case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED: {
        /* event data can be POINTS; the drawable is PIXELS: re-query */
        int pw = 0, ph = 0;
        if (SDL_GetWindowSizeInPixels(g_window, &pw, &ph) && pw > 0 && ph > 0) {
            /* app_resize is GAME code: it must not run before app_init. A
             * resize that lands during the WebGPU bring-up wait is not lost -
             * web_engine_init re-queries the pixel size when it runs. On GL
             * the init already happened in SDL_AppInit, so this stays the
             * same unconditional path it always was. */
            if (g_engine_live) { /* LIVE, not inited (the 8c928c0 audit):
                                  * a resize after a FAILED app_init must
                                  * not call into the dead engine's hooks */
                rp_viewport(pw, ph);
                app_resize(pw, ph);
            }
        }
        sync_mouse_scale();
        return SDL_APP_CONTINUE;
    }
    case SDL_EVENT_WINDOW_FOCUS_LOST:
    case SDL_EVENT_WINDOW_MINIMIZED:
    case SDL_EVENT_WINDOW_HIDDEN:
        /* Tab switch / blur / minimize drops key-up / pointer-up events in the
         * browser; clear down state to prevent stuck keys (#29). */
        in_clear_down();
        /* Focus loss also ends the IME composition (#3): the OS drops the
         * composing text, so the preedit must go with it. */
        in_on_ime_focus_lost();
        return SDL_APP_CONTINUE;
    default:
        break;
    }
    /* SDL input backend: write shared atomics ONLY (input.txt).
     * Touch + gamepad mirror the native SDL backend so the browser
     * gets the same device abstraction (sensor opens stay absent:
     * no backend ops registered here, in_sensor_enable() is false). */
    switch (e->type) {
    case SDL_EVENT_FINGER_DOWN:
    case SDL_EVENT_FINGER_UP:
    case SDL_EVENT_FINGER_MOTION:
        if (!g_touch_dev_registered) {
            g_touch_dev_registered = true;
            in_on_device_add(AME_DEV_TOUCH, 0, "touchscreen");
        }
        in_on_touch((long)e->tfinger.fingerID, e->tfinger.x, e->tfinger.y,
                    e->type != SDL_EVENT_FINGER_UP);
        break;
    case SDL_EVENT_GAMEPAD_ADDED:
        web_gp_open(e->gdevice.which);
        break;
    case SDL_EVENT_GAMEPAD_REMOVED:
        web_gp_close(web_gp_slot(e->gdevice.which));
        break;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
    case SDL_EVENT_GAMEPAD_BUTTON_UP: {
        int slot = web_gp_slot(e->gbutton.which);
        int btn = web_gp_button(e->gbutton.button);
        if (slot >= 0 && btn >= 0)
            in_on_gamepad_button(slot, btn,
                                 e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN);
        break;
    }
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: {
        int slot = web_gp_slot(e->gaxis.which);
        int axis = web_gp_axis(e->gaxis.axis);
        if (slot >= 0 && axis >= 0) {
            Sint16 v = e->gaxis.value;
            float norm = v < 0 ? (float)v / 32768.0f : (float)v / 32767.0f;
            in_on_gamepad_axis(slot, axis, norm);
        }
        break;
    }
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP:
        if (!e->key.repeat)
            in_on_key(e->key.scancode, e->type == SDL_EVENT_KEY_DOWN);
        break;
    case SDL_EVENT_MOUSE_MOTION:
        in_on_mouse_move(e->motion.x * g_mouse_scale,
                         e->motion.y * g_mouse_scale);
        break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP: {
        float x = e->button.x * g_mouse_scale;
        float y = e->button.y * g_mouse_scale;
        in_on_mouse_button_at(e->button.button - 1,
                              e->type == SDL_EVENT_MOUSE_BUTTON_DOWN,
                              x, y);
        if (e->type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
            const ame_ev ev = { .kind = AME_EV_CLICK, .x = x, .y = y,
                                .button = e->button.button - 1 };
            (void)app_event(&ev);
        }
        break;
    }
    case SDL_EVENT_MOUSE_WHEEL:
        in_on_wheel(e->wheel.y);
        break;
    case SDL_EVENT_TEXT_INPUT:
        /* Committed (final) text. Committed text has NO CURSOR, so it needs
         * no unit conversion - which is why the web path can deliver text
         * without naming a producer at all.
         *
         * NB: SDL_EVENT_TEXT_EDITING is deliberately NOT dispatched here.
         * The SDLop web backend's DOM input produces committed text only:
         * the browser composes the IME internally and hands the FINAL text
         * to the page's keydown/keypress path, so on web there is no
         * preedit and therefore no cursor whose units would need
         * converting. If the backend ever grows a web editing event, it
         * will come from the browser's selectionStart/selectionEnd, which
         * are UTF-16 code units, and this branch must then name that
         * producer explicitly - guessing it would be exactly the bug the
         * adapter exists to prevent. */
        in_on_ime_commit(e->text.text ? e->text.text : "");
        break;
    default:
        break;
    }
    return SDL_APP_CONTINUE;
}

static void web_shutdown(void) {
    if (g_quit_called)
        return;
    g_quit_called = 1;
    /* EVERY STEP GUARDS ITS OWN STATE (the 8c928c0 audit): a partial
     * bring-up - a failed app_init, a refused device, a broken context -
     * must still release what DID start. The old all-or-nothing engine
     * gate skipped the whole teardown and leaked the context, the window,
     * SDL itself and the log. */
    if (g_engine_live) {
        app_quit();
        rp_shutdown();
    }
    if (g_engine_inited) { /* web_engine_init got as far as audio_init */
        audio_shutdown();
        for (int g = 0; g < AME_GAMEPAD_MAX; g++)
            web_gp_close(g);
    }
#if defined(AME_RHI_WGPU)
    /* The WebGPU backend owns its device, surface and handle tables and
     * rp_shutdown does NOT release them (the GL backend is torn down with
     * its context below). Without this the device leaks on quit - harmless
     * in a tab teardown, a real leak in the probe/embedding case. */
    if (g_rhi_started)
        rhi_shutdown();
#endif
    if (g_gl) {
        SDL_GL_DestroyContext(g_gl);
        g_gl = NULL;
    }
    if (g_window) {
        SDL_DestroyWindow(g_window);
        g_window = NULL;
    }
    SDL_Quit();
    ame_log_close();
}

/* The engine half of bring-up, ONCE: everything that needs a live renderer
 * (audio attach, app_init -> rp_init -> rhi_init, the camera/resize contract,
 * the loop resolution). Called from SDL_AppInit when the backend is already
 * ready (every GL build) and from SDL_AppIterate the first time rhi_ready()
 * turns true (WebGPU, where the device lands asynchronously). */

static SDL_AppResult web_engine_init(void) {
    g_engine_inited = 1;
    ame_time_init(&g_time); /* arithmetic defaults; app_loop() decides */
    in_reset();
    audio_init(48000, 2);
    audio_attach_sdl();

    if (app_init() != 0) {
        if (ame_last_error_code() == AME_ERR_OK)
            ame_set_error(AME_ERR_PLATFORM, "app_init returned failure");
        ame_log_last_error();
        return SDL_APP_FAILURE;
    }
    g_engine_live = 1;
    if (rp_has_camera() && app_resize_is_stub()) {
        ame_set_error(AME_ERR_PLATFORM,
                      "camera installed (rp_init desc or rp_set_camera) but "
                      "app_resize() is not implemented - implement "
                      "app_resize(int w, int h) to rebuild your camera on "
                      "window resize (app.h)");
        ame_log_last_error();
        return SDL_APP_FAILURE;
    }
    /* sync the game to the canvas REAL pixel size from frame one */
    {
        int pw = 0, ph = 0;
        if (SDL_GetWindowSizeInPixels(g_window, &pw, &ph) && pw > 0 && ph > 0
            && (pw != AME_WEB_W || ph != AME_WEB_H)) {
            rp_viewport(pw, ph);
            app_resize(pw, ph);
        }
    }
    sync_mouse_scale();
    g_quit_called = 0;
    g_last_time = 0.0;
    resolve_loop();
    capture_shot_init(); /* the shared Stage-0 shot flow (capture_shot.h) */

    /* SDL3 contract: CONTINUE enters the loop; SUCCESS here would mean
     * "done, quit cleanly" and the app would exit after one frame (the
     * mistake the capture-parity check caught in app_sdl.c). */
    return g_running ? SDL_APP_CONTINUE : SDL_APP_SUCCESS;
}

/* --- the SDL_MAIN_USE_CALLBACKS entry (the shape app_sdl.c sets) --------- */

SDL_AppResult SDL_AppInit(void **appstate, int argc, char **argv) {
    *appstate = NULL;
    g_argc = argc;
    g_argv = argv;
    /* THE ONE WEB PATH (S6): SDLop's wasm32-wasi target. The Emscripten
     * branch (its SDL3-audio device + the Module['canvas'] selector
     * hint) left with the emcc bundles this commit replaces. */
    /* NO SDL_INIT_AUDIO: SDLop implements no audio by design. The
     * engine's audio is the wasm web sink, wired by audio_init() +
     * audio_attach_sdl() below (the compiled-aware chain leads with
     * AME_AUDIO_BACKEND_WEB on __wasi__; see src/audio.c). */
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        ame_set_errorf(AME_ERR_PLATFORM, "SDL_Init failed: %s", SDL_GetError());
        ame_log_last_error();
        return SDL_APP_FAILURE;
    }
    if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD))
        ame_log(AME_LOG_WARN, "SDL_INIT_GAMEPAD failed: %s", SDL_GetError());
#if !defined(AME_RHI_WGPU)
    /* WebGL 2 context = GLES3. The canvas is the page's #canvas - the
     * host owns canvas choice (sdlop_host_win_create), so there is no
     * selector hint and no Module['canvas'] lookup here. */
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK,
                        SDL_GL_CONTEXT_PROFILE_ES);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24);
#endif

#if defined(AME_RHI_WGPU)
    /* WebGPU owns the canvas: SDLop_webgpu.h refuses SDL_WINDOW_OPENGL on a
     * window used with WebGPU - a canvas holds ONE context kind, and asking
     * for a GL one makes the WebGPU surface unobtainable. */
    g_window = SDL_CreateWindow(AME_WEB_TITLE, AME_WEB_W, AME_WEB_H,
                                SDL_WINDOW_RESIZABLE);
#else
    g_window = SDL_CreateWindow(AME_WEB_TITLE, AME_WEB_W, AME_WEB_H,
                                SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE);
#endif
    if (!g_window) {
        ame_set_errorf(AME_ERR_PLATFORM, "window creation failed: %s",
                       SDL_GetError());
        ame_log_last_error();
        return SDL_APP_FAILURE;
    }

    /* THE BRING-UP KICK, right after the window exists and before ANY
     * renderer init (rp_init -> load_gl -> rhi_init): the backend records the
     * window it draws into here. On GL this is just the record (ready at
     * once); on WebGPU it starts the adapter/device chain. */
    rhi_start(g_window);
#if defined(AME_RHI_WGPU)
    g_rhi_started = 1;
#endif

#if !defined(AME_RHI_WGPU)
    g_gl = SDL_GL_CreateContext(g_window);
    if (!g_gl) {
        ame_set_errorf(AME_ERR_PLATFORM, "GL context creation failed: %s",
                       SDL_GetError());
        ame_log_last_error();
        return SDL_APP_FAILURE;
    }
    SDL_GL_SetSwapInterval(1);

    /* The proc table is the web backend's generated trampolines
     * (webgl_api.def -> tools/gen_webgl.py). The getter is SDLop's raw
     * lookup - context-free, unlike SDL_GL_GetProcAddress - so a
     * resolution can never depend on make-current bookkeeping. */
    extern void *SDLOP_WebGLGetProcAddress(const char *name);
    rp_set_gl_loader((ame_gl_getproc_fn)SDLOP_WebGLGetProcAddress);
#endif /* !AME_RHI_WGPU */

    if (!rhi_ready()) {
        /* WebGPU only (GL is ready the moment rhi_start returns): the device
         * arrives through the host's event loop, so the engine init moves to
         * SDL_AppIterate. This line is load-bearing for the boot gate: it is
         * the observed "not ready yet" half of the transition the gate
         * asserts (wait line BEFORE ready line BEFORE the app's rp_init line). */
        ame_log(AME_LOG_INFO,
                "web: rhi_start: device not ready at window creation - "
                "engine init waits for the loop (rhi_ready)");
        return SDL_APP_CONTINUE;
    }
    return web_engine_init();
}

SDL_AppResult SDL_AppEvent(void *appstate, SDL_Event *event) {
    (void)appstate;
    return on_event(event);
}

SDL_AppResult SDL_AppIterate(void *appstate) {
    (void)appstate;
    if (!g_running)
        return SDL_APP_SUCCESS;
    if (!g_engine_inited) {
        /* The WebGPU bring-up gate: the device is delivered BETWEEN frames
         * (rhi_start's callbacks run when the host's loop turns), so the
         * FIRST render init must wait here - a C busy-wait could never see
         * it. On GL this block never runs (web_engine_init ran in
         * SDL_AppInit), so GL apps are untouched. */
        if (!rhi_ready()) {
            g_ready_polls++;
            /* A DEFINITIVE bring-up failure must not spin to the
             * timeout: the backend sets the error when the request is
             * refused (no navigator.gpu, no adapter, no device, no
             * surface) - fail now, with that error, instead of burning
             * ~10 s of polls first (e81b62d review). */
            if (ame_last_error_code() != AME_ERR_OK) {
                ame_log_last_error();
                return SDL_APP_FAILURE;
            }
            /* A device that never arrives must FAIL by name, not hang the
             * page: 600 frames is ~10 s at 60 Hz. */
            if (g_ready_polls > 600) {
                ame_set_error(AME_ERR_PLATFORM,
                              "rhi_ready() never became true - the WebGPU "
                              "device request did not complete (no adapter?); "
                              "engine init is refused rather than run against "
                              "a dead backend");
                ame_log_last_error();
                return SDL_APP_FAILURE;
            }
            return SDL_APP_CONTINUE;
        }
        ame_log(AME_LOG_INFO, "web: rhi_ready after %d poll(s) - engine init",
                g_ready_polls);
        SDL_AppResult r = web_engine_init();
        if (r != SDL_APP_CONTINUE)
            return r;
    }
    /* FEED THE PUSH DEVICE (audio.h's audio_pump_device contract): the
     * web sink is a ring the PAGE drains (web/ame_audio.mjs attachAudio
     * -> ame_web_audio_drain), and nothing on wasm pulls the mixer
     * (SDLop has no audio callback by design), so the frame's wall
     * clock is the mixer's only clock. This runs even while paused:
     * the device keeps being fed (voices ring out; the ring never
     * underruns into the page's zero-fill silence). */
    audio_pump_device(ame_time_seconds());
    if (g_paused)
        return SDL_APP_CONTINUE; /* parked: alive but idle until resumed */

    double now = ame_time_seconds();
    double dt = g_last_time > 0.0 ? now - g_last_time : 0.0;
    g_last_time = now;
    /* the same gate the desktop loop uses: a hidden tab clamps, an overloaded
     * frame drops steps instead of bursting (time.h) */
    int steps = ame_time_plan(&g_time, dt);
    for (int i = 0; i < steps; i++) {
        in_begin_step();
        if (g_step_hook((float)g_time.delta) != 0)
            return SDL_APP_FAILURE;
        ame_time_commit(&g_time);
        /* ame_request_quit() from inside a hook stops HERE: the rest of
         * the substeps and a whole extra render/swap are work the quit
         * already asked not to do */
        if (!g_running)
            return SDL_APP_SUCCESS;
    }

#if defined(AME_RHI_WGPU)
    /* The WebGPU backend submits and presents in rhi_frame_end, and the
     * renderer core speaks only passes/blits (render.c never brackets a
     * frame): without this bracket nothing reaches the queue - measured as
     * 9 drawn surface passes, 0 submits, a canvas that never updates. */
    rhi_frame_begin();
#endif
    if (app_render() != 0) {
#if defined(AME_RHI_WGPU)
        /* the frame must CLOSE even on failure: abandoning the encoder
         * and the acquired surface texture leaks the frame's GPU state
         * (e81b62d review) */
        rhi_frame_end();
#endif
        return SDL_APP_FAILURE;
    }
    /* THE SHOT (Stage 0 exit for every app): after the frame's draws are
     * encoded and before the present. On WebGPU the capture's copy is
     * encoded into THIS frame's encoder (rhi_read_pixels), so it must run
     * before rhi_frame_end submits; the completion lands on a later frame
     * and the flow keeps the loop alive until it does (capture_shot.h).
     * Without this call the web build had no capture at all - the gap
     * W3c.2c's parity gate found. */
    {
        int pw = 0, ph = 0;
        SDL_GetWindowSizeInPixels(g_window, &pw, &ph);
        if (capture_shot_if_due(pw, ph)) {
#if defined(AME_RHI_WGPU)
            rhi_frame_end(); /* submit the closing frame before exiting */
#endif
            ame_request_quit();
            return SDL_APP_SUCCESS;
        }
    }
#if defined(AME_RHI_WGPU)
    rhi_frame_end();
#else
    /* GL presents by swapping. */
    SDL_GL_SwapWindow(g_window);
#endif
    return SDL_APP_CONTINUE;
}

void SDL_AppQuit(void *appstate, SDL_AppResult result) {
    (void)appstate;
    (void)result;
    /* web_shutdown's steps guard their own state (the 8c928c0 audit):
     * a run that failed BEFORE the engine went live still releases its
     * window, context, SDL and log - only the app-dependent half is
     * gated, and it is gated inside. */
    web_shutdown();
}
