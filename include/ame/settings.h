/* Settings data layer: TOML definitions, typed values and apply/revert.
 * Device controls and settings UI are separate future work.
 * Objects are app-owned; access one object from one thread or synchronize it.
 */
#ifndef AME_SETTINGS_H
#define AME_SETTINGS_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef struct ame_settings ame_settings;
typedef enum ame_setting_type {
    AME_SETTING_BOOL,
    AME_SETTING_INT,
    AME_SETTING_FLOAT,
    AME_SETTING_STRING,
    AME_SETTING_ENUM,
    /* "#RRGGBB" or "#RRGGBBAA" strings (docs/settings.txt). */
    AME_SETTING_COLOR,
    /* Selected device name; rows carry kind and may carry sub ids. */
    AME_SETTING_DEVICE,
    /* Trigger-only rows with no value: a button, a divider, a heading. */
    AME_SETTING_ACTION,
    AME_SETTING_HEADER,
    AME_SETTING_SPACER
} ame_setting_type;
typedef enum ame_setting_support {
    AME_SETTING_IMPLEMENTED,
    AME_SETTING_UNSUPPORTED_BUILD,
    AME_SETTING_NOT_IMPLEMENTED,
    AME_SETTING_HIDDEN
} ame_setting_support;
typedef struct ame_setting_value {
    ame_setting_type type;
    union {
        bool b;
        int64_t i;
        double f;
        const char *s;
    } as;
} ame_setting_value;

typedef struct ame_setting_info {
    const char *id, *category, *label, *help, *unit;
    /* Optional filter group (accessibility, audio, video, ui, perf).
     * kind names the device family and is set on device rows only. */
    const char *group, *kind;
    ame_setting_type type;
    ame_setting_support support; /* effective: supported AND app-bound */
    bool live, dirty;
    bool has_min, has_max, has_step;
    /* Range and step use the setting's numeric type. Step is display metadata,
     * not quantization; edits are validated against type and min/max only. */
    ame_setting_value min, max, step;
    size_t option_count;
    size_t sub_count; /* device rows only; sub ids via ame_settings_sub_at */
    int last_apply_result; /* 0 until success; callback's nonzero code on fail */
} ame_setting_info;

/* Parse [[category]] / [[category.setting]] definitions from a byte span.
 * Returns NULL and sets ame_last_error_detail() on any invalid definition or
 * parse/allocation failure; never returns a partially parsed catalog. The
 * source buffer may be released after this call. See docs/settings.txt for
 * supported fields and types. */
ame_settings *ame_settings_create(const char *toml, size_t len);
void ame_settings_destroy(ame_settings *settings);
size_t ame_settings_count(const ame_settings *settings);
/* Categories are in definition order, including empty categories. first/count
 * identify a contiguous range in info_at; duplicate category names remain
 * distinct here (reset by name affects every matching category). label falls
 * back to name when omitted. NULL count input returns zero. */
typedef struct ame_setting_category {
    const char *name, *label;
    size_t first, count;
} ame_setting_category;
size_t ame_settings_category_count(const ame_settings *settings);
bool ame_settings_category_at(const ame_settings *settings, size_t index,
                              ame_setting_category *out);
/* All strings in categories, info, options, keywords and returned values are borrowed from settings,
 * invalidated by destroy; value strings can also be invalidated by edits,
 * apply, revert, reset, load or staging. No call allocates when merely reading. */
bool ame_settings_info_at(const ame_settings *settings, size_t index, ame_setting_info *out);
const char *ame_settings_option_at(const ame_settings *settings, const char *id, size_t index);
/* Sub ids of a device row: the per-device sub-control set (docs/settings.txt).
 * Every sub id names a valued, non-device row in the same catalog. Returns 0 /
 * NULL and sets the error for non-device rows, unknown ids and bad indexes. */
const char *ame_settings_sub_at(const ame_settings *settings, const char *id, size_t index);
/* Optional keywords are ordered strings; zero is returned both for no keywords
 * and on an invalid object/id (which also sets the error). Out-of-range access
 * returns NULL and sets the error. These accessors do not implement search. */
size_t ame_settings_keyword_count(const ame_settings *settings, const char *id);
const char *ame_settings_keyword_at(const ame_settings *settings, const char *id, size_t index);
/* A supported non-live setting becomes implemented only when a non-NULL
 * applier is bound; a supported live setting is bound with a NULL applier and
 * the app reads its pending value via effective(). Other support states cannot
 * be bound. Binding does not invoke the callback, and apply skips clean rows:
 * the app must establish the initial applied/default state in the subsystem
 * separately. Callback returns 0 on success; it must not mutate this object. */
typedef int (*ame_setting_applier)(const char *id, const ame_setting_value *value, void *user);
bool ame_settings_bind(ame_settings *settings, const char *id, ame_setting_applier fn, void *user);
/* Invoke a bound action row's applier once (a button press). The callback
 * receives a value of type AME_SETTING_ACTION with a zeroed payload. Returns
 * the callback's code, or -1 for unknown ids, non-action rows, unbound rows
 * and reentry. Actions, headers and spacers hold no value: get/set/export
 * never touch them. */
