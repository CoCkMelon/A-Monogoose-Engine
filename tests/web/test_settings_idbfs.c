/* Browser-only persistence round trip; build instructions in README.txt. */
#include "ame/fs.h"
#include "ame/settings.h"
#include <emscripten.h>
#include <stdio.h>
#include <string.h>
static int stale_unchanged(void) {
    FILE *f = fopen("/prefs/settings.toml.tmp", "rb");
    if (!f) return 0;
    char b[16] = {0};
    size_t n = fread(b, 1, sizeof b - 1, f);
    int ok = !ferror(f) && n == 5 && !strcmp(b, "stale");
    fclose(f);
    return ok;
}
static int make_stale(void) {
    FILE *f = ame_fs_fopen("settings.toml.tmp", "wb");
    if (!f) return 0;
    int ok = fputs("stale", f) >= 0;
    if (fclose(f) != 0) ok = 0;
    return ok;
}
static const char *pref(void) {
    return "/prefs/";
}
EM_JS(void, title, (const char *s), { document.title = UTF8ToString(s); });
EM_JS(void, reload_verify, (void), { location.search = '?verify=1'; });
EM_JS(int, is_verify, (void), { return location.search.includes('verify=1'); });
EM_JS(int, preload_failed, (void), { return !!Module.ameFsPreloadError; });
EM_JS(void, inject_failure, (void), {
    Module.savedSync = FS.syncfs;
    FS.syncfs = function(populate, cb) { cb(new Error('injected failure')); };
});
EM_JS(void, restore_sync, (void), { FS.syncfs = Module.savedSync; });
static const char defs[] =
    "[[category]]\nname='game'\n"
    "[[category.setting]]\nid='score'\nlabel='Score'\ntype='int'\ndefault=1\nsupport='supported'\n"
    "[[category.setting]]\nid='name'\nlabel='Name'\ntype='string'\ndefault='base'\nsupport='"
    "supported'\nlive=true\n";
static int calls, failed_sync;
static int applied(const char *id, const ame_setting_value *v, void *p) {
    (void)p;
    if (!strcmp(id, "score") && v->type == AME_SETTING_INT && v->as.i == 42)
        ++calls;
    return 0;
}
static void injected_result(int ok, void *p) {
    (void)p;
    failed_sync = ok ? -1 : 1;
}
static void sync_result(int ok, void *p) {
    (void)p;
    if (!ok || failed_sync != 1) {
        title("FAIL sync callback");
        return;
    }
    reload_verify();
}
int main(void) {
    if (preload_failed())
        return 1;
    ame_fs_ops ops = {.pref_path = pref, .asset_to_file = NULL};
    ame_fs_set_ops(&ops);
    ame_settings *s = ame_settings_create(defs, strlen(defs));
    if (!s || !ame_settings_bind(s, "score", applied, NULL) ||
        !ame_settings_bind(s, "name", NULL, NULL)) {
        title("FAIL init");
        ame_settings_destroy(s);
        return 1;
    }
    if (is_verify()) {
        ame_setting_value v;
        int ok = stale_unchanged() && ame_settings_load_file(s, "settings.toml", 0, NULL, NULL) == 0 &&
                 ame_settings_applied(s, "score", &v) && v.as.i == 1 &&
                 ame_settings_pending(s, "score", &v) && v.as.i == 42 &&
                 ame_settings_pending(s, "name", &v) && !strcmp(v.as.s, "web \"save\" ☃") &&
                 ame_settings_apply(s) == 0 && calls == 1 && ame_settings_applied(s, "score", &v) &&
                 v.as.i == 42 && ame_settings_reset(s, "game") &&
                 ame_settings_pending(s, "score", &v) && v.as.i == 1 &&
                 ame_settings_effective(s, "score", &v) && v.as.i == 42 &&
                 ame_settings_effective(s, "name", &v) && !strcmp(v.as.s, "base") &&
                 ame_settings_revert(s) && ame_settings_pending(s, "score", &v) && v.as.i == 42 &&
                 ame_settings_effective(s, "name", &v) && !strcmp(v.as.s, "web \"save\" ☃");
        const char invalid[] = "[settings]\nscore=9\nunknown=true\n";
        const char preset[] = "[settings]\nscore=7\nname='preset'\n";
        ok = ok && ame_settings_stage_toml(s, invalid, sizeof invalid - 1, true, NULL, NULL) == 1 &&
             ame_settings_pending(s, "score", &v) && v.as.i == 42 &&
             ame_settings_stage_toml(s, preset, sizeof preset - 1, true, NULL, NULL) == 0 &&
             ame_settings_pending(s, "score", &v) && v.as.i == 7 &&
             ame_settings_effective(s, "score", &v) && v.as.i == 42 &&
             ame_settings_effective(s, "name", &v) && !strcmp(v.as.s, "preset") &&
             ame_settings_revert(s) && ame_settings_pending(s, "score", &v) && v.as.i == 42;
        ame_settings_destroy(s);
        title(ok ? "PASS settings IDBFS reload" : "FAIL restored settings");
        return ok ? 0 : 1;
    }
    if (!make_stale()) { title("FAIL stale setup"); ame_settings_destroy(s); return 1; }
    ame_setting_value v = {.type = AME_SETTING_INT, .as.i = 42};
    int ok = ame_settings_set(s, "score", &v);
    v = (ame_setting_value){.type = AME_SETTING_STRING, .as.s = "web \"save\" ☃"};
    ok = ok && ame_settings_set(s, "name", &v) && ame_settings_apply(s) == 0 && calls == 1 &&
         ame_settings_save_file(s, "settings.toml");
    ame_settings_destroy(s);
    if (!ok) {
        title("FAIL save settings");
        return 1;
    }
    inject_failure();
    ame_fs_sync(injected_result, NULL);
    restore_sync();
    ame_fs_sync(sync_result, NULL);
    return 0;
}
