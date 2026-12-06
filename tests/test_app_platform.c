/* tests — app platform seam (#134 Phase 2, slice 1).
 *
 * The audio_backend test's shape: every backend this build compiles must
 * create and behave; an absent kind must say so. The dummy is the
 * deterministic anchor (window-less, real timer); device kinds report
 * what they got. */
#include "utest.h"
#include <ame/ame.h>
#include <ame/app.h>
#include <ame/app_platform.h>
#include <SDL3/SDL.h>
#include <string.h>

/* minimal game hooks: the sdlpull pump routes window events into the app
 * layer (app.h), so the test records what arrives */
static int g_ev_seen[4];
static int g_ev_count;
int app_event(const ame_ev *ev) {
    if (g_ev_count < 4)
        g_ev_seen[g_ev_count] = ev->kind;
    g_ev_count++;
    return 0;
}
static int g_resized_w, g_resized_h;
void app_resize(int w, int h) {
    g_resized_w = w;
    g_resized_h = h;
}

static const ame_app_backend_kind KINDS[3] = {
    AME_APP_BACKEND_SDL3, AME_APP_BACKEND_SDLPULL, AME_APP_BACKEND_DUMMY,
};
static const char *KIND_NAMES[3] = { "sdl3", "sdlpull", "dummy" };

