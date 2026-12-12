/* Biscuit Fuel on the trunk app_* hooks (loop.txt, app.h).
 *
 * Ported from the game lineage's SDL-callback app.c: the engine bootstrap
 * (src/app_sdl.c) owns SDL/GL and the split threads; this file implements
 * the six hooks. Logic thread: input poll + bf_tick + cue drain + snapshot
 * publish at the fixed rate. Main thread: copy-out + draw. No SDL here.
 */
#include "bf_audio.h"
#include "config.h"
#include "gameplay.h"
#include "input.h"
#include "render/pipeline.h"
#include "ui.h"

/* OPT-IN: Unity-style names for the engine lifecycle (include/ame/unity.h).
 * Adds no code: every alias is an #define to the symbol below, so this file
 * still defines app_init / app_fixed / app_render under the names the engine
 * links against. Included after the engine headers so the aliases can never
 * rewrite an engine declaration. */
#include <ame/unity.h>
#ifdef BF_WEB_PERSIST
#include "web_persist.h"
/* WASM EXPORT MARKER (S6): the loader calls these - the browser buttons
 * and the profile UI are JS->C. The bundle build names them in
 * -Wl,--export=; the attribute keeps -O2 from dropping them. The old
 * BF_WEB_EXPORT was this same pair of facts in one macro. */
#define BF_WEB_EXPORT __attribute__((used))
/* Browser buttons request actions; FixedUpdate (app_fixed) remains the sole writer. */
static int web_save_request, web_watch_toggle_request, web_watch_save_request, web_retry_request;
static int web_watch_reset_request;
BF_WEB_EXPORT void biscuit_request_save(void) { web_save_request = 1; }
BF_WEB_EXPORT void biscuit_request_watch_toggle(void) { web_watch_toggle_request = 1; }
BF_WEB_EXPORT void biscuit_request_watch_save(void) { web_watch_save_request = 1; }
BF_WEB_EXPORT void biscuit_request_sync_retry(void) { web_retry_request = 1; }
BF_WEB_EXPORT void biscuit_request_watch_reset(void) { web_watch_reset_request = 1; }
#endif
#ifdef BF_WITH_SAVE
#include "save_game.h"
#include <ame/save.h>
#endif
#if defined(BF_WITH_SETTINGS) && APP_DEBUG_DRAW
#include "settings_screen.h"
#include "watch_settings.h"
#endif

#include <ame/ame.h>
#include <ame/app.h>
#include <ame/audio.h>
#include <ame/input.h>

#include <stdio.h>
#include <ame/debug.h>
#include <ame/render.h>
#include <ame/text.h>

AME_SNAP_DEFINE(BfSnap)

static bf_view VIEW;
static BfSnap_snap SNAP;
static double T0;
#if defined(BF_WITH_SETTINGS) && APP_DEBUG_DRAW
static BfWatchSettings WATCH_SETTINGS;
static const char *const SETTINGS_PATH = "biscuit-settings.toml";
static BfSettingsScreen SCREEN;
/* apply-on-commit applier (settings.txt): sets the real thing once. */
static int apply_master_volume(const char *id, const ame_setting_value *v, void *user)
{
    (void)id;
    (void)user;
    if (v->type == AME_SETTING_INT)
        audio_master((float)v->as.i / 100.0f);
    return 0;
}
/* App-specific appliers bind BEFORE the load prunes unbound rows. */
static void bind_app_settings(ame_settings *st, void *user)
{
    (void)user;
    ame_settings_bind(st, "audio.master_volume", apply_master_volume, NULL);
}
/* Built-in preset value sets (settings.txt PRESETS): staged through the
 * strict import path and applied; saving stays explicit. */
static const char PRESET_LOW[] =
    "[settings]\n'ui.text_scale' = 90\n'audio.master_volume' = 40\n";
static const char PRESET_MED[] =
    "[settings]\n'ui.text_scale' = 100\n'audio.master_volume' = 70\n";
static const char PRESET_HIGH[] =
    "[settings]\n'ui.text_scale' = 130\n'audio.master_volume' = 90\n";
