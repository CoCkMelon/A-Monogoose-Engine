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
    CHECK(write_text("bad.toml", "[save]\nversion=1\n[game]\nlevel='biscuit_fuel_demo'\ncheckpoint="
                                 "'S_spawn_10'\nfuel=9999.0\ncar_hp='bad'\n[pickups]\n"));
    CHECK(bf_restore_progress("bad.toml") == 0);
    CHECK(G.car.fuel == G.car.max_fuel && G.car.hp == G.car.max_hp);
    bf_reset(1);
    CHECK(jump >= 0 && cookie >= 0);
    memcpy(G.fuel_id[jump], G.fuel_id[cookie], AME_MESH_NAME_MAX);
    CHECK(bf_save_progress("progress.toml") == AME_SAVE_ERROR); /* duplicate IDs */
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
    ame_fs_set_ops(NULL);
    printf("biscuit save: %s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
