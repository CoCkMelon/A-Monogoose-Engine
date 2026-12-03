/* Typed settings data; parsing, state and binding only, not persistence/UI. */
#include "ame/settings.h"
#include "ame/error.h"
#include "internal/toml_private.h"
#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct entry {
    const char *id, *category, *label, *help, *unit;
    ame_setting_type type;
    ame_setting_support requested;
    bool live, bound, has_min, has_max, has_step;
    ame_setting_value min, max, step, def, applied, pending;
    toml_datum_t options;
    ame_setting_applier fn;
    void *user;
    int last_apply_result;
} entry;
struct ame_settings {
    toml_result_t doc;
    entry *entries;
    size_t count;
    bool applying;
};

static bool fail(const char *id, const char *message) {
    ame_set_errorf(AME_ERR_INVALID_ARGUMENT, "settings%s%s: %s", id ? " " : "", id ? id : "",
                   message);
    return false;
}
static bool oom(void) {
    ame_set_error(AME_ERR_OUT_OF_MEMORY, "settings allocation failed");
    return false;
}
static bool is_string_type(ame_setting_type t) {
    return t == AME_SETTING_STRING || t == AME_SETTING_ENUM;
}
static bool string_ok(toml_datum_t d) {
    return d.type == TOML_STRING && d.u.str.len >= 0 && strlen(d.u.s) == (size_t)d.u.str.len;
}
static char *copy_string(const char *s) {
    size_t n = strlen(s);
    if (n == SIZE_MAX)
        return NULL;
    char *p = malloc(n + 1);
    if (p)
        memcpy(p, s, n + 1);
    return p;
}
static void release_value(ame_setting_value *v) {
    if (is_string_type(v->type))
        free((void *)v->as.s);
    v->as.s = NULL;
}
static bool copy_value(ame_setting_value *dst, const ame_setting_value *src) {
    *dst = *src;
    if (is_string_type(src->type)) {
        dst->as.s = copy_string(src->as.s);
        if (!dst->as.s)
            return oom();
    }
    return true;
}
static bool equal_value(const ame_setting_value *a, const ame_setting_value *b) {
    if (a->type != b->type)
        return false;
    switch (a->type) {
    case AME_SETTING_BOOL:
        return a->as.b == b->as.b;
    case AME_SETTING_INT:
        return a->as.i == b->as.i;
    case AME_SETTING_FLOAT:
        return a->as.f == b->as.f;
    case AME_SETTING_STRING:
    case AME_SETTING_ENUM:
        return strcmp(a->as.s, b->as.s) == 0;
    }
    return false;
}
static bool dirty(const entry *e) {
    return !equal_value(&e->pending, &e->applied);
}
static ame_setting_support support(const entry *e) {
    return e->requested == AME_SETTING_IMPLEMENTED && !e->bound ? AME_SETTING_NOT_IMPLEMENTED
                                                                : e->requested;
}
static entry *find(const ame_settings *s, const char *id) {
    if (!s || !id || !*id) {
        fail(NULL, "missing object or id");
        return NULL;
    }
    for (size_t i = 0; i < s->count; ++i)
        if (!strcmp(s->entries[i].id, id))
            return &s->entries[i];
    fail(id, "unknown id");
    return NULL;
}
static bool get_string(toml_datum_t tab, const char *key, const char **out, bool required) {
    toml_datum_t d = toml_get(tab, key);
    if (d.type == TOML_UNKNOWN && !required) {
        *out = NULL;
        return true;
    }
    if (!string_ok(d) || (required && !d.u.str.len))
        return fail(NULL, key);
    *out = d.u.s;
    return true;
}
static bool datum_value(toml_datum_t d, ame_setting_type type, ame_setting_value *out) {
    out->type = type;
    switch (type) {
    case AME_SETTING_BOOL:
        if (d.type != TOML_BOOLEAN)
            return false;
        out->as.b = d.u.boolean;
        return true;
    case AME_SETTING_INT:
        if (d.type != TOML_INT64)
            return false;
        out->as.i = d.u.int64;
        return true;
    case AME_SETTING_FLOAT:
        if (d.type != TOML_FP64 || !isfinite(d.u.fp64))
            return false;
        out->as.f = d.u.fp64;
        return true;
    case AME_SETTING_STRING:
    case AME_SETTING_ENUM:
        if (!string_ok(d))
            return false;
        out->as.s = d.u.s;
        return true;
    }
    return false;
}
/* Settings strings may later be serialized as TOML, which requires UTF-8. */
static bool valid_utf8(const char *s) {
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        unsigned char a = *p++;
        if (a < 0x80)
            continue;
        unsigned char b = *p;
        if (!b)
            return false;
        ++p;
        if (a >= 0xc2 && a <= 0xdf) {
            if ((b & 0xc0) != 0x80)
                return false;
            continue;
        }
        if ((b & 0xc0) != 0x80 || (a == 0xe0 && b < 0xa0) || (a == 0xed && b >= 0xa0) ||
            (a == 0xf0 && b < 0x90) || (a == 0xf4 && b >= 0x90))
            return false;
        unsigned char c = *p;
        if (!c || (c & 0xc0) != 0x80)
            return false;
        ++p;
        if (a >= 0xe0 && a <= 0xef)
            continue;
        if (a < 0xf0 || a > 0xf4)
            return false;
        unsigned char d = *p;
        if (!d || (d & 0xc0) != 0x80)
            return false;
        ++p;
    }
    return true;
}
static bool valid_value(const entry *e, const ame_setting_value *v) {
    if (!v || v->type != e->type)
        return fail(e->id, "wrong value type");
    if (e->type == AME_SETTING_INT) {
        if ((e->has_min && v->as.i < e->min.as.i) || (e->has_max && v->as.i > e->max.as.i))
            return fail(e->id, "integer outside range");
    } else if (e->type == AME_SETTING_FLOAT) {
        if (!isfinite(v->as.f) || (e->has_min && v->as.f < e->min.as.f) ||
            (e->has_max && v->as.f > e->max.as.f))
            return fail(e->id, "float outside range or non-finite");
    } else if (is_string_type(e->type)) {
        if (!v->as.s || !valid_utf8(v->as.s))
            return fail(e->id, "NULL or invalid UTF-8 string");
        if (e->type == AME_SETTING_ENUM) {
            for (int i = 0; i < e->options.u.arr.size; ++i)
                if (!strcmp(v->as.s, e->options.u.arr.elem[i].u.s))
                    return true;
            return fail(e->id, "value is not an enum option");
        }
    }
    return true;
}
static bool numeric_field(entry *e, toml_datum_t tab, const char *key, bool *present,
                          ame_setting_value *out) {
    toml_datum_t d = toml_get(tab, key);
    *present = d.type != TOML_UNKNOWN;
    if (!*present)
        return true;
    if ((e->type != AME_SETTING_INT && e->type != AME_SETTING_FLOAT) ||
        !datum_value(d, e->type, out))
        return fail(e->id, key);
    return true;
}
static bool init_entry(entry *e, toml_datum_t tab, const char *category) {
    const char *type, *state = NULL;
    e->category = category;
    if (tab.type != TOML_TABLE)
        return fail(NULL, "setting must be a table");
    if (!get_string(tab, "id", &e->id, true) || !get_string(tab, "label", &e->label, true) ||
        !get_string(tab, "type", &type, true) || !get_string(tab, "support", &state, false) ||
        !get_string(tab, "help", &e->help, false) || !get_string(tab, "unit", &e->unit, false))
        return false;
    if (!strcmp(type, "bool"))
        e->type = AME_SETTING_BOOL;
    else if (!strcmp(type, "int"))
        e->type = AME_SETTING_INT;
    else if (!strcmp(type, "float"))
        e->type = AME_SETTING_FLOAT;
    else if (!strcmp(type, "string"))
        e->type = AME_SETTING_STRING;
    else if (!strcmp(type, "enum"))
        e->type = AME_SETTING_ENUM;
    else
        return fail(e->id, "unsupported definition type");
    if (!state || !strcmp(state, "not_implemented"))
        e->requested = AME_SETTING_NOT_IMPLEMENTED;
    else if (!strcmp(state, "supported") || !strcmp(state, "implemented"))
        e->requested = AME_SETTING_IMPLEMENTED;
    else if (!strcmp(state, "unsupported_build"))
        e->requested = AME_SETTING_UNSUPPORTED_BUILD;
    else if (!strcmp(state, "hidden"))
        e->requested = AME_SETTING_HIDDEN;
    else
        return fail(e->id, "invalid support state");
    toml_datum_t d = toml_get(tab, "live");
    if (d.type != TOML_UNKNOWN && d.type != TOML_BOOLEAN)
        return fail(e->id, "live must be boolean");
    e->live = d.type == TOML_BOOLEAN && d.u.boolean;
    if (!numeric_field(e, tab, "min", &e->has_min, &e->min) ||
        !numeric_field(e, tab, "max", &e->has_max, &e->max) ||
        !numeric_field(e, tab, "step", &e->has_step, &e->step))
        return false;
    if (e->type == AME_SETTING_INT) {
        if ((e->has_min && e->has_max && e->min.as.i > e->max.as.i) ||
            (e->has_step && e->step.as.i <= 0))
            return fail(e->id, "invalid range or step");
    } else if (e->type == AME_SETTING_FLOAT) {
        if ((e->has_min && e->has_max && e->min.as.f > e->max.as.f) ||
            (e->has_step && e->step.as.f <= 0))
            return fail(e->id, "invalid range or step");
    }
    e->options = toml_get(tab, "options");
    if (e->type == AME_SETTING_ENUM) {
        if (e->options.type != TOML_ARRAY || e->options.u.arr.size <= 0)
            return fail(e->id, "enum needs options");
        for (int i = 0; i < e->options.u.arr.size; ++i) {
            toml_datum_t x = e->options.u.arr.elem[i];
            if (!string_ok(x))
                return fail(e->id, "enum options must be strings without NUL");
            for (int j = 0; j < i; ++j)
                if (!strcmp(x.u.s, e->options.u.arr.elem[j].u.s))
                    return fail(e->id, "duplicate enum option");
        }
    } else if (e->options.type != TOML_UNKNOWN)
        return fail(e->id, "options only allowed for enum");
    ame_setting_value v = {0};
    if (!datum_value(toml_get(tab, "default"), e->type, &v))
        return fail(e->id, "default has wrong type");
    if (!valid_value(e, &v))
        return false;
    if (!copy_value(&e->def, &v) || !copy_value(&e->applied, &v) || !copy_value(&e->pending, &v))
        return false;
    return true;
}
void ame_settings_destroy(ame_settings *s) {
    if (!s)
        return;
    if (s->applying) {
        fail(NULL, "destroy during apply");
        return;
    }
    for (size_t i = 0; i < s->count; ++i) {
        release_value(&s->entries[i].def);
        release_value(&s->entries[i].applied);
        release_value(&s->entries[i].pending);
    }
    free(s->entries);
    toml_free(s->doc);
    free(s);
}
ame_settings *ame_settings_create(const char *text, size_t len) {
    if (!text || len > INT_MAX) {
        fail(NULL, "invalid definition span");
        return NULL;
    }
    ame_settings *s = calloc(1, sizeof *s);
    if (!s) {
        oom();
        return NULL;
    }
    s->doc = toml_parse(text, (int)len);
    if (!s->doc.ok) {
        ame_set_errorf(AME_ERR_INVALID_ARGUMENT, "settings TOML: %s", s->doc.errmsg);
        ame_settings_destroy(s);
        return NULL;
    }
    toml_datum_t cats = toml_get(s->doc.toptab, "category");
    if (cats.type != TOML_ARRAY) {
        fail(NULL, "category must be an array of tables");
        ame_settings_destroy(s);
        return NULL;
    }
    size_t count = 0;
    for (int c = 0; c < cats.u.arr.size; ++c) {
        toml_datum_t cat = cats.u.arr.elem[c];
        const char *name;
        if (cat.type != TOML_TABLE) {
            fail(NULL, "category must contain tables");
            ame_settings_destroy(s);
            return NULL;
        }
        if (!get_string(cat, "name", &name, true)) {
            ame_settings_destroy(s);
            return NULL;
        }
        toml_datum_t arr = toml_get(cat, "setting");
        if (arr.type == TOML_UNKNOWN)
            continue;
        if (arr.type != TOML_ARRAY || (size_t)arr.u.arr.size > SIZE_MAX - count) {
            fail(name, "setting must be an array of tables");
            ame_settings_destroy(s);
            return NULL;
        }
        count += (size_t)arr.u.arr.size;
    }
    if (count > INT_MAX || count > SIZE_MAX / sizeof(entry)) {
        fail(NULL, "too many settings");
        ame_settings_destroy(s);
        return NULL;
    }
    if (count && !(s->entries = calloc(count, sizeof(entry)))) {
        oom();
        ame_settings_destroy(s);
        return NULL;
    }
    for (int c = 0; c < cats.u.arr.size; ++c) {
        toml_datum_t cat = cats.u.arr.elem[c], arr = toml_get(cat, "setting");
        const char *name = toml_get(cat, "name").u.s;
        if (arr.type == TOML_UNKNOWN)
            continue;
        for (int i = 0; i < arr.u.arr.size; ++i) {
            entry *e = &s->entries[s->count++];
            if (!init_entry(e, arr.u.arr.elem[i], name)) {
                ame_settings_destroy(s);
                return NULL;
            }
            for (size_t j = 0; j + 1 < s->count; ++j)
                if (!strcmp(e->id, s->entries[j].id)) {
                    fail(e->id, "duplicate id");
                    ame_settings_destroy(s);
                    return NULL;
                }
        }
    }
    return s;
}
size_t ame_settings_count(const ame_settings *s) {
    return s ? s->count : 0;
}
bool ame_settings_info_at(const ame_settings *s, size_t index, ame_setting_info *out) {
    if (!s || !out || index >= s->count)
        return fail(NULL, "invalid info index or output");
    const entry *e = &s->entries[index];
    *out = (ame_setting_info){.id = e->id,
                              .category = e->category,
                              .label = e->label,
                              .help = e->help,
                              .unit = e->unit,
                              .type = e->type,
                              .support = support(e),
                              .live = e->live,
                              .dirty = dirty(e),
                              .has_min = e->has_min,
                              .has_max = e->has_max,
                              .has_step = e->has_step,
                              .min = e->min,
                              .max = e->max,
                              .step = e->step,
                              .option_count =
                                  e->type == AME_SETTING_ENUM ? (size_t)e->options.u.arr.size : 0,
                              .last_apply_result = e->last_apply_result};
    return true;
}
const char *ame_settings_option_at(const ame_settings *s, const char *id, size_t i) {
    entry *e = find(s, id);
    if (!e)
        return NULL;
    if (e->type != AME_SETTING_ENUM || i >= (size_t)e->options.u.arr.size) {
        fail(id, "invalid option index");
        return NULL;
    }
    return e->options.u.arr.elem[i].u.s;
}
bool ame_settings_bind(ame_settings *s, const char *id, ame_setting_applier fn, void *user) {
    entry *e = find(s, id);
    if (!e)
        return false;
    if (s->applying)
        return fail(id, "mutation during apply");
    if (e->requested != AME_SETTING_IMPLEMENTED || (e->live ? fn != NULL : fn == NULL))
        return fail(id, "unsupported row or wrong applier for live mode");
    e->fn = fn;
    e->user = user;
    e->bound = true;
    return true;
}
static bool get_value(const ame_settings *s, const char *id, ame_setting_value *out, int which) {
    if (!out)
        return fail(id, "missing output");
    entry *e = find(s, id);
    if (!e)
        return false;
    if (which == 0)
        *out = e->def;
    else if (which == 1)
        *out = e->applied;
    else if (which == 2 || e->live)
        *out = e->pending;
    else
        *out = e->applied;
    return true;
}
bool ame_settings_default(const ame_settings *s, const char *id, ame_setting_value *out) {
    return get_value(s, id, out, 0);
}
bool ame_settings_applied(const ame_settings *s, const char *id, ame_setting_value *out) {
    return get_value(s, id, out, 1);
}
bool ame_settings_pending(const ame_settings *s, const char *id, ame_setting_value *out) {
    return get_value(s, id, out, 2);
}
bool ame_settings_effective(const ame_settings *s, const char *id, ame_setting_value *out) {
    return get_value(s, id, out, 3);
}
bool ame_settings_set(ame_settings *s, const char *id, const ame_setting_value *v) {
    entry *e = find(s, id);
    if (!e)
        return false;
    if (s->applying)
        return fail(id, "mutation during apply");
    if (support(e) != AME_SETTING_IMPLEMENTED)
        return fail(id, "setting is not implemented");
    if (!valid_value(e, v))
        return false;
    ame_setting_value next;
    if (!copy_value(&next, v))
        return false;
    release_value(&e->pending);
    e->pending = next;
    return true;
}
int ame_settings_apply(ame_settings *s) {
    if (!s || s->applying) {
        fail(NULL, "invalid object or reentrant apply");
        return -1;
    }
    s->applying = true;
    int failed = 0;
    for (size_t i = 0; i < s->count; ++i) {
        entry *e = &s->entries[i];
        if (!dirty(e))
            continue;
        ame_setting_value next;
        if (!copy_value(&next, &e->pending)) {
            e->last_apply_result = -1;
            ++failed;
            continue;
        }
        int result = e->live ? 0 : e->fn(e->id, &e->pending, e->user);
        if (result) {
            release_value(&next);
            e->last_apply_result = result;
            ++failed;
            ame_set_errorf(AME_ERR_PLATFORM, "settings applier %s failed (%d)", e->id, result);
            continue;
        }
        release_value(&e->applied);
        e->applied = next;
        e->last_apply_result = 0;
    }
    s->applying = false;
    return failed;
}
bool ame_settings_revert(ame_settings *s) {
    if (!s || s->applying)
        return fail(NULL, "invalid object or mutation during apply");
    if (!s->count)
        return true;
    ame_setting_value *next = calloc(s->count, sizeof *next);
    if (!next)
        return oom();
    size_t i = 0;
    for (; i < s->count; ++i)
        if (!copy_value(&next[i], &s->entries[i].applied))
            break;
    if (i != s->count) {
        for (size_t j = 0; j < i; ++j)
            release_value(&next[j]);
        free(next);
        return false;
    }
    for (i = 0; i < s->count; ++i) {
        release_value(&s->entries[i].pending);
        s->entries[i].pending = next[i];
    }
    free(next);
    return true;
}