static void apply_preset(const char *span, size_t len, const char *name)
{
    if (ame_settings_stage_toml(WATCH_SETTINGS.settings, span, len, true, NULL,
                                NULL) != 0 ||
        ame_settings_apply(WATCH_SETTINGS.settings) != 0) {
        ame_log_last_error();
        snprintf(SCREEN.notice, sizeof SCREEN.notice, "Preset rejected.");
        return;
    }
    ame_log(AME_LOG_INFO, "Biscuit: preset %s applied (F8 saves)", name);
    snprintf(SCREEN.notice, sizeof SCREEN.notice, "Preset %s applied.", name);
}
#ifdef BF_WEB_PERSIST
/* Browser builds are single-threaded. The loader copies bounded file bytes
 * into this buffer and queues them; only FixedUpdate (app_fixed) edits WATCH_SETTINGS. */
#define BF_PROFILE_MAX 1048576
static unsigned char web_profile_buffer[BF_PROFILE_MAX + 1];
static int web_profile_pending; /* byte count + 1; zero means idle */
BF_WEB_EXPORT unsigned char *biscuit_profile_buffer(void) {
    return web_profile_pending ? NULL : web_profile_buffer;
}
BF_WEB_EXPORT int biscuit_profile_import(int len) {
    if (web_profile_pending || len < 0 || len > BF_PROFILE_MAX)
        return 0;
    web_profile_pending = len + 1;
    return 1;
}
/* Browser calls this synchronously from a click; the web app has no pthreads. */
BF_WEB_EXPORT int biscuit_profile_export(void) {
    if (web_profile_pending)
        return -1;
    size_t len = 0;
    if (!bf_watch_export_profile(&WATCH_SETTINGS, (char *)web_profile_buffer,
                                 sizeof web_profile_buffer, &len) || len > BF_PROFILE_MAX)
        return -1;
    return (int)len;
}
/* C->JS status line for the profile UI. The page channel is the loader
 * bridge (the S5 seam); until it lands this logs, and the UI's own
 * toasts carry the user-facing text. */
static void profile_notice(const char *message) {
    fprintf(stderr, "biscuit profile: %s\n", message);
}
#endif
#endif
#ifdef BF_WITH_SAVE
static const char *const PROGRESS_PATH = "biscuit-progress.toml";
/* Never silently overwrite a malformed/newer file after failed restoration. */
static int g_progress_writable;
#endif

/* live watch floats for the trunk debug overlay (ame/debug.h): the sim
 * snapshot feeds them per frame, the overlay reads the pinned pointers. */
static float g_w_car_x, g_w_car_y, g_w_speed, g_w_fuel, g_w_hp;

/* loop declaration (app.h, loop.txt) - Setup() aliases app_loop: this app is stepped at a fixed rate,
 * so dt is exactly 1/hz every call and replays stay frame-rate independent.
 * ame_loop_defaults() = FIXED 1000 Hz, 4-step gate: copy and change hz. */
ame_loop_desc Setup(void) {
    return ame_loop_defaults();
}

