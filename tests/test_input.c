/* tests — input action layer (input.txt): bindings, edges, axes. Backend
 * events are simulated with in_on_* exactly as SDL/asyncinput would call
 * them (they only write atomics; the logic thread polls). */
#include "utest.h"
#include <ame/ame.h>
#include <ame/input.h>

#include <math.h>
#include <string.h>

#define IN_TAP_FLOOD 40u /* > queue cap (32) + touch slots, forces drops */

/* backend-thread writer for the soak: only in_on_* calls, exactly what
 * SDL/asyncinput threads do; TSan validates the atomic protocol. */
#include <SDL3/SDL_thread.h>
static int utest_soak_writer(void *arg) {
    (void)arg;
    for (long i = 0; i < 4000; i++) {
        in_on_gamepad_button(0, AME_GP_A, (i & 1) != 0);
        in_on_gamepad_axis(0, AME_GP_AXIS_LX, (float)(i % 100) / 100.0f - 0.5f);
        in_on_touch(5, 0.25f, 0.25f, true);
        in_on_touch(5, 0.25f, 0.25f, false);
        float v[3] = { 0.1f, 0.2f, 0.3f };
        in_on_sensor(AME_SENSOR_ACCEL, v, (unsigned long long)i);
        if ((i & 7) == 0)
            in_on_device_add(AME_DEV_GAMEPAD, 1, "soakpad");
        if ((i & 7) == 4)
            in_on_device_remove(AME_DEV_GAMEPAD, 1);
        if ((i & 63) == 63)
            in_clear_down();
    }
    return 0;
}
static SDL_Thread *g_soak_th;
static void utest_soak_start(void) {
    g_soak_th = SDL_CreateThread(utest_soak_writer, "input-soak", NULL);
}
static void utest_soak_stop(void) { SDL_WaitThread(g_soak_th, NULL); }

static void utest_soak_start(void);
static void utest_soak_stop(void);

static int utest_devices_tail(void); /* appended device-abstraction cases */

#define KEY_A 4   /* arbitrary backend codes (SDL scancodes in a real build) */
#define KEY_D 7
#define KEY_SP 44
#define KEY_R 21

