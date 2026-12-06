#include "ame/save.h"
#include "ame/error.h"
#include "ame/fs.h"
#include "internal/persist.h"
#include "internal/toml_private.h"
#include <float.h>
#include <limits.h>
#include <math.h>
#include <stdlib.h>

struct ame_save_writer {
    FILE *file;
    bool failed, in_section;
};
struct ame_save_reader {
    toml_datum_t root;
    ame_save_diagnostic diagnostic;
    void *user;
};
static int fail(const char *message) {
    ame_set_errorf(AME_ERR_INVALID_ARGUMENT, "save: %s", message);
    return AME_SAVE_ERROR;
}
static size_t file_limit(const ame_save_desc *desc) {
    return desc->max_file_bytes ? desc->max_file_bytes : AME_SAVE_DEFAULT_FILE_LIMIT;
}
static bool valid_name(const char *name) { return name && *name && ame_persist_valid_utf8(name); }
static bool emitted(ame_save_writer *w, bool ok) {
    if (!ok || ferror(w->file))
        w->failed = true;
    return !w->failed;
}
static bool key_prefix(ame_save_writer *w, const char *key) {
    if (!w)
        return false;
    if (w->failed || !w->in_section || !valid_name(key)) {
        w->failed = true;
        return false;
    }
    ame_persist_write_quoted(w->file, key);
    return emitted(w, fputs(" = ", w->file) >= 0);
}
bool ame_save_begin_section(ame_save_writer *w, const char *name) {
    if (!w)
        return false;
    if (w->failed || !valid_name(name) || !strcmp(name, "save")) {
        w->failed = true;
        return false;
    }
    FILE *f = w->file;
    fputc('[', f);
    ame_persist_write_quoted(f, name);
    fputs("]\n", f);
    w->in_section = true;
    return emitted(w, true);
}
bool ame_save_put_i(ame_save_writer *w, const char *key, int64_t v) {
    return key_prefix(w, key) && emitted(w, fprintf(w->file, "%lld\n", (long long)v) >= 0);
}
bool ame_save_put_b(ame_save_writer *w, const char *key, bool v) {
    return key_prefix(w, key) && emitted(w, fputs(v ? "true\n" : "false\n", w->file) >= 0);
}
bool ame_save_put_f(ame_save_writer *w, const char *key, double v) {
    if (!w)
        return false;
    if (!isfinite(v)) {
        w->failed = true;
        return false;
    }
    return key_prefix(w, key) &&
           emitted(w, ame_persist_write_float(w->file, v) && fputc('\n', w->file) != EOF);
}
bool ame_save_put_str(ame_save_writer *w, const char *key, const char *v) {
    if (!w)
        return false;
    if (!v || !ame_persist_valid_utf8(v)) {
        w->failed = true;
        return false;
    }
    if (!key_prefix(w, key))
        return false;
    ame_persist_write_quoted(w->file, v);
    return emitted(w, fputc('\n', w->file) != EOF);
}
bool ame_save_put_vec(ame_save_writer *w, const char *key, const float *values, size_t count) {
    if (!w)
        return false;
    if ((!values && count) || count > INT_MAX) {
        w->failed = true;
        return false;
    }
    for (size_t i = 0; i < count; i++)
        if (!isfinite(values[i])) {
            w->failed = true;
            return false;
        }
    if (!key_prefix(w, key))
        return false;
    bool ok = fputc('[', w->file) != EOF;
    for (size_t i = 0; i < count && ok; i++)
        ok = (!i || fputs(", ", w->file) >= 0) && ame_persist_write_float(w->file, values[i]);
    return emitted(w, ok && fputs("]\n", w->file) >= 0);
}
static int read_document(FILE *f, size_t limit, toml_result_t *out) {
    char *buf = malloc(limit + 1);
    if (!buf) {
        fclose(f);
        ame_set_error(AME_ERR_OUT_OF_MEMORY, "save allocation failed");
        return -1;
    }
    size_t n = fread(buf, 1, limit + 1, f);
    bool bad = ferror(f) != 0 || n > limit;
    if (fclose(f) != 0)
        bad = true;
    if (bad) {
        free(buf);
        return fail("read failed or file exceeds size limit");
    }
    *out = toml_parse(buf, (int)n);
    free(buf);
    if (!out->ok) {
        ame_set_errorf(AME_ERR_INVALID_ARGUMENT, "save TOML: %s", out->errmsg);
        toml_free(*out);
        return -1;
    }
    return 0;
}
/* Look up an exact single key, not a dotted path or a NUL-containing alias. */
static const toml_datum_t *lookup(const toml_datum_t *tab, const char *key) {
    if (!tab || tab->type != TOML_TABLE || !key)
        return NULL;
    size_t n = strlen(key);
    for (int i = 0; i < tab->u.tab.size; i++)
        if (tab->u.tab.len[i] >= 0 && (size_t)tab->u.tab.len[i] == n &&
            !memcmp(tab->u.tab.key[i], key, n))
            return &tab->u.tab.value[i];
    return NULL;
}
static bool version_of(toml_datum_t *root, int64_t *version) {
    const toml_datum_t *s = lookup(root, "save"), *v = lookup(s, "version");
    if (!v || v->type != TOML_INT64 || v->u.int64 < 1)
        return false;
    *version = v->u.int64;
    return true;
}
int ame_save_write_file(const char *path, const ame_save_desc *desc, void *user) {
    if (!path || !*path || !desc || desc->version < 1 || !desc->write || file_limit(desc) > INT_MAX)
        return fail("invalid write arguments");
    char raw[1024], tmp[1024];
    /* NO ame_fs_write_path() HERE. It used to resolve `path` into a `dst` that
     * was then never read - but the call is not inert: it also runs mkpath()
     * on the parent, so "remove the unused variable" and "remove the call"
     * are not the same change. It is safe to drop only because
     * ame_persist_open_temp() resolves the same path itself (persist.h:124
     * calls ame_fs_write_path on the temp name, which has the same parent and
     * therefore creates the same directory). The validation still happens, it
     * just happens once, where the file is actually opened. */
    FILE *f = ame_persist_open_temp(path, raw, sizeof raw, tmp, sizeof tmp);
    if (!f) {
        int err = errno;
        ame_set_errorf(AME_ERR_FILE_OPEN, "save temp for %s (errno %d)", path, err);
        return -1;
    }
    ame_save_writer w = {.file = f};
    if (fprintf(f, "[save]\nversion = %d\n", desc->version) < 0)
        w.failed = true;
    int app = desc->write(&w, user);
    bool ok = !w.failed && app == 0 && !ferror(f);
    if (fflush(f) != 0)
        ok = false;
    if (fclose(f) != 0)
        ok = false;
    if (ok) {
        f = fopen(tmp, "rb");
        toml_result_t parsed;
        if (!f)
            ok = false;
        else if (read_document(f, file_limit(desc), &parsed) != 0)
            ok = false;
        else {
            int64_t v;
            ok = version_of(&parsed.toptab, &v) && v == desc->version;
            toml_free(parsed);
        }
    }
    if (!ok) {
        remove(tmp);
        return fail("write callback, output validation or file write failed");
    }
    if (ame_fs_replace_file(raw, path) != 0) {
        remove(tmp);
        return fail("file replacement failed");
    }
    return 0;
}
int ame_save_read_file(const char *path, const ame_save_desc *desc, void *user,
                       ame_save_diagnostic diagnostic, void *diagnostic_user) {
    if (!path || !*path || !desc || desc->version < 1 || !desc->read || file_limit(desc) > INT_MAX)
        return fail("invalid read arguments");
    char resolved[1024];
    if (!ame_fs_write_path(path, resolved, sizeof resolved))
        return fail("invalid input path");
    errno = 0;
    FILE *f = fopen(resolved, "rb");
    if (!f) {
        int missing = errno == ENOENT;
        ame_set_errorf(AME_ERR_FILE_OPEN, "save file: %s", resolved);
        return missing ? AME_SAVE_NOT_FOUND : AME_SAVE_ERROR;
    }
    toml_result_t parsed;
    if (read_document(f, file_limit(desc), &parsed) != 0)
        return -1;
    int64_t version;
    if (!version_of(&parsed.toptab, &version)) {
        toml_free(parsed);
        return fail("missing or invalid [save].version");
    }
    if (version > desc->version) {
        toml_free(parsed);
        ame_set_errorf(AME_ERR_INVALID_ARGUMENT, "save version %lld is newer than supported %d",
                       (long long)version, desc->version);
        return AME_SAVE_NEWER_VERSION;
    }
    ame_save_reader reader = {
        .root = parsed.toptab, .diagnostic = diagnostic, .user = diagnostic_user};
    int result = desc->read(&reader, (int)version, user);
    toml_free(parsed);
    if (result)
        return fail("read callback failed");
    return 0;
}
static void report(const ame_save_reader *r, const char *section, const char *key,
                   const char *reason) {
    if (r && r->diagnostic)
        r->diagnostic(section, key, reason, r->user);
}
bool ame_save_get_section(const ame_save_reader *r, const char *name, ame_save_section *out) {
    if (!r || !out || !valid_name(name))
        return false;
    const toml_datum_t *d = lookup(&r->root, name);
    if (!d || d->type != TOML_TABLE) {
        report(r, name, NULL, "missing or invalid section");
        return false;
    }
    out->_table = d;
    out->_reader = r;
    out->_name = name;
    return true;
}
static int table_count(const toml_datum_t *t) {
    return t && t->type == TOML_TABLE ? t->u.tab.size : -1;
}
static const char *table_key_at(const toml_datum_t *t, int index) {
    int count = table_count(t);
    if (index < 0 || index >= count)
        return NULL;
    const char *key = t->u.tab.key[index];
    int len = t->u.tab.len[index];
    if (!key || len < 0 || strlen(key) != (size_t)len)
        return NULL; /* embedded NUL cannot be represented by this API */
    return key;
}
int ame_save_root_key_count(const ame_save_reader *r) {
    return r ? table_count(&r->root) : -1;
}
const char *ame_save_root_key_at(const ame_save_reader *r, int index) {
    return r ? table_key_at(&r->root, index) : NULL;
}
int ame_save_sec_key_count(const ame_save_section *s) {
    return s && s->_reader ? table_count(s->_table) : -1;
}
const char *ame_save_sec_key_at(const ame_save_section *s, int index) {
    return s && s->_reader ? table_key_at(s->_table, index) : NULL;
}
static const toml_datum_t *field(const ame_save_section *s, const char *key, toml_type_t type) {
    if (!s || !s->_reader || !valid_name(key))
        return NULL;
    const toml_datum_t *d = lookup(s->_table, key);
    if (!d || d->type != type) {
        report(s->_reader, s->_name, key, "missing or invalid field");
        return NULL;
    }
    return d;
}
int64_t ame_save_sec_get_i(const ame_save_section *s, const char *key, int64_t fallback) {
    const toml_datum_t *d = field(s, key, TOML_INT64);
    return d ? d->u.int64 : fallback;
}
bool ame_save_sec_get_b(const ame_save_section *s, const char *key, bool fallback) {
    const toml_datum_t *d = field(s, key, TOML_BOOLEAN);
    return d ? d->u.boolean : fallback;
}
double ame_save_sec_get_f(const ame_save_section *s, const char *key, double fallback) {
    const toml_datum_t *d = field(s, key, TOML_FP64);
    if (!d)
        return fallback;
    if (!isfinite(d->u.fp64)) {
        report(s->_reader, s->_name, key, "non-finite float");
        return fallback;
    }
    return d->u.fp64;
}
const char *ame_save_sec_get_str(const ame_save_section *s, const char *key, const char *fallback) {
    const toml_datum_t *d = field(s, key, TOML_STRING);
    if (!d)
        return fallback;
    if (d->u.str.len < 0 || strlen(d->u.s) != (size_t)d->u.str.len) {
        report(s->_reader, s->_name, key, "NUL in string");
        return fallback;
    }
    return d->u.s;
}
int ame_save_sec_get_vec(const ame_save_section *s, const char *key, float *out, size_t capacity) {
    if (!out && capacity)
        return -1;
    const toml_datum_t *d = field(s, key, TOML_ARRAY);
    if (!d)
        return -1;
    for (int i = 0; i < d->u.arr.size; i++) {
        toml_datum_t v = d->u.arr.elem[i];
        double n = v.type == TOML_INT64 ? (double)v.u.int64 : v.type == TOML_FP64 ? v.u.fp64 : NAN;
        if (!isfinite(n) || fabs(n) > FLT_MAX) {
            report(s->_reader, s->_name, key, "invalid vector element");
            return -1;
        }
    }
    for (int i = 0; i < d->u.arr.size && (size_t)i < capacity; i++) {
        toml_datum_t v = d->u.arr.elem[i];
        out[i] = (float)(v.type == TOML_INT64 ? (double)v.u.int64 : v.u.fp64);
    }
    return d->u.arr.size;
}
