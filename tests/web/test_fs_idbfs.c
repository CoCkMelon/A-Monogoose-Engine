#include "ame/fs.h"
#include <emscripten.h>
#include <stdio.h>
#include <string.h>

static const char *pref(void) { return "/prefs/"; }
static const char *nonpersistent_pref(void) { return "/"; }
EM_JS(void, title, (const char *s), { document.title = UTF8ToString(s); });
EM_JS(void, reload_verify, (void), { location.search = '?verify=1'; });
EM_JS(int, is_verify, (void), { return location.search.includes('verify=1'); });
EM_JS(int, preload_failed, (void), { return !!Module.ameFsPreloadError; });
EM_JS(void, inject_failure, (void), { Module.savedSync = FS.syncfs; FS.syncfs = (populate, cb) => cb(new Error('injected failure')); });
EM_JS(void, restore_sync, (void), { FS.syncfs = Module.savedSync; });
static int rejected, failed_cb, busy_cb;
static void not_persistent(int ok, void *p) { (void)p; rejected = ok ? -1 : 1; }
static void inject_result(int ok, void *p) { (void)p; failed_cb = ok ? -1 : 1; }
static void busy_result(int ok, void *p) { (void)p; busy_cb = ok ? -1 : 1; }
static void sync_result(int ok, void *p) {
    (void)p;
    if (!ok || busy_cb != 1 || failed_cb != 1 || rejected != 1) {
        title("FAIL sync callback or busy check");
        return;
    }
    reload_verify();
}
int main(void) {
    if (preload_failed()) return 1;
    int verify = is_verify();
    ame_fs_ops ops = {pref, NULL};
    ame_fs_set_ops(&ops);
    if (verify) {
        FILE *f = fopen("/prefs/save.toml", "rb");
        char buf[64] = {0};
        int ok = f && fread(buf, 1, sizeof buf - 1, f) == strlen("value = 42\n")
                 && strcmp(buf, "value = 42\n") == 0;
        if (f) fclose(f);
        if (ok) title("PASS IDBFS reload");
        else title("FAIL reload data");
        return 0;
    }
    ame_fs_ops memops = {nonpersistent_pref, NULL};
    ame_fs_set_ops(&memops);
    ame_fs_sync(not_persistent, NULL);
    ame_fs_set_ops(&ops);
    FILE *f = ame_fs_fopen("save.toml.tmp", "wb");
    int ok = f && fputs("value = 42\n", f) >= 0 && fclose(f) == 0;
    if (!ok || ame_fs_replace_file("save.toml.tmp", "save.toml") != 0) {
        title("FAIL write or replace");
        return 1;
    }
    inject_failure();
    ame_fs_sync(inject_result, NULL);
    restore_sync();
    ame_fs_sync(sync_result, NULL);
    ame_fs_sync(busy_result, NULL);
    return 0;
}