int Awake(void)
{
#ifdef BF_WEB_PERSIST
    if (!bf_web_persist_init())
        return 1;
#endif
    game_input_bindings();
    /* v1 debug overlay: hand-registered floats, no reflection */
    ame_debug_watch("car_x", &g_w_car_x);
    ame_debug_watch("car_y", &g_w_car_y);
    ame_debug_watch("vx", &g_w_speed);
    ame_debug_watch("fuel", &g_w_fuel);
    ame_debug_watch("hp", &g_w_hp);
    bf_reset(1);
#ifdef BF_WITH_SAVE
    int load_status = bf_restore_progress(PROGRESS_PATH);
    g_progress_writable = load_status == 0 || load_status == AME_SAVE_NOT_FOUND;
    if (load_status == AME_SAVE_NOT_FOUND) {
        ame_clear_error();
        ame_log(AME_LOG_INFO, "Biscuit: no saved progress; F6 saves this run");
    } else if (load_status == 0) {
        ame_log(AME_LOG_INFO, "Biscuit: progress restored; F6 saves");
    } else {
        ame_log_last_error();
        ame_log(AME_LOG_WARN, "Biscuit: save disabled to protect the unreadable/newer file");
#ifdef BF_WEB_PERSIST
        bf_web_persist_notice("Progress save disabled: the existing file could not be restored.");
#endif
    }
#endif
    game_input_reset();
    bf_set_input_ok(1);

    if (!bf_view_init(&VIEW, APP_DEFAULT_WIDTH, APP_DEFAULT_HEIGHT)) {
#ifdef BF_WEB_PERSIST
        bf_web_persist_startup_failed();
#endif
        return 1;
    }

    /* 2D painter order: `layer` is the draw order; a depth test would clip
     * the layer values (and the ribbon's extruded z) against the ortho
     * depth range. */
    /* The level ribbon is ~2.4k tris on its own; the DEFAULT cap of 16384
     * would silently drop it plus everything pushed after it, so this app
     * states 32768 explicitly. blend stays at the default (on) - alpha-cutout
     * sprites need it. */
    ame_rp_desc d = {
        .width = VIEW.vw, .height = VIEW.vh,
        .max_quads = 32768,
        .clear = { 0.10f, 0.13f, 0.20f, 1.0f },
        .depth_test = false,
        .cam = VIEW.cam,
        .blend = true,
    };
    if (rp_init(&d) != 0) {
#ifdef BF_WEB_PERSIST
        bf_web_persist_startup_failed();
#endif
        return 1;
    }
    if (text_init(true) < 0) {
#ifdef BF_WEB_PERSIST
        bf_web_persist_startup_failed();
#endif
        return 1;
    }

    bf_audio_init();
#if defined(BF_WITH_SETTINGS) && APP_DEBUG_DRAW
    int settings_status =
        bf_watch_settings_init(&WATCH_SETTINGS, SETTINGS_PATH, bind_app_settings, NULL);
    bf_screen_init(&SCREEN, WATCH_SETTINGS.settings);
    if (settings_status == -2)
        ame_log(AME_LOG_INFO, "Biscuit: default watch; F7 toggles, F8 saves settings");
    else if (settings_status < 0) {
        ame_log_last_error();
        ame_log(AME_LOG_WARN, "Biscuit: settings save disabled after load failure");
#ifdef BF_WEB_PERSIST
        bf_web_persist_notice("Settings save disabled: the existing file could not be loaded.");
#endif
    } else if (settings_status > 0) {
        ame_log(AME_LOG_WARN, "Biscuit: settings save disabled after skipped fields");
#ifdef BF_WEB_PERSIST
        bf_web_persist_notice("Settings save disabled: the existing file contains skipped fields.");
#endif
    }
    else
        ame_log(AME_LOG_INFO, "Biscuit: watch setting restored; F7 toggles, F8 saves");
#endif
    BfSnap_snap_init(&SNAP);
    BfSnap s;
    bf_snapshot(&s);
    BfSnap_publish(&SNAP, &s);
    T0 = ame_time_seconds();
    return 0;
}

