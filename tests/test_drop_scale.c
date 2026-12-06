/* tests — a dropped file's position must be in WINDOW PIXELS (#208 section 4).
 *
 * THE DEFECT. SDL reports input positions in WINDOW POINTS; the engine's
 * contract (include/ame/app.h) is WINDOW PIXELS, and the engine converts
 * with g_mouse_scale - the window's pixel size over its point size, which
 * is 1 on an ordinary display and 2 on a Retina panel.
 *
 * The desktop bootstrap converted the mouse positions:
 *
 *     case SDL_EVENT_MOUSE_MOTION:
 *         in_on_mouse_move(event->motion.x * g_mouse_scale,
 *                          event->motion.y * g_mouse_scale);
 *
 * and the button positions, and the click event built from them - but NOT
 * the drop:
 *
 *     case SDL_EVENT_DROP_FILE: {
 *         const ame_ev ev = { .kind = AME_EV_DROP_FILE,
 *                             .x = event->drop.x, .y = event->drop.y,
 *                             .path = event->drop.data };
 *
 * So on a HiDPI display a dropped file landed at half the position the
 * game was told about: a drop at the bottom-right corner of a 2x display
 * was reported at (iw/2, ih/2). The same line was wrong in the web
 * bootstrap (src/app_web.c), where the scale is the browser's device
 * pixel ratio.
 *
 * WHY THIS TEST COMPILES THE BOOTSTRAP. The defect is two characters in a
 * platform bootstrap, so a unit test of a helper function would prove
 * nothing about the call site. The test includes src/app_sdl.c itself -
 * the same pattern as tests/test_obj_fault.c including src/obj.c - so it
 * drives the REAL handler with a REAL SDL event and reads the REAL
 * ame_ev the game would have received.
 *
 * WHY THE SCALE IS SET BY HAND. g_mouse_scale is computed from the
 * window's pixel and point sizes, and a headless test has no 2x display.
 * The static is visible here because the bootstrap's source is part of
 * this translation unit - which is the second reason to include it.
 */
#define SDL_MAIN_HANDLED 1 /* the bootstrap must not generate a main() */
#include "../src/app_sdl.c"
#undef main /* SDL_main.h renamed main -> SDL_main; the test owns the entry */

#include "utest.h"

#include <math.h>
#include <string.h>

/* The game's mandatory hooks (include/ame/app.h). The optional ones
 * (app_event, app_quit, app_resize) have weak defaults in the
 * bootstrap; app_event is overridden from the other translation unit. */
int app_init(void) { return 0; }
ame_loop_desc app_loop(void) { return ame_loop_defaults(); }
int app_render(void) { return 0; }

/* the captured event (tests/drop_event_hook.c) */
extern ame_ev g_drop_ev;
extern int g_drop_seen;

#define SCALE 2.0f /* a 2x display: 1 point is 2 pixels */

/* ONE path for the whole suite, captured once. ut_temp_path() returns a shared
 * static buffer, so calling it per drop would hand each case a DIFFERENT name
 * and the "the path still carries the file name" assertions would compare
 * against a buffer the last call overwrote. */
static char dropped_path[512];

static void send_drop(float x, float y)
{
    SDL_Event ev;
    memset(&ev, 0, sizeof ev);
    ev.type = SDL_EVENT_DROP_FILE;
    ev.drop.x = x;
    ev.drop.y = y;
    ev.drop.data = dropped_path;
    g_drop_seen = 0;
    (void)SDL_AppEvent(NULL, &ev);
}

int main(void)
{
    printf("=== test_drop_scale (headless) ===\n");

    snprintf(dropped_path, sizeof dropped_path, "%s", ut_temp_path("dropped.txt"));
    app_runtime_set_mouse_scale(SCALE);

    UT_CASE("a dropped file is reported in window pixels");
    {
        send_drop(100.0f, 50.0f);
        UT_ASSERT(g_drop_seen == 1);
        UT_ASSERT(g_drop_ev.kind == AME_EV_DROP_FILE);
        UT_ASSERTF(g_drop_ev.x == 100.0f * SCALE,
                   "drop x is %g, expected %g (points -> pixels)",
                   (double)g_drop_ev.x, (double)(100.0f * SCALE));
        UT_ASSERTF(g_drop_ev.y == 50.0f * SCALE,
                   "drop y is %g, expected %g (points -> pixels)",
                   (double)g_drop_ev.y, (double)(50.0f * SCALE));
        UT_ASSERT(g_drop_ev.path != NULL);
        UT_ASSERT(strcmp(g_drop_ev.path, dropped_path) == 0);
    }

    UT_CASE("the drop path still carries the file name");
    {
        send_drop(0.0f, 0.0f);
        UT_ASSERT(g_drop_seen == 1);
        UT_ASSERT(g_drop_ev.path != NULL);
        UT_ASSERT(strcmp(g_drop_ev.path, dropped_path) == 0);
        /* at the origin the scale makes no visible difference, so this
         * case cannot pass by accident if the conversion were dropped */
        UT_ASSERT(g_drop_ev.x == 0.0f);
        UT_ASSERT(g_drop_ev.y == 0.0f);
    }

    UT_CASE("the mouse path is scaled the same way (the sibling)");
    {
        /* the mouse is the conversion the drop event MISSED: both are
         * SDL positions in points, and both must reach the game in
         * pixels. If this ever stops being true, the two paths have
         * drifted again and the drop case below means nothing. */
        float x = 0.0f, y = 0.0f;
        SDL_Event ev;
        memset(&ev, 0, sizeof ev);
        ev.type = SDL_EVENT_MOUSE_MOTION;
        ev.motion.x = 100.0f;
        ev.motion.y = 50.0f;
        (void)SDL_AppEvent(NULL, &ev);
        in_mouse_pos(&x, &y);
        UT_ASSERTF(x == 100.0f * SCALE, "mouse x is %g, expected %g",
                   (double)x, (double)(100.0f * SCALE));
        UT_ASSERTF(y == 50.0f * SCALE, "mouse y is %g, expected %g",
                   (double)y, (double)(50.0f * SCALE));
    }

    UT_CASE("a scale of 1 leaves the position alone");
    {
        app_runtime_set_mouse_scale(1.0f);
        send_drop(100.0f, 50.0f);
        UT_ASSERT(g_drop_ev.x == 100.0f);
        UT_ASSERT(g_drop_ev.y == 50.0f);
        app_runtime_set_mouse_scale(SCALE);
    }

    return ut_done("test_drop_scale");
}
