/* Browser adapter probe, not the full Biscuit web application. */
#include "watch_settings.h"
#include <ame/fs.h>
#include <emscripten.h>
static const char *pref(void) { return "/prefs/"; }
EM_JS(void, title, (const char *s), { document.title = UTF8ToString(s); });
EM_JS(void, reload_verify, (void), { location.search = '?verify=1'; });
EM_JS(int, is_verify, (void), { return location.search.includes('verify=1'); });
EM_JS(int, preload_failed, (void), { return !!Module.ameFsPreloadError; });
static void synced(int ok, void *p) {
    (void)p;
    if (ok)
        reload_verify();
    else
        title("FAIL watch sync");
}
int main(void) {
    if (preload_failed())
        return 1;
    ame_fs_ops ops = {.pref_path = pref};
    ame_fs_set_ops(&ops);
    BfWatchSettings w;
    int status = bf_watch_settings_init(&w, "watch.toml");
    if (is_verify()) {
        int ok = status == 0 && !bf_watch_visible(&w);
        bf_watch_settings_shutdown(&w);
        title(ok ? "PASS Biscuit watch IDBFS reload" : "FAIL watch restore");
        return ok ? 0 : 1;
    }
    int ok = status == -2 && bf_watch_visible(&w) && bf_watch_toggle(&w) && !bf_watch_visible(&w) &&
             bf_watch_save(&w, "watch.toml");
    bf_watch_settings_shutdown(&w);
    if (!ok) {
        title("FAIL watch write");
        return 1;
    }
    ame_fs_sync(synced, NULL);
    return 0;
}
