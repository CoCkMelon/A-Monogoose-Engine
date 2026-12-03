/* Biscuit's durable schema: no pool handles or transient physics state. */
#include "save_game.h"
#include "abilities.h"
#include "sim.h"
#include <ame/error.h>
#include <ame/save.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define BF_SAVE_LEVEL "biscuit_fuel_demo"
/* Manually advanced when authoring changes alter save meaning. This is not
 * the TOML serialization version. No legacy migration is provided yet. */
#define BF_CONTENT_REVISION 1
/* v2 prevents pre-revision v1 readers from rewriting a v2 file. */
#define BF_SAVE_SCHEMA_VERSION 2
#define BF_MANIFEST_CAP ((BF_MAX_FUEL + BF_MAX_SPAWN) * (AME_MESH_NAME_MAX + 8) + 16)
typedef struct SavedPickup {
    char id[AME_MESH_NAME_MAX];
    bool collected;
} SavedPickup;
typedef struct SavedGame {
    SavedPickup pickup[BF_MAX_FUEL];
    int n_pickup;
    char spawn[BF_MAX_SPAWN][AME_MESH_NAME_MAX];
    char manifest[BF_MANIFEST_CAP];
    int n_spawn, checkpoint;
    bool jump, won;
    float fuel, hp, human_hp, max_fuel, max_hp, human_max_hp;
} SavedGame;
static int invalid(const char *why) {
    ame_set_errorf(AME_ERR_INVALID_ARGUMENT, "Biscuit save: %s", why);
    return AME_SAVE_ERROR;
}
static int compare_id(const void *a, const void *b) {
    const char *const *x = a, *const *y = b;
    return strcmp(*x, *y);
}
/* Canonical, order-independent exact list: kinds and decimal byte lengths
 * disambiguate even IDs containing separators. This detects identity set
 * drift, not semantic reuse, geometry changes, or file tampering. */
