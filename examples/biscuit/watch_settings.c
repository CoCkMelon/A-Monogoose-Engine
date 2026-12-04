#include "watch_settings.h"
#include <ame/error.h>
#include <string.h>

/* The sole row is genuinely backed by app_render's debug watch. The embedded
 * definition is deliberately small; this is not a settings-screen catalog. */
static const char definitions[] = "[[category]]\nname='debug'\n"
                                  "[[category.setting]]\nid='debug.watch'\nlabel='Debug watch'\n"
                                  "type='bool'\ndefault=true\nsupport='supported'\nlive=true\n";
static const char *const WATCH_ID = "debug.watch";
static void diagnostic(const char *id, const char *reason, void *user) {
    (void)user;
    ame_log(AME_LOG_WARN, "Biscuit settings: %s: %s", id, reason);
}
static bool publish(BfWatchSettings *w) {
    ame_setting_value v;
    if (!ame_settings_effective(w->settings, WATCH_ID, &v) || v.type != AME_SETTING_BOOL)
        return false;
    atomic_store_explicit(&w->visible, v.as.b, memory_order_relaxed);
    return true;
}
int bf_watch_settings_init(BfWatchSettings *w, const char *path) {
    if (!w || !path || !*path) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT, "Biscuit watch settings: invalid init");
        return -1;
    }
    w->settings = NULL;
    w->writable = false;
    atomic_init(&w->visible, true); /* safe renderer fallback even if parsing fails */
    w->settings = ame_settings_create(definitions, sizeof definitions - 1);
    if (!w->settings)
        return -1;
    /* bind/apply on a clean default do not invoke a callback; initialise the
     * renderer from the declared default before loading persisted values. */
    ame_setting_value def;
    if (!ame_settings_default(w->settings, WATCH_ID, &def) || def.type != AME_SETTING_BOOL ||
        !ame_settings_bind(w->settings, WATCH_ID, NULL, NULL)) {
        ame_settings_destroy(w->settings);
        w->settings = NULL;
        return -1;
    }
    atomic_store_explicit(&w->visible, def.as.b, memory_order_relaxed);
    int status = ame_settings_load_file(w->settings, path, 0, diagnostic, NULL);
    if (status == -2) {
        ame_clear_error();
        w->writable = true;
        return status;
    }
    if (status < 0)
        return -1;
    if (ame_settings_apply(w->settings) != 0 || !publish(w))
        return -1;
    /* Skipped keys would be lost by save_file; protect the original. */
    w->writable = status == 0;
    return status;
}
bool bf_watch_visible(const BfWatchSettings *w) {
    return w && atomic_load_explicit(&w->visible, memory_order_relaxed);
}
bool bf_watch_toggle(BfWatchSettings *w) {
    if (!w || !w->settings) {
        ame_set_error(AME_ERR_NOT_INITIALIZED, "Biscuit watch settings");
        return false;
    }
    ame_setting_value v;
    if (!ame_settings_effective(w->settings, WATCH_ID, &v) || v.type != AME_SETTING_BOOL)
        return false;
    v.as.b = !v.as.b;
    if (!ame_settings_set(w->settings, WATCH_ID, &v) || ame_settings_apply(w->settings) != 0)
        return false;
    return publish(w);
}
bool bf_watch_reset(BfWatchSettings *w) {
    if (!w || !w->settings) {
        ame_set_error(AME_ERR_NOT_INITIALIZED, "Biscuit watch settings");
        return false;
    }
    return ame_settings_reset(w->settings, "debug") && ame_settings_apply(w->settings) == 0 &&
           publish(w);
}
int bf_watch_import_profile(BfWatchSettings *w, const char *toml, size_t len) {
    if (!w || !w->settings) {
        ame_set_error(AME_ERR_NOT_INITIALIZED, "Biscuit watch settings");
        return -1;
    }
    int result = ame_settings_stage_toml(w->settings, toml, len, true, diagnostic, NULL);
    if (result != 0)
        return result;
    if (ame_settings_apply(w->settings) != 0 || !publish(w))
        return -1;
    return 0;
}
bool bf_watch_export_profile(const BfWatchSettings *w, char *buffer, size_t capacity,
                             size_t *length) {
    if (!w || !w->settings) {
        ame_set_error(AME_ERR_NOT_INITIALIZED, "Biscuit watch settings");
        return false;
    }
    return ame_settings_export_toml(w->settings, buffer, capacity, length);
}
bool bf_watch_save(BfWatchSettings *w, const char *path) {
    if (!w || !w->settings || !w->writable) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "Biscuit settings save disabled after load failure or skipped fields");
        return false;
    }
    return ame_settings_save_file(w->settings, path);
}
void bf_watch_settings_shutdown(BfWatchSettings *w) {
    if (!w)
        return;
    ame_settings_destroy(w->settings);
    w->settings = NULL;
    w->writable = false;
}
