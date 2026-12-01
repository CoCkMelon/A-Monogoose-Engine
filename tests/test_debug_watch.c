/* test_debug_watch.c - registry semantics of the v1 watch overlay.
 * Drawing itself is the headless screenshot smoke (biscuit HUD); layout is
 * CPU-only but needs the font, so keep this test GL/text-free. */
#include "ame/ame.h"
#include "ame/debug.h"
#include "utest.h"

#include <stdio.h>
#include <string.h>

int main(void)
{
    UT_CASE("register and read back");
    {
        static float fuel = 42.5f;
        static int fps = 60;
        ame_debug_watch_clear();
        int a = ame_debug_watch("fuel", &fuel);
        int b = ame_debug_watch_int("fps", &fps);
        UT_ASSERT(a >= 0 && b >= 0 && a != b);
        UT_ASSERT(ame_debug_watch_count() == 2);
        UT_ASSERT(ame_debug_watch_name(a) != NULL);
        UT_ASSERT(strcmp(ame_debug_watch_name(a), "fuel") == 0);
        UT_ASSERT(strcmp(ame_debug_watch_name(b), "fps") == 0);
        UT_OK();
    }

    UT_CASE("same name replaces the slot");
    {
        static float v1 = 1.0f, v2 = 2.0f;
        ame_debug_watch_clear();
        int a = ame_debug_watch("car_x", &v1);
        int b = ame_debug_watch("car_x", &v2);
        UT_ASSERT(a == b && ame_debug_watch_count() == 1);
        UT_OK();
    }

    UT_CASE("capacity is bounded and reported");
    {
        static float vals[AME_DEBUG_WATCH_MAX + 4];
        char name[16];
        ame_debug_watch_clear();
        int ok = 0;
        for (int k = 0; k < AME_DEBUG_WATCH_MAX + 4; k++) {
            snprintf(name, sizeof name, "w%d", k);
            if (ame_debug_watch(name, &vals[k]) >= 0)
                ok++;
        }
        UT_ASSERTF(ok == AME_DEBUG_WATCH_MAX, "kept %d != %d", ok,
                   AME_DEBUG_WATCH_MAX);
        UT_ASSERT(ame_debug_watch_count() == AME_DEBUG_WATCH_MAX);
        UT_ASSERT(ame_debug_watch_name(-1) == NULL);
        UT_ASSERT(ame_debug_watch_name(AME_DEBUG_WATCH_MAX) == NULL);
        UT_OK();
    }

    UT_CASE("bad input rejected");
    {
        static float v = 1.0f;
        ame_debug_watch_clear();
        UT_ASSERT(ame_debug_watch(NULL, &v) < 0);
        UT_ASSERT(ame_debug_watch("", &v) < 0);
        UT_ASSERT(ame_debug_watch("x", NULL) < 0);
        UT_ASSERT(ame_debug_watch_count() == 0);
        UT_OK();
    }

    UT_CASE("names that differ only past the limit cannot collide");
    {
        /* Two DIFFERENT watches whose names share their first
         * AME_DEBUG_NAME_MAX-1 characters used to register as ONE entry
         * (strncmp over the full width + a clipped stored name), so the
         * overlay silently drew a single row under one name while the app
         * believed it had registered two values. */
        static float a = 1.0f, b = 2.0f;
        char n1[64], n2[64];
        ame_debug_watch_clear();
        memset(n1, 'p', sizeof n1);
        memcpy(n2, n1, sizeof n1);
        n1[AME_DEBUG_NAME_MAX - 1] = 'A';
        n2[AME_DEBUG_NAME_MAX - 1] = 'B';
        n1[AME_DEBUG_NAME_MAX] = '\0';
        n2[AME_DEBUG_NAME_MAX] = '\0';

        /* a name that cannot be stored whole is REFUSED, not clipped */
        UT_ASSERTF(ame_debug_watch(n1, &a) < 0,
                   "an unstorable name must be refused, not clipped");
        UT_ASSERTF(ame_debug_watch(n2, &b) < 0,
                   "an unstorable name must be refused, not clipped");
        UT_ASSERTF(ame_debug_watch_count() == 0,
                   "a refused watch must not occupy a slot, count=%d",
                   ame_debug_watch_count());

        /* EXACTLY at the limit still works, and stays distinct */
        char ok1[AME_DEBUG_NAME_MAX], ok2[AME_DEBUG_NAME_MAX];
        memset(ok1, 'q', sizeof ok1);
        memset(ok2, 'q', sizeof ok2);
        ok1[AME_DEBUG_NAME_MAX - 1] = '\0';
        ok2[AME_DEBUG_NAME_MAX - 1] = '\0';
        ok2[AME_DEBUG_NAME_MAX - 2] = 'Z'; /* differs inside the limit */
        int s1 = ame_debug_watch(ok1, &a);
        int s2 = ame_debug_watch(ok2, &b);
        UT_ASSERT(s1 >= 0 && s2 >= 0);
        UT_ASSERTF(s1 != s2, "two distinct names must be two slots");
        UT_ASSERT(ame_debug_watch_count() == 2);
        UT_ASSERT(strcmp(ame_debug_watch_name(s1), ok1) == 0);
        UT_ASSERT(strcmp(ame_debug_watch_name(s2), ok2) == 0);

        /* An over-length name sharing a 23-char prefix with an EXISTING watch
         * is ALSO refused rather than clipping onto and overwriting `s1`. */
        char longer[64];
        memset(longer, 'q', sizeof longer);
        longer[AME_DEBUG_NAME_MAX - 1] = 'X';
        longer[AME_DEBUG_NAME_MAX] = '\0';
        ame_clear_error();
        UT_ASSERTF(ame_debug_watch(longer, &b) < 0,
                   "over-length name must not clip onto existing prefix slot");
        UT_ASSERTF(strstr(ame_last_error_detail(),
                          "AME_DEBUG_NAME_MAX") != NULL,
                   "prefix-colliding over-length refusal must name limit: '%s'",
                   ame_last_error_detail());
        UT_ASSERT(ame_debug_watch_count() == 2);
        UT_ASSERT(strcmp(ame_debug_watch_name(s1), ok1) == 0);
        UT_OK();
    }

    UT_CASE("every refusal says why (no bare -1)");
    {
        static float v = 1.0f;
        char nm[32];

        /* the table filling up is the case an app hits as a level grows */
        ame_debug_watch_clear();
        for (int i = 0; i < AME_DEBUG_WATCH_MAX; i++) {
            snprintf(nm, sizeof nm, "w%d", i);
            UT_ASSERT(ame_debug_watch(nm, &v) >= 0);
        }
        ame_clear_error();
        UT_ASSERT(ame_debug_watch("overflow_row", &v) < 0);
        UT_ASSERTF(strstr(ame_last_error_detail(), "AME_DEBUG_WATCH_MAX")
                   != NULL,
                   "a full table must name the cap: '%s'",
                   ame_last_error_detail());
        /* and an over-length name when full still reports AME_DEBUG_NAME_MAX
         * rather than blaming table capacity */
        {
            char big[64];
            memset(big, 'z', sizeof big);
            big[AME_DEBUG_NAME_MAX + 4] = '\0';
            ame_clear_error();
            UT_ASSERT(ame_debug_watch(big, &v) < 0);
            UT_ASSERTF(strstr(ame_last_error_detail(),
                              "AME_DEBUG_NAME_MAX") != NULL,
                       "over-length name on full table must name length cap: '%s'",
                       ame_last_error_detail());
        }
        /* and it must not have clobbered a live row */
        UT_ASSERT(ame_debug_watch_count() == AME_DEBUG_WATCH_MAX);
        UT_ASSERT(ame_debug_watch_name(AME_DEBUG_WATCH_MAX) == NULL);
        UT_ASSERT(strcmp(ame_debug_watch_name(0), "w0") == 0);

        /* a null / empty name and a missing value pointer are named too */
        ame_debug_watch_clear();
        ame_clear_error();
        UT_ASSERT(ame_debug_watch(NULL, &v) < 0);
        UT_ASSERTF(strstr(ame_last_error_detail(), "null or empty") != NULL,
                   "'%s'", ame_last_error_detail());
        ame_clear_error();
        UT_ASSERT(ame_debug_watch("", &v) < 0);
        UT_ASSERTF(ame_last_error_detail()[0] != '\0', "empty name silent");
        ame_clear_error();
        UT_ASSERT(ame_debug_watch("x", NULL) < 0);
        UT_ASSERTF(strstr(ame_last_error_detail(), "value pointer") != NULL,
                   "'%s'", ame_last_error_detail());

        /* an over-long name (#59) must name the limit it broke */
        ame_clear_error();
        {
            char big[64];
            memset(big, 'z', sizeof big);
            big[AME_DEBUG_NAME_MAX + 4] = '\0';
            UT_ASSERT(ame_debug_watch(big, &v) < 0);
            UT_ASSERTF(strstr(ame_last_error_detail(),
                              "AME_DEBUG_NAME_MAX") != NULL,
                       "an over-long name must name the cap: '%s'",
                       ame_last_error_detail());
        }
        /* a SUCCESSFUL registration leaves no stale diagnostic */
        ame_clear_error();
        UT_ASSERT(ame_debug_watch("fine", &v) >= 0);
        UT_ASSERT(ame_last_error_detail()[0] == '\0');
        UT_OK();
    }

    return ut_done("test_debug_watch");
}
