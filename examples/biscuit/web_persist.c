#include "web_persist.h"
#include <ame/error.h>
#include <ame/fs.h>
#include <stdio.h>

/* THE PAGE HOOKS, STUBBED PENDING THE LOADER BRIDGE (S5, issue #3):
 * the five EM_JS channels below were the Emscripten Module surface -
 * storage-ready latch, status line, dirty flag, startup-failure marker,
 * save-lock release. The page channel that replaces them is the loader
 * bridge at the WASI seam (the shape tools/web_capture_parity/host.html
 * proves); until that lands these log and no-op. The BROWSER-LOCK
 * semantics went with the synchronous Emscripten boot that needed them.
 */
typedef enum { WEB_DISABLED, WEB_READY, WEB_BUSY, WEB_FAILED, WEB_STOPPING } WebState;
static WebState state;
static const char *pref(void) { return "/biscuit-prefs/"; }
static void status(const char *message) {
    fprintf(stderr, "biscuit: %s\n", message);
}
static void dirty(int value) { (void)value; }
static void mark_startup_failed(void) {
    fprintf(stderr, "biscuit: startup failed (renderer or assets)\n");
}
static void release_lock(void) {}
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
    /* NO BROWSER STORE ON THIS BUILD (S5 is open on issue #3): run
     * DEGRADED rather than refuse - a game that plays is a better
     * answer than one that will not start because its saves cannot
     * survive a reload. can_write() stays false so the save button
     * says what is true; the bridge turns it back on. */
    state = WEB_DISABLED;
    ame_fs_ops ops = {.pref_path = pref};
    ame_fs_set_ops(&ops);
    status("Saves do not persist in this build yet (issue #3).");
    ame_log(AME_LOG_WARN, "Biscuit: browser persistence unavailable (S5 open); "
                          "running with session-only state");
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