static bool make_manifest(SavedGame *s) {
    const char *ids[BF_MAX_FUEL > BF_MAX_SPAWN ? BF_MAX_FUEL : BF_MAX_SPAWN];
    size_t used = 0;
    s->manifest[0] = 0;
    for (int kind = 0; kind < 2; ++kind) {
        int count = kind ? s->n_pickup : s->n_spawn;
        for (int i = 0; i < count; ++i)
            ids[i] = kind ? s->pickup[i].id : s->spawn[i];
        qsort(ids, (size_t)count, sizeof ids[0], compare_id);
        for (int i = 0; i < count; ++i) {
            /* Marker IDs are bounded below AME_MESH_NAME_MAX (64), so
             * unsigned is sufficient and portable to MinGW's printf. */
            int n = snprintf(s->manifest + used, sizeof s->manifest - used, "%c%u:%s",
                             kind ? 'P' : 'S', (unsigned)strlen(ids[i]), ids[i]);
            if (n < 0 || (size_t)n >= sizeof s->manifest - used)
                return false;
            used += (size_t)n;
        }
    }
    return true;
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
    return ok && make_manifest(out);
}
static int emit(ame_save_writer *w, void *user) {
    const SavedGame *s = user;
    if (!ame_save_begin_section(w, "game") || !ame_save_put_str(w, "level", BF_SAVE_LEVEL) ||
        !ame_save_put_i(w, "content_revision", BF_CONTENT_REVISION) ||
        !ame_save_put_str(w, "content_manifest", s->manifest) ||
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
    if (user)
        ++*(int *)user;
    ame_log(AME_LOG_WARN, "Biscuit save: %s%s%s: %s", section, key ? "/" : "", key ? key : "",
            reason);
}
static bool bounded(const ame_save_section *s, const char *key, float max, float *out) {
    /* Reject before narrowing: a double just above max can round down to max
     * as float. The getter diagnoses missing, wrong-type or non-finite data. */
    double v = ame_save_sec_get_f(s, key, NAN);
    if (!isfinite(v) || v < 0 || v > (double)max) {
        ame_log(AME_LOG_WARN, "Biscuit save: %s invalid or outside range; restore rejected", key);
        return false;
    }
    *out = (float)v;
    return true;
}
static bool named(const char *key, const char *const *names, size_t count) {
    if (!key)
        return false;
    for (size_t i = 0; i < count; ++i)
        if (!strcmp(key, names[i]))
            return true;
    return false;
}
static bool only_keys(const ame_save_section *section, const char *const *names, size_t count) {
    int n = ame_save_sec_key_count(section);
    if (n < 0)
        return false;
    for (int i = 0; i < n; ++i)
        if (!named(ame_save_sec_key_at(section, i), names, count))
            return false;
    return true;
}
static bool known_layout(const ame_save_reader *r, const ame_save_section *game,
                         const ame_save_section *pickups, const SavedGame *s) {
    static const char *const roots[] = {"save", "game", "pickups"};
    static const char *const header[] = {"version"};
    static const char *const fields[] = {"level",      "content_revision", "content_manifest",
                                         "checkpoint", "car_jump",         "won",
                                         "fuel",       "car_hp",           "human_hp"};
    int n = ame_save_root_key_count(r);
    if (n < 0)
        return false;
    for (int i = 0; i < n; ++i)
        if (!named(ame_save_root_key_at(r, i), roots, sizeof roots / sizeof roots[0]))
            return false;
    ame_save_section save;
    if (!ame_save_get_section(r, "save", &save) ||
        !only_keys(&save, header, sizeof header / sizeof header[0]) ||
        !only_keys(game, fields, sizeof fields / sizeof fields[0]))
        return false;
    n = ame_save_sec_key_count(pickups);
    if (n < 0)
        return false;
    for (int i = 0; i < n; ++i) {
        const char *key = ame_save_sec_key_at(pickups, i);
        bool found = false;
        if (key)
            for (int j = 0; j < s->n_pickup; ++j)
                if (!strcmp(key, s->pickup[j].id)) {
                    found = true;
                    break;
                }
        if (!found)
            return false;
    }
    return true;
}
static int read_game(const ame_save_reader *r, int version, void *user) {
    SavedGame *s = user;
    ame_save_section game, pickups;
    if (version != BF_SAVE_SCHEMA_VERSION) {
        ame_log(AME_LOG_WARN, "Biscuit save: legacy schema %d has no supported migration", version);
        return -1;
    }
    if (!ame_save_get_section(r, "game", &game) || !ame_save_get_section(r, "pickups", &pickups))
        return -1;
    if (!known_layout(r, &game, &pickups, s)) {
        ame_log(AME_LOG_WARN, "Biscuit save: unknown or unrepresentable field");
        return -1;
    }
    const char *level = ame_save_sec_get_str(&game, "level", "");
    if (strcmp(level, BF_SAVE_LEVEL))
        return -1;
    /* Schema v1 was the pre-revision legacy case and was rejected above.
     * A missing v2 revision is invalid, not an alias for current. No
     * unrecognized revision or mismatching manifest is implicitly migrated. */
    int64_t revision = ame_save_sec_get_i(&game, "content_revision", -1);
    const char *manifest = ame_save_sec_get_str(&game, "content_manifest", "");
    if (revision != BF_CONTENT_REVISION || strcmp(manifest, s->manifest)) {
        ame_log(AME_LOG_WARN, "Biscuit save: incompatible content revision or marker manifest");
        return -1;
    }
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
    if (!bounded(&game, "fuel", s->max_fuel, &s->fuel) ||
        !bounded(&game, "car_hp", s->max_hp, &s->hp) ||
        !bounded(&game, "human_hp", s->human_max_hp, &s->human_hp))
        return -1;
    for (int i = 0; i < s->n_pickup; i++)
        s->pickup[i].collected = ame_save_sec_get_b(&pickups, s->pickup[i].id, false);
    return 0;
}
int bf_save_progress(const char *path) {
    SavedGame s;
    if (!capture(&s, false))
        return invalid("missing/duplicate IDs or invalid game state");
    ame_save_desc d = {.version = BF_SAVE_SCHEMA_VERSION, .write = emit};
    return ame_save_write_file(path, &d, &s);
}
int bf_restore_progress(const char *path) {
    SavedGame s;
    if (!capture(&s, true))
        return invalid("restore needs a freshly reset course with stable IDs");
    ame_save_desc d = {.version = BF_SAVE_SCHEMA_VERSION, .read = read_game};
    int diagnostics = 0;
    int status = ame_save_read_file(path, &d, &s, diag, &diagnostics);
    if (status)
        return status;
    /* Even a known key may hide a nested table or have an invalid type; do
     * not silently default and overwrite it. No commit on diagnostics. */
    if (diagnostics)
        return invalid("missing or invalid field; original file protected");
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