int FixedUpdate(float dt)
{
    /* The settings screen is modal: F10 toggles it; while open the gameplay
     * poll is suppressed (holds zeroed) and the screen keys are read below. */
    int screen_open = 0;
#if defined(BF_WITH_SETTINGS) && APP_DEBUG_DRAW
    if (in_pressed(BF_ACT_SETTINGS)) {
        bf_screen_set_open(&SCREEN, !SCREEN.open);
        ame_log(AME_LOG_INFO, "Biscuit: settings screen %s",
                SCREEN.open ? "open" : "closed");
        game_input_reset();
    }
    screen_open = SCREEN.open;
#endif
    if (screen_open) {
        bf_hold_accel(0);
        bf_hold_yaw(0);
        bf_hold_move(0);
        bf_hold_boost(0);
    } else {
        game_input_poll();
    }
#ifdef BF_WEB_PERSIST
    int web_save = web_save_request, web_toggle = web_watch_toggle_request;
    int web_watch_save = web_watch_save_request, web_retry = web_retry_request;
    int web_reset = web_watch_reset_request;
    (void)web_save; (void)web_toggle; (void)web_watch_save; (void)web_reset;
    web_save_request = web_watch_toggle_request = web_watch_save_request = web_retry_request = 0;
    web_watch_reset_request = 0;
    if (web_retry)
        bf_web_persist_retry();
#else
#define web_save 0
#define web_toggle 0
#define web_watch_save 0
#define web_reset 0
#endif
#if defined(BF_WITH_SETTINGS) && APP_DEBUG_DRAW
#ifdef BF_WEB_PERSIST
    if (web_profile_pending) {
        int len = web_profile_pending - 1;
        int result = bf_watch_import_profile(&WATCH_SETTINGS, (const char *)web_profile_buffer,
                                             (size_t)len);
        web_profile_pending = 0;
        if (result != 0) {
            profile_notice("Profile rejected: invalid or unsupported settings; nothing changed.");
            ame_log(AME_LOG_WARN, "Biscuit: imported settings profile rejected (%d)", result);
        } else {
            profile_notice(WATCH_SETTINGS.writable
                ? "Profile applied in memory. Save setting to keep it."
                : "Profile applied in memory; settings save disabled to protect the file.");
            ame_log(AME_LOG_INFO, "Biscuit: settings profile applied in memory");
        }
    }
#endif
    if (screen_open) {
        /* modal keys: navigation/edit; commit/revert; indexed group reset;
         * presets; ESC closes the screen without touching pending edits. */
        if (in_pressed(BF_ACT_QUIT))
            bf_screen_set_open(&SCREEN, false);
        bf_screen_input(&SCREEN, in_pressed(BF_ACT_UP), in_pressed(BF_ACT_DOWN),
                        in_pressed(BF_ACT_LEFT), in_pressed(BF_ACT_RIGHT));
        if (in_pressed(BF_ACT_ADVANCE)) {
            if (ame_settings_apply(WATCH_SETTINGS.settings) != 0) {
                ame_log_last_error();
                snprintf(SCREEN.notice, sizeof SCREEN.notice, "Apply failed.");
                ame_log(AME_LOG_WARN, "Biscuit: settings apply failed");
            } else {
                snprintf(SCREEN.notice, sizeof SCREEN.notice, "Applied.");
                ame_log(AME_LOG_INFO, "Biscuit: settings applied");
            }
        }
        if (in_pressed(BF_ACT_UI_REVERT)) {
            ame_settings_revert(WATCH_SETTINGS.settings);
            snprintf(SCREEN.notice, sizeof SCREEN.notice, "Edits reverted.");
            ame_log(AME_LOG_INFO, "Biscuit: settings edits reverted");
        }
        if (in_pressed(BF_ACT_WATCH_RESET)) {
            int cat = bf_screen_selected_category(&SCREEN);
            if (cat < 0 ||
                !ame_settings_reset_category_at(WATCH_SETTINGS.settings,
                                                (size_t)cat) ||
                ame_settings_apply(WATCH_SETTINGS.settings) != 0) {
                ame_log_last_error();
                snprintf(SCREEN.notice, sizeof SCREEN.notice, "Reset failed.");
            } else
                snprintf(SCREEN.notice, sizeof SCREEN.notice,
                         "Group reset to defaults.");
        }
        if (in_pressed(BF_ACT_PRESET_LOW))
            apply_preset(PRESET_LOW, sizeof PRESET_LOW - 1, "Low");
        if (in_pressed(BF_ACT_PRESET_MED))
            apply_preset(PRESET_MED, sizeof PRESET_MED - 1, "Medium");
        if (in_pressed(BF_ACT_PRESET_HIGH))
            apply_preset(PRESET_HIGH, sizeof PRESET_HIGH - 1, "High");
    }
    if (!screen_open && (in_pressed(BF_ACT_WATCH_TOGGLE) || web_toggle)) {
        if (!bf_watch_toggle(&WATCH_SETTINGS))
            ame_log_last_error();
        else
            ame_log(AME_LOG_INFO, "Biscuit: debug watch %s (F8 saves)",
                    bf_watch_visible(&WATCH_SETTINGS) ? "on" : "off");
    }
    if (!screen_open && (in_pressed(BF_ACT_WATCH_RESET) || web_reset)) {
        if (!bf_watch_reset(&WATCH_SETTINGS)) {
            ame_log_last_error();
#ifdef BF_WEB_PERSIST
            bf_web_persist_notice("Could not reset the debug-watch setting.");
#endif
        } else {
            ame_log(AME_LOG_INFO, "Biscuit: debug watch reset to default (F8 saves)");
#ifdef BF_WEB_PERSIST
            /* A reset is allowed while a prior sync is busy/failed, but must
             * not hide the more urgent storage status behind a reset notice. */
            if (bf_web_persist_can_write())
                bf_web_persist_notice(WATCH_SETTINGS.writable
                    ? "Debug watch reset to default. Save setting to keep it."
                    : "Debug watch reset to default in memory; settings save disabled to protect the file.");
#endif
        }
    }
    if (in_pressed(BF_ACT_WATCH_SAVE) || web_watch_save) {
#ifdef BF_WEB_PERSIST
        if (!bf_web_persist_can_write()) {
            ame_log(AME_LOG_WARN, "Biscuit: browser storage is not ready for another write");
        } else
#endif
        if (!bf_watch_save(&WATCH_SETTINGS, SETTINGS_PATH)) {
            ame_log_last_error();
#ifdef BF_WEB_PERSIST
            bf_web_persist_notice("Settings save failed or is disabled to protect the existing file.");
#endif
        } else {
#ifdef BF_WEB_PERSIST
            bf_web_persist_sync();
#else
            ame_log(AME_LOG_INFO, "Biscuit: settings saved (no power-loss guarantee)");
#endif
        }
    }
#endif
#ifdef BF_WITH_SAVE
    if (in_pressed(BF_ACT_SAVE) || web_save) {
        if (!g_progress_writable) {
            ame_log(AME_LOG_WARN, "Biscuit: save disabled after restore failure");
#ifdef BF_WEB_PERSIST
            bf_web_persist_notice("Progress save disabled: the existing file could not be restored.");
#endif
        }
#ifdef BF_WEB_PERSIST
        else if (!bf_web_persist_can_write())
            ame_log(AME_LOG_WARN, "Biscuit: browser storage is not ready for another write");
#endif
        else if (bf_save_progress(PROGRESS_PATH) != 0) {
            ame_log_last_error();
#ifdef BF_WEB_PERSIST
            bf_web_persist_notice("Progress save failed; browser storage was not changed.");
#endif
        }
        else {
#ifdef BF_WEB_PERSIST
            bf_web_persist_sync();
#else
            ame_log(AME_LOG_INFO, "Biscuit: progress saved (no power-loss guarantee)");
#endif
        }
    }
#endif
#ifndef BF_WEB_PERSIST
#undef web_save
#undef web_toggle
#undef web_watch_save
#undef web_reset
#endif
    if (!screen_open && in_pressed(BF_ACT_RELOAD)) {
        /* dev hot reload (levels.txt): rebuild the immutable mesh and the
         * course exactly once, the same way a cold load does */
        bf_view_reload_level(&VIEW);
        bf_reset(1);
    }
    bf_tick(dt, (float)(ame_time_seconds() - T0));
    bf_cues_drain();
    BfSnap s;
    bf_snapshot(&s);
    BfSnap_publish(&SNAP, &s);
    return 0;
}

