/* test_prefab — name/prefix -> spawn callback registry (levels.txt MARKERS). */
#include <ame/prefab.h>

#include <string.h>

#include "utest.h"

static int g_calls;
static char g_last[64];
static float g_pos[3];
static float g_ang;

static ame_handle spawn_slime(void *user, const char *instance_name,
                            const float pos[3], float angle)
{
    (void)user;
    (void)pos;
    (void)angle;
    g_calls++;
    snprintf(g_last, sizeof g_last, "%s", instance_name);
    if (pos) {
        g_pos[0] = pos[0];
        g_pos[1] = pos[1];
        g_pos[2] = pos[2];
    }
    g_ang = angle;
    return (ame_handle){ .idx = 7, .gen = 1 };
}

static ame_handle spawn_col(void *user, const char *instance_name,
                            const float pos[3], float angle)
{
    (void)user;
    (void)instance_name;
    (void)pos;
    (void)angle;
    g_calls++;
    return (ame_handle){ .idx = 9, .gen = 2 };
}

static ame_handle spawn_k(void *user, const char *instance_name,
                          const float pos[3], float angle)
{
    (void)user;
    (void)instance_name;
    (void)pos;
    (void)angle;
    g_calls++;
    return (ame_handle){ .idx = 11, .gen = 3 };
}

static ame_handle spawn_exact(void *user, const char *instance_name,
                              const float pos[3], float angle)
{
    (void)user;
    (void)instance_name;
    (void)pos;
    (void)angle;
    g_calls++;
    return (ame_handle){ .idx = 42, .gen = 4 };
}

static ame_handle reject(void *user, const char *instance_name,
                       const float pos[3], float angle)
{
    (void)user;
    (void)instance_name;
    (void)pos;
    (void)angle;
    return AME_HANDLE_INVALID;
}

/* a builder that says WHY it refused: the engine must not clobber this */
static ame_handle reject_oom(void *user, const char *instance_name,
                              const float pos[3], float angle)
{
    (void)user;
    (void)instance_name;
    (void)pos;
    (void)angle;
    ame_set_errorf(AME_ERR_OUT_OF_MEMORY, "prefab pool is full");
    return AME_HANDLE_INVALID;
}

