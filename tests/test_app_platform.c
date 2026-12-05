/* tests — app platform seam (#134 Phase 2, slice 1).
 *
 * The audio_backend test's shape: every backend this build compiles must
 * create and behave; an absent kind must say so. The dummy is the
 * deterministic anchor (window-less, real timer); device kinds report
 * what they got. */
#include "utest.h"
#include <ame/ame.h>
#include <ame/app_platform.h>
#include <string.h>

static const ame_app_backend_kind KINDS[3] = {
    AME_APP_BACKEND_SDL3, AME_APP_BACKEND_SDLOP, AME_APP_BACKEND_DUMMY,
};
static const char *KIND_NAMES[3] = { "sdl3", "sdlop", "dummy" };

int main(void) {
    printf("=== test_app_platform ===\n");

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

    UT_OK();
    return ut_done("test_app_platform");
}