void OnResize(int w, int h)
{
    bf_view_resize(&VIEW, w, h);
}

int OnRender(void)
{
    static BfSnap frame;
    (void)BfSnap_latest_copy(&SNAP, &frame);
    bf_view_draw(&VIEW, &frame);
    ui_render_hud(&frame, VIEW.vw, VIEW.vh); /* same batch as the world */
#if defined(BF_WITH_SETTINGS) && APP_DEBUG_DRAW
    bf_screen_render(&SCREEN, VIEW.vw, VIEW.vh);
#endif
#if APP_DEBUG_DRAW
#if defined(BF_WITH_SETTINGS)
    if (bf_watch_visible(&WATCH_SETTINGS))
#endif
    {
        g_w_car_x = frame.car_x;
        g_w_car_y = frame.car_y;
        g_w_speed = frame.car_vx;
        g_w_fuel = frame.fuel;
        g_w_hp = frame.hp;
        {   /* anchored by measurement, not by magic offset: the block ends
             * `margin` px from the right edge at any viewport width/scale */
            ame_debug_watch_style st = {
                .scale = 1.5f,
                .tint = { 0.75f, 0.95f, 0.75f, 1.0f },
                .value_tint = { 0.93f, 1.0f, 0.93f, 1.0f },
                .bg = { 0.02f, 0.04f, 0.06f, 0.55f },
                .pad = 8.0f,
                .layer = 60.0f,
            };
            float ww = 0.0f;
            ame_debug_watch_size(st.scale, &ww, NULL);
            ame_debug_watch_draw((float)VIEW.vw - 12.0f - ww - st.pad,
                               12.0f + st.pad, &st);
        }
    }
#endif
    bf_view_present(&VIEW);
    return 0;
}

void OnDestroy(void)
{
#ifdef BF_WEB_PERSIST
    bf_web_persist_shutdown();
#endif
#if defined(BF_WITH_SETTINGS) && APP_DEBUG_DRAW
    bf_watch_settings_shutdown(&WATCH_SETTINGS);
#endif
    bf_audio_shutdown();
    bf_view_shutdown(&VIEW);
    rp_shutdown();
}
