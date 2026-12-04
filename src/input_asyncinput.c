/* ame-next — asyncinput backend (input.txt, AME_INPUT_ASYNCINPUT builds).
 *
 * Self-guarded: compiles to an empty TU unless the target defines
 * AME_INPUT_ASYNCINPUT. The engine calls in_asyncinput_init() from app
 * setup; asyncinput runs its OWN reader thread and invokes our callback,
 * which ONLY writes the shared input atomics (never gameplay, pools, sim).
 * Key ids are canonical AME_KEY_* scancodes engine-wide; evdev KEY_* codes are
 * mapped here so the action/binding layer is backend-agnostic.
 */
#if defined(AME_INPUT_ASYNCINPUT)

#include <ame/input.h>

#include <asyncinput.h>

#include <stdatomic.h>

static bool g_available;

bool in_asyncinput_available(void) { return g_available; }

/* evdev KEY_* -> AME_KEY_* (canonical engine key id). Common set. */
static int ni_to_ame_key(int code) {
    switch (code) {
    case KEY_Q: return AME_KEY_Q;
    case KEY_W: return AME_KEY_W;
    case KEY_E: return AME_KEY_E;
    case KEY_R: return AME_KEY_R;
    case KEY_T: return AME_KEY_T;
    case KEY_Y: return AME_KEY_Y;
    case KEY_U: return AME_KEY_U;
    case KEY_I: return AME_KEY_I;
    case KEY_O: return AME_KEY_O;
    case KEY_P: return AME_KEY_P;
    case KEY_A: return AME_KEY_A;
    case KEY_S: return AME_KEY_S;
    case KEY_D: return AME_KEY_D;
    case KEY_F: return AME_KEY_F;
    case KEY_G: return AME_KEY_G;
    case KEY_H: return AME_KEY_H;
    case KEY_J: return AME_KEY_J;
    case KEY_K: return AME_KEY_K;
    case KEY_L: return AME_KEY_L;
    case KEY_Z: return AME_KEY_Z;
    case KEY_X: return AME_KEY_X;
    case KEY_C: return AME_KEY_C;
    case KEY_V: return AME_KEY_V;
    case KEY_B: return AME_KEY_B;
    case KEY_N: return AME_KEY_N;
    case KEY_M: return AME_KEY_M;
    case KEY_1: return AME_KEY_1;
    case KEY_2: return AME_KEY_2;
    case KEY_3: return AME_KEY_3;
    case KEY_4: return AME_KEY_4;
    case KEY_5: return AME_KEY_5;
    case KEY_6: return AME_KEY_6;
    case KEY_7: return AME_KEY_7;
    case KEY_8: return AME_KEY_8;
    case KEY_9: return AME_KEY_9;
    case KEY_0: return AME_KEY_0;
    case KEY_SPACE:     return AME_KEY_SPACE;
    case KEY_ENTER:     return AME_KEY_RETURN;
    case KEY_ESC:       return AME_KEY_ESCAPE;
    case KEY_BACKSPACE: return AME_KEY_BACKSPACE;
    case KEY_TAB:       return AME_KEY_TAB;
    case KEY_LEFTCTRL:  return AME_KEY_LCTRL;
    case KEY_LEFTSHIFT: return AME_KEY_LSHIFT;
    case KEY_LEFTALT:   return AME_KEY_LALT;
    case KEY_UP:    return AME_KEY_UP;
    case KEY_DOWN:  return AME_KEY_DOWN;
    case KEY_LEFT:  return AME_KEY_LEFT;
    case KEY_RIGHT: return AME_KEY_RIGHT;
    default: return -1;
    }
}

/* The virtual pointer position built from relative motion.
 *
 * Relative events carry no absolute position, so this is a VIRTUAL
 * coordinate: it starts at the origin and tracks the accumulated motion
 * from there. It is what an asyncinput build publishes as the mouse
 * position (the SDL input path is compiled out there - see app_sdl.c),
 * so it is used for picking.
 *
 * Only the asyncinput reader thread touches it. It is not an _Atomic
 * because _Atomic float fetch_add does not exist in GCC 14's C23
 * stdatomic generics; the engine-side publication is the atomic part
 * (in_on_mouse_move). */
