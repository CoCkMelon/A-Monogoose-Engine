/* Typed settings data; parsing, state and binding only, not persistence/UI. */
#include "ame/settings.h"
#include "ame/error.h"
#include "ame/fs.h"
#include "internal/toml_private.h"
#include "internal/persist.h"
#include <errno.h>
#include <float.h>
#include <limits.h>
#include <locale.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#endif

typedef struct entry {
    const char *id, *category, *label, *help, *unit, *group, *kind;
    ame_setting_type type;
    ame_setting_support requested;
    bool live, bound, has_min, has_max, has_step;
    ame_setting_value min, max, step, def, applied, pending;
    toml_datum_t options, keywords, sub;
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
    return t == AME_SETTING_STRING || t == AME_SETTING_ENUM || t == AME_SETTING_COLOR ||
           t == AME_SETTING_DEVICE;
}
/* action/header/spacer rows exist to be rendered and (actions) triggered; they
 * hold no value, so get/set/export/reset-value paths skip or reject them. */
static bool type_has_value(ame_setting_type t) {
    return t != AME_SETTING_ACTION && t != AME_SETTING_HEADER && t != AME_SETTING_SPACER;
}
static bool color_ok(const char *s) {
    size_t n;
    if (!s || s[0] != '#')
        return false;
    n = strlen(s + 1);
    if (n != 6 && n != 8)
        return false;
    for (size_t i = 1; i <= n; ++i) {
        char c = s[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')))
            return false;
    }
    return true;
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
        /* Preserve signed zero through edit/apply/persistence. */
        return a->as.f == b->as.f && (a->as.f != 0.0 || !!signbit(a->as.f) == !!signbit(b->as.f));
    case AME_SETTING_STRING:
    case AME_SETTING_ENUM:
    case AME_SETTING_COLOR:
    case AME_SETTING_DEVICE:
        return strcmp(a->as.s, b->as.s) == 0;
    case AME_SETTING_ACTION:
    case AME_SETTING_HEADER:
    case AME_SETTING_SPACER:
        return true; /* value-less rows are never dirty */
    }
    return false;
}
static bool dirty(const entry *e) {
    return !equal_value(&e->pending, &e->applied);
}
static ame_setting_support support(const entry *e) {
    if (!type_has_value(e->type) && e->type != AME_SETTING_ACTION)
        return e->requested; /* dividers need no applier to stand as declared */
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
    case AME_SETTING_COLOR:
    case AME_SETTING_DEVICE:
        if (!string_ok(d))
            return false;
        out->as.s = d.u.s;
        return true;
    case AME_SETTING_ACTION:
    case AME_SETTING_HEADER:
    case AME_SETTING_SPACER:
        return false;
    }
    return false;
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
        if (!v->as.s || !ame_persist_valid_utf8(v->as.s))
            return fail(e->id, "NULL or invalid UTF-8 string");
        if (e->type == AME_SETTING_ENUM) {
            for (int i = 0; i < e->options.u.arr.size; ++i)
                if (!strcmp(v->as.s, e->options.u.arr.elem[i].u.s))
                    return true;
            return fail(e->id, "value is not an enum option");
        }
        if (e->type == AME_SETTING_COLOR && !color_ok(v->as.s))
            return fail(e->id, "color must be #RRGGBB or #RRGGBBAA");
        if (e->type == AME_SETTING_DEVICE && !v->as.s[0])
            return fail(e->id, "device name must not be empty");
    } else if (!type_has_value(e->type)) {
        return fail(e->id, "setting has no value");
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
        !get_string(tab, "help", &e->help, false) || !get_string(tab, "unit", &e->unit, false) ||
        !get_string(tab, "group", &e->group, false))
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
    else if (!strcmp(type, "color"))
        e->type = AME_SETTING_COLOR;
    else if (!strcmp(type, "device"))
        e->type = AME_SETTING_DEVICE;
    else if (!strcmp(type, "action"))
        e->type = AME_SETTING_ACTION;
    else if (!strcmp(type, "header"))
        e->type = AME_SETTING_HEADER;
    else if (!strcmp(type, "spacer"))
        e->type = AME_SETTING_SPACER;
    else
        return fail(e->id, "unsupported definition type");
    if (!get_string(tab, "kind", &e->kind, e->type == AME_SETTING_DEVICE))
        return false;
    if (e->type != AME_SETTING_DEVICE && e->kind)
        return fail(e->id, "kind only allowed for device");
    if (e->type == AME_SETTING_DEVICE && e->kind && strcmp(e->kind, "input_device") &&
        strcmp(e->kind, "audio_output") && strcmp(e->kind, "audio_input"))
        return fail(e->id, "kind must be input_device, audio_output or audio_input");
    e->sub = toml_get(tab, "sub");
    if (e->sub.type != TOML_UNKNOWN) {
        if (e->type != AME_SETTING_DEVICE)
            return fail(e->id, "sub only allowed for device");
        if (e->sub.type != TOML_ARRAY)
            return fail(e->id, "sub must be an array of ids");
        for (int i = 0; i < e->sub.u.arr.size; ++i) {
            toml_datum_t x = e->sub.u.arr.elem[i];
            if (!string_ok(x) || !x.u.str.len)
                return fail(e->id, "sub ids must be non-empty strings");
            for (int j = 0; j < i; ++j)
                if (!strcmp(x.u.s, e->sub.u.arr.elem[j].u.s))
                    return fail(e->id, "duplicate sub id");
        }
    }
    if (!type_has_value(e->type)) {
        toml_datum_t dv = toml_get(tab, "default"), lv = toml_get(tab, "live");
        if (dv.type != TOML_UNKNOWN)
            return fail(e->id, "value-less row must not declare default");
        if (lv.type != TOML_UNKNOWN)
            return fail(e->id, "value-less row must not declare live");
        if (e->unit)
            return fail(e->id, "value-less row must not declare unit");
    }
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
    e->keywords = toml_get(tab, "keywords");
    if (e->keywords.type != TOML_UNKNOWN) {
        if (e->keywords.type != TOML_ARRAY)
            return fail(e->id, "keywords must be an array of strings");
        for (int i = 0; i < e->keywords.u.arr.size; ++i)
            if (!string_ok(e->keywords.u.arr.elem[i]))
                return fail(e->id, "keywords must be strings without NUL");
    }
    ame_setting_value v = {.type = e->type};
    if (type_has_value(e->type)) {
        if (!datum_value(toml_get(tab, "default"), e->type, &v))
            return fail(e->id, "default has wrong type");
        if (!valid_value(e, &v))
            return false;
    }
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
        const char *name, *label;
        if (cat.type != TOML_TABLE) {
            fail(NULL, "category must contain tables");
            ame_settings_destroy(s);
            return NULL;
        }
        if (!get_string(cat, "name", &name, true) ||
            !get_string(cat, "label", &label, false)) {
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
    /* sub ids may forward-reference rows, so they resolve only now: each must
     * name a valued, non-device row of this catalog. */
    for (size_t i = 0; i < s->count; ++i) {
        entry *e = &s->entries[i];
        if (e->sub.type != TOML_ARRAY)
            continue;
        for (int k = 0; k < e->sub.u.arr.size; ++k) {
            const char *want = e->sub.u.arr.elem[k].u.s;
            entry *target = NULL;
            for (size_t j = 0; j < s->count; ++j)
                if (!strcmp(s->entries[j].id, want)) {
                    target = &s->entries[j];
                    break;
                }
            if (!target) {
                fail(e->id, "sub id not in catalog");
                ame_settings_destroy(s);
                return NULL;
            }
            if (!type_has_value(target->type) || target->type == AME_SETTING_DEVICE) {
                fail(e->id, "sub id must be a valued non-device row");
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
size_t ame_settings_category_count(const ame_settings *s) {
    if (!s)
        return 0;
    toml_datum_t cats = toml_get(s->doc.toptab, "category");
    return (size_t)cats.u.arr.size;
}
bool ame_settings_category_at(const ame_settings *s, size_t index, ame_setting_category *out) {
    if (!s || !out || index >= ame_settings_category_count(s))
        return fail(NULL, "invalid category index or output");
    toml_datum_t cats = toml_get(s->doc.toptab, "category");
    size_t first = 0;
    for (size_t i = 0; i < index; ++i) {
        toml_datum_t arr = toml_get(cats.u.arr.elem[i], "setting");
        if (arr.type == TOML_ARRAY)
            first += (size_t)arr.u.arr.size;
    }
    toml_datum_t cat = cats.u.arr.elem[index];
    toml_datum_t name = toml_get(cat, "name"), label = toml_get(cat, "label");
    toml_datum_t arr = toml_get(cat, "setting");
    *out = (ame_setting_category){.name = name.u.s,
                                  .label = label.type == TOML_STRING ? label.u.s : name.u.s,
                                  .first = first,
                                  .count = arr.type == TOML_ARRAY ? (size_t)arr.u.arr.size : 0};
    return true;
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
                              .group = e->group,
                              .kind = e->kind,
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
                              .sub_count = e->sub.type == TOML_ARRAY ? (size_t)e->sub.u.arr.size : 0,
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
const char *ame_settings_sub_at(const ame_settings *s, const char *id, size_t i) {
    entry *e = find(s, id);
    if (!e)
        return NULL;
    if (e->type != AME_SETTING_DEVICE || e->sub.type != TOML_ARRAY || i >= (size_t)e->sub.u.arr.size) {
        fail(id, "invalid sub index");
        return NULL;
    }
    return e->sub.u.arr.elem[i].u.s;
}
size_t ame_settings_keyword_count(const ame_settings *s, const char *id) {
    entry *e = find(s, id);
    if (!e || e->keywords.type == TOML_UNKNOWN)
        return 0;
    return (size_t)e->keywords.u.arr.size;
}
const char *ame_settings_keyword_at(const ame_settings *s, const char *id, size_t index) {
    entry *e = find(s, id);
    if (!e)
        return NULL;
    if (e->keywords.type != TOML_ARRAY || index >= (size_t)e->keywords.u.arr.size) {
        fail(id, "invalid keyword index");
        return NULL;
    }
    return e->keywords.u.arr.elem[index].u.s;
}
int ame_settings_trigger(ame_settings *s, const char *id) {
    entry *e = find(s, id);
    if (!e)
        return -1;
    if (s->applying) {
        fail(id, "mutation during apply");
        return -1;
    }
    if (e->type != AME_SETTING_ACTION) {
        fail(id, "not an action row");
        return -1;
    }
    if (!e->fn) {
        fail(id, "action is not bound");
        return -1;
    }
    ame_setting_value v = {.type = AME_SETTING_ACTION};
    return e->fn(e->id, &v, e->user);
}
bool ame_settings_bind(ame_settings *s, const char *id, ame_setting_applier fn, void *user) {
    entry *e = find(s, id);
    if (!e)
        return false;
    if (s->applying)
        return fail(id, "mutation during apply");
    if (!type_has_value(e->type) && e->type != AME_SETTING_ACTION)
        return fail(id, "row takes no applier");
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
    if (!type_has_value(e->type))
        return fail(id, "setting has no value");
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

/* Stage the selected rows before replacing any pending values. A NULL name
 * selects the whole range; otherwise only rows with that name are selected. */
static bool reset_range(ame_settings *s, size_t first, size_t count, const char *category) {
    size_t selected = 0;
    for (size_t j = 0; j < count; ++j) {
        entry *e = &s->entries[first + j];
        if (support(e) == AME_SETTING_IMPLEMENTED &&
            (!category || !strcmp(e->category, category)))
            ++selected;
    }
    if (!selected)
        return true;
    typedef struct reset_value {
        ame_setting_value value;
        bool selected;
    } reset_value;
    reset_value *next = calloc(count, sizeof *next);
    if (!next)
        return oom();
    size_t j = 0;
    for (; j < count; ++j) {
        entry *e = &s->entries[first + j];
        next[j].selected = support(e) == AME_SETTING_IMPLEMENTED &&
                           (!category || !strcmp(e->category, category));
        if (next[j].selected && !copy_value(&next[j].value, &e->def))
            break;
    }
    if (j != count) {
        for (size_t k = 0; k < j; ++k)
            release_value(&next[k].value);
        free(next);
        return false;
    }
    /* Do not consult category after releasing values: it can itself be a
     * borrowed pending string from this object. */
    for (j = 0; j < count; ++j) {
        entry *e = &s->entries[first + j];
        if (next[j].selected) {
            release_value(&e->pending);
            e->pending = next[j].value;
        }
    }
    free(next);
    return true;
}
bool ame_settings_reset(ame_settings *s, const char *category) {
    if (!s || s->applying)
        return fail(NULL, "invalid object or mutation during apply");
    if (category) {
        if (!*category)
            return fail(NULL, "empty category");
        toml_datum_t cats = toml_get(s->doc.toptab, "category");
        bool found = false;
        for (int i = 0; i < cats.u.arr.size; ++i) {
            const char *name = toml_get(cats.u.arr.elem[i], "name").u.s;
            if (!strcmp(name, category)) {
                found = true;
                break;
            }
        }
        if (!found)
            return fail(category, "unknown category");
    }
    return reset_range(s, 0, s->count, category);
}
bool ame_settings_reset_category_at(ame_settings *s, size_t index) {
    if (!s || s->applying)
        return fail(NULL, "invalid object or mutation during apply");
    ame_setting_category category;
    if (!ame_settings_category_at(s, index, &category))
        return false;
    return reset_range(s, category.first, category.count, NULL);
}

/* Read an already opened file completely, up to the caller's bound. */
static int read_span(FILE *f, const char *path, size_t limit, char **text, size_t *len) {
    if (!limit)
        limit = AME_SETTINGS_DEFAULT_FILE_LIMIT;
    if (limit > INT_MAX) {
        fclose(f);
        fail(path, "file limit exceeds parser capacity");
        return -1;
    }
    char *buf = malloc(limit + 1);
    if (!buf) {
        fclose(f);
        oom();
        return -1;
    }
    size_t n = fread(buf, 1, limit + 1, f);
    bool bad = ferror(f) != 0, too_large = n > limit;
    if (fclose(f) != 0)
        bad = true;
    if (bad || too_large) {
        free(buf);
        ame_set_errorf(AME_ERR_FILE_READ, "settings %s: %s", path,
                       bad ? "read failed" : "file exceeds size limit");
        return -1;
    }
    buf[n] = '\0';
    *text = buf;
    *len = n;
    return 0;
}

ame_settings *ame_settings_create_file(const char *path, size_t max_bytes) {
    if (!path || !*path) {
        fail(NULL, "empty definition path");
        return NULL;
    }
    FILE *f = ame_fs_fopen(path, "rb");
    if (!f) {
        ame_set_errorf(AME_ERR_FILE_OPEN, "settings definitions: %s", path);
        return NULL;
    }
    char *text = NULL;
    size_t len = 0;
    if (read_span(f, path, max_bytes, &text, &len) != 0)
        return NULL;
    ame_settings *s = ame_settings_create(text, len);
    free(text);
    return s;
}

typedef struct staged_value {
    bool present;
    ame_setting_value value;
} staged_value;
static void free_staged(staged_value *stage, size_t n) {
    if (!stage)
        return;
    for (size_t i = 0; i < n; ++i)
        if (stage[i].present)
            release_value(&stage[i].value);
    free(stage);
}
static void load_diagnostic(ame_settings *s, ame_settings_diagnostic fn, void *user, const char *id,
                            const char *reason) {
    ame_set_errorf(AME_ERR_INVALID_ARGUMENT, "settings %s: %s", id, reason);
    if (fn) {
        s->applying = true;
        fn(id, reason, user);
        s->applying = false;
    }
}
static entry *lookup_entry(ame_settings *s, const char *id, size_t *index) {
    for (size_t i = 0; i < s->count; ++i)
        if (!strcmp(s->entries[i].id, id)) {
            if (index)
                *index = i;
            return &s->entries[i];
        }
    return NULL;
}
int ame_settings_load_file(ame_settings *s, const char *path, size_t max_bytes,
                           ame_settings_diagnostic diag, void *user) {
    if (!s || s->applying || !path || !*path) {
        fail(NULL, "invalid object, path or reentrant load");
        return -1;
    }
    char resolved[1024];
    if (!ame_fs_write_path(path, resolved, sizeof resolved)) {
        fail(path, "unresolvable user path");
        return -1;
    }
    errno = 0;
    FILE *f = fopen(resolved, "rb");
    if (!f) {
        int missing = errno == ENOENT;
        ame_set_errorf(AME_ERR_FILE_OPEN, "settings values: %s", resolved);
        return missing ? -2 : -1;
    }
    char *text = NULL;
    size_t len = 0;
    if (read_span(f, resolved, max_bytes, &text, &len) != 0)
        return -1;
    int result = ame_settings_stage_toml(s, text, len, false, diag, user);
    free(text);
    return result;
}

int ame_settings_stage_toml(ame_settings *s, const char *text, size_t len, bool strict,
                            ame_settings_diagnostic diag, void *user) {
    if (!s || s->applying || !text || len > INT_MAX) {
        fail(NULL, "invalid object, span or reentrant values load");
        return -1;
    }
    toml_result_t parsed = toml_parse(text, (int)len);
    if (!parsed.ok) {
        ame_set_errorf(AME_ERR_INVALID_ARGUMENT, "settings values TOML: %s", parsed.errmsg);
        toml_free(parsed);
        return -1;
    }
    toml_datum_t table = toml_get(parsed.toptab, "settings");
    if (table.type != TOML_TABLE) {
        fail(NULL, "values file must contain [settings]");
        toml_free(parsed);
        return -1;
    }
    staged_value *stage = NULL;
    if (s->count && !(stage = calloc(s->count, sizeof *stage))) {
        oom();
        toml_free(parsed);
        return -1;
    }
    int skipped = 0;
    for (int i = 0; i < parsed.toptab.u.tab.size; ++i) {
        const char *key = parsed.toptab.u.tab.key[i];
        if ((size_t)parsed.toptab.u.tab.len[i] != strlen(key)) {
            load_diagnostic(s, diag, user, "<invalid key>", "NUL in root key");
            ++skipped;
            continue;
        }
        if (strcmp(key, "settings")) {
            load_diagnostic(s, diag, user, key, "unknown top-level key");
            ++skipped;
        }
    }
    for (int i = 0; i < table.u.tab.size; ++i) {
        const char *key = table.u.tab.key[i];
        if ((size_t)table.u.tab.len[i] != strlen(key)) {
            load_diagnostic(s, diag, user, "<invalid key>", "NUL in setting id");
            ++skipped;
            continue;
        }
        size_t index = 0;
        entry *e = lookup_entry(s, key, &index);
        if (!e) {
            load_diagnostic(s, diag, user, key, "unknown id");
            ++skipped;
            continue;
        }
        if (support(e) != AME_SETTING_IMPLEMENTED) {
            load_diagnostic(s, diag, user, key, "setting is unavailable or not bound");
            ++skipped;
            continue;
        }
        ame_setting_value value = {0};
        if (!datum_value(table.u.tab.value[i], e->type, &value) || !valid_value(e, &value)) {
            load_diagnostic(s, diag, user, key, "invalid type or value");
            ++skipped;
            continue;
        }
        if (!copy_value(&stage[index].value, &value)) {
            free_staged(stage, s->count);
            toml_free(parsed);
            return -1;
        }
        stage[index].present = true;
    }
    if (strict && skipped) {
        free_staged(stage, s->count);
        toml_free(parsed);
        return skipped;
    }
    for (size_t i = 0; i < s->count; ++i)
        if (stage[i].present) {
            release_value(&s->entries[i].pending);
            s->entries[i].pending = stage[i].value;
            stage[i].present = false;
        }
    free_staged(stage, s->count);
    toml_free(parsed);
    return skipped;
}

/* Count first, then write, so a short caller buffer is never partially filled. */
typedef struct settings_output {
    char *buffer;
    FILE *file;
    size_t capacity, length;
} settings_output;
static bool output_bytes(settings_output *out, const char *bytes, size_t n) {
    if (n > SIZE_MAX - out->length || (out->buffer && n > out->capacity - out->length))
        return false;
    if (out->buffer)
        memcpy(out->buffer + out->length, bytes, n);
    else if (out->file && fwrite(bytes, 1, n, out->file) != n)
        return false;
    out->length += n;
    return true;
}
static bool output_text(settings_output *out, const char *text) {
    return output_bytes(out, text, strlen(text));
}
static bool output_quoted(settings_output *out, const char *text) {
    static const char hex[] = "0123456789abcdef";
    if (!output_text(out, "\""))
        return false;
    for (const unsigned char *p = (const unsigned char *)text; *p; ++p) {
        if (*p == '\"' || *p == '\\') {
            char escape[] = {'\\', (char)*p};
            if (!output_bytes(out, escape, sizeof escape))
                return false;
        } else if (*p < 0x20 || *p == 0x7f) {
            char escape[] = {'\\', 'u', '0', '0', hex[*p >> 4], hex[*p & 15]};
            if (!output_bytes(out, escape, sizeof escape))
                return false;
        } else if (!output_bytes(out, (const char *)p, 1))
            return false;
    }
    return output_text(out, "\"");
}
static bool output_value(settings_output *out, const ame_setting_value *v) {
    char number[128];
    switch (v->type) {
    case AME_SETTING_BOOL:
        return output_text(out, v->as.b ? "true" : "false");
    case AME_SETTING_INT: {
        int n = snprintf(number, sizeof number, "%lld", (long long)v->as.i);
        return n >= 0 && (size_t)n < sizeof number && output_bytes(out, number, (size_t)n);
    }
    case AME_SETTING_FLOAT:
        return ame_persist_format_float(number, sizeof number, v->as.f) && output_text(out, number);
    case AME_SETTING_STRING:
    case AME_SETTING_ENUM:
    case AME_SETTING_COLOR:
    case AME_SETTING_DEVICE:
        return output_quoted(out, v->as.s);
    case AME_SETTING_ACTION:
    case AME_SETTING_HEADER:
    case AME_SETTING_SPACER:
        return false;
    }
    return false;
}
static bool output_settings(settings_output *out, const ame_settings *s) {
    if (!output_text(out, "[settings]\n"))
        return false;
    for (size_t i = 0; i < s->count; ++i) {
        const entry *e = &s->entries[i];
        if (support(e) != AME_SETTING_IMPLEMENTED || !type_has_value(e->type))
            continue;
        if (!output_quoted(out, e->id) || !output_text(out, " = ") ||
            !output_value(out, &e->applied) || !output_text(out, "\n"))
            return false;
    }
    return true;
}
bool ame_settings_export_toml(const ame_settings *s, char *buffer, size_t capacity,
                              size_t *length) {
    if (!s || s->applying || !length || (!buffer && capacity))
        return fail(NULL, "invalid object, output or reentrant export");
    settings_output count = {0};
    if (!output_settings(&count, s) || count.length == SIZE_MAX)
        return fail(NULL, "settings output too large or cannot be formatted");
    *length = count.length;
    if (!buffer)
        return true;
    if (capacity <= count.length)
        return fail(NULL, "settings output buffer too small");
    settings_output out = {.buffer = buffer, .capacity = capacity - 1};
    if (!output_settings(&out, s) || out.length != count.length)
        return fail(NULL, "settings changed or could not be formatted during export");
    buffer[out.length] = '\0';
    return true;
}

bool ame_settings_save_file(const ame_settings *s, const char *path) {
    if (!s || s->applying || !path || !*path)
        return fail(NULL, "invalid object, path or reentrant save");
    char raw_tmp[1024], tmp[1024], dst[1024];
    if (!ame_fs_write_path(path, dst, sizeof dst))
        return fail(path, "unresolvable or overlong output path");
    FILE *f = ame_persist_open_temp(path, raw_tmp, sizeof raw_tmp, tmp, sizeof tmp);
    if (!f) {
        int err = errno;
        ame_set_errorf(AME_ERR_FILE_OPEN, "settings temp for %s (errno %d)", path, err);
        return false;
    }
    settings_output output = {.file = f};
    bool ok = output_settings(&output, s);
    if (ferror(f) || fflush(f) != 0)
        ok = false;
    if (fclose(f) != 0)
        ok = false;
    if (!ok) {
        remove(tmp);
        ame_set_errorf(AME_ERR_PLATFORM, "settings temp write failed: %s", tmp);
        return false;
    }
    if (ame_fs_replace_file(raw_tmp, path) != 0) {
        remove(tmp);
        ame_set_errorf(AME_ERR_PLATFORM, "settings replacement failed: %s", dst);
        return false;
    }
    return true;
}