int ame_settings_trigger(ame_settings *settings, const char *id);
bool ame_settings_default(const ame_settings *settings, const char *id, ame_setting_value *out);
bool ame_settings_applied(const ame_settings *settings, const char *id, ame_setting_value *out);
bool ame_settings_pending(const ame_settings *settings, const char *id, ame_setting_value *out);
bool ame_settings_effective(const ame_settings *settings, const char *id, ame_setting_value *out);
/* Disabled/unbound rows reject edits. Failure does not change pending state. */
bool ame_settings_set(ame_settings *settings, const char *id, const ame_setting_value *value);
/* Best-effort apply: successful dirty entries commit; failed entries stay
 * dirty and do not block later entries. Returns failure count, or -1 for bad
 * arguments/reentry. Revert restores pending from applied, including live
 * settings. Either may allocate when copying strings. */
int ame_settings_apply(ame_settings *settings);
bool ame_settings_revert(ame_settings *settings);
/* Stage declared defaults for all bound/implemented rows, or only rows in an
 * exact named category. NULL means all categories; empty/unknown names fail.
 * An existing empty category succeeds. Unavailable rows are untouched. This
 * is transactional on allocation failure and invokes no appliers or I/O;
 * live values take effect immediately, while non-live values need apply().
 * Dirty flags compare the staged defaults against applied values. */
bool ame_settings_reset(ame_settings *settings, const char *category);
/* Stage defaults for exactly one ordered category, selected by the same index
 * as category_at. Other categories are untouched, even with the same name.
 * An empty category succeeds; invalid index, reentry and allocation failure
 * leave every row unchanged. Other reset semantics are identical to reset(). */
bool ame_settings_reset_category_at(ame_settings *settings, size_t index);

/* Explicit file operations: apply/revert never perform I/O. A zero max_bytes
 * selects the 1 MiB default; otherwise it must fit in an int. Definition files
 * use normal ame_fs read resolution (cwd, pref, packaged asset). */
#define AME_SETTINGS_DEFAULT_FILE_LIMIT ((size_t)1048576)
ame_settings *ame_settings_create_file(const char *path, size_t max_bytes);

/* User values use the WRITE/pref path even on reads, never a cwd asset with
 * the same relative name. Load stages validated values into pending; it does
 * not call appliers or advance applied. Bind supported rows first, load, then
 * apply explicitly. The app must separately establish initial defaults.
 * Unknown, unsupported/unbound and invalid fields are skipped, counted and
 * reported per ID; diagnostic is optional, id/reason are borrowed for that
 * callback only. Whole-file parse/read/limit/allocation failures leave all
 * pending values unchanged. Returns skipped count, -1 on failure, or -2 if
 * the file is missing. Callbacks must not mutate/destroy/reenter the object. */
typedef void (*ame_settings_diagnostic)(const char *id, const char *reason, void *user);
int ame_settings_load_file(ame_settings *settings, const char *path, size_t max_bytes,
                           ame_settings_diagnostic diagnostic, void *user);

/* Stage a [settings] TOML byte span, for example a built-in preset or an
 * imported profile. The caller owns the span and enforces any desired size
 * limit; len must fit in int. Missing keys leave pending unchanged. The same
 * per-field validation/diagnostics and return values as load_file apply,
 * except there is no -2 (no file access). If strict is true, ANY skipped
 * field prevents all changes; false stages valid fields despite skips, as
 * load_file does. Fatal parse/allocation failures are always transactional.
 * No appliers, file writes or browser sync are invoked. A profile is not
 * required to contain every setting; unavailable rows are not implemented. */
int ame_settings_stage_toml(ame_settings *settings, const char *toml, size_t len, bool strict,
                            ame_settings_diagnostic diagnostic, void *user);

/* Encode the same [settings] snapshot as save_file into caller storage, with
 * no explicit allocation or file access. Only applied values of bound/implemented rows
 * are included; dirty pending values are not exported. Rows without a value
 * (action/header/spacer) are never written. On success *length is
 * the byte count excluding the NUL terminator. Pass buffer=NULL, capacity=0
 * to query that count. For output capacity must be greater than *length; an
 * undersized buffer is not modified and *length receives the required count.
 * buffer and length must not overlap each other, the settings object or its
 * borrowed strings. The caller must keep the object and process locale stable
 * between sizing and writing. Invalid arguments and reentrant calls fail. No apply, save or web
 * synchronization is performed. */
bool ame_settings_export_toml(const ame_settings *settings, char *buffer, size_t capacity,
                              size_t *length);

/* Write only applied values of bound/implemented rows to an exclusively
 * created same-directory temp with a per-attempt suffix, close, then replace
 * path. Existing temps are not truncated or removed; up to 128 collisions are
 * skipped, then the write fails. Crashes can leave temps for owner cleanup.
 * Caller serializes writers and keeps the pref path stable. Failed writes/replaces
 * do not deliberately alter the old destination. Callers must serialize
 * competing writes and syncs to the same path. Unknown and unavailable values are lost on rewrite;
 * downgrade is lossy. This function does NOT sync IDBFS or fsync: after success the app must call
 * ame_fs_sync() and await its callback for browser persistence. Native fs_sync is a no-op and this
 * is not power-loss durability. */
bool ame_settings_save_file(const ame_settings *settings, const char *path);
#ifdef __cplusplus
}
#endif
#endif
