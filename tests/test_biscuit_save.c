#define _POSIX_C_SOURCE 200809L
#include "abilities.h"
#include "gameplay.h"
#include "save_game.h"
#include "sim.h"
#include "triggers.h"
#include <ame/fs.h>
#include <ame/save.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static int failures;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #x);                            \
            failures++;                                                                            \
        }                                                                                          \
    } while (0)
static const char *pref(void) { return "./biscuit_save_test/"; }
static int write_text(const char *path, const char *text) {
    FILE *f = ame_fs_fopen(path, "wb");
    if (!f)
        return 0;
    int ok = fputs(text, f) >= 0;
    if (fclose(f))
        ok = 0;
    return ok;
}
static int read_text(const char *path, char *buf, size_t cap) {
    FILE *f = fopen(path, "rb");
    if (!f)
        return 0;
    size_t n = fread(buf, 1, cap - 1, f);
    int ok = !ferror(f) && feof(f);
    fclose(f);
    buf[n] = 0;
    return ok;
}
static int replace_once(char *out, size_t cap, const char *src, const char *from, const char *to) {
    const char *p = strstr(src, from);
    if (!p || strstr(p + strlen(from), from))
        return 0;
    size_t before = (size_t)(p - src), need = before + strlen(to) + strlen(p + strlen(from));
    if (need >= cap)
        return 0;
    memcpy(out, src, before);
    strcpy(out + before, to);
    strcat(out, p + strlen(from));
    return 1;
}
static int use_obj(const char *path) {
#ifdef _WIN32
    return _putenv_s("BF_LEVEL_OBJ", path);
#else
    return setenv("BF_LEVEL_OBJ", path, 1);
#endif
}
static int fuel_index(const char *id) {
    for (int i = 0; i < BF_MAX_FUEL; i++)
        if (!strcmp(G.fuel_id[i], id))
            return i;
    return -1;
}
static int spawn_index(const char *id) {
    for (int i = 0; i < G.n_spawn; i++)
        if (!strcmp(G.spawn_id[i], id))
            return i;
    return -1;
}
static int old_reader_called(const ame_save_reader *reader, int version, void *user) {
    (void)reader;
    (void)version;
    *(int *)user = 1;
    return 0;
}
static void rejected_unchanged(const char *fixture) {
    char after[8192] = {0};
    CHECK(write_text("revision.toml", fixture));
    bf_reset(1);
    int jump = fuel_index("J_jump_04"), cookie = fuel_index("C_cookie_00");
    CHECK(jump >= 0 && cookie >= 0);
    CHECK(bf_restore_progress("revision.toml") == AME_SAVE_ERROR);
    CHECK(!ability_get_car_jump() && !G.won && G.spawn_i == 0 && G.car.fuel == G.car.max_fuel &&
          G.car.hp == G.car.max_hp && G.human.hp == G.human.max_hp &&
          (jump < 0 || G.fuel_pool.alive[jump]) && (cookie < 0 || G.fuel_pool.alive[cookie]));
    CHECK(read_text("./biscuit_save_test/revision.toml", after, sizeof after));
    CHECK(!strcmp(fixture, after));
}
/* Range policy is app-owned: test each field independently, with otherwise
 * valid nondefault state, so a rejection cannot be caused by another field. */