static float g_rel_x, g_rel_y;

/* A window-space position is bounded; an accumulator of relative motion
 * is not, because nothing ever resets it. Without a bound the virtual
 * position grows without limit for the life of the process - a long
 * running session eventually drives it past the range the engine's
 * fixed-point mouse coordinate can represent, and the published position
 * stops meaning anything.
 *
 * The bound is far larger than any real display (64K px against a
 * 16K-px-wide window), and keeps the published coordinate well inside
 * the int32 range at the engine's x16 fixed-point scale. */
#define IN_ASYNC_MOUSE_LIMIT 65536.0f

/* Accumulate one relative-motion event and publish the virtual position.
 * Past the bound the position stops at the edge, the way a pointer stops
 * at the edge of a window, and recovers as the motion reverses. */
static void accum_rel(int code, int value) {
    if (code == NI_REL_X)
        g_rel_x += (float)value;
    else if (code == NI_REL_Y)
        g_rel_y += (float)value;
    if (g_rel_x > IN_ASYNC_MOUSE_LIMIT)
        g_rel_x = IN_ASYNC_MOUSE_LIMIT;
    else if (g_rel_x < -IN_ASYNC_MOUSE_LIMIT)
        g_rel_x = -IN_ASYNC_MOUSE_LIMIT;
    if (g_rel_y > IN_ASYNC_MOUSE_LIMIT)
        g_rel_y = IN_ASYNC_MOUSE_LIMIT;
    else if (g_rel_y < -IN_ASYNC_MOUSE_LIMIT)
        g_rel_y = -IN_ASYNC_MOUSE_LIMIT;
    in_on_mouse_move(g_rel_x, g_rel_y);
}

#if defined(AME_ASYNCINPUT_TEST)
/* Test-only hooks: drive the accumulator and read the virtual position,
 * so the suite can exercise it deterministically without a device node.
 * Compiled out unless AME_ASYNCINPUT_TEST is defined, so the shipping
 * component does not carry them. */
void ame_asyncinput_test_rel(int code, int value, float *x, float *y) {
    accum_rel(code, value);
    if (x)
        *x = g_rel_x;
    if (y)
        *y = g_rel_y;
}

void ame_asyncinput_test_reset(void) {
    g_rel_x = 0.0f;
    g_rel_y = 0.0f;
}
#endif

/* runs on asyncinput's reader thread: atomics ONLY (input.txt pattern) */
static void on_raw_input(const struct ni_event *ev, void *ud) {
    (void)ud;
    if (ni_is_key_event(ev)) {
        if (ev->value == 2) /* evdev auto-repeat: ignore (matches SDL repeat filter) */
            return;
        /* mouse buttons arrive as NI_EV_KEY with NI_BTN_* codes */
        if (ni_is_mouse_button_code(ev->code)) {
            int btn = ev->code == NI_BTN_LEFT ? AME_BTN_LEFT
                    : ev->code == NI_BTN_RIGHT ? AME_BTN_RIGHT
                    : ev->code == NI_BTN_MIDDLE ? AME_BTN_MIDDLE : -1;
            if (btn >= 0)
                in_on_mouse_button(btn, ev->value != 0);
            return;
        }
        int sc = ni_to_ame_key(ev->code);
        if (sc >= 0)
            in_on_key(sc, ev->value != 0);
        return;
    }
    if (ni_is_rel_event(ev))
        accum_rel(ev->code, ev->value);
}

bool in_asyncinput_init(void) {
    ni_register_callback(on_raw_input, NULL, 0);
    if (ni_init(0) != 0) {
        /* no permission on /dev/input/event* — game keeps running with no
         * raw keyboard/mouse (input.txt); surface a clear message */
        g_available = false;
        return false;
    }
    g_available = true;
    return true;
}

void in_asyncinput_shutdown(void) {
    if (g_available)
        ni_shutdown();
    g_available = false;
}

#else /* !AME_INPUT_ASYNCINPUT */
/* empty TU: the SDL input path in app_sdl.c is the backend */
#endif