int main(void)
{
    printf("=== test_prefab (name -> spawn) ===\n");

    UT_CASE("prefix kinds resolve loaded marker names");
    {
        ame_prefab_reset();
        g_calls = 0;
        UT_ASSERT(ame_prefab_register_prefix("E_", spawn_slime, NULL) == 0);
        UT_ASSERT(ame_prefab_register_prefix("K_col_", spawn_col, NULL) == 0);
        UT_ASSERT(ame_prefab_register_prefix("K_", spawn_k, NULL) == 0);

        ame_handle h = ame_prefab_spawn("E_slime_01", "E_slime_01", NULL, 0.0f);
        UT_ASSERT(ame_handle_valid(h) && h.idx == 7);
        UT_ASSERT(strcmp(g_last, "E_slime_01") == 0);

        h = ame_prefab_spawn("K_col_wall", NULL, NULL, 0.0f);
        UT_ASSERTF(h.idx == 9, "longest prefix K_col_ must win, got idx %u",
                   (unsigned)h.idx);
        h = ame_prefab_spawn("K_other", NULL, NULL, 0.0f);
        UT_ASSERT(h.idx == 11);
        UT_ASSERT(g_calls == 3);
        UT_OK();
    }

    UT_CASE("exact beats prefix; unknown returns INVALID");
    {
        UT_ASSERT(ame_prefab_register("E_boss", spawn_exact, NULL) == 0);
        ame_handle h = ame_prefab_spawn("E_boss", "E_boss", NULL, 0.0f);
        UT_ASSERT(h.idx == 42);
        h = ame_prefab_spawn("E_slime_02", "E_slime_02", NULL, 0.0f);
        UT_ASSERT(h.idx == 7);
        UT_ASSERT(!ame_handle_valid(ame_prefab_spawn("Z_nothing", "x", NULL, 0.0f)));
        UT_ASSERT(ame_prefab_match("Z_nothing") == NULL);
        UT_ASSERT(strcmp(ame_prefab_match("K_col_floor"), "K_col_") == 0);
        UT_ASSERT(strcmp(ame_prefab_match("E_boss"), "E_boss") == 0);
        UT_OK();
    }

    UT_CASE("marker transform reaches the builder");
    {
        ame_prefab_reset();
        UT_ASSERT(ame_prefab_register_prefix("C_", spawn_slime, NULL) == 0);
        const float p[3] = { 12.5f, 1.25f, 0.0f };
        ame_handle h = ame_prefab_spawn("C_cookie_03", "C_cookie_03", p, 0.5f);
        UT_ASSERT(ame_handle_valid(h));
        UT_ASSERT(g_pos[0] == 12.5f && g_pos[1] == 1.25f && g_pos[2] == 0.0f);
        UT_ASSERT(g_ang == 0.5f);
        UT_OK();
    }

    UT_CASE("a rejecting builder yields INVALID");
    {
        UT_ASSERT(ame_prefab_register_prefix("T_", reject, NULL) == 0);
        UT_ASSERT(!ame_handle_valid(ame_prefab_spawn("T_door_keyred", NULL, NULL, 0.0f)));
        UT_OK();
    }

    UT_CASE("bad args and duplicates fail; reset clears");
    {
        UT_ASSERT(ame_prefab_register(NULL, spawn_slime, NULL) == -1);
        UT_ASSERT(ame_prefab_register("", spawn_slime, NULL) == -1);
        UT_ASSERT(ame_prefab_register("dup", NULL, NULL) == -1);
        UT_ASSERT(ame_prefab_register("dup", spawn_slime, NULL) == 0);
        UT_ASSERT(ame_prefab_register("dup", spawn_slime, NULL) == -1);
        /* same key as exact AND prefix is allowed (different tables) */
        UT_ASSERT(ame_prefab_register_prefix("dup", spawn_col, NULL) == 0);
        ame_prefab_reset();
        UT_ASSERT(ame_prefab_match("dup") == NULL);
        UT_ASSERT(!ame_handle_valid(ame_prefab_spawn("E_slime_01", NULL, NULL, 0.0f)));
        UT_OK();
    }

    UT_CASE("registry capacity is bounded");
    {
        ame_prefab_reset();
        static char keys[100][8]; /* keys are borrowed: must outlive reg */
        int ok = 0;
        for (int i = 0; i < 100; i++) {
            snprintf(keys[i], sizeof keys[i], "k%d", i);
            if (ame_prefab_register(keys[i], spawn_slime, NULL) == 0)
                ok++;
        }
        UT_ASSERTF(ok == 64, "capacity 64, registered %d", ok);
        ame_prefab_reset();
        UT_OK();
    }

    UT_CASE("a spawn that resolves nothing says so, and names the name (#218)");
    {
        ame_prefab_reset();
        UT_ASSERT(ame_prefab_register_prefix("E_", spawn_slime, NULL) == 0);

        /* A typo in a DCC marker name: the object does not resolve, and
         * the author has to be told WHICH name failed and why. ("Turet"
         * is the "Turet" of the jam game's silent-miss pattern.) */
        ame_clear_error();
        ame_handle h = ame_prefab_spawn("Turet_01", "Turet_01", NULL, 0.0f);
        UT_ASSERT(!ame_handle_valid(h));
        UT_ASSERTF(ame_last_error_code() == AME_ERR_NOT_FOUND,
                   "a name that resolves nothing must be AME_ERR_NOT_FOUND, got %s",
                   ame_error_name(ame_last_error_code()));
        UT_ASSERTF(strstr(ame_last_error_detail(), "Turet_01") != NULL,
                   "the diagnostic must name the offending object, got '%s'",
                   ame_last_error_detail());

        /* the same for an exact name that is not registered */
        ame_clear_error();
        h = ame_prefab_spawn("Boss", NULL, NULL, 0.0f);
        UT_ASSERT(!ame_handle_valid(h));
        UT_ASSERT(ame_last_error_code() == AME_ERR_NOT_FOUND);
        UT_ASSERT(strstr(ame_last_error_detail(), "Boss") != NULL);

        /* a successful spawn sets NO diagnostic */
        ame_clear_error();
        h = ame_prefab_spawn("E_slime_01", "E_slime_01", NULL, 0.0f);
        UT_ASSERT(ame_handle_valid(h));
        UT_ASSERTF(ame_last_error_code() == AME_ERR_OK,
                   "a successful spawn must not raise a diagnostic");
        UT_OK();
    }

    UT_CASE("a builder that refuses says so, and keeps its own reason (#218)");
    {
        ame_prefab_reset();
        UT_ASSERT(ame_prefab_register_prefix("T_", reject, NULL) == 0);

        /* a SILENT builder still gets a diagnostic naming the key and the
         * instance: "the builder said no" beats silence. */
        ame_clear_error();
        ame_handle h = ame_prefab_spawn("T_door_keyred", "T_door_keyred", NULL, 0.0f);
        UT_ASSERT(!ame_handle_valid(h));
        UT_ASSERTF(ame_last_error_code() != AME_ERR_OK,
                   "a failed spawn must leave a diagnostic, got OK");
        UT_ASSERTF(strstr(ame_last_error_detail(), "T_door_keyred") != NULL,
                   "the diagnostic must name the offending object, got '%s'",
                   ame_last_error_detail());
        UT_ASSERTF(strstr(ame_last_error_detail(), "T_") != NULL,
                   "the diagnostic must name the kind key, got '%s'",
                   ame_last_error_detail());
        UT_OK();
    }

    UT_CASE("a builder's own diagnostic is not clobbered (#218)");
    {
        ame_prefab_reset();
        UT_ASSERT(ame_prefab_register_prefix("P_", reject_oom, NULL) == 0);

        /* the builder knows WHY (pool full); the engine must not overwrite
         * that with a generic refusal. */
        ame_clear_error();
        ame_handle h = ame_prefab_spawn("P_gold_01", "P_gold_01", NULL, 0.0f);
        UT_ASSERT(!ame_handle_valid(h));
        UT_ASSERTF(ame_last_error_code() == AME_ERR_OUT_OF_MEMORY,
                   "the builder's own code must survive, got %s",
                   ame_error_name(ame_last_error_code()));
        UT_ASSERTF(strstr(ame_last_error_detail(), "pool is full") != NULL,
                   "the builder's own detail must survive, got '%s'",
                   ame_last_error_detail());
        UT_OK();
    }

    UT_CASE("a failed spawn never leaves a stale diagnostic (#218)");
    {
        ame_prefab_reset();
        UT_ASSERT(ame_prefab_register_prefix("T_", reject, NULL) == 0);

        /* an unrelated earlier failure must not be mistaken for this
         * spawn's diagnosis */
        ame_set_error(AME_ERR_FILE_READ, "stale failure from an earlier step");
        ame_handle h = ame_prefab_spawn("T_door_keyred", NULL, NULL, 0.0f);
        UT_ASSERT(!ame_handle_valid(h));
        UT_ASSERTF(ame_last_error_code() != AME_ERR_FILE_READ,
                   "a failed spawn must replace the stale diagnostic, got %s",
                   ame_error_name(ame_last_error_code()));
        UT_ASSERTF(strstr(ame_last_error_detail(), "T_door_keyred") != NULL,
                   "the diagnostic must be about THIS spawn, got '%s'",
                   ame_last_error_detail());
        UT_OK();
    }

    UT_CASE("a successful spawn does not erase an earlier failure (errors.txt)");
    {
        ame_prefab_reset();
        UT_ASSERT(ame_prefab_register_prefix("E_", spawn_slime, NULL) == 0);

        /* errors.txt: "Successful operations do not erase a previous
         * failure from another operation". */
        ame_set_error(AME_ERR_FILE_READ, "stale failure from an earlier step");
        ame_handle h = ame_prefab_spawn("E_slime_01", "E_slime_01", NULL, 0.0f);
        UT_ASSERT(ame_handle_valid(h));
        UT_ASSERTF(ame_last_error_code() == AME_ERR_FILE_READ,
                   "a successful spawn must not erase an earlier failure");
        UT_OK();
    }

    UT_CASE("the match query stays silent (#218)");
    {
        ame_prefab_reset();
        UT_ASSERT(ame_prefab_register_prefix("E_", spawn_slime, NULL) == 0);

        /* ame_prefab_match is a QUERY: its NULL is a legitimate answer,
         * so it must not raise a diagnostic. */
        ame_clear_error();
        UT_ASSERT(ame_prefab_match("Z_nothing") == NULL);
        UT_ASSERTF(ame_last_error_code() == AME_ERR_OK,
                   "a query must not raise a diagnostic, got %s",
                   ame_error_name(ame_last_error_code()));
        UT_ASSERT(ame_prefab_match("E_slime_01") != NULL);
        UT_ASSERT(ame_last_error_code() == AME_ERR_OK);
        UT_OK();
    }

    return ut_done("test_prefab");
}