static void range_tests(const char *saved) {
    struct RangeField { const char *from, *key; float max; } fields[] = {
        {"\"fuel\" = 37.5", "fuel", 0},
        {"\"car_hp\" = 45.0", "car_hp", 0},
        {"\"human_hp\" = 65.0", "human_hp", 0},
    };
    bf_reset(1);
    fields[0].max = G.car.max_fuel;
    fields[1].max = G.car.max_hp;
    fields[2].max = G.human.max_hp;
    char edit[8192], to[128];
    for (size_t i = 0; i < sizeof fields / sizeof fields[0]; ++i) {
        CHECK(fields[i].max > 0 && isfinite(fields[i].max));
        /* Closed bounds and the immediately adjacent positive float are
         * accepted; verify their actual staged values after commit. */
        const float accepted[] = {0.0f, -0.0f, nextafterf(0.0f, INFINITY),
                                  nextafterf(fields[i].max, -INFINITY), fields[i].max};
        for (size_t j = 0; j < sizeof accepted / sizeof accepted[0]; ++j) {
            CHECK(snprintf(to, sizeof to, "\"%s\" = %.17e", fields[i].key,
                           (double)accepted[j]) < (int)sizeof to);
            CHECK(replace_once(edit, sizeof edit, saved, fields[i].from, to));
            CHECK(write_text("range-valid.toml", edit));
            bf_reset(1);
            CHECK(bf_restore_progress("range-valid.toml") == 0);
            float got = i == 0 ? G.car.fuel : i == 1 ? G.car.hp : G.human.hp;
            CHECK(got == accepted[j]);
            if (accepted[j] == 0.0f)
                CHECK(signbit(got) == signbit(accepted[j]));
            CHECK(ability_get_car_jump() && G.spawn_i == spawn_index("S_spawn_10"));
        }
        /* Values one float below zero, one double above max (which might
         * otherwise round back to max), and extreme finite values reject. */
        const double bad[] = {(double)nextafterf(0.0f, -INFINITY),
                              nextafter((double)fields[i].max, INFINITY), 9999.0, 1e300};
        for (size_t j = 0; j < sizeof bad / sizeof bad[0]; ++j) {
            CHECK(snprintf(to, sizeof to, "\"%s\" = %.17e", fields[i].key, bad[j]) <
                  (int)sizeof to);
            CHECK(replace_once(edit, sizeof edit, saved, fields[i].from, to));
            rejected_unchanged(edit);
        }
        const char *invalid[] = {"nan", "+inf", "-inf", "'bad'", "0"};
        for (size_t j = 0; j < sizeof invalid / sizeof invalid[0]; ++j) {
            CHECK(snprintf(to, sizeof to, "\"%s\" = %s", fields[i].key, invalid[j]) <
                  (int)sizeof to);
            CHECK(replace_once(edit, sizeof edit, saved, fields[i].from, to));
            rejected_unchanged(edit);
        }
    }
}
int main(void) {
    ame_fs_ops ops = {.pref_path = pref};
    ame_fs_set_ops(&ops);
    remove("./biscuit_save_test/progress.toml");
    remove("./biscuit_save_test/progress.toml.tmp");
    bf_reset(1);
    bf_skip_dialogue();
    CHECK(bf_restore_progress("progress.toml") == AME_SAVE_NOT_FOUND);
    int jump = fuel_index("J_jump_04"), cookie = fuel_index("C_cookie_00"),
        spawn = spawn_index("S_spawn_10");
    CHECK(jump >= 0 && cookie >= 0 && spawn >= 0);
    if (jump < 0 || cookie < 0 || spawn < 0)
        return 1;
    /* Exercise real pickup/checkpoint triggers, not serialized pool handles. */
    bf_teleport(G.fuel_x[cookie], G.fuel_y[cookie]);
    bf_tick(0.001f, 0.001);
    bf_skip_dialogue();
    bf_teleport(G.fuel_x[jump], G.fuel_y[jump]);
    bf_tick(0.001f, 0.002);
    CHECK(!G.fuel_pool.alive[jump] && !G.fuel_pool.alive[cookie]);
    CHECK(ability_get_car_jump() && G.spawn_i == spawn);
    bf_lock(&G.mu);
    G.car.fuel = 37.5f;
    G.car.hp = 45.0f;
    G.human.hp = 65.0f;
    bf_unlock(&G.mu);
    CHECK(bf_save_progress("progress.toml") == 0);
    /* Rebuild from baked markers rather than OBJ; IDs survive representation. */
    CHECK(use_obj("/does-not-exist/biscuit.obj") == 0);
    bf_reset(1);
    CHECK(ability_get_car_jump() == 0 && G.fuel_pool.alive[jump] && G.fuel_pool.alive[cookie]);
    /* Perturb marker-to-slot order while preserving identity and position. */
    int other = fuel_index("C_cookie_01");
    CHECK(other >= 0 && other != jump);
    char id[AME_MESH_NAME_MAX];
    memcpy(id, G.fuel_id[jump], sizeof id);
    memcpy(G.fuel_id[jump], G.fuel_id[other], sizeof id);
    memcpy(G.fuel_id[other], id, sizeof id);
    float x = G.fuel_x[jump], y = G.fuel_y[jump];
    G.fuel_x[jump] = G.fuel_x[other];
    G.fuel_y[jump] = G.fuel_y[other];
    G.fuel_x[other] = x;
    G.fuel_y[other] = y;
    CHECK(bf_restore_progress("progress.toml") == 0);
    jump = fuel_index("J_jump_04");
    cookie = fuel_index("C_cookie_00");
    spawn = spawn_index("S_spawn_10");
    CHECK(jump >= 0 && cookie >= 0 && spawn >= 0 && !G.fuel_pool.alive[jump] &&
          !G.fuel_pool.alive[cookie]);
    other = fuel_index("C_cookie_01");
    CHECK(other >= 0 && G.fuel_pool.alive[other]);
    CHECK(ability_get_car_jump() == 1 && G.spawn_i == spawn && G.car.x == G.spawn_pt_x[spawn] &&
          G.car.y == G.spawn_pt_y[spawn]);
    CHECK(bf_restore_progress("progress.toml") == AME_SAVE_ERROR); /* not fresh */
    CHECK(G.car.fuel == 37.5f && G.car.hp == 45.0f && G.human.hp == 65.0f && G.car.vx == 0 &&
          G.car.vy == 0);
    /* Save in the baked path, restore from the OBJ path too. */
    CHECK(bf_save_progress("cross.toml") == 0);
    CHECK(use_obj(BF_LEVEL_OBJ) == 0);
    bf_reset(1);
    CHECK(bf_restore_progress("cross.toml") == 0);
    jump = fuel_index("J_jump_04");
    cookie = fuel_index("C_cookie_00");
    CHECK(jump >= 0 && cookie >= 0 && !G.fuel_pool.alive[jump] && !G.fuel_pool.alive[cookie]);
    CHECK(ability_get_car_jump() && G.car.fuel == 37.5f);

    char saved[8192] = {0}, edited[8192] = {0}, edited2[8192] = {0};
    CHECK(read_text("./biscuit_save_test/cross.toml", saved, sizeof saved));
    int called = 0;
    ame_save_desc old = {.version = 1, .read = old_reader_called};
    CHECK(ame_save_read_file("cross.toml", &old, &called, NULL, NULL) == AME_SAVE_NEWER_VERSION);
    CHECK(!called); /* pre-revision readers cannot rewrite the new format */
    range_tests(saved);
    CHECK(strstr(saved, "\"content_revision\" = 1\n") != NULL);
    CHECK(strstr(saved, "\"content_manifest\" = ") != NULL);
    CHECK(replace_once(edited, sizeof edited, saved, "\"content_revision\" = 1\n", ""));
    rejected_unchanged(edited); /* v2 missing revision is invalid */
    CHECK(replace_once(edited, sizeof edited, saved, "\"content_revision\" = 1",
                       "\"content_revision\" = 2"));
    rejected_unchanged(edited); /* newer content; schema still v2 */
    CHECK(replace_once(edited, sizeof edited, saved, "\"content_revision\" = 1",
                       "\"content_revision\" = 0"));
    rejected_unchanged(edited); /* unrecognized older revision */
    CHECK(replace_once(edited, sizeof edited, saved, "\"content_revision\" = 1",
                       "\"content_revision\" = '1'"));
    rejected_unchanged(edited); /* wrong type */
    CHECK(replace_once(edited, sizeof edited, saved,
                       "\"content_manifest\" = ", "\"old_manifest\" = "));
    rejected_unchanged(edited);
    CHECK(replace_once(edited, sizeof edited, saved, "\"checkpoint\" = \"S_spawn_10\"",
                       "\"checkpoint\" = \"S_missing\""));
    rejected_unchanged(edited); /* valid manifest cannot authorize unknown checkpoint */

    CHECK(replace_once(edited, sizeof edited, saved, "\"fuel\" = 37.5", "\"fuel\" = {future=1}"));
    rejected_unchanged(edited);
    CHECK(replace_once(edited, sizeof edited, saved, "[\"pickups\"]\n",
                       "[\"pickups\"]\n\"C_future\" = true\n"));
    rejected_unchanged(edited);
    CHECK(replace_once(edited, sizeof edited, saved, "[\"game\"]\n",
                       "[\"game\"]\n\"future\" = 123\n"));
    rejected_unchanged(edited);
    CHECK(replace_once(edited, sizeof edited, saved, "[save]\n", "[save]\nfuture = true\n"));
    rejected_unchanged(edited);
    CHECK(snprintf(edited, sizeof edited, "%s\n[future]\nvalue = 1\n", saved) < (int)sizeof edited);
    rejected_unchanged(edited);
    CHECK(replace_once(edited, sizeof edited, saved, "[\"pickups\"]\n",
                       "[\"pickups\"]\n\"C_cookie_00\\u0000suffix\" = true\n"));
    rejected_unchanged(edited);
    CHECK(replace_once(edited, sizeof edited, saved, "\"C_cookie_00\" = true",
                       "\"C_cookie_00\" = {future=1}"));
    rejected_unchanged(edited);
    CHECK(replace_once(edited, sizeof edited, saved, "\"C_cookie_00\" = true\n", ""));
    rejected_unchanged(edited);
    CHECK(snprintf(edited, sizeof edited, "\"future\\u0000root\" = 1\n%s", saved) <
          (int)sizeof edited);
    rejected_unchanged(edited);
    /* New or removed marker identities do not become compatible merely
     * because somebody forgot to bump the revision. */
    bf_reset(1);
    triggers_add_fuel(1000, 1000, 1, "C_new_pickup");
    CHECK(fuel_index("C_new_pickup") >= 0);
    CHECK(bf_restore_progress("cross.toml") == AME_SAVE_ERROR);
    CHECK(!ability_get_car_jump() && G.spawn_i == 0);
    bf_reset(1);
    int removed = fuel_index("C_cookie_00");
    CHECK(removed >= 0);
    if (removed >= 0) {
        G.fuel_present[removed] = 0;
        G.fuel_pool.alive[removed] = 0;
        CHECK(bf_restore_progress("cross.toml") == AME_SAVE_ERROR);
        CHECK(!ability_get_car_jump() && G.spawn_i == 0);
    }
    bf_reset(1);
    triggers_add_spawn(1000, 1000, "S_new_spawn");
    CHECK(spawn_index("S_new_spawn") >= 0);
    CHECK(bf_restore_progress("cross.toml") == AME_SAVE_ERROR);
    CHECK(!ability_get_car_jump() && G.spawn_i == 0);
    bf_reset(1);
    int cp_changed = spawn_index("S_spawn_10");
    CHECK(cp_changed > 0);
    if (cp_changed > 0) {
        strcpy(G.spawn_id[cp_changed], "S_renamed");
        CHECK(bf_restore_progress("cross.toml") == AME_SAVE_ERROR);
        CHECK(!ability_get_car_jump() && G.spawn_i == 0);
    }
    bf_reset(1);
    int cp_removed = spawn_index("S_spawn_10");
    CHECK(cp_removed > 0);
    if (cp_removed > 0) {
        for (int i = cp_removed; i + 1 < G.n_spawn; ++i) {
            memcpy(G.spawn_id[i], G.spawn_id[i + 1], AME_MESH_NAME_MAX);
            G.spawn_pt_x[i] = G.spawn_pt_x[i + 1];
            G.spawn_pt_y[i] = G.spawn_pt_y[i + 1];
        }
        --G.n_spawn;
        CHECK(bf_restore_progress("cross.toml") == AME_SAVE_ERROR);
        CHECK(!ability_get_car_jump() && G.spawn_i == 0);
    }
    /* Content identity changes are not schema-version changes. The saved
     * file must be rejected before any durable state is committed. */
    bf_reset(1);
    jump = fuel_index("J_jump_04");
    CHECK(jump >= 0);
    if (jump >= 0) {
        strcpy(G.fuel_id[jump], "J_renamed");
        CHECK(bf_restore_progress("cross.toml") == AME_SAVE_ERROR);
        CHECK(!ability_get_car_jump() && G.spawn_i == 0 && G.fuel_pool.alive[jump] &&
              G.car.fuel == G.car.max_fuel);
    }
    bf_reset(1);
    CHECK(write_text("legacy.toml", "[save]\nversion=1\n[game]\nlevel='biscuit_fuel_demo'\n"
                                    "checkpoint='S_spawn_10'\n[pickups]\n"));
    CHECK(bf_restore_progress("legacy.toml") == AME_SAVE_ERROR);
    CHECK(!ability_get_car_jump() && G.spawn_i == 0);
    /* Whole-file failure and newer versions leave the freshly rebuilt state intact. */
    bf_reset(1);
    CHECK(write_text("bad.toml", "[save]\nversion=9\n"));
    CHECK(bf_restore_progress("bad.toml") == AME_SAVE_NEWER_VERSION &&
          ability_get_car_jump() == 0 && G.fuel_pool.alive[jump]);
    CHECK(write_text(
        "bad.toml",
        "[save]\nversion=1\n[game]\nlevel='wrong'\ncheckpoint='S_spawn_10'\n[pickups]\n"));
    CHECK(bf_restore_progress("bad.toml") == AME_SAVE_ERROR && ability_get_car_jump() == 0 &&
          G.fuel_pool.alive[jump]);
    CHECK(write_text(
        "bad.toml",
        "[save]\nversion=1\n[game]\nlevel='biscuit_fuel_demo'\ncheckpoint='unknown'\n[pickups]\n"));
    CHECK(bf_restore_progress("bad.toml") == AME_SAVE_ERROR && G.spawn_i == 0);
    CHECK(replace_once(edited, sizeof edited, saved, "\"fuel\" = 37.5", "\"fuel\" = 9999.0"));
    CHECK(replace_once(edited2, sizeof edited2, edited, "\"car_hp\" = 45.0", "\"car_hp\" = 'bad'"));
    CHECK(write_text("bad.toml", edited2));
    CHECK(bf_restore_progress("bad.toml") == AME_SAVE_ERROR);
    CHECK(G.spawn_i == 0 && G.car.fuel == G.car.max_fuel && G.car.hp == G.car.max_hp);
    bf_reset(1);
    CHECK(jump >= 0 && cookie >= 0);
    memcpy(G.fuel_id[jump], G.fuel_id[cookie], AME_MESH_NAME_MAX);
    CHECK(bf_save_progress("progress.toml") == AME_SAVE_ERROR); /* duplicate IDs */
    /* Largest supported identity list and maximum-length IDs round-trip.
     * Length-prefixing also handles punctuation used by runtime OBJ IDs. */
    bf_reset(1);
    for (int i = 0; i < BF_MAX_FUEL; ++i)
        if (!G.fuel_present[i])
            triggers_add_fuel(2000 + (float)i, 1000, 1, "temporary");
    while (G.n_spawn < BF_MAX_SPAWN)
        triggers_add_spawn(2000 + (float)G.n_spawn, 1000, "temporary");
    for (int i = 0; i < BF_MAX_FUEL; ++i) {
        CHECK(G.fuel_present[i]);
        memset(G.fuel_id[i], 'x', AME_MESH_NAME_MAX - 1);
        G.fuel_id[i][0] = 'P';
        G.fuel_id[i][1] = (char)('A' + i);
        G.fuel_id[i][2] = ':';
        G.fuel_id[i][3] = '"';
        G.fuel_id[i][AME_MESH_NAME_MAX - 1] = 0;
    }
    for (int i = 0; i < BF_MAX_SPAWN; ++i) {
        memset(G.spawn_id[i], 'y', AME_MESH_NAME_MAX - 1);
        G.spawn_id[i][0] = 'S';
        G.spawn_id[i][1] = (char)('A' + i);
        G.spawn_id[i][2] = ':';
        G.spawn_id[i][3] = '"';
        G.spawn_id[i][AME_MESH_NAME_MAX - 1] = 0;
    }
    CHECK(bf_save_progress("capacity.toml") == 0);
    CHECK(bf_restore_progress("capacity.toml") == 0);
    remove("./biscuit_save_test/capacity.toml");
    bf_reset(1);
    char too_long[AME_MESH_NAME_MAX + 8];
    memset(too_long, 'X', sizeof too_long - 1);
    too_long[sizeof too_long - 1] = 0;
    triggers_add_fuel(1000, 1000, 1, too_long);
    int invalid_id = -1;
    for (int i = 0; i < BF_MAX_FUEL; ++i)
        if (G.fuel_present[i] && !G.fuel_id[i][0])
            invalid_id = i;
    CHECK(invalid_id >= 0);
    if (invalid_id >= 0) {
        bf_fuel_slots_free(&G.fuel_pool, G.fuel_h[invalid_id]);
        bf_fuel_slots_apply_frees(&G.fuel_pool);
    }
    CHECK(bf_save_progress("progress.toml") == AME_SAVE_ERROR); /* even after pickup */
    remove("./biscuit_save_test/progress.toml");
    remove("./biscuit_save_test/cross.toml");
    remove("./biscuit_save_test/bad.toml");
    remove("./biscuit_save_test/legacy.toml");
    remove("./biscuit_save_test/revision.toml");
    ame_fs_set_ops(NULL);
    printf("biscuit save: %s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