int main(void) {
    printf("=== test_input ===\n");
    in_reset();

    UT_CASE("bind + held/pressed edges once");
    UT_ASSERT(in_bind_key(AME_ACT_JUMP, KEY_SP));
    UT_ASSERT(in_bind_key(AME_ACT_LEFT, KEY_A));

    in_begin_step();                    /* step 1: nothing down */
    UT_ASSERT(!in_held(AME_ACT_JUMP));
    in_on_key(KEY_SP, true);            /* backend writes atomics */
    in_begin_step();                    /* step 2: press edge */
    UT_ASSERT(in_held(AME_ACT_JUMP));
    UT_ASSERT(in_pressed(AME_ACT_JUMP));
    UT_ASSERT(!in_released(AME_ACT_JUMP));
    in_begin_step();                    /* step 3: still held, no edge */
    UT_ASSERT(in_held(AME_ACT_JUMP));
    UT_ASSERT(!in_pressed(AME_ACT_JUMP));
    in_on_key(KEY_SP, false);
    in_begin_step();                    /* step 4: release edge */
    UT_ASSERT(!in_held(AME_ACT_JUMP));
    UT_ASSERT(in_released(AME_ACT_JUMP));
    UT_ASSERT(!in_pressed(AME_ACT_JUMP));
    in_begin_step();                    /* step 5: quiet */
    UT_ASSERT(!in_released(AME_ACT_JUMP));

    UT_CASE("keyboard + second binding on one action");
    UT_ASSERT(in_bind_key(AME_ACT_JUMP, KEY_R)); /* two keys -> same action */
    in_on_key(KEY_R, true);
    in_begin_step();
    UT_ASSERT(in_pressed(AME_ACT_JUMP));

    UT_CASE("mouse pos / buttons / wheel accumulate");
    in_on_mouse_move(320.5f, 240.0f);
    in_on_mouse_button(AME_BTN_LEFT, true);
    in_on_wheel(1.0f);
    in_begin_step();
    UT_ASSERT_NEAR(in_axis(AME_AXIS_MOUSE_X), 320.5f, 1e-3);
    UT_ASSERT_NEAR(in_axis(AME_AXIS_MOUSE_Y), 240.0f, 1e-3);
    UT_ASSERT(in_mouse_button_raw(AME_BTN_LEFT));
    UT_ASSERT(in_btn_held(AME_BTN_LEFT));
    UT_ASSERT_NEAR(in_axis(AME_AXIS_WHEEL), 1.0f, 1e-3);

    UT_CASE("mouse buttons bind as actions and clicks keep coordinates");
    UT_ASSERT(in_bind_button(AME_ACT_FIRE, AME_BTN_LEFT));
    in_begin_step();
    UT_ASSERT(in_held(AME_ACT_FIRE));
    UT_ASSERT(!in_pressed(AME_ACT_FIRE)); /* rebind does not invent an edge */
    in_on_mouse_button(AME_BTN_LEFT, false);
    in_begin_step();
    UT_ASSERT(!in_btn_held(AME_BTN_LEFT));
    in_on_mouse_button_at(AME_BTN_LEFT, true, 320.5f, 240.0f);
    in_begin_step();
    UT_ASSERT(in_pressed(AME_ACT_FIRE));
    float cx = 0, cy = 0;
    UT_ASSERT(in_click_consumed(&cx, &cy));
    UT_ASSERT_NEAR(cx, 320.5f, 1e-3);
    UT_ASSERT_NEAR(cy, 240.0f, 1e-3);
    UT_ASSERT(in_click_consumed(&cx, &cy));
    UT_ASSERT_NEAR(cx, 320.5f, 1e-3);
    UT_ASSERT_NEAR(cy, 240.0f, 1e-3);
    UT_ASSERT(!in_click_consumed(NULL, NULL));
    in_begin_step();
    UT_ASSERT_NEAR(in_axis(AME_AXIS_WHEEL), 0.0f, 1e-3); /* consumed (delta) */

    UT_CASE("real-time raw read (sub-tick)");
    in_on_key(KEY_A, true);
    UT_ASSERT(in_key_down_raw(KEY_A)); /* no begin_step needed */

    utest_devices_tail();

    UT_OK();
    UT_CASE("binding refusals are diagnosable (proven, not assumed)");
    {
        /* AME_ACTION_MAX / AME_BIND_PER_ACTION were believed honest by
         * reading the source. This pins it: every refusal returns false AND
         * names what was wrong, so a caller knows whether to change the
         * action id or stop adding keys. */
        in_reset();

        ame_clear_error();
        UT_ASSERT(!in_bind_key(AME_ACTION_MAX, 4)); /* one past the last */
        UT_ASSERTF(strstr(ame_last_error_detail(), "out of range") != NULL,
                   "an out-of-range action must say so: '%s'",
                   ame_last_error_detail());

        ame_clear_error();
        UT_ASSERT(!in_bind_key(-1, 4));
        UT_ASSERTF(ame_last_error_detail()[0] != '\0',
                   "a negative action must say so");

        ame_clear_error();
        UT_ASSERT(!in_bind_key(AME_ACT_JUMP, AME_KEYS_MAX)); /* bad key id */
        UT_ASSERTF(strstr(ame_last_error_detail(), "key id") != NULL,
                   "a bad key id must say so: '%s'",
                   ame_last_error_detail());

        /* fill one action's slots, then one more must be refused AND named */
        int n = 0;
        for (int k = 0; k < AME_BIND_PER_ACTION; k++)
            if (in_bind_key(AME_ACT_JUMP, 4 + k))
                n++;
        UT_ASSERT(n == AME_BIND_PER_ACTION);
        ame_clear_error();
        UT_ASSERT(!in_bind_key(AME_ACT_JUMP, 4 + AME_BIND_PER_ACTION));
        UT_ASSERTF(strstr(ame_last_error_detail(), "binding slots") != NULL,
                   "a full action must name the limit: '%s'",
                   ame_last_error_detail());

        /* a SUCCESSFUL bind leaves no stale diagnostic */
        ame_clear_error();
        UT_ASSERT(in_bind_key(AME_ACT_LEFT, 4));
        UT_ASSERT(ame_last_error_detail()[0] == '\0');
        UT_OK();
    }

    return ut_done("test_input");
}

/* --- device abstraction (input.h): registry, touch, gamepads, sensors ----
 * Appended cases; same simulation style: in_on_* as any backend would. */

static bool g_fake_enable_called;
static bool g_fake_enable(int sensor) { (void)sensor; g_fake_enable_called = true; return true; }
static void g_fake_disable(int sensor) { (void)sensor; }
static const ame_input_backend g_fake_backend = {
    .enable = g_fake_enable, .disable = g_fake_disable,
};
/* a second identity: the swap cases must be refused whatever it points at */
static const ame_input_backend g_other_backend = {
    .enable = g_fake_enable, .disable = g_fake_disable,
};

