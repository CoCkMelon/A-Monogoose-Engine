/* Browser-only game-save sync and reload probe; see README.txt. */
#include "ame/fs.h"
#include "ame/save.h"
#include <emscripten.h>
#include <string.h>
#include <stdio.h>
static int stale_unchanged(void) {
    FILE *f = fopen("/prefs/game.toml.tmp", "rb");
    if (!f) return 0;
    char b[16] = {0};
    size_t n = fread(b, 1, sizeof b - 1, f);
    int ok = !ferror(f) && n == 5 && !strcmp(b, "stale");
    fclose(f);
    return ok;
}
static int make_stale(void) {
    FILE *f = ame_fs_fopen("game.toml.tmp", "wb");
    if (!f) return 0;
    int ok = fputs("stale", f) >= 0;
    if (fclose(f) != 0) ok = 0;
    return ok;
}
static const char *pref(void) { return "/prefs/"; }
EM_JS(void, title, (const char *s), { document.title = UTF8ToString(s); });
EM_JS(void, reload_verify, (void), { location.search = '?verify=1'; });
EM_JS(int, is_verify, (void), { return location.search.includes('verify=1'); });
EM_JS(int, preload_failed, (void), { return !!Module.ameFsPreloadError; });
static int emit(ame_save_writer *w, void *u) {
    (void)u;
    float pos[] = {1.25f, -2.0f, 3.0f};
    return ame_save_begin_section(w, "player") && ame_save_put_i(w, "score", 42) &&
                   ame_save_put_b(w, "unlock", true) &&
                   ame_save_put_str(w, "level", "web \"save\" ☃") &&
                   ame_save_put_vec(w, "position", pos, 3)
               ? 0
               : -1;
}
static int restore(const ame_save_reader *r, int version, void *u) {
    (void)u;
    ame_save_section s;
    float pos[3];
    return version == 2 && ame_save_get_section(r, "player", &s) &&
                   ame_save_sec_get_i(&s, "score", 0) == 42 &&
                   ame_save_sec_get_b(&s, "unlock", false) &&
                   !strcmp(ame_save_sec_get_str(&s, "level", ""), "web \"save\" ☃") &&
                   ame_save_sec_get_vec(&s, "position", pos, 3) == 3 && pos[0] == 1.25f &&
                   pos[1] == -2 && pos[2] == 3
               ? 0
               : -1;
}
static void synced(int ok, void *u) {
    (void)u;
    if (ok)
        reload_verify();
    else
        title("FAIL save sync");
}
int main(void) {
    if (preload_failed())
        return 1;
    ame_fs_ops ops = {.pref_path = pref, .asset_to_file = NULL};
    ame_fs_set_ops(&ops);
    ame_save_desc desc = {.version = 2, .write = emit, .read = restore};
    if (is_verify()) {
        int ok = stale_unchanged() && ame_save_read_file("game.toml", &desc, NULL, NULL, NULL) == 0;
        title(ok ? "PASS save IDBFS reload" : "FAIL save restore");
        return ok ? 0 : 1;
    }
    if (!make_stale() || ame_save_write_file("game.toml", &desc, NULL) != 0) {
        title("FAIL save write");
        return 1;
    }
    ame_fs_sync(synced, NULL);
    return 0;
}
