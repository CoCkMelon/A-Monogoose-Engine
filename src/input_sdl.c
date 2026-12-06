/* ame-next — SDL input adapter (#134 Phase 2), extracted from app_sdl.c.
 *
 * The producer half of the input story: SDL events in, platform-neutral
 * atomics out (input.txt rule: write shared atomics ONLY - the logic
 * thread turns them into actions at the fixed step). Key ids are
 * canonical AME_KEY_* scancodes engine-wide; the same adapter serves
 * push bootstraps (SDL_AppEvent) and pull backends (pump_events).
 *
 * Self-guarded like input_asyncinput.c: the keyboard/mouse/touch/gamepad
 * EVENT producers compile only when SDL owns the buttons - asyncinput
 * builds keep SDL to windowing only. The device machinery (sensors,
 * rumble, gamepad slots) is unconditional: it rides the vtable either
 * way. */
#include "internal/input_sdl.h"

#include <SDL3/SDL.h>

/* --- device machinery (always compiled: sensors + rumble + slots) -------- */
static SDL_Gamepad *g_gp[AME_GAMEPAD_MAX];
static SDL_Sensor  *g_sens[AME_SENSOR_COUNT];

static void gp_close_slot(int slot) {
    if (slot < 0 || !g_gp[slot])
        return;
    SDL_CloseGamepad(g_gp[slot]);
    g_gp[slot] = NULL;
    in_on_device_remove(AME_DEV_GAMEPAD, slot);
}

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

static const ame_input_backend SDL_INPUT_BACKEND = {
    .enable = sdl_sensor_enable,
    .disable = sdl_sensor_disable,
    .rumble = sdl_gamepad_rumble,
};

const ame_input_backend *in_sdl_backend(void) {
    return &SDL_INPUT_BACKEND;
}

void in_sdl_shutdown(void) {
    for (int sn = 0; sn < AME_SENSOR_COUNT; sn++)
        sdl_sensor_disable(sn);
    for (int g = 0; g < AME_GAMEPAD_MAX; g++)
        gp_close_slot(g);
    in_set_backend(NULL);
}

#if defined(AME_INPUT_SDL) || !defined(AME_INPUT_ASYNCINPUT)

static bool g_touch_dev_registered;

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

/* the IME producer's platform convention: which of SDL's six text-input
 * producers is talking, because edit.start/length units differ (see the
 * analysis this moves from app_sdl.c):
 *
 *   Windows   SDL_windowskeyboard.c reports a UTF-16 CODE UNIT index -
 *             the only producer in the whole set that disagrees.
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
 *
 * So the UNIT CONVENTION is decided by the OS family: Windows is UTF-16,
 * every other platform is codepoint. The enum names all six producers so
 * a platform whose convention differs can be selected without changing
 * the adapter. */
static ame_ime_backend sdl_ime_backend(void) {
#if defined(_WIN32)
    return AME_IME_BACKEND_WINDOWS;
#elif defined(__APPLE__)
    return AME_IME_BACKEND_COCOA;
#else
    /* Linux and the BSDs: Wayland, X11/XIM, IBus or Fcitx. All report a
     * codepoint index; the video driver only narrows the label. */
    const char *drv = SDL_GetCurrentVideoDriver();
    if (drv && SDL_strcasecmp(drv, "x11") == 0)
        return AME_IME_BACKEND_X11_XIM;
    return AME_IME_BACKEND_WAYLAND;
#endif
}

void in_sdl_event(const SDL_Event *event, float mouse_scale) {
    switch (event->type) {
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP:
        if (!event->key.repeat)
            in_on_key(event->key.scancode, event->type == SDL_EVENT_KEY_DOWN);
        break;
    case SDL_EVENT_MOUSE_MOTION:
        in_on_mouse_move(event->motion.x * mouse_scale,
                         event->motion.y * mouse_scale);
        break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP: {
        float x = event->button.x * mouse_scale;
        float y = event->button.y * mouse_scale;
        in_on_mouse_button_at(event->button.button - 1,
                              event->type == SDL_EVENT_MOUSE_BUTTON_DOWN,
                              x, y);
        break;
    }
    case SDL_EVENT_MOUSE_WHEEL:
        in_on_wheel(event->wheel.y);
        break;
    case SDL_EVENT_TEXT_EDITING:
        /* The preedit (the composing text) and its cursor. The six SDL
         * producers disagree on edit.start/edit.length units (see
         * sdl_ime_backend above); the adapter converts. The event's text
         * pointer is SDL's temporary string, released at the top of the
         * next SDL_PumpEventsInternal - the adapter COPIES during this
         * callback, which is why the copy happens here and not at poll. */
        in_on_ime_preedit(event->edit.text ? event->edit.text : "",
                          (int)event->edit.start,
                          (int)event->edit.length,
                          sdl_ime_backend());
        break;
    case SDL_EVENT_TEXT_INPUT:
        /* Committed text. SDL caps this event at 32 bytes (SDL2 compat),
         * so a paste arrives in several events - which is why the adapter
         * queues committed text instead of replacing it. NB: the text
         * lives in event->text.text (SDL_TextInputEvent), NOT
         * event->edit.text (SDL_TextEditingEvent). */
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
}

#else /* asyncinput owns the buttons: SDL does windowing only */

void in_sdl_event(const SDL_Event *event, float mouse_scale) {
    (void)event;
    (void)mouse_scale;
}

#endif