static int utest_devices_tail(void) {
    UT_CASE("registry: keyboard+mouse always present, add/remove pad");
    in_reset();
    UT_ASSERT(in_device_present(AME_DEV_KEYBOARD, 0));
    UT_ASSERT(in_device_present(AME_DEV_MOUSE, 0));
    UT_ASSERT(in_device_count() >= 2);
    in_on_device_add(AME_DEV_GAMEPAD, 0, "testpad");
    UT_ASSERT(in_device_present(AME_DEV_GAMEPAD, 0));
    int n = in_device_count();
    ame_input_device d;
    bool found = false;
    for (int i = 0; i < n; i++)
        if (in_device_info(i, &d) && d.kind == AME_DEV_GAMEPAD) {
            found = d.slot == 0 && strcmp(d.name, "testpad") == 0;
        }
    UT_ASSERT(found);
    in_on_device_remove(AME_DEV_GAMEPAD, 0);
    UT_ASSERT(!in_device_present(AME_DEV_GAMEPAD, 0));

    /* Issue #12: announcing the SAME (kind, slot) again reuses its slot and
     * rewrites the row in place. Before the seqlock fix that in-place rewrite
     * was a plain memcpy racing in_device_info()'s read, so a concurrent
     * reader could see half the old name and half the new one (bounded by
     * AME_DEV_NAME_MAX, never out of bounds, but torn). Serially the defect is
     * invisible - which is why it needed TSan to find - so these assertions pin
     * the OBSERVABLE contract the fix guarantees: a re-announce replaces the
     * row whole, adds no device, and never leaves a stale or mixed name. */
    UT_CASE("registry: re-announcing a device replaces its row whole (#12)");
    in_reset();
    in_on_device_add(AME_DEV_GAMEPAD, 1, "pad");
    int n1 = in_device_count();
    /* longer name into the same slot: the tail of the old name must not
     * survive, and the row count must not grow */
    in_on_device_add(AME_DEV_GAMEPAD, 1, "a-much-longer-pad-name");
    UT_ASSERT(in_device_count() == n1);
    UT_ASSERT(in_device_present(AME_DEV_GAMEPAD, 1));
    bool seen = false, exact = false;
    for (int i = 0; i < in_device_count(); i++) {
        ame_input_device r;
        if (!in_device_info(i, &r) || r.kind != AME_DEV_GAMEPAD
            || r.slot != 1)
            continue;
        seen = true;
        exact = strcmp(r.name, "a-much-longer-pad-name") == 0;
    }
    UT_ASSERT(seen && exact);
    /* shorter name over a longer one: no bytes of the old name may remain
     * past the new terminator */
    in_on_device_add(AME_DEV_GAMEPAD, 1, "x");
    /* seen/exact are RESET before every loop. Left over from the previous loop
     * they latch true, so a row that vanished entirely - the one regression
     * this case exists to catch - would still pass the assertion. */
    seen = false; exact = false;
    for (int i = 0; i < in_device_count(); i++) {
        ame_input_device r;
        if (!in_device_info(i, &r) || r.kind != AME_DEV_GAMEPAD
            || r.slot != 1)
            continue;
        seen = true;
        exact = strcmp(r.name, "x") == 0;
    }
    UT_ASSERT(seen && exact);
    /* remove-then-add churn, the third reachable path: the slot is reused and
     * the device count stays put across many cycles */
    for (int i = 0; i < 64; i++) {
        in_on_device_remove(AME_DEV_GAMEPAD, 1);
        UT_ASSERT(!in_device_present(AME_DEV_GAMEPAD, 1));
        in_on_device_add(AME_DEV_GAMEPAD, 1, "churn");
        UT_ASSERT(in_device_present(AME_DEV_GAMEPAD, 1));
        UT_ASSERT(in_device_count() == n1);
    }
    /* a name at the cap must be truncated to AME_DEV_NAME_MAX-1 and still
     * NUL-terminated, not torn */
    char long_name[AME_DEV_NAME_MAX * 2];
    memset(long_name, 'z', sizeof long_name - 1);
    long_name[sizeof long_name - 1] = '\0';
    in_on_device_add(AME_DEV_GAMEPAD, 1, long_name);
    seen = false; exact = false;
    for (int i = 0; i < in_device_count(); i++) {
        ame_input_device r;
        if (!in_device_info(i, &r) || r.kind != AME_DEV_GAMEPAD
            || r.slot != 1)
            continue;
        seen = true;
        exact = strlen(r.name) == AME_DEV_NAME_MAX - 1
                && r.name[AME_DEV_NAME_MAX - 1] == '\0';
    }
    UT_ASSERT(seen && exact);
    in_on_device_remove(AME_DEV_GAMEPAD, 1);

    UT_CASE("gamepad button binds into the action system");
    UT_ASSERT(in_bind_gamepad(AME_ACT_JUMP, 0, AME_GP_A));
    in_begin_step();
    UT_ASSERT(!in_held(AME_ACT_JUMP));
    in_on_gamepad_button(0, AME_GP_A, true);
    in_begin_step();
    UT_ASSERT(in_held(AME_ACT_JUMP));
    UT_ASSERT(in_pressed(AME_ACT_JUMP));
    in_begin_step();
    UT_ASSERT(!in_pressed(AME_ACT_JUMP));
    in_on_gamepad_button(0, AME_GP_A, false);
    in_begin_step();
    UT_ASSERT(in_released(AME_ACT_JUMP));
    UT_ASSERT(in_gamepad_button(0, AME_GP_A) == false);

    UT_CASE("gamepad axis binds with signed threshold");
    UT_ASSERT(in_bind_gamepad_axis(AME_ACT_BOOST, 0, AME_GP_AXIS_RT, 0.5f));
    UT_ASSERT(in_bind_gamepad_axis(AME_ACT_LEFT, 0, AME_GP_AXIS_LX, -0.5f));
    in_on_gamepad_axis(0, AME_GP_AXIS_RT, 0.7f);
    in_on_gamepad_axis(0, AME_GP_AXIS_LX, -0.8f);
    in_begin_step();
    UT_ASSERT(in_held(AME_ACT_BOOST));
    UT_ASSERT(in_held(AME_ACT_LEFT));
    UT_ASSERT(in_gamepad_axis(0, AME_GP_AXIS_RT) > 0.65f);
    in_on_gamepad_axis(0, AME_GP_AXIS_RT, 0.3f);
    in_on_gamepad_axis(0, AME_GP_AXIS_LX, 0.8f); /* wrong sign: not held */
    in_begin_step();
    UT_ASSERT(!in_held(AME_ACT_BOOST));
    UT_ASSERT(!in_held(AME_ACT_LEFT));

    UT_CASE("touch points + one-shot taps");
    in_on_touch(11, 0.25f, 0.5f, true);
    in_on_touch(12, 0.75f, 0.5f, true);
    UT_ASSERT(in_touch_count() == 2);
    ame_input_touch t;
    UT_ASSERT(in_touch_point(0, &t) && t.id == 11 && t.x > 0.24f && t.x < 0.26f);
    UT_ASSERT(in_touch_point(1, &t) && t.id == 12);
    UT_ASSERT(!in_touch_point(2, &t));
    in_on_touch(11, 0.25f, 0.5f, false);
    UT_ASSERT(in_touch_count() == 1);
    float tx = -1, ty = -1;
    UT_ASSERT(in_tap_consumed(&tx, &ty));
    UT_ASSERT(tx > 0.24f && tx < 0.26f && ty > 0.49f && ty < 0.51f);
    UT_ASSERT(!in_tap_consumed(&tx, &ty));   /* consumed exactly once */
    in_on_touch(12, 0.75f, 0.5f, false);
    UT_ASSERT(in_touch_count() == 0);

    UT_CASE("sensors: enable via backend ops, values + timestamps");
    UT_ASSERT(!in_sensor_enabled(AME_SENSOR_ACCEL));
    UT_ASSERT(!in_sensor_enable(AME_SENSOR_ACCEL));  /* no backend yet */
    in_set_backend(&g_fake_backend);
    UT_ASSERT(in_sensor_enable(AME_SENSOR_ACCEL));
    UT_ASSERT(g_fake_enable_called);
    UT_ASSERT(in_sensor_enable(AME_SENSOR_ACCEL));   /* idempotent */
    float v[3] = { 0.1f, -9.8f, 0.3f };
    in_on_sensor(AME_SENSOR_ACCEL, v, 1234567ull);
    float out[3]; unsigned long long ts = 0;
    UT_ASSERT(in_sensor_get(AME_SENSOR_ACCEL, out, &ts));
    UT_ASSERT(out[1] < -9.7f && out[1] > -9.9f && ts == 1234567ull);
    UT_ASSERT(!in_sensor_get(AME_SENSOR_GYRO, out, &ts)); /* not enabled */
    /* swapping the backend out from under a live sensor is the crash the
     * audit's "install-once" note was about: the enabled sensor would call
     * into a struct the app may already have freed */
    UT_CASE("backend cannot be swapped while a sensor is enabled");
    ame_clear_error();
    in_set_backend(&g_other_backend);
    UT_ASSERTF(ame_last_error_code() == AME_ERR_INPUT,
               "swap under a live sensor was accepted (err=%s)",
               ame_error_name(ame_last_error_code()));
    UT_ASSERT(g_fake_enable_called); /* the old backend is still in place */
    in_set_backend(NULL);            /* same rule for clearing it */
    UT_ASSERT(ame_last_error_code() == AME_ERR_INPUT);

    in_sensor_disable(AME_SENSOR_ACCEL);
    UT_ASSERT(!in_sensor_enabled(AME_SENSOR_ACCEL));
    UT_ASSERT(!in_sensor_get(AME_SENSOR_ACCEL, out, &ts));
    /* with nothing enabled the backend may be replaced or cleared */
    ame_clear_error();
    in_set_backend(&g_other_backend);
    UT_ASSERT(ame_last_error_code() == AME_ERR_OK);
    in_set_backend(&g_fake_backend);
    UT_CASE("dpad buttons bind like face buttons");
    in_reset();
    UT_ASSERT(in_bind_gamepad(AME_ACT_LEFT, 0, AME_GP_DPAD_LEFT));
    in_on_gamepad_button(0, AME_GP_DPAD_LEFT, true);
    in_begin_step();
    UT_ASSERT(in_held(AME_ACT_LEFT));
    UT_ASSERT(in_pressed(AME_ACT_LEFT));
    in_on_gamepad_button(0, AME_GP_DPAD_LEFT, false);
    in_begin_step();
    UT_ASSERT(in_released(AME_ACT_LEFT));

    UT_CASE("rumble: graceful without backend or pad");
    UT_ASSERT(!in_gamepad_rumble(0, 0.5f, 0.5f, 100));   /* no backend ops */
    in_set_backend(&g_fake_backend);                     /* ops w/o rumble */
    UT_ASSERT(!in_gamepad_rumble(0, 0.5f, 0.5f, 100));   /* NULL fn ptr */
    UT_ASSERT(!in_gamepad_rumble(0, 0.5f, 0.5f, 0));     /* bad duration */
    UT_ASSERT(!in_gamepad_rumble(AME_GAMEPAD_MAX, 0.5f, 0.5f, 10));
    in_set_backend(NULL);

    UT_CASE("tap queue overflow counts drops");
    in_reset();
    for (long id = 1; id <= IN_TAP_FLOOD; id++) {
        in_on_touch(id, 0.5f, 0.5f, true);
        in_on_touch(id, 0.5f, 0.5f, false);
    }
    unsigned dropped = in_tap_dropped();
    float fx, fy;
    unsigned consumed = 0;
    while (in_tap_consumed(&fx, &fy))
        consumed++;
    UT_ASSERT(consumed + dropped == IN_TAP_FLOOD);
    UT_ASSERT(dropped > 0 && consumed > 0);

    UT_CASE("in_clear_down clears EVERY down state (hunt regression)");
    in_reset();
    in_on_key(KEY_A, true);
    in_on_mouse_button(AME_BTN_LEFT, true);
    in_on_gamepad_button(0, AME_GP_A, true);
    in_on_touch(77, 0.5f, 0.5f, true);
    in_on_touch(77, 0.5f, 0.5f, false);      /* queues a tap */
    in_clear_down();
    UT_ASSERT(!in_key_down_raw(KEY_A));
    UT_ASSERT(!in_mouse_button_raw(AME_BTN_LEFT));
    UT_ASSERT(in_touch_count() == 0);
    float qx, qy;
    UT_ASSERT(!in_tap_consumed(&qx, &qy));   /* tap queue drained */
    in_begin_step();
    UT_ASSERT(!in_gamepad_button(0, AME_GP_A));

    UT_CASE("removed gamepad leaves no ghost stick/button (hunt regression)");
    in_reset();
    in_on_device_add(AME_DEV_GAMEPAD, 0, "pad");
    in_on_gamepad_button(0, AME_GP_A, true);
    in_on_gamepad_axis(0, AME_GP_AXIS_LX, -1.0f);
    in_begin_step();
    UT_ASSERT(in_gamepad_button(0, AME_GP_A));
    UT_ASSERT(in_gamepad_axis(0, AME_GP_AXIS_LX) < -0.9f);
    in_on_device_remove(AME_DEV_GAMEPAD, 0);  /* yanked mid-tilt */
    in_begin_step();
    UT_ASSERT(!in_gamepad_button(0, AME_GP_A));
    UT_ASSERT(in_gamepad_axis(0, AME_GP_AXIS_LX) == 0.0f);
    bool saw_pad = false;             /* registry keeps other kinds: reset
                                       * clears state, not physical devices */
    for (int i = 0; i < in_device_count(); i++) {
        ame_input_device d;
        if (in_device_info(i, &d) && d.kind == AME_DEV_GAMEPAD)
            saw_pad = true;
    }
    UT_ASSERT(!saw_pad);

    UT_CASE("sub-step tap delivers both pressed and released edges (#29)");
    in_reset();
    UT_ASSERT(in_bind_key(AME_ACT_JUMP, KEY_SP));
    UT_ASSERT(in_bind_button(AME_ACT_JUMP, AME_BTN_LEFT));
    UT_ASSERT(in_bind_gamepad(AME_ACT_BOOST, 0, AME_GP_A));
    /* Key down + up before the next step. */
    in_on_key(KEY_SP, true);
    in_on_key(KEY_SP, false);
    in_begin_step();
    UT_ASSERT(!in_held(AME_ACT_JUMP));
    UT_ASSERT(in_pressed(AME_ACT_JUMP));
    UT_ASSERT(in_released(AME_ACT_JUMP));
    /* Edges must not leak into the following step. */
    in_begin_step();
    UT_ASSERT(!in_held(AME_ACT_JUMP));
    UT_ASSERT(!in_pressed(AME_ACT_JUMP));
    UT_ASSERT(!in_released(AME_ACT_JUMP));
    /* Mouse button sub-step tap. */
    in_on_mouse_button(AME_BTN_LEFT, true);
    in_on_mouse_button(AME_BTN_LEFT, false);
    in_begin_step();
    UT_ASSERT(!in_held(AME_ACT_JUMP));
    UT_ASSERT(in_pressed(AME_ACT_JUMP));
    UT_ASSERT(in_released(AME_ACT_JUMP));
    /* Gamepad button sub-step tap. */
    in_on_gamepad_button(0, AME_GP_A, true);
    in_on_gamepad_button(0, AME_GP_A, false);
    in_begin_step();
    UT_ASSERT(!in_held(AME_ACT_BOOST));
    UT_ASSERT(in_pressed(AME_ACT_BOOST));
    UT_ASSERT(in_released(AME_ACT_BOOST));
    /* Held across multiple steps still triggers pressed only on step 1. */
    in_on_key(KEY_SP, true);
    in_begin_step();
    UT_ASSERT(in_held(AME_ACT_JUMP));
    UT_ASSERT(in_pressed(AME_ACT_JUMP));
    UT_ASSERT(!in_released(AME_ACT_JUMP));
    in_begin_step();
    UT_ASSERT(in_held(AME_ACT_JUMP));
    UT_ASSERT(!in_pressed(AME_ACT_JUMP));
    UT_ASSERT(!in_released(AME_ACT_JUMP));
    /* Sub-step release + re-press delivers both edges and ends held. */
    in_on_key(KEY_SP, false);
    in_on_key(KEY_SP, true);
    in_begin_step();
    UT_ASSERT(in_held(AME_ACT_JUMP));
    UT_ASSERT(in_pressed(AME_ACT_JUMP));
    UT_ASSERT(in_released(AME_ACT_JUMP));

    UT_CASE("raw queries ignore edge bits, bind-after-tap consumes 0x06, focus loss clears (#29)");
    in_reset();
    /* Raw queries must mask IN_BIT_DOWN so a sub-step tap reads false once released. */
    in_on_key(KEY_SP, true);
    UT_ASSERT(in_key_down_raw(KEY_SP));
    in_on_key(KEY_SP, false);
    UT_ASSERT(!in_key_down_raw(KEY_SP));
    in_on_mouse_button(AME_BTN_LEFT, true);
    UT_ASSERT(in_mouse_button_raw(AME_BTN_LEFT));
    in_on_mouse_button(AME_BTN_LEFT, false);
    UT_ASSERT(!in_mouse_button_raw(AME_BTN_LEFT));
    /* Binding after a pre-bind tap must consume pending edge bits. */
    UT_ASSERT(in_bind_key(AME_ACT_JUMP, KEY_SP));
    UT_ASSERT(in_bind_button(AME_ACT_JUMP, AME_BTN_LEFT));
    in_on_gamepad_button(0, AME_GP_A, true);
    in_on_gamepad_button(0, AME_GP_A, false);
    UT_ASSERT(in_bind_gamepad(AME_ACT_BOOST, 0, AME_GP_A));
    in_begin_step();
    UT_ASSERT(!in_pressed(AME_ACT_JUMP));
    UT_ASSERT(!in_released(AME_ACT_JUMP));
    UT_ASSERT(!in_pressed(AME_ACT_BOOST));
    UT_ASSERT(!in_released(AME_ACT_BOOST));
    /* Binding a second action to an already-bound button must NOT swallow
     * an in-flight sub-step tap on the first action. */
    in_on_mouse_button(AME_BTN_LEFT, true);
    in_on_mouse_button(AME_BTN_LEFT, false);
    UT_ASSERT(in_bind_button(AME_ACT_RIGHT, AME_BTN_LEFT));
    in_begin_step();
    UT_ASSERT(in_pressed(AME_ACT_JUMP));
    UT_ASSERT(in_released(AME_ACT_JUMP));
    /* Focus loss via in_clear_down clears held state and pending edge bits. */
    in_on_key(KEY_SP, true);
    in_begin_step();
    UT_ASSERT(in_held(AME_ACT_JUMP));
    in_on_mouse_button(AME_BTN_LEFT, true);
    in_on_mouse_button(AME_BTN_LEFT, false);
    in_clear_down();
    in_begin_step();
    UT_ASSERT(!in_held(AME_ACT_JUMP));
    UT_ASSERT(!in_pressed(AME_ACT_JUMP));
    UT_ASSERT(in_released(AME_ACT_JUMP));
    in_begin_step();
    UT_ASSERT(!in_released(AME_ACT_JUMP));

    UT_CASE("in_clear_down clears gp_axis and pre-clear clicks/taps (#137)");
    in_reset();
    UT_ASSERT(in_bind_gamepad_axis(AME_ACT_RIGHT, 0, AME_GP_AXIS_LX, 0.5f));
    in_on_gamepad_axis(0, AME_GP_AXIS_LX, 0.9f);
    in_begin_step();
    UT_ASSERT(in_held(AME_ACT_RIGHT));
    UT_ASSERT_NEAR(in_gamepad_axis(0, AME_GP_AXIS_LX), 0.9f, 1e-3f);
    in_on_mouse_button_at(AME_BTN_LEFT, true, 10.0f, 20.0f);
    in_on_mouse_button_at(AME_BTN_LEFT, false, 10.0f, 20.0f);
    in_on_touch(1, 0.25f, 0.75f, true);
    in_on_touch(1, 0.25f, 0.75f, false);
    in_clear_down();
    /* Post-clear click and tap must survive while pre-clear ones are gone. */
    in_on_mouse_button_at(AME_BTN_LEFT, true, 77.0f, 88.0f);
    in_on_mouse_button_at(AME_BTN_LEFT, false, 77.0f, 88.0f);
    in_on_touch(2, 0.60f, 0.40f, true);
    in_on_touch(2, 0.60f, 0.40f, false);
    float post_cx = 0.0f, post_cy = 0.0f, post_tx = 0.0f, post_ty = 0.0f;
    UT_ASSERT(in_click_consumed(&post_cx, &post_cy));
    UT_ASSERT_NEAR(post_cx, 77.0f, 1e-2f);
    UT_ASSERT_NEAR(post_cy, 88.0f, 1e-2f);
    UT_ASSERT(!in_click_consumed(NULL, NULL));
    UT_ASSERT(in_tap_consumed(&post_tx, &post_ty));
    UT_ASSERT_NEAR(post_tx, 0.60f, 1e-2f);
    UT_ASSERT_NEAR(post_ty, 0.40f, 1e-2f);
    UT_ASSERT(!in_tap_consumed(NULL, NULL));
    in_begin_step();
    UT_ASSERT(!in_held(AME_ACT_RIGHT));
    UT_ASSERT(in_released(AME_ACT_RIGHT));
    UT_ASSERT_NEAR(in_gamepad_axis(0, AME_GP_AXIS_LX), 0.0f, 1e-3f);
    in_begin_step();
    UT_ASSERT(!in_released(AME_ACT_RIGHT));

    UT_CASE("threaded soak: backend writer vs logic reader (TSan bait)");
    in_reset();
    utest_soak_start();
    for (int step = 0; step < 400; step++) {
        in_begin_step();
        (void)in_held(AME_ACT_JUMP);
        (void)in_pressed(AME_ACT_LEFT);
        (void)in_touch_count();
        ame_input_touch tp;
        (void)in_touch_point(0, &tp);
        float ax, ay;
        (void)in_click_consumed(&ax, &ay);
        (void)in_tap_consumed(&ax, &ay);
        float v[3]; unsigned long long ts;
        (void)in_sensor_get(AME_SENSOR_ACCEL, v, &ts);
        ame_input_device dv;
        for (int i = 0; i < in_device_count(); i++)
            (void)in_device_info(i, &dv);
    }
    utest_soak_stop();
    UT_ASSERT(in_touch_count() >= 0);

    UT_CASE("key binds with scancode >= AME_BUTTON_MAX do not read S.btns OOB (#150)");
    in_reset();
    UT_ASSERT(in_bind_key(0, AME_KEY_W));
    UT_ASSERT(in_bind_key(1, AME_KEY_S));
    UT_ASSERT(in_bind_key(7, AME_KEY_RETURN));
    UT_ASSERT(in_bind_key(8, AME_KEYS_MAX - 1));
    for (int step = 0; step < 5; step++) {
        in_begin_step();
        UT_ASSERT(!in_pressed(7));
        UT_ASSERT(!in_released(7));
        UT_ASSERT(!in_pressed(8));
        UT_ASSERT(!in_released(8));
    }

    UT_CASE("non-finite backend input is rejected, not quantised to garbage");
    in_reset();
    float ax = 0.0f, ay = 0.0f;
    /* C23 6.3.1.4p1: float->int conversion is undefined when the value
     * cannot be represented. Before the guard these published INT32_MIN,
     * which reads back as a huge negative coordinate. */
    in_on_mouse_move(NAN, NAN);
    in_mouse_pos(&ax, &ay);
    UT_ASSERT(!(ax != ax));            /* NaN must not survive */
    UT_ASSERT(!(ay != ay));
    UT_ASSERT_NEAR(ax, 0.0f, 0.001f);
    UT_ASSERT_NEAR(ay, 0.0f, 0.001f);

    in_on_mouse_move(INFINITY, -INFINITY);
    in_mouse_pos(&ax, &ay);
    UT_ASSERT_NEAR(ax, (float)INT32_MAX / 16.0f, 1.0f);
    UT_ASSERT_NEAR(ay, (float)INT32_MIN / 16.0f, 1.0f);

    /* out of int32 range after scaling: saturate, never wrap */
    in_on_mouse_move(1.0e30f, -1.0e30f);
    in_mouse_pos(&ax, &ay);
    UT_ASSERT_NEAR(ax, (float)INT32_MAX / 16.0f, 1.0f);
    UT_ASSERT_NEAR(ay, (float)INT32_MIN / 16.0f, 1.0f);

    /* wheel, click, tap, gamepad axis, sensor take the same path */
    in_on_wheel(NAN);
    in_begin_step();
    UT_ASSERT_NEAR(in_axis(AME_AXIS_WHEEL), 0.0f, 0.001f);

    in_on_mouse_button_at(0, true, NAN, NAN);
    UT_ASSERT(in_click_consumed(&ax, &ay));
    UT_ASSERT_NEAR(ax, 0.0f, 0.001f);
    UT_ASSERT_NEAR(ay, 0.0f, 0.001f);

    in_on_touch(3, NAN, NAN, true);
    in_on_touch(3, NAN, NAN, false);
    UT_ASSERT(in_tap_consumed(&ax, &ay));
    UT_ASSERT_NEAR(ax, 0.0f, 0.001f);
    UT_ASSERT_NEAR(ay, 0.0f, 0.001f);

    in_on_gamepad_axis(0, AME_GP_AXIS_LX, NAN);
    in_begin_step();
    UT_ASSERT_NEAR(in_gamepad_axis(0, AME_GP_AXIS_LX), 0.0f, 0.001f);

    float sv[3] = { NAN, INFINITY, -INFINITY };
    in_set_backend(&g_fake_backend);
    UT_ASSERT(in_sensor_enable(AME_SENSOR_ACCEL));
    in_on_sensor(AME_SENSOR_ACCEL, sv, 12345);
    float rv[3]; unsigned long long rts;
    UT_ASSERT(in_sensor_get(AME_SENSOR_ACCEL, rv, &rts));
    UT_ASSERT(!(rv[0] != rv[0]));
    UT_ASSERT_NEAR(rv[1], (float)INT32_MAX / 1024.0f, 1.0f);
    UT_ASSERT_NEAR(rv[2], (float)INT32_MIN / 1024.0f, 1.0f);

    in_set_backend(NULL);

    UT_CASE("a non-finite gamepad-axis threshold is refused");
    in_reset();
    UT_ASSERT(!in_bind_gamepad_axis(0, 0, AME_GP_AXIS_LX, NAN));
    UT_ASSERT(!in_bind_gamepad_axis(0, 0, AME_GP_AXIS_LX, INFINITY));

    in_set_backend(NULL);
    return 0;
}
