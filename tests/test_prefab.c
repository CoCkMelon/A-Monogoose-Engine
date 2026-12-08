/* test_prefab — name/prefix -> spawn callback registry (levels.txt MARKERS). */
#include <ame/obj.h>
#include <ame/prefab.h>

#include <stdio.h>
#include <stdlib.h>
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

/* validators for the #219 pre-flight: 0 = accept, nonzero = refuse */
static int validate_oom(void *user, const char *instance_name,
                        const float pos[3], float angle)
{
    (void)user;
    (void)instance_name;
    (void)pos;
    (void)angle;
    ame_set_errorf(AME_ERR_OUT_OF_MEMORY, "prefab pool is full");
    return -1;
}

static int validate_silent(void *user, const char *instance_name,
                           const float pos[3], float angle)
{
    (void)user;
    (void)instance_name;
    (void)pos;
    (void)angle;
    return -1;
}

static int validate_accept(void *user, const char *instance_name,
                           const float pos[3], float angle)
{
    (void)user;
    (void)instance_name;
    (void)pos;
    (void)angle;
    return 0;
}

int main(void)
{
    printf("=== test_prefab (name -> spawn) ===\n");

    UT_CASE("prefix kinds resolve loaded marker names");
    {
        ame_prefab_reset();
        g_calls = 0;
        UT_ASSERT(ame_prefab_register_prefix("E_", spawn_slime, NULL, NULL) == 0);
        UT_ASSERT(ame_prefab_register_prefix("K_col_", spawn_col, NULL, NULL) == 0);
        UT_ASSERT(ame_prefab_register_prefix("K_", spawn_k, NULL, NULL) == 0);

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
        UT_ASSERT(ame_prefab_register("E_boss", spawn_exact, NULL, NULL) == 0);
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
        UT_ASSERT(ame_prefab_register_prefix("C_", spawn_slime, NULL, NULL) == 0);
        const float p[3] = { 12.5f, 1.25f, 0.0f };
        ame_handle h = ame_prefab_spawn("C_cookie_03", "C_cookie_03", p, 0.5f);
        UT_ASSERT(ame_handle_valid(h));
        UT_ASSERT(g_pos[0] == 12.5f && g_pos[1] == 1.25f && g_pos[2] == 0.0f);
        UT_ASSERT(g_ang == 0.5f);
        UT_OK();
    }

    UT_CASE("a rejecting builder yields INVALID");
    {
        UT_ASSERT(ame_prefab_register_prefix("T_", reject, NULL, NULL) == 0);
        UT_ASSERT(!ame_handle_valid(ame_prefab_spawn("T_door_keyred", NULL, NULL, 0.0f)));
        UT_OK();
    }

    UT_CASE("bad args and duplicates fail; reset clears");
    {
        UT_ASSERT(ame_prefab_register(NULL, spawn_slime, NULL, NULL) == -1);
        UT_ASSERT(ame_prefab_register("", spawn_slime, NULL, NULL) == -1);
        UT_ASSERT(ame_prefab_register("dup", NULL, NULL, NULL) == -1);
        UT_ASSERT(ame_prefab_register("dup", spawn_slime, NULL, NULL) == 0);
        UT_ASSERT(ame_prefab_register("dup", spawn_slime, NULL, NULL) == -1);
        /* same key as exact AND prefix is allowed (different tables) */
        UT_ASSERT(ame_prefab_register_prefix("dup", spawn_col, NULL, NULL) == 0);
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
            if (ame_prefab_register(keys[i], spawn_slime, NULL, NULL) == 0)
                ok++;
        }
        UT_ASSERTF(ok == 64, "capacity 64, registered %d", ok);
        ame_prefab_reset();
        UT_OK();
    }

    UT_CASE("a spawn that resolves nothing says so, and names the name (#218)");
    {
        ame_prefab_reset();
        UT_ASSERT(ame_prefab_register_prefix("E_", spawn_slime, NULL, NULL) == 0);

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
        UT_ASSERT(ame_prefab_register_prefix("T_", reject, NULL, NULL) == 0);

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
        UT_ASSERT(ame_prefab_register_prefix("P_", reject_oom, NULL, NULL) == 0);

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
        UT_ASSERT(ame_prefab_register_prefix("T_", reject, NULL, NULL) == 0);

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
        UT_ASSERT(ame_prefab_register_prefix("E_", spawn_slime, NULL, NULL) == 0);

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
        UT_ASSERT(ame_prefab_register_prefix("E_", spawn_slime, NULL, NULL) == 0);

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

    UT_CASE("marker names: the v1 grammar accepts the spec examples (#221)");
    {
        static const char *good[] = {
            "P_player", "E_slime_01", "T_door_keyred", "S_spawn_p1",
            "G_goal", "C_cookie_03", "K_col_wall",
        };
        for (unsigned i = 0; i < sizeof good / sizeof good[0]; i++) {
            ame_clear_error();
            UT_ASSERTF(ame_prefab_validate_name(good[i]) == 0,
                       "'%s' must be a valid v1 marker name, got '%s'",
                       good[i], ame_last_error_detail());
        }
        /* an empty or NULL name is an authoring error too */
        ame_clear_error();
        UT_ASSERT(ame_prefab_validate_name("") == -1);
        UT_ASSERT(ame_prefab_validate_name(NULL) == -1);
        UT_OK();
    }

    UT_CASE("marker names: the fixture sidecar drives the grammar (#221)");
    {
        /* tests/assets/marker_names.expected: name|verdict, where the
         * verdict is OK or a substring the diagnostic must contain. The
         * fixture, the grammar and the messages cannot drift apart
         * silently because this reads them as data. */
        FILE *f = fopen(AME_MARKER_EXPECT, "r");
        UT_ASSERTF(f != NULL, "fixture sidecar %s must open", AME_MARKER_EXPECT);
        char line[256];
        int entries = 0, banned = 0;
        while (fgets(line, sizeof line, f)) {
            if (line[0] == '#' || line[0] == '\n' || line[0] == '\r')
                continue;
            char *bar = strchr(line, '|');
            UT_ASSERT(bar != NULL);
            *bar = '\0';
            char *verdict = bar + 1;
            verdict[strcspn(verdict, "\r\n")] = '\0';
            ame_clear_error();
            int r = ame_prefab_validate_name(line);
            if (strcmp(verdict, "OK") == 0) {
                UT_ASSERTF(r == 0, "'%s' must be accepted, got '%s'",
                           line, ame_last_error_detail());
            } else {
                UT_ASSERTF(r == -1, "'%s' must be rejected (%s)",
                           line, verdict);
                UT_ASSERTF(strstr(ame_last_error_detail(), line) != NULL,
                           "the diagnostic must name the object, got '%s'",
                           ame_last_error_detail());
                UT_ASSERTF(strstr(ame_last_error_detail(), verdict) != NULL,
                           "the diagnostic for '%s' must contain '%s', got '%s'",
                           line, verdict, ame_last_error_detail());
                banned++;
            }
            entries++;
        }
        fclose(f);
        UT_ASSERTF(entries >= 12, "the sidecar must carry the whole fixture, got %d",
                   entries);
        UT_ASSERTF(banned >= 6, "the fixture must carry the jam's banned shapes, got %d",
                   banned);
        UT_OK();
    }

    UT_CASE("marker names: the fixture .obj loads and the sidecar covers it (#221)");
    {
        ame_mesh m;
        ame_mesh_init(&m);
        UT_ASSERTF(ame_obj_load_file(AME_MARKER_OBJ, &m) == 0,
                   "fixture %s must load, got '%s'",
                   AME_MARKER_OBJ, ame_last_error_detail());
        /* the loader's marker tier is the POINT groups (locator vertex,
         * no faces: first_vert == -1); geometry like the fixture's floor
         * triangle is not a marker. Empty tier-label groups ('g markers')
         * are dropped by the loader. */
        int nmark = 0;
        for (int i = 0; i < m.group_count; i++)
            if (m.groups[i].first_vert < 0)
                nmark++;
        UT_ASSERTF(nmark >= 12, "fixture must yield the markers, got %d", nmark);
        for (int i = 0; i < m.group_count; i++) {
            const char *nm = m.groups[i].name;
            if (m.groups[i].first_vert >= 0)
                continue; /* geometry, not a marker */
            /* every fixture name carries a verdict in the sidecar */
            FILE *f = fopen(AME_MARKER_EXPECT, "r");
            UT_ASSERT(f != NULL);
            char line[256];
            int found = 0;
            while (fgets(line, sizeof line, f)) {
                if (line[0] == '#' || line[0] == '\n' || line[0] == '\r')
                    continue;
                char *bar = strchr(line, '|');
                if (!bar)
                    continue;
                *bar = '\0';
                if (strcmp(line, nm) == 0) {
                    found = 1;
                    break;
                }
            }
            fclose(f);
            UT_ASSERTF(found, "fixture group '%s' has no verdict in the sidecar", nm);
        }
        /* and the whole marker tier, fed to the batch validator, is
         * rejected on the fixture's DUPLICATED stable id (E_slime_01 is
         * in the file twice): a repeated marker name is an authoring
         * bug, not last-one-wins. */
        const char **names = (const char **)malloc(
            (size_t)nmark * sizeof *names);
        UT_ASSERT(names != NULL);
        int nn = 0;
        for (int i = 0; i < m.group_count; i++)
            if (m.groups[i].first_vert < 0)
                names[nn++] = m.groups[i].name;
        ame_clear_error();
        UT_ASSERT(ame_prefab_validate_names(names, nn) == -1);
        UT_ASSERTF(strstr(ame_last_error_detail(), "duplicate") != NULL,
                   "the fixture's duplicated E_slime_01 must be rejected as a duplicate, got '%s'",
                   ame_last_error_detail());
        UT_ASSERTF(strstr(ame_last_error_detail(), "E_slime_01") != NULL,
                   "the diagnostic must name the duplicated marker, got '%s'",
                   ame_last_error_detail());
        free(names);
        ame_mesh_free(&m);
        UT_OK();
    }

    UT_CASE("marker names: duplicates and data shapes are authoring bugs (#221)");
    {
        /* the jam's exact move: a kind word with a number glued on -
         * "Fuel120", "Mine3" - is data, not identity, and the grammar
         * rejects it even though a "Fuel"/"Mine" prefix WOULD match it. */
        ame_clear_error();
        UT_ASSERT(ame_prefab_validate_name("Fuel120") == -1);
        UT_ASSERT(strstr(ame_last_error_detail(), "Fuel120") != NULL);

        /* a duplicated stable id in a batch, independent of any loader */
        const char *dup[] = { "E_slime_01", "M_mine_05", "E_slime_01" };
        ame_clear_error();
        UT_ASSERT(ame_prefab_validate_names(dup, 3) == -1);
        UT_ASSERTF(strstr(ame_last_error_detail(), "duplicate") != NULL,
                   "got '%s'", ame_last_error_detail());

        /* a clean batch passes */
        const char *ok[] = { "E_slime_01", "M_mine_05", "C_cookie_03" };
        ame_clear_error();
        UT_ASSERT(ame_prefab_validate_names(ok, 3) == 0);
        UT_OK();
    }

    UT_CASE("validator gates the builder; refusals mutate nothing (#219)");
    {
        /* validate_oom says WHY (like reject_oom); validate_silent does
         * not, and must still get the engine's naming diagnostic. */
        ame_prefab_reset();
        g_calls = 0;
        UT_ASSERT(ame_prefab_register("V_gate", spawn_slime, validate_oom,
                                      NULL) == 0);
        UT_ASSERT(ame_prefab_register("V_quiet", spawn_slime,
                                      validate_silent, NULL) == 0);
        UT_ASSERT(ame_prefab_register("V_free", spawn_slime, NULL,
                                      NULL) == 0);

        /* accept: the validator passed, the builder ran */
        ame_clear_error();
        UT_ASSERT(ame_prefab_preflight("V_free", "V_free_01", NULL,
                                       0.0f) == 0);
        UT_ASSERTF(ame_handle_valid(ame_prefab_spawn("V_free", "V_free_01",
                                                     NULL, 0.0f)),
                   "NULL validate must accept");
        UT_ASSERT(g_calls == 1);

        /* refuse with its own diagnostic: preserved verbatim */
        ame_clear_error();
        UT_ASSERT(ame_prefab_preflight("V_gate", "V_gate_01", NULL,
                                       0.0f) == -1);
        UT_ASSERTF(ame_last_error_code() == AME_ERR_OUT_OF_MEMORY,
                   "the validator's own diagnostic wins: code=%d",
                   (int)ame_last_error_code());
        UT_ASSERT(strstr(ame_last_error_detail(), "pool") != NULL);

        /* spawn refuses the same way AND the builder never ran: the
         * abort-safe contract - nothing was mutated by a refused spawn */
        int calls_before = g_calls;
        ame_clear_error();
        UT_ASSERT(!ame_handle_valid(ame_prefab_spawn("V_gate", "V_gate_01",
                                                     NULL, 0.0f)));
        UT_ASSERT(g_calls == calls_before);
        UT_ASSERT(ame_last_error_code() == AME_ERR_OUT_OF_MEMORY);

        /* silent validator: the engine names key + instance instead */
        ame_clear_error();
        UT_ASSERT(ame_prefab_preflight("V_quiet", "V_quiet_09", NULL,
                                       0.0f) == -1);
        UT_ASSERTF(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT,
                   "silent validator gets the engine diagnostic");
        UT_ASSERT(strstr(ame_last_error_detail(), "V_quiet") != NULL);
        UT_ASSERT(strstr(ame_last_error_detail(), "V_quiet_09") != NULL);
        UT_OK();
    }

    UT_CASE("preflight gives the loader an all-or-nothing tier (#219)");
    {
        /* the failure the issue names: a tier of 40 rejects on 37 and
         * the first 36 pools are already mutated. The loader loop runs
         * preflight over the WHOLE tier first - a refusal at 2 means
         * nothing was spawned at all. */
        ame_prefab_reset();
        g_calls = 0;
        UT_ASSERT(ame_prefab_register_prefix("P_", spawn_slime,
                                             validate_accept, NULL) == 0);
        const char *tier[] = { "P_a_01", "P_b_02", "P_c_03", "P_d_04" };
        int spawned = 0;
        int refused_at = -1;
        for (int i = 0; i < 4; i++) {
            if (ame_prefab_preflight(tier[i], tier[i], NULL, 0.0f) != 0) {
                refused_at = i;
                break;
            }
            spawned++;
        }
        UT_ASSERTF(refused_at == -1, "validator accepts all: refused at %d",
                   refused_at);
        for (int i = 0; i < spawned; i++)
            UT_ASSERT(ame_handle_valid(ame_prefab_spawn(tier[i], tier[i],
                                                        NULL, 0.0f)));
        UT_ASSERT(g_calls == 4);

        /* now make the validator refuse marker 2 of a fresh tier: the
         * preflight pass stops there and g_calls stays 0 - no partial
         * level */
        ame_prefab_reset();
        g_calls = 0;
        UT_ASSERT(ame_prefab_register_prefix("Q_", spawn_slime, validate_oom,
                                             NULL) == 0);
        const char *tier2[] = { "Q_a_01", "Q_b_02", "Q_c_03" };
        /* validate_oom refuses everything - the first preflight is the
         * refusal, and the loop must not continue past it */
        int ok = 1;
        for (int i = 0; i < 3; i++) {
            if (ame_prefab_preflight(tier2[i], tier2[i], NULL, 0.0f) != 0) {
                ok = 0;
                break;
            }
        }
        UT_ASSERT(ok == 0);
        UT_ASSERT(g_calls == 0);
        UT_OK();
    }

    return ut_done("test_prefab");
}
