#include "web_persist.h"
#include <ame/error.h>
#include <ame/fs.h>
#include <emscripten.h>

typedef enum { WEB_DISABLED, WEB_READY, WEB_BUSY, WEB_FAILED, WEB_STOPPING } WebState;
static WebState state;
static const char *pref(void) { return "/biscuit-prefs/"; }
EM_JS(int, preloaded, (void), { return Module.ameBiscuitStorageReady === true; });
EM_JS(void, status, (const char *message), {
    if (typeof Module.ameBiscuitStatus === 'function')
        Module.ameBiscuitStatus(UTF8ToString(message));
});
EM_JS(void, dirty, (int value), { Module.ameBiscuitDirty = !!value; });
EM_JS(void, mark_startup_failed, (void), {
    Module.ameBiscuitStartupError = 'Biscuit could not initialize its renderer or assets.';
});
EM_JS(void, release_lock, (void), {
    if (typeof Module.ameBiscuitRelease === 'function') {
        Module.ameBiscuitRelease();
        Module.ameBiscuitRelease = null;
    }
});
static void sync_done(int ok, void *user) {
    (void)user;
    if (state == WEB_STOPPING) {
        if (ok)
            dirty(0);
        release_lock();
        state = WEB_DISABLED;
        return;
    }
    state = ok ? WEB_READY : WEB_FAILED;
    if (ok) {
        dirty(0);
        status("Saved to browser storage.");
        ame_log(AME_LOG_INFO, "Biscuit: browser sync completed");
    } else {
        status("Browser sync failed. Retry sync before saving again; do not close this tab.");
        ame_log(AME_LOG_WARN, "Biscuit: browser sync failed; retry before closing");
    }
}
bool bf_web_persist_init(void) {
    if (!preloaded()) {
        state = WEB_DISABLED;
        ame_log(AME_LOG_WARN, "Biscuit: browser storage not populated; refusing startup");
        return false;
    }
    ame_fs_ops ops = {.pref_path = pref};
    ame_fs_set_ops(&ops);
    state = WEB_READY;
    status("Browser storage ready.");
    return true;
}
bool bf_web_persist_can_write(void) {
    if (state == WEB_READY)
        return true;
    if (state == WEB_BUSY)
        status("Saving in progress; wait for completion.");
    else if (state == WEB_FAILED)
        status("Browser sync failed. Retry sync before saving again; do not close this tab.");
    return false;
}
bool bf_web_persist_can_quit(void) {
    if (state == WEB_BUSY || state == WEB_FAILED) {
        status("Finish or retry browser storage sync before quitting.");
        return false;
    }
    return true;
}
void bf_web_persist_notice(const char *message) { status(message); }
void bf_web_persist_sync(void) {
    if (state != WEB_READY)
        return;
    dirty(1);
    state = WEB_BUSY; /* callback may be synchronous on immediate failure */
    status("Saving to browser storage...");
    ame_fs_sync(sync_done, NULL);
}
void bf_web_persist_retry(void) {
    if (state != WEB_FAILED)
        return;
    state = WEB_BUSY;
    status("Retrying browser storage sync...");
    ame_fs_sync(sync_done, NULL);
}
void bf_web_persist_shutdown(void) {
    if (state == WEB_BUSY)
        state = WEB_STOPPING;
    else {
        release_lock();
        state = WEB_DISABLED;
    }
}

void bf_web_persist_startup_failed(void) {
    mark_startup_failed();
    status("Biscuit could not initialize its renderer or assets.");
    bf_web_persist_shutdown();
}
