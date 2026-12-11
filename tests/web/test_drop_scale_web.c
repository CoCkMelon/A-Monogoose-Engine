/* tests/web — a dropped file's position must be in WINDOW PIXELS on the
 * web path too (#208 section 4).
 *
 * The web bootstrap (src/app_web.c) is Emscripten-only, so this suite is
 * built with emcc and run under Node - the pattern the other web tests
 * use (see tests/web/README.txt). It is the SAME defect as the desktop
 * one: SDL reports the drop position in points (in the browser: CSS
 * pixels), the engine's contract (ame/app.h) is window pixels, and the
 * mouse positions were scaled while the drop was not.
 *
 * The bootstrap's source is INCLUDED, not compiled beside it, for the same
 * reason the desktop suite includes it: on_event and g_mouse_scale are
 * static, and the test has to drive the real handler with a real SDL
 * event and read the real ame_ev the game would have received.
 *
 * The game's event hook is captured from a second translation unit
 * (tests/drop_event_hook.c): the bootstrap defines a WEAK app_event, and
 * a strong definition in the same translation unit would be a
 * redefinition error. Across translation units the strong one wins.
 */
#define SDL_MAIN_HANDLED 1 /* SDL_main.h must not emit its main() glue: this
                            * TU owns the entry. Mirrors tests/test_drop_scale.c
                            * - the old "#define main ame_web_bootstrap_main"
                            * renamed the bootstrap's own main, which the
                            * callback port removed; the glue is what collides
                            * now. */
#include "../../src/app_web.c"
#undef main /* AND THIS IS NOT DECORATIVE. SDL_main.h has two independent
             * branches: HANDLED suppresses the app-entry GLUE, but the
             * "#define main SDL_main" rename fires on SDL_MAIN_USE_CALLBACKS
             * (which app_web.c defines for itself), outside the HANDLED
             * guard. Without this line the test's main(void) collides with
             * the renamed prototype: "conflicting types for 'SDL_main'".
             * An earlier commit deleted it on bad advice and the emcc job
             * caught it - both lines are load-bearing, for different
             * branches. */

#include <ame/input.h>

#include <math.h>
#include <stdio.h>
#include <string.h>

/* the captured event (tests/drop_event_hook.c) */
extern ame_ev g_drop_ev;
extern int g_drop_seen;

/* the game's mandatory hooks */
int app_init(void) { return 0; }
ame_loop_desc app_loop(void) { return ame_loop_defaults(); }
int app_render(void) { return 0; }

#define SCALE 2.0f /* a 2x display: 1 CSS point is 2 device pixels */

static int g_fail;

static void check(int ok, const char *what, double got, double want)
{
    if (ok) {
        printf("ok   %s (%g)\n", what, got);
        return;
    }
    printf("FAIL %s: got %g, want %g\n", what, got, want);
    g_fail++;
}

static void send_drop(float x, float y)
{
    SDL_Event ev;
    memset(&ev, 0, sizeof ev);
    ev.type = SDL_EVENT_DROP_FILE;
    ev.drop.x = x;
    ev.drop.y = y;
    ev.drop.data = "/tmp/dropped.txt";
    g_drop_seen = 0;
    on_event(&ev);
}

int main(void)
{
    printf("=== test_drop_scale_web (node) ===\n");

    g_mouse_scale = SCALE;

    /* the drop: SDL reports points, the game must receive pixels */
    send_drop(100.0f, 50.0f);
    check(g_drop_seen == 1, "the game saw the drop", g_drop_seen, 1);
    check(g_drop_ev.kind == AME_EV_DROP_FILE, "the kind is DROP_FILE",
          g_drop_ev.kind, AME_EV_DROP_FILE);
    check(g_drop_ev.x == 100.0f * SCALE, "drop x", (double)g_drop_ev.x,
          100.0f * SCALE);
    check(g_drop_ev.y == 50.0f * SCALE, "drop y", (double)g_drop_ev.y,
          50.0f * SCALE);
    check(g_drop_ev.path != NULL && strcmp(g_drop_ev.path, "/tmp/dropped.txt") == 0,
          "the path came through", 0, 0);

    /* the sibling: the mouse is the conversion the drop event MISSED */
    {
        float x = 0.0f, y = 0.0f;
        SDL_Event ev;
        memset(&ev, 0, sizeof ev);
        ev.type = SDL_EVENT_MOUSE_MOTION;
        ev.motion.x = 100.0f;
        ev.motion.y = 50.0f;
        on_event(&ev);
        in_mouse_pos(&x, &y);
        check(x == 100.0f * SCALE, "mouse x", (double)x, 100.0f * SCALE);
        check(y == 50.0f * SCALE, "mouse y", (double)y, 50.0f * SCALE);
    }

    /* a scale of 1 leaves the position alone */
    g_mouse_scale = 1.0f;
    send_drop(100.0f, 50.0f);
    check(g_drop_ev.x == 100.0f, "drop x at scale 1", (double)g_drop_ev.x, 100.0f);
    check(g_drop_ev.y == 50.0f, "drop y at scale 1", (double)g_drop_ev.y, 50.0f);

    if (g_fail) {
        printf("== test_drop_scale_web: %d FAILED check(s) ==\n", g_fail);
        return 1;
    }
    printf("== test_drop_scale_web: all checks passed ==\n");
    return 0;
}
