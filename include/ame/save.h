/* App-owned versioned save state. No gameplay objects or engine handles are
 * serialized by this interface. Sync after writing is an explicit app step. */
#ifndef AME_SAVE_H
#define AME_SAVE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef struct ame_save_writer ame_save_writer;
typedef struct ame_save_reader ame_save_reader;
/* Borrowed, valid only during the read callback. Do not construct manually. */
typedef struct ame_save_section {
    const void *_table;
    const ame_save_reader *_reader;
    const char *_name;
} ame_save_section;

typedef struct ame_save_desc {
    int version; /* positive; newer file versions are refused */
    /* Callbacks return 0 on success; any other result fails the operation. */
    int (*write)(ame_save_writer *writer, void *user);
    int (*read)(const ame_save_reader *reader, int file_version, void *user);
    size_t max_file_bytes; /* 0 = 1 MiB default; otherwise <= INT_MAX */
} ame_save_desc;
typedef void (*ame_save_diagnostic)(const char *section, const char *key, const char *reason,
                                    void *user);
#define AME_SAVE_DEFAULT_FILE_LIMIT ((size_t)1048576)
#define AME_SAVE_ERROR (-1)
#define AME_SAVE_NOT_FOUND (-2)
#define AME_SAVE_NEWER_VERSION (-3)

/* Both paths are resolved as WRITE/pref paths, including on reads. Write calls
 * the app into an exclusively-created same-directory temp with a unique
 * per-attempt suffix, validates emitted TOML, closes and replaces only on
 * success. Existing temps are never truncated or removed; up to 128 collisions
 * are skipped, then the write fails. A crash can leave temps for the owner to
 * clean up. Caller serializes writers/syncs and keeps pref-path stable.
 * As with the parser and settings, synchronize concurrent locale changes.
 * Returns 0, or AME_SAVE_ERROR. Does NOT fsync or start IDBFS sync. */
int ame_save_write_file(const char *path, const ame_save_desc *desc, void *user);
/* The read callback is invoked only after the entire file parses and its
 * [save].version is validated. It receives older versions for app migration;
 * newer versions return AME_SAVE_NEWER_VERSION without calling it. Missing
 * files return AME_SAVE_NOT_FOUND. The app should read into temporary game
 * state and commit only after its callback succeeds: arbitrary app state
 * cannot be rolled back by this API. Diagnostics are per missing/invalid
 * field (key is NULL for section errors); IDs/reasons and returned strings
 * are borrowed only during callback. */
int ame_save_read_file(const char *path, const ame_save_desc *desc, void *user,
                       ame_save_diagnostic diagnostic, void *diagnostic_user);

/* Section/key names are UTF-8 strings, emitted as quoted single TOML keys.
 * "save" is reserved for the engine's version header. put requires a current
 * section; any failure poisons the write, even if the callback ignores it.
 * Duplicate keys/sections are rejected by validation before replacement. */
bool ame_save_begin_section(ame_save_writer *writer, const char *section);
bool ame_save_put_i(ame_save_writer *writer, const char *key, int64_t value);
bool ame_save_put_f(ame_save_writer *writer, const char *key, double value);
bool ame_save_put_b(ame_save_writer *writer, const char *key, bool value);
bool ame_save_put_str(ame_save_writer *writer, const char *key, const char *value);
bool ame_save_put_vec(ame_save_writer *writer, const char *key, const float *values, size_t count);

/* Enumerate immediate top-level keys or direct section keys without changing
 * them. Count returns -1 for an invalid argument. Key returns NULL for an
 * invalid/out-of-range index or a TOML key containing embedded NUL; callers
 * that protect against unknown data must treat NULL as a failure, not skip it.
 * Empty keys are returned as "". Order is unspecified. Names are borrowed and
 * only valid in the read callback. This is detection, not preservation. */
int ame_save_root_key_count(const ame_save_reader *reader);
const char *ame_save_root_key_at(const ame_save_reader *reader, int index);
int ame_save_sec_key_count(const ame_save_section *section);
const char *ame_save_sec_key_at(const ame_save_section *section, int index);

/* Missing/invalid sections return false and report a diagnostic. The reserved
 * [save] header can be read/enumerated but never written by app callbacks. Getters
 * return the provided default on missing/wrong-type/non-finite data and
 * report per-field diagnostics. Returned strings are borrowed from reader. */
bool ame_save_get_section(const ame_save_reader *reader, const char *name, ame_save_section *out);
int64_t ame_save_sec_get_i(const ame_save_section *section, const char *key, int64_t fallback);
double ame_save_sec_get_f(const ame_save_section *section, const char *key, double fallback);
bool ame_save_sec_get_b(const ame_save_section *section, const char *key, bool fallback);
const char *ame_save_sec_get_str(const ame_save_section *section, const char *key,
                                 const char *fallback);
/* Returns actual element count, copying at most capacity; a NULL output is
 * allowed only when capacity is zero. All elements must be finite and fit in
 * float; validation failure returns -1 without writing any output. */
int ame_save_sec_get_vec(const ame_save_section *section, const char *key, float *out,
                         size_t capacity);
#ifdef __cplusplus
}
#endif
#endif
