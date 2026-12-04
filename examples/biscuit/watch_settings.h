#ifndef BF_WATCH_SETTINGS_H
#define BF_WATCH_SETTINGS_H
#include <ame/settings.h>
#include <stdatomic.h>
#include <stdbool.h>
/* One logic-thread-owned settings object; only visible is shared with render. */
typedef struct BfWatchSettings {
    ame_settings *settings;
    atomic_bool visible;
    bool writable;
} BfWatchSettings;
/* App-side applier registration, run during init BEFORE the user file is
 * loaded (unbound rows are pruned at load). May be NULL. */
typedef void (*BfWatchBind)(ame_settings *settings, void *user);
/* The embedded boot-fallback catalog (settings_catalog.toml); for tests. */
const char *bf_watch_settings_embedded_defs(size_t *len);
/* Initialises the renderer's default explicitly, binds live rows, runs the
 * app's bind hook, and loads user values. The catalog comes from
 * biscuit-settings-defs.toml when the ame_fs read resolution finds it,
 * otherwise the embedded copy. Returns skipped count, -2 if missing, -1 if
 * fatal; a failed or partially skipped load keeps writes disabled to avoid
 * pruning a user file. Call init once on a fresh object, and shutdown after
 * the rendering and logic threads stop. Init, shutdown and edits are
 * serialized; only bf_watch_visible may be read concurrently by the rendering
 * thread. */
int bf_watch_settings_init(BfWatchSettings *watch, const char *path,
                           BfWatchBind bind, void *bind_user);
bool bf_watch_visible(const BfWatchSettings *watch);
bool bf_watch_toggle(BfWatchSettings *watch);
/* Reset and apply the live default in memory; saving remains explicit. */
bool bf_watch_reset(BfWatchSettings *watch);
/* Import validates the complete profile before applying the live value;
 * skipped fields reject the whole import. Neither operation writes a file. */
int bf_watch_import_profile(BfWatchSettings *watch, const char *toml, size_t len);
bool bf_watch_export_profile(const BfWatchSettings *watch, char *buffer, size_t capacity,
                             size_t *length);
bool bf_watch_save(BfWatchSettings *watch, const char *path);
void bf_watch_settings_shutdown(BfWatchSettings *watch);
#endif
