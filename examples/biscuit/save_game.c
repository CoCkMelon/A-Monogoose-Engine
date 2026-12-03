/* Biscuit's durable schema: no pool handles or transient physics state. */
#include "save_game.h"
#include "abilities.h"
#include "sim.h"
#include <ame/error.h>
#include <ame/save.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#define BF_SAVE_LEVEL "biscuit_fuel_demo"
typedef struct SavedPickup {
    char id[AME_MESH_NAME_MAX];
    bool collected;
} SavedPickup;
typedef struct SavedGame {
    SavedPickup pickup[BF_MAX_FUEL];
    int n_pickup;
    char spawn[BF_MAX_SPAWN][AME_MESH_NAME_MAX];
    int n_spawn, checkpoint;
    bool jump, won;
    float fuel, hp, human_hp, max_fuel, max_hp, human_max_hp;
} SavedGame;
static int invalid(const char *why) {
    ame_set_errorf(AME_ERR_INVALID_ARGUMENT, "Biscuit save: %s", why);
    return AME_SAVE_ERROR;
}
/* Called only when simulation cannot advance during the whole operation.
 * Take a bounded snapshot under the lock; never do file IO under the lock. */
static bool capture(SavedGame *out, bool fresh) {
    if (!G.inited)
        return false;
    memset(out, 0, sizeof *out);
    bf_lock(&G.mu);
    bool ok = G.n_spawn > 0 && G.n_spawn <= BF_MAX_SPAWN && G.spawn_i >= 0 && G.spawn_i < G.n_spawn;
    out->n_spawn = G.n_spawn;
    out->checkpoint = G.spawn_i;
    if (ok)
        for (int i = 0; i < G.n_spawn; i++) {
            if (!G.spawn_id[i][0])
                ok = false;
            for (int j = 0; j < i; j++)
                if (!strcmp(G.spawn_id[i], G.spawn_id[j]))
                    ok = false;
            memcpy(out->spawn[i], G.spawn_id[i], sizeof out->spawn[i]);
        }
    for (int i = 0; i < BF_MAX_FUEL; i++)
        if (G.fuel_present[i]) {
            if (!G.fuel_id[i][0])
                ok = false;
            if (fresh && !G.fuel_pool.alive[i])
                ok = false;
            SavedPickup *p = &out->pickup[out->n_pickup++];
            memcpy(p->id, G.fuel_id[i], sizeof p->id);
            p->collected = !G.fuel_pool.alive[i];
            for (int j = 0; j < out->n_pickup - 1; j++)
                if (!strcmp(p->id, out->pickup[j].id))
                    ok = false;
        } else if (G.fuel_pool.alive[i])
            ok = false;
    out->jump = ability_get_car_jump() != 0;
    out->won = G.won != 0;
    out->fuel = G.car.fuel;
    out->hp = G.car.hp;
    out->human_hp = G.human.hp;
    out->max_fuel = G.car.max_fuel;
    out->max_hp = G.car.max_hp;
    out->human_max_hp = G.human.max_hp;
    if (fresh && (out->jump || out->won || out->checkpoint != 0))
        ok = false;
    if (!isfinite(out->fuel) || !isfinite(out->hp) || !isfinite(out->human_hp) ||
        !isfinite(out->max_fuel) || !isfinite(out->max_hp) || !isfinite(out->human_max_hp) ||
        out->fuel < 0 || out->fuel > out->max_fuel || out->hp < 0 || out->hp > out->max_hp ||
        out->human_hp < 0 || out->human_hp > out->human_max_hp)
        ok = false;
    bf_unlock(&G.mu);
    return ok;
}
static int emit(ame_save_writer *w, void *user) {
    const SavedGame *s = user;
    if (!ame_save_begin_section(w, "game") || !ame_save_put_str(w, "level", BF_SAVE_LEVEL) ||
        !ame_save_put_str(w, "checkpoint", s->spawn[s->checkpoint]) ||
        !ame_save_put_b(w, "car_jump", s->jump) || !ame_save_put_b(w, "won", s->won) ||
        !ame_save_put_f(w, "fuel", s->fuel) || !ame_save_put_f(w, "car_hp", s->hp) ||
        !ame_save_put_f(w, "human_hp", s->human_hp) || !ame_save_begin_section(w, "pickups"))
        return -1;
    for (int i = 0; i < s->n_pickup; i++)
        if (!ame_save_put_b(w, s->pickup[i].id, s->pickup[i].collected))
            return -1;
    return 0;
}
static void diag(const char *section, const char *key, const char *reason, void *user) {
    (void)user;
    ame_log(AME_LOG_WARN, "Biscuit save: %s%s%s: %s", section, key ? "/" : "", key ? key : "",
            reason);
}
static float bounded(const ame_save_section *s, const char *key, float fallback, float max) {
    double v = ame_save_sec_get_f(s, key, fallback);
    if (!isfinite(v) || v < 0 || v > max) {
        ame_log(AME_LOG_WARN, "Biscuit save: %s outside range; default used", key);
        return fallback;
    }
    return (float)v;
}
static int read_game(const ame_save_reader *r, int version, void *user) {
    SavedGame *s = user;
    ame_save_section game, pickups;
    if (version != 1 || !ame_save_get_section(r, "game", &game) ||
        !ame_save_get_section(r, "pickups", &pickups))
        return -1;
    const char *level = ame_save_sec_get_str(&game, "level", "");
    if (strcmp(level, BF_SAVE_LEVEL))
        return -1;
    const char *checkpoint = ame_save_sec_get_str(&game, "checkpoint", s->spawn[0]);
    int index = -1;
    for (int i = 0; i < s->n_spawn; i++)
        if (!strcmp(checkpoint, s->spawn[i])) {
            index = i;
            break;
        }
    if (index < 0)
        return -1;
    s->checkpoint = index;
    s->jump = ame_save_sec_get_b(&game, "car_jump", false);
    s->won = ame_save_sec_get_b(&game, "won", false);
    s->fuel = bounded(&game, "fuel", s->max_fuel, s->max_fuel);
    s->hp = bounded(&game, "car_hp", s->max_hp, s->max_hp);
    s->human_hp = bounded(&game, "human_hp", s->human_max_hp, s->human_max_hp);
    for (int i = 0; i < s->n_pickup; i++)
        s->pickup[i].collected = ame_save_sec_get_b(&pickups, s->pickup[i].id, false);
    return 0;
}
int bf_save_progress(const char *path) {
    SavedGame s;
    if (!capture(&s, false))
        return invalid("missing/duplicate IDs or invalid game state");
    ame_save_desc d = {.version = 1, .write = emit};
    return ame_save_write_file(path, &d, &s);
}
int bf_restore_progress(const char *path) {
    SavedGame s;
    if (!capture(&s, true))
        return invalid("restore needs a freshly reset course with stable IDs");
    ame_save_desc d = {.version = 1, .read = read_game};
    int status = ame_save_read_file(path, &d, &s, diag, NULL);
    if (status)
        return status;
    /* The caller serializes reset/ticks/restore: identity was captured before
     * parsing, and the course remains unchanged through this commit. */
    bf_lock(&G.mu);
    G.spawn_i = s.checkpoint;
    G.spawn_x = G.spawn_pt_x[s.checkpoint];
    G.spawn_y = G.spawn_pt_y[s.checkpoint];
    ability_set_car_jump(s.jump);
    G.won = s.won;
    G.car.fuel = s.fuel;
    G.car.hp = s.hp;
    G.human.hp = s.human_hp;
    for (int i = 0; i < BF_MAX_FUEL; i++)
        if (G.fuel_id[i][0]) {
            for (int j = 0; j < s.n_pickup; j++)
                if (s.pickup[j].collected && !strcmp(G.fuel_id[i], s.pickup[j].id))
                    bf_fuel_slots_free(&G.fuel_pool, G.fuel_h[i]);
        }
    bf_fuel_slots_apply_frees(&G.fuel_pool);
    sim_teleport_unlocked(G.spawn_x, G.spawn_y);
    G.cam_x = G.car.x;
    G.cam_y = G.car.y + 0.6f;
    bf_unlock(&G.mu);
    return 0;
}