int main(void) {
    printf("=== test_app_platform ===\n");
    /* before ANY backend creation: the video driver is chosen at the
     * first SDL video init, and offscreen is what makes windowed backends
     * testable on headless runners */
    SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "offscreen");

    UT_CASE("every compiled backend creates, reports itself, destroys");
    {
        for (int k = 0; k < 3; k++) {
            ame_app_backend *be =
                ame_app_backend_create(KINDS[k], "test", 640, 480);
            if (!be) {
                /* two honest refusals, both skip: the kind is not
                 * compiled (absence) or the environment cannot open a
                 * window (headless runner, AME_ERR_PLATFORM) */
                ame_error_code e = ame_last_error_code();
                UT_ASSERTF(e == AME_ERR_UNSUPPORTED || e == AME_ERR_PLATFORM,
                           "create(%s) failed for another reason: %s",
                           KIND_NAMES[k], ame_last_error());
                fprintf(stderr, "  %-8s %s - skipped\n", KIND_NAMES[k],
                        e == AME_ERR_UNSUPPORTED ? "not compiled in"
                                                 : "no window available");
                continue;
            }
            UT_ASSERT(ame_app_backend_active(be) == KINDS[k]);
            UT_ASSERTF(ame_app_backend_name(be)
                       && strcmp(ame_app_backend_name(be), KIND_NAMES[k]) == 0,
                       "name is '%s', not '%s'",
                       ame_app_backend_name(be) ? ame_app_backend_name(be)
                                                : "(null)",
                       KIND_NAMES[k]);
            ame_app_backend_destroy(be);
        }
        ame_app_backend_destroy(NULL); /* NULL-safe, like free() */
    }

    UT_CASE("dummy: window-less but on the clock");
    {
        ame_app_backend *be =
            ame_app_backend_create(AME_APP_BACKEND_DUMMY, "test", 640, 480);
        UT_ASSERT(be != NULL);
        UT_ASSERT(!ame_app_backend_windowed(be));
        UT_ASSERT(ame_app_backend_gl_loader(be) == NULL);
        UT_ASSERT(ame_app_backend_swap(be)); /* nothing to present */
        UT_ASSERT(ame_app_backend_pump_events(be) == 0);
        int w = 0, h = 0;
        ame_app_backend_window_size_px(be, &w, &h);
        UT_ASSERTF(w == 640 && h == 480, "size reads %dx%d", w, h);
        /* the timer is real: freq > 0 and now advances (the loop policy
         * and the audio pump need a working clock even headless) */
        UT_ASSERT(ame_app_backend_perf_freq(be) > 0);
        uint64_t t0 = ame_app_backend_perf_now(be);
        ame_app_backend_delay_ns(be, 2000000); /* ~2 ms */
        uint64_t t1 = ame_app_backend_perf_now(be);
        UT_ASSERTF(t1 > t0, "the clock did not advance");
        ame_app_backend_destroy(be);
    }

    UT_CASE("NULL tolerates everything the audio contract does");
    {
        UT_ASSERT(ame_app_backend_active(NULL) == AME_APP_BACKEND_DUMMY);
        UT_ASSERT(strcmp(ame_app_backend_name(NULL), "none") == 0);
        UT_ASSERT(!ame_app_backend_windowed(NULL));
        UT_ASSERT(ame_app_backend_gl_loader(NULL) == NULL);
        UT_ASSERT(!ame_app_backend_swap(NULL));
        UT_ASSERT(ame_app_backend_pump_events(NULL) == 0);
        UT_ASSERT(ame_app_backend_perf_now(NULL) == 0);
        UT_ASSERT(ame_app_backend_perf_freq(NULL) == 1);
        ame_app_backend_delay_ns(NULL, 1); /* no-op */
        int w = -1, h = -1;
        ame_app_backend_window_size_px(NULL, &w, &h);
        UT_ASSERT(w == 0 && h == 0);
    }

    UT_CASE("bad arguments fail loudly");
    {
        UT_ASSERT(ame_app_backend_create(AME_APP_BACKEND_DUMMY, "t", 0, 480)
                  == NULL);
        UT_ASSERT(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT);
        UT_ASSERT(ame_app_backend_create(AME_APP_BACKEND_DUMMY, "t", 640, -1)
                  == NULL);
        UT_ASSERT(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT);
    }

    UT_CASE("sdlpull: the pull pump translates window + input events");
    {
        ame_app_backend *be =
            ame_app_backend_create(AME_APP_BACKEND_SDLPULL, "test", 320, 240);
        if (!be) {
            fprintf(stderr, "  sdlpull %s - skipped\n",
                    ame_last_error_code() == AME_ERR_UNSUPPORTED
                        ? "not compiled in (build with AME_WITH_APP_BACKEND=sdlpull)"
                        : "cannot open a window here");
        } else {
            UT_ASSERT(ame_app_backend_windowed(be));
            /* window creation injects a startup burst (shown/resize/focus);
             * drain it so the counts below describe OUR events */
            (void)ame_app_backend_pump_events(be);
            SDL_Event e;
            memset(&e, 0, sizeof e);
            e.type = SDL_EVENT_QUIT;
            SDL_PushEvent(&e);
            e.type = SDL_EVENT_KEY_DOWN;
            e.key.scancode = SDL_SCANCODE_A;
            SDL_PushEvent(&e);
            e.type = SDL_EVENT_DROP_FILE;
            e.drop.x = 3.0f;
            e.drop.y = 4.0f;
            SDL_PushEvent(&e);
            g_ev_count = 0;
            int n = ame_app_backend_pump_events(be);
            UT_ASSERTF(n >= 3, "pump handled %d of the 3 pushed events", n);
            /* the CONTRACT: app_event saw the window events (quit, drop)
             * and ONLY those - the key went to in_on_key via the shared
             * adapter, and injected window noise never reaches app_event */
            UT_ASSERTF(g_ev_count == 2, "app_event saw %d of 2 window events",
                       g_ev_count);
            UT_ASSERT(g_ev_seen[0] == AME_EV_QUIT);
            UT_ASSERT(g_ev_seen[1] == AME_EV_DROP_FILE);
            ame_app_backend_destroy(be);
        }
    }

    SDL_Quit(); /* full teardown before exit. NOTE: this does NOT clear the
                 * one-time ~2.7 KB video-bootstrap allocation LSan reports
                 * here (A/B measured: the same bytes survive SDL_Quit) -
                 * that is vendor-side with zero engine frames, and the
                 * per-test LSAN_OPTIONS=detect_leaks=0 in tests/CMakeLists
                 * is what keeps this test green while ASan/UBSan stay on. */
    UT_OK();
    return ut_done("test_app_platform");
}
