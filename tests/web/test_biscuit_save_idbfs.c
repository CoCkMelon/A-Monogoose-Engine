/* Browser probe of Biscuit's real sim + save adapter, with audio/render stubbed.
 * The full Biscuit web application and startup orchestration are not wired. */
#include "abilities.h"
#include "gameplay.h"
#include "save_game.h"
#include "sim.h"
#include <ame/fs.h>
#include <ame/save.h>
#include <emscripten.h>
#include <stdio.h>
#include <string.h>
void bf_cue_push(int kind) { (void)kind; }
void bf_cues_clear(void) {}
static const char *pref(void) { return "/prefs/"; }
EM_JS(void, title, (const char *s), { document.title = UTF8ToString(s); });
EM_JS(void, reload_verify, (void), { location.search = '?verify=1'; });
EM_JS(int, is_verify, (void), { return location.search.includes('verify=1'); });
EM_JS(int, preload_failed, (void), { return !!Module.ameFsPreloadError; });
static int fuel_index(const char *id) {
    for (int i = 0; i < BF_MAX_FUEL; ++i)
        if (!strcmp(G.fuel_id[i], id))
            return i;
    return -1;
}
static int spawn_index(const char *id) {
    for (int i = 0; i < G.n_spawn; ++i)
        if (!strcmp(G.spawn_id[i], id))
            return i;
    return -1;
}
/* Replace just the fuel scalar in a known-good persisted fixture. Invalid
 * range data stays in the virtual file and must not commit staged state. */
static int reject_fuel(const char *good, const char *value) {
    const char *old = "\"fuel\" = 37.5";
    const char *p = strstr(good, old);
    char bad[8192], readback[8192];
    if (!p || strstr(p + strlen(old), old))
        return 0;
    int n = snprintf(bad, sizeof bad, "%.*s\"fuel\" = %s%s", (int)(p - good), good,
                     value, p + strlen(old));
    if (n < 0 || (size_t)n >= sizeof bad)
        return 0;
    FILE *f = ame_fs_fopen("biscuit.toml", "wb");
    if (!f)
        return 0;
    int ok = fputs(bad, f) >= 0;
    if (fclose(f) != 0)
        ok = 0;
    bf_reset(1);
    int j = fuel_index("J_jump_04");
    if (bf_restore_progress("biscuit.toml") != AME_SAVE_ERROR || ability_get_car_jump() ||
        G.spawn_i != 0 || j < 0 || !G.fuel_pool.alive[j] || G.car.fuel != G.car.max_fuel)
        ok = 0;
    f = ame_fs_fopen("biscuit.toml", "rb");
    if (!f)
        return 0;
    size_t size = fread(readback, 1, sizeof readback - 1, f);
    readback[size] = 0;
    if (ferror(f) || !feof(f) || strcmp(readback, bad))
        ok = 0;
    if (fclose(f) != 0)
        ok = 0;
    return ok;
}
static void synced(int ok, void *user) {
    (void)user;
    if (ok)
        reload_verify();
    else
        title("FAIL Biscuit sync");
}
int main(void) {
    if (preload_failed())
        return 1;
    ame_fs_ops ops = {.pref_path = pref};
    ame_fs_set_ops(&ops);
    bf_reset(1);
    bf_skip_dialogue();
    int j = fuel_index("J_jump_04"), c = fuel_index("C_cookie_00"), cp = spawn_index("S_spawn_10");
    if (j < 0 || c < 0 || cp < 0) {
        title("FAIL Biscuit markers");
        return 1;
    }
    if (is_verify()) {
        int ok = bf_restore_progress("biscuit.toml") == 0 && ability_get_car_jump() &&
                 !G.fuel_pool.alive[j] && !G.fuel_pool.alive[c] && G.spawn_i == cp &&
                 G.car.x == G.spawn_pt_x[cp] && G.car.fuel == 37.5f && G.car.hp == 45.0f;
        if (ok) {
            FILE *f = ame_fs_fopen("biscuit.toml", "rb");
            char good[8192];
            if (!f)
                ok = 0;
            else {
                size_t n = fread(good, 1, sizeof good - 1, f);
                good[n] = 0;
                if (ferror(f) || !feof(f))
                    ok = 0;
                if (fclose(f) != 0)
                    ok = 0;
            }
            if (ok && (!reject_fuel(good, "100.00000000000001") ||
                       !reject_fuel(good, "-1.4012984643248171e-45") ||
                       !reject_fuel(good, "nan")))
                ok = 0;
            if (ok) {
                f = ame_fs_fopen("biscuit.toml", "wb");
                if (!f)
                    ok = 0;
                else {
                    if (fputs(good, f) < 0)
                        ok = 0;
                    if (fclose(f) != 0)
                        ok = 0;
                }
            }
        }
        if (ok) {
            /* The browser harness supplies sync; this check is adapter-level,
             * not the full app's F6 guard. An unknown field must not commit. */
            FILE *f = ame_fs_fopen("biscuit.toml", "ab");
            if (!f)
                ok = 0;
            else {
                if (fputs("\"C_future\" = true\n", f) < 0)
                    ok = 0;
                if (fclose(f) != 0)
                    ok = 0;
            }
            bf_reset(1);
            int j2 = fuel_index("J_jump_04");
            if (bf_restore_progress("biscuit.toml") != AME_SAVE_ERROR || ability_get_car_jump() ||
                G.spawn_i != 0 || j2 < 0 || !G.fuel_pool.alive[j2])
                ok = 0;
            f = ame_fs_fopen("biscuit.toml", "rb");
            char data[8192] = {0};
            if (!f)
                ok = 0;
            else {
                size_t n = fread(data, 1, sizeof data - 1, f);
                data[n] = 0;
                if (ferror(f))
                    ok = 0;
                fclose(f);
            }
            if (!strstr(data, "\"C_future\" = true"))
                ok = 0;
        }
        title(ok ? "PASS Biscuit IDBFS reload" : "FAIL Biscuit restored state, invalid range or unknown field");
        return ok ? 0 : 1;
    }
    bf_teleport(G.fuel_x[c], G.fuel_y[c]);
    bf_tick(0.001f, 0.001);
    bf_skip_dialogue();
    bf_teleport(G.fuel_x[j], G.fuel_y[j]);
    bf_tick(0.001f, 0.002);
    if (G.fuel_pool.alive[j] || G.fuel_pool.alive[c] || !ability_get_car_jump() ||
        G.spawn_i != cp) {
        title("FAIL Biscuit gameplay");
        return 1;
    }
    G.car.fuel = 37.5f;
    G.car.hp = 45.0f;
    if (bf_save_progress("biscuit.toml") != 0) {
        title("FAIL Biscuit save");
        return 1;
    }
    ame_fs_sync(synced, NULL);
    return 0;
}
