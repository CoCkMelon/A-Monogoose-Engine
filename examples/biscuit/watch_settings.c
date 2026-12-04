static const char definitions[] =
    "# Biscuit settings catalog (docs/settings.txt: definitions schema).\n"
    "# This file is the canonical catalog. It is embedded as the boot fallback in\n"
    "# watch_settings.c; a file named biscuit-settings-defs.toml found through the\n"
    "# normal ame_fs read resolution (cwd, pref, packaged asset) overrides it\n"
    "# without a rebuild. tests/biscuit_settings.c asserts the file and the\n"
    "# embedded copy stay identical.\n"
    "\n"
    "[[category]]\n"
    "name = 'debug'\n"
    "label = 'Debug'\n"
    "\n"
    "  [[category.setting]]\n"
    "  id = 'debug.watch'\n"
    "  label = 'Debug Watch'\n"
    "  type = 'bool'\n"
    "  default = true\n"
    "  support = 'supported'\n"
    "  live = true\n"
    "  help = 'Shows the live debug overlay. Read every frame; no apply step.'\n"
    "\n"
    "  [[category.setting]]\n"
    "  id = 'debug.hidden_demo'\n"
    "  label = 'Hidden Demo Row'\n"
    "  type = 'bool'\n"
    "  default = false\n"
    "  support = 'hidden'\n"
    "  help = 'Excluded from the settings screen filter.'\n"
    "\n"
    "[[category]]\n"
    "name = 'audio'\n"
    "label = 'Audio'\n"
    "\n"
    "  [[category.setting]]\n"
    "  id = 'audio.master_volume'\n"
    "  label = 'Master Volume'\n"
    "  type = 'int'\n"
    "  min = 0\n"
    "  max = 100\n"
    "  step = 5\n"
    "  unit = '%'\n"
    "  default = 80\n"
    "  support = 'supported'\n"
    "  live = false\n"
    "  help = 'Overall output gain. Applied on commit through audio_master().'\n"
    "\n"
    "[[category]]\n"
    "name = 'ui'\n"
    "label = 'Interface'\n"
    "\n"
    "  [[category.setting]]\n"
    "  id = 'ui.text_scale'\n"
    "  label = 'UI Text Scale'\n"
    "  type = 'int'\n"
    "  min = 50\n"
    "  max = 200\n"
    "  step = 10\n"
    "  unit = '%'\n"
    "  default = 100\n"
    "  support = 'supported'\n"
    "  live = true\n"
    "  help = 'Scales HUD and settings text. Read every frame by the UI.'\n"
    "\n"
    "[[category]]\n"
    "name = 'video'\n"
    "label = 'Video'\n"
    "\n"
    "  [[category.setting]]\n"
    "  id = 'video.vsync'\n"
    "  label = 'VSync'\n"
    "  type = 'bool'\n"
    "  default = true\n"
    "  support = 'not_implemented'\n"
    "  help = 'Listed but not wired yet: the engine owns the swap interval today.'\n"
    "\n"
    "[[category]]\n"
    "name = 'input'\n"
    "label = 'Input'\n"
    "\n"
    "  [[category.setting]]\n"
    "  id = 'input.mouse.raw'\n"
    "  label = 'Raw Input (Low Latency)'\n"
    "  type = 'bool'\n"
    "  default = true\n"
    "  support = 'unsupported_build'\n"
    "  help = 'Needs the asyncinput backend (docs/input.txt); SDL/web builds mark it unavailable.'\n";

#include "watch_settings.h"
#include <ame/error.h>
#include <string.h>

/* The embedded catalog is generated from examples/biscuit/settings_catalog.toml
 * (tests/biscuit_settings.c asserts file and embed stay identical). A file
 * named biscuit-settings-defs.toml found through the normal ame_fs read
 * resolution (cwd, pref, packaged asset) overrides it without a rebuild. */
#define BF_CATALOG_FILE "biscuit-settings-defs.toml"
#define BF_CATALOG_LIMIT ((size_t)65536)

const char *bf_watch_settings_embedded_defs(size_t *len)
{
    if (len)
        *len = sizeof definitions - 1;
    return definitions;
}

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
int bf_watch_settings_init(BfWatchSettings *w, const char *path,
                           BfWatchBind bind, void *bind_user) {
    if (!w || !path || !*path) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT, "Biscuit watch settings: invalid init");
        return -1;
    }
    w->settings = NULL;
    w->writable = false;
    atomic_init(&w->visible, true); /* safe renderer fallback even if parsing fails */
    /* file-first catalog: editable without a rebuild; embedded copy is the
     * boot fallback so a missing/malformed override never blocks startup. */
    w->settings = ame_settings_create_file(BF_CATALOG_FILE, BF_CATALOG_LIMIT);
    if (!w->settings) {
        ame_clear_error();
        w->settings = ame_settings_create(definitions, sizeof definitions - 1);
    }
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
    /* live rows the app polls directly; NULL applier per the bind contract. */
    ame_settings_bind(w->settings, "ui.text_scale", NULL, NULL);
    /* app-specific appliers must bind BEFORE the load prunes unbound rows */
    if (bind)
        bind(w->settings, bind_user);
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
}
