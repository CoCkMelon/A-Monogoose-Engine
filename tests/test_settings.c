#include "ame/settings.h"
#include "ame/error.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x);                           \
            ++failures;                                                                            \
        }                                                                                          \
    } while (0)
static int calls_good, calls_bad;
static int good(const char *id, const ame_setting_value *v, void *u) {
    (void)id;
    (void)v;
    (void)u;
    ++calls_good;
    return 0;
}
static int bad(const char *id, const ame_setting_value *v, void *u) {
    (void)id;
    (void)v;
    (void)u;
    ++calls_bad;
    return 42;
}
static ame_settings *reentrant_object;
static int reentrant(const char *id, const ame_setting_value *v, void *u) {
    (void)u;
    CHECK(!ame_settings_set(reentrant_object, id, v));
    CHECK(!ame_settings_revert(reentrant_object));
    CHECK(!ame_settings_reset(reentrant_object, NULL));
    CHECK(!ame_settings_reset_category_at(reentrant_object, 0));
    CHECK(ame_settings_apply(reentrant_object) == -1);
    ame_settings_destroy(reentrant_object); /* refused; object remains alive */
    return 0;
}
static ame_setting_value vi(int64_t x) {
    return (ame_setting_value){.type = AME_SETTING_INT, .as.i = x};
}
static ame_setting_value vf(double x) {
    return (ame_setting_value){.type = AME_SETTING_FLOAT, .as.f = x};
}
static ame_setting_value vs(ame_setting_type t, const char *s) {
    return (ame_setting_value){.type = t, .as.s = s};
}

static void reject(const char *doc) {
    ame_clear_error();
    ame_settings *s = ame_settings_create(doc, strlen(doc));
    CHECK(!s);
    CHECK(ame_last_error_code() != AME_ERR_OK);
    ame_settings_destroy(s);
}

static int calls_action;
static int action_fn(const char *id, const ame_setting_value *v, void *u) {
    (void)id;
    (void)u;
    ++calls_action;
    CHECK(v && v->type == AME_SETTING_ACTION);
    return 0;
}
static void test_schema(void) {
    static const char defs[] =
        "[[category]]\n"
        "name = 'input'\n"
        "label = 'Input'\n"
        "  [[category.setting]]\n"
        "  id = 'input.mouse.sens'\n"
        "  label = 'Sensitivity'\n"
        "  type = 'float'\n"
        "  default = 1.0\n"
        "  support = 'supported'\n"
        "  live = true\n"
        "  [[category.setting]]\n"
        "  id = 'input.device.mouse'\n"
        "  label = 'Mouse Device'\n"
        "  type = 'device'\n"
        "  kind = 'input_device'\n"
        "  sub = ['input.mouse.sens']\n"
        "  group = 'input'\n"
        "  default = 'System Mouse'\n"
        "  support = 'supported'\n"
        "[[category]]\n"
        "name = 'ui'\n"
        "label = 'UI'\n"
        "  [[category.setting]]\n"
        "  id = 'ui.tint'\n"
        "  label = 'Tint'\n"
        "  type = 'color'\n"
        "  default = '#112233'\n"
        "  support = 'supported'\n"
        "  live = true\n"
        "  [[category.setting]]\n"
        "  id = 'sys.bench'\n"
        "  label = 'Benchmark'\n"
        "  type = 'action'\n"
        "  support = 'supported'\n"
        "  [[category.setting]]\n"
        "  id = 'ui.head'\n"
        "  label = 'Heading'\n"
        "  type = 'header'\n"
        "  support = 'supported'\n"
        "  [[category.setting]]\n"
        "  id = 'ui.gap'\n"
        "  label = 'Gap'\n"
        "  type = 'spacer'\n"
        "  support = 'supported'\n";
    ame_settings *s = ame_settings_create(defs, strlen(defs));
    CHECK(s != NULL);
    if (!s)
        return;
    ame_setting_info info;
    CHECK(ame_settings_count(s) == 6);
    CHECK(ame_settings_info_at(s, 1, &info));
    CHECK(!strcmp(info.id, "input.device.mouse") && info.type == AME_SETTING_DEVICE);
    CHECK(info.kind && !strcmp(info.kind, "input_device"));
    CHECK(info.group && !strcmp(info.group, "input"));
    CHECK(info.sub_count == 1);
    CHECK(!strcmp(ame_settings_sub_at(s, "input.device.mouse", 0), "input.mouse.sens"));
    CHECK(!ame_settings_sub_at(s, "input.device.mouse", 1));
    CHECK(!ame_settings_sub_at(s, "ui.tint", 0));
    CHECK(ame_settings_info_at(s, 2, &info) && info.type == AME_SETTING_COLOR &&
          !info.kind && !info.group && info.sub_count == 0);
    CHECK(ame_settings_info_at(s, 3, &info) && info.type == AME_SETTING_ACTION);
    CHECK(ame_settings_info_at(s, 4, &info) && info.type == AME_SETTING_HEADER);
    CHECK(ame_settings_info_at(s, 5, &info) && info.type == AME_SETTING_SPACER);
    /* dividers stand as declared without any binding */
    CHECK(info.support == AME_SETTING_IMPLEMENTED);
    /* bind the live and device rows so they export */
    CHECK(ame_settings_bind(s, "input.mouse.sens", NULL, NULL));
    CHECK(ame_settings_bind(s, "ui.tint", NULL, NULL));
    CHECK(ame_settings_bind(s, "input.device.mouse", good, NULL));
    /* value-less rows reject reads and edits */
    ame_setting_value val = vs(AME_SETTING_STRING, "x");
    CHECK(!ame_settings_set(s, "ui.head", &val));
    CHECK(!ame_settings_default(s, "ui.gap", &val));
    CHECK(!ame_settings_pending(s, "sys.bench", &val));
    CHECK(!ame_settings_bind(s, "ui.head", action_fn, NULL));
    CHECK(!ame_settings_bind(s, "ui.gap", NULL, NULL));
    /* color validation */
    val = vs(AME_SETTING_COLOR, "#ffee00aa");
    CHECK(ame_settings_set(s, "ui.tint", &val));
    val = vs(AME_SETTING_COLOR, "red");
    CHECK(!ame_settings_set(s, "ui.tint", &val));
    val = vs(AME_SETTING_COLOR, "#12345");
    CHECK(!ame_settings_set(s, "ui.tint", &val));
    val = vs(AME_SETTING_COLOR, "#1234567");
    CHECK(!ame_settings_set(s, "ui.tint", &val));
    /* device validation */
    val = vs(AME_SETTING_DEVICE, "Gaming Mouse");
    CHECK(ame_settings_set(s, "input.device.mouse", &val));
    val = vs(AME_SETTING_DEVICE, "");
    CHECK(!ame_settings_set(s, "input.device.mouse", &val));
    /* actions trigger their applier once */
    CHECK(ame_settings_trigger(s, "ui.head") == -1);
    CHECK(ame_settings_trigger(s, "sys.bench") == -1);
    CHECK(ame_settings_trigger(s, "ghost") == -1);
    CHECK(ame_settings_bind(s, "sys.bench", action_fn, NULL));
    CHECK(ame_settings_trigger(s, "sys.bench") == 0 && calls_action == 1);
    val = vs(AME_SETTING_STRING, "no");
    CHECK(!ame_settings_set(s, "sys.bench", &val));
    CHECK(ame_settings_apply(s) == 0);
    /* export: values round-trip, value-less rows never appear */
    size_t len = 0;
    char buf[1024];
    CHECK(ame_settings_export_toml(s, NULL, 0, &len) && len > 0 && len < sizeof buf);
    CHECK(ame_settings_export_toml(s, buf, sizeof buf, &len));
    CHECK(strstr(buf, "\"input.device.mouse\" = \"Gaming Mouse\""));
    CHECK(strstr(buf, "\"ui.tint\" = \"#ffee00aa\""));
    CHECK(!strstr(buf, "sys.bench") && !strstr(buf, "ui.head") && !strstr(buf, "ui.gap"));
    CHECK(ame_settings_stage_toml(s, buf, strlen(buf), true, NULL, NULL) == 0);
    CHECK(ame_settings_pending(s, "ui.tint", &val) && !strcmp(val.as.s, "#ffee00aa"));
    CHECK(ame_settings_pending(s, "input.device.mouse", &val) &&
          !strcmp(val.as.s, "Gaming Mouse"));
    /* a values file naming a value-less row skips it loudly */
    static const char badvals[] = "[settings]\n\"sys.bench\" = 1\n";
    CHECK(ame_settings_stage_toml(s, badvals, strlen(badvals), false, NULL, NULL) == 1);
    ame_settings_destroy(s);
    /* rejected definitions */
    reject("[[category]]\nname='x'\n[[category.setting]]\nid='a'\nlabel='A'\ntype='device'"
           "\ndefault='D'\n"); /* device without kind */
    reject("[[category]]\nname='x'\n[[category.setting]]\nid='a'\nlabel='A'\ntype='device'"
           "\nkind='quantum'\ndefault='D'\n"); /* unknown kind */
    reject("[[category]]\nname='x'\n[[category.setting]]\nid='a'\nlabel='A'\ntype='bool'"
           "\nkind='input_device'\ndefault=true\n"); /* kind on non-device */
    reject("[[category]]\nname='x'\n[[category.setting]]\nid='a'\nlabel='A'\ntype='bool'"
           "\nsub=['b']\ndefault=true\n"); /* sub on non-device */
    reject("[[category]]\nname='x'\n[[category.setting]]\nid='a'\nlabel='A'\ntype='device'"
           "\nkind='input_device'\nsub=['ghost']\ndefault='D'\n"); /* sub id unknown */
    reject("[[category]]\nname='x'\n[[category.setting]]\nid='a'\nlabel='A'\ntype='device'"
           "\nkind='input_device'\nsub=['a']\ndefault='D'\n"); /* sub is the row itself */
    reject("[[category]]\nname='x'\n[[category.setting]]\nid='a'\nlabel='A'\ntype='device'"
           "\nkind='input_device'\nsub=[3]\ndefault='D'\n"); /* sub element not a string */
    reject("[[category]]\nname='x'\n[[category.setting]]\nid='a'\nlabel='A'\ntype='device'"
           "\nkind='audio_output'\nsub=['b','b']\ndefault='D'\n[[category.setting]]"
           "\nid='b'\nlabel='B'\ntype='bool'\ndefault=true\n"); /* duplicate sub */
    reject("[[category]]\nname='x'\n[[category.setting]]\nid='a'\nlabel='A'\ntype='device'"
           "\nkind='input_device'\nsub=['b']\ndefault='D'\n[[category.setting]]"
           "\nid='b'\nlabel='B'\ntype='device'\nkind='input_device'\ndefault='E'\n"); /* sub is a device */
    reject("[[category]]\nname='x'\n[[category.setting]]\nid='a'\nlabel='A'\ntype='action'"
           "\ndefault=1\n"); /* default on action */
    reject("[[category]]\nname='x'\n[[category.setting]]\nid='a'\nlabel='A'\ntype='header'"
           "\nlive=true\n"); /* live on header */
    reject("[[category]]\nname='x'\n[[category.setting]]\nid='a'\nlabel='A'\ntype='spacer'"
           "\nunit='%'\n"); /* unit on spacer */
    reject("[[category]]\nname='x'\n[[category.setting]]\nid='a'\nlabel='A'\ntype='color'"
           "\ndefault='red'\n"); /* bad color */
    reject("[[category]]\nname='x'\n[[category.setting]]\nid='a'\nlabel='A'\ntype='color'"
           "\ndefault='#12345'\n"); /* bad color length */
    reject("[[category]]\nname='x'\n[[category.setting]]\nid='a'\nlabel='A'\ntype='device'"
           "\nkind='input_device'\ndefault=''\n"); /* empty device name */
}
static void test_ui_metadata(void) {
    const char *doc = "[[category]]\nname='display'\nlabel='Display settings'\n"
        "[[category.setting]]\nid='scale'\nlabel='Scale'\ntype='int'\ndefault=1\nsupport='supported'\nlive=true\n"
        "keywords=['size', 'zoom', '']\n"
        "[[category.setting]]\nid='future'\nlabel='Future'\ntype='bool'\ndefault=false\n"
        "keywords=[]\nsupport='hidden'\n"
        "[[category]]\nname='empty'\n"
        "[[category]]\nname='display'\nlabel='More display'\n"
        "[[category.setting]]\nid='other'\nlabel='Other'\ntype='bool'\ndefault=true\nsupport='supported'\nlive=true\n";
    ame_settings *s = ame_settings_create(doc, strlen(doc));
    CHECK(s != NULL);
    if (!s) return;
    ame_setting_category c = {0};
    ame_setting_info i;
    CHECK(ame_settings_category_count(NULL) == 0);
    CHECK(ame_settings_category_count(s) == 3);
    CHECK(ame_settings_count(s) == 3);
    CHECK(ame_settings_category_at(s, 0, &c));
    CHECK(!strcmp(c.name, "display") && !strcmp(c.label, "Display settings") && c.first == 0 && c.count == 2);
    CHECK(ame_settings_info_at(s, c.first + 1, &i) && !strcmp(i.id, "future"));
    CHECK(ame_settings_category_at(s, 1, &c));
    CHECK(!strcmp(c.name, "empty") && !strcmp(c.label, "empty") && c.first == 2 && c.count == 0);
    CHECK(ame_settings_category_at(s, 2, &c));
    CHECK(!strcmp(c.name, "display") && !strcmp(c.label, "More display") && c.first == 2 && c.count == 1);
    CHECK(ame_settings_info_at(s, c.first, &i) && !strcmp(i.id, "other"));
    const char *saved_label = c.label;
    const char *saved_keyword = ame_settings_keyword_at(s, "scale", 1);
    CHECK(ame_settings_bind(s, "scale", NULL, NULL));
    CHECK(ame_settings_bind(s, "other", NULL, NULL));
    ame_setting_value v = vi(4), out;
    CHECK(ame_settings_set(s, "scale", &v));
    v = (ame_setting_value){.type=AME_SETTING_BOOL, .as.b=false};
    CHECK(ame_settings_set(s, "other", &v));
    CHECK(ame_settings_apply(s) == 0);
    CHECK(!ame_settings_reset_category_at(NULL, 0));
    CHECK(!ame_settings_reset_category_at(s, SIZE_MAX));
    CHECK(!ame_settings_reset_category_at(s, 3));
    CHECK(ame_settings_reset_category_at(s, 1)); /* empty */
    CHECK(ame_settings_pending(s, "scale", &out) && out.as.i == 4);
    CHECK(ame_settings_pending(s, "other", &out) && !out.as.b);
    CHECK(ame_settings_reset_category_at(s, 0));
    CHECK(ame_settings_pending(s, "scale", &out) && out.as.i == 1);
    CHECK(ame_settings_effective(s, "scale", &out) && out.as.i == 1);
    CHECK(ame_settings_pending(s, "other", &out) && !out.as.b);
    CHECK(ame_settings_reset_category_at(s, 2));
    CHECK(ame_settings_pending(s, "other", &out) && out.as.b);
    CHECK(ame_settings_revert(s));
    CHECK(ame_settings_reset(s, "display")); /* both sections */
    CHECK(ame_settings_pending(s, "scale", &out) && out.as.i == 1);
    CHECK(ame_settings_pending(s, "other", &out) && out.as.b);
    CHECK(!strcmp(saved_label, "More display") && !strcmp(saved_keyword, "zoom"));
    CHECK(!ame_settings_category_at(s, 3, &c));
    CHECK(!strcmp(c.label, "More display") && c.first == 2 && c.count == 1);
    CHECK(!ame_settings_category_at(s, SIZE_MAX, &c));
    CHECK(!ame_settings_category_at(s, 0, NULL));
    CHECK(!ame_settings_category_at(NULL, 0, &c));
    CHECK(ame_settings_keyword_count(s, "scale") == 3);
    CHECK(!strcmp(ame_settings_keyword_at(s, "scale", 0), "size"));
    CHECK(!strcmp(ame_settings_keyword_at(s, "scale", 1), "zoom"));
    CHECK(!strcmp(ame_settings_keyword_at(s, "scale", 2), ""));
    CHECK(ame_settings_keyword_count(s, "future") == 0);
    CHECK(ame_settings_keyword_count(s, "other") == 0);
    CHECK(!ame_settings_keyword_at(s, "scale", 3));
    CHECK(!ame_settings_keyword_at(s, "future", 0));
    CHECK(!ame_settings_keyword_at(s, "other", 0));
    ame_clear_error();
    CHECK(ame_settings_keyword_count(s, "missing") == 0 && ame_last_error_code() != AME_ERR_OK);
    CHECK(!ame_settings_keyword_at(NULL, "scale", 0));
    ame_settings_destroy(s);
    const char *empty = "category=[]\n";
    s = ame_settings_create(empty, strlen(empty));
    CHECK(s != NULL);
    if (s) {
        CHECK(ame_settings_category_count(s) == 0 && ame_settings_count(s) == 0);
        CHECK(!ame_settings_category_at(s, 0, &c));
        ame_settings_destroy(s);
    }
    reject("[[category]]\nname='bad'\nlabel=42\n");
    reject("[[category]]\nname='bad'\nlabel=\"bad\\u0000label\"\n");
    reject("[[category]]\nname='bad'\n[[category.setting]]\nid='x'\nlabel='X'\ntype='bool'\ndefault=false\nkeywords=1\n");
    reject("[[category]]\nname='bad'\n[[category.setting]]\nid='x'\nlabel='X'\ntype='bool'\ndefault=false\nkeywords=['ok',1]\n");
    reject("[[category]]\nname='bad'\n[[category.setting]]\nid='x'\nlabel='X'\ntype='bool'\ndefault=false\nkeywords=[\"bad\\u0000word\"]\n");
    /* Failure after an earlier string-valued row must free the partial catalog. */
    reject("[[category]]\nname='bad'\n"
           "[[category.setting]]\nid='first'\nlabel='First'\ntype='string'\ndefault='allocated'\n"
           "[[category.setting]]\nid='second'\nlabel='Second'\ntype='bool'\ndefault=false\nkeywords=[true]\n");
}
static void test_reset_borrowed_name(void) {
    const char *doc = "[[category]]\nname='display'\n"
        "[[category.setting]]\nid='a'\nlabel='A'\ntype='string'\ndefault='initial'\nsupport='supported'\nlive=true\n"
        "[[category.setting]]\nid='b'\nlabel='B'\ntype='string'\ndefault='original'\nsupport='supported'\nlive=true\n";
    ame_settings *s = ame_settings_create(doc, strlen(doc));
    CHECK(s != NULL);
    if (!s) return;
    CHECK(ame_settings_bind(s, "a", NULL, NULL));
    CHECK(ame_settings_bind(s, "b", NULL, NULL));
    ame_setting_value v = vs(AME_SETTING_STRING, "display"), a, b;
    CHECK(ame_settings_set(s, "a", &v));
    v = vs(AME_SETTING_STRING, "changed");
    CHECK(ame_settings_set(s, "b", &v));
    CHECK(ame_settings_pending(s, "a", &a));
    /* The name aliases a pending value that reset will free. */
    CHECK(ame_settings_reset(s, a.as.s));
    CHECK(ame_settings_pending(s, "a", &a) && !strcmp(a.as.s, "initial"));
    CHECK(ame_settings_pending(s, "b", &b) && !strcmp(b.as.s, "original"));
    ame_settings_destroy(s);
}
static void test_reset(void) {
    const char *doc = "[[category]]\nname='display'\n"
        "[[category.setting]]\nid='i'\nlabel='I'\ntype='int'\ndefault=1\nsupport='supported'\n"
        "[[category.setting]]\nid='b'\nlabel='B'\ntype='bool'\ndefault=true\nsupport='supported'\nlive=true\n"
        "[[category.setting]]\nid='f'\nlabel='F'\ntype='float'\ndefault=1.0\nsupport='supported'\nlive=true\n"
        "[[category.setting]]\nid='u'\nlabel='U'\ntype='int'\ndefault=2\nsupport='supported'\n"
        "[[category.setting]]\nid='h'\nlabel='H'\ntype='int'\ndefault=3\nsupport='hidden'\n"
        "[[category]]\nname='audio'\n"
        "[[category.setting]]\nid='s'\nlabel='S'\ntype='string'\ndefault='first'\nsupport='supported'\nlive=true\n"
        "[[category.setting]]\nid='e'\nlabel='E'\ntype='enum'\noptions=['a','b']\ndefault='a'\nsupport='supported'\nlive=true\n"
        "[[category]]\nname='empty'\n";
    ame_settings *s = ame_settings_create(doc, strlen(doc));
    CHECK(s != NULL);
    if (!s) return;
    CHECK(ame_settings_bind(s, "i", good, NULL));
    CHECK(ame_settings_bind(s, "b", NULL, NULL));
    CHECK(ame_settings_bind(s, "f", NULL, NULL));
    CHECK(ame_settings_bind(s, "s", NULL, NULL));
    CHECK(ame_settings_bind(s, "e", NULL, NULL));
    ame_setting_value v = vi(9), out;
    CHECK(ame_settings_set(s, "i", &v));
    v = (ame_setting_value){.type=AME_SETTING_BOOL, .as.b=false};
    CHECK(ame_settings_set(s, "b", &v));
    v = vf(2.0); CHECK(ame_settings_set(s, "f", &v));
    v = vs(AME_SETTING_STRING, "changed"); CHECK(ame_settings_set(s, "s", &v));
    v = vs(AME_SETTING_ENUM, "b"); CHECK(ame_settings_set(s, "e", &v));
    CHECK(ame_settings_apply(s) == 0);
    int calls_before = calls_good;
    CHECK(ame_settings_reset_category_at(s, 0));
    CHECK(calls_good == calls_before);
    CHECK(ame_settings_pending(s, "i", &out) && out.as.i == 1);
    CHECK(ame_settings_effective(s, "i", &out) && out.as.i == 9);
    CHECK(ame_settings_effective(s, "b", &out) && out.as.b);
    CHECK(ame_settings_pending(s, "s", &out) && !strcmp(out.as.s, "changed"));
    CHECK(ame_settings_pending(s, "u", &out) && out.as.i == 2);
    CHECK(ame_settings_revert(s));
    CHECK(!ame_settings_reset(NULL, NULL));
    CHECK(!ame_settings_reset(s, ""));
    CHECK(!ame_settings_reset(s, "missing"));
    CHECK(ame_settings_reset(s, "empty"));
    CHECK(ame_settings_reset(s, "display"));
    CHECK(calls_good == calls_before);
    CHECK(ame_settings_pending(s, "i", &out) && out.as.i == 1);
    CHECK(ame_settings_effective(s, "i", &out) && out.as.i == 9);
    CHECK(ame_settings_effective(s, "b", &out) && out.as.b);
    CHECK(ame_settings_effective(s, "f", &out) && out.as.f == 1.0);
    CHECK(ame_settings_pending(s, "s", &out) && !strcmp(out.as.s, "changed"));
    CHECK(ame_settings_pending(s, "u", &out) && out.as.i == 2);
    CHECK(ame_settings_pending(s, "h", &out) && out.as.i == 3);
    ame_setting_info info;
    CHECK(ame_settings_info_at(s, 0, &info) && info.dirty);
    CHECK(ame_settings_revert(s));
    CHECK(ame_settings_pending(s, "i", &out) && out.as.i == 9);
    CHECK(ame_settings_effective(s, "b", &out) && !out.as.b);
    CHECK(ame_settings_reset(s, NULL));
    CHECK(ame_settings_pending(s, "s", &out) && !strcmp(out.as.s, "first"));
    CHECK(ame_settings_pending(s, "e", &out) && !strcmp(out.as.s, "a"));
    CHECK(ame_settings_bind(s, "i", bad, NULL));
    CHECK(ame_settings_apply(s) == 1);
    CHECK(ame_settings_info_at(s, 0, &info) && info.dirty && info.last_apply_result == 42);
    CHECK(ame_settings_applied(s, "i", &out) && out.as.i == 9);
    CHECK(ame_settings_applied(s, "s", &out) && !strcmp(out.as.s, "first"));
    CHECK(ame_settings_bind(s, "i", good, NULL));
    CHECK(ame_settings_apply(s) == 0);
    CHECK(ame_settings_applied(s, "i", &out) && out.as.i == 1);
    CHECK(ame_settings_info_at(s, 0, &info) && !info.dirty);
    ame_settings_destroy(s);
}
/* #129 regression: named sections already holding persisted and mirrored
 * values, then save, save-to-another-path, and the combined
 * import/reset/save flow, reporting what the settings index selects. */
static void test_combined_import_reset_save(void) {
    const char *doc =
        "[[category]]\nname='progress'\n"
        "[[category.setting]]\nid='progress.stage'\nlabel='Stage'\ntype='int'\ndefault=1\nsupport='supported'\nlive=true\n"
        "[[category]]\nname='repeat'\n"
        "[[category.setting]]\nid='repeat.a'\nlabel='A'\ntype='int'\ndefault=2\nsupport='supported'\nlive=true\n"
        "[[category.setting]]\nid='repeat.b'\nlabel='B'\ntype='int'\ndefault=3\nsupport='supported'\nlive=true\n"
        "[[category]]\nname='repeat'\n"
        "[[category.setting]]\nid='repeat.c'\nlabel='C'\ntype='int'\ndefault=4\nsupport='supported'\nlive=true\n"
        "[[category]]\nname='empty'\n";
    ame_settings *s = ame_settings_create(doc, strlen(doc));
    CHECK(s != NULL);
    if (!s) return;
    CHECK(ame_settings_bind(s, "progress.stage", NULL, NULL));
    CHECK(ame_settings_bind(s, "repeat.a", NULL, NULL));
    CHECK(ame_settings_bind(s, "repeat.b", NULL, NULL));
    CHECK(ame_settings_bind(s, "repeat.c", NULL, NULL));
    ame_setting_value v = vi(21), out;
    CHECK(ame_settings_set(s, "progress.stage", &v));
    v = vi(22); CHECK(ame_settings_set(s, "repeat.b", &v));
    CHECK(ame_settings_apply(s) == 0);
    v = vi(99); CHECK(ame_settings_set(s, "repeat.a", &v)); /* mirrored pending */
    /* save: the applied state persists; the mirrored value does not. */
    CHECK(ame_settings_save_file(s, "settings-combined-main.toml"));
    /* save_to: the same applied state saved to an explicit second path. */
    CHECK(ame_settings_save_file(s, "settings-combined-copy.toml"));
    /* what the settings index selects (category_at order -> first,count). */
    ame_setting_category c;
    CHECK(ame_settings_category_count(s) == 4);
    CHECK(ame_settings_category_at(s, 0, &c) && !strcmp(c.name, "progress") && c.first == 0 && c.count == 1);
    CHECK(ame_settings_category_at(s, 1, &c) && !strcmp(c.name, "repeat") && c.first == 1 && c.count == 2);
    CHECK(ame_settings_category_at(s, 2, &c) && !strcmp(c.name, "repeat") && c.first == 3 && c.count == 1);
    CHECK(ame_settings_category_at(s, 3, &c) && !strcmp(c.name, "empty") && c.first == 4 && c.count == 0);
    CHECK(!ame_settings_category_at(s, 4, &c));
    /* combined import/reset/save flow. */
    const char *profile = "[settings]\n'progress.stage' = 7\n'repeat.c' = 8\n";
    CHECK(ame_settings_stage_toml(s, profile, strlen(profile), true, NULL, NULL) == 0);
    CHECK(ame_settings_pending(s, "progress.stage", &out) && out.as.i == 7);
    CHECK(ame_settings_pending(s, "repeat.c", &out) && out.as.i == 8);
    /* reset of a repeated-name category is selected by index, not name. */
    CHECK(ame_settings_reset_category_at(s, 2));
    CHECK(ame_settings_pending(s, "repeat.c", &out) && out.as.i == 4);
    CHECK(ame_settings_pending(s, "repeat.a", &out) && out.as.i == 99);
    CHECK(ame_settings_reset(s, "progress"));
    CHECK(ame_settings_pending(s, "progress.stage", &out) && out.as.i == 1);
    CHECK(ame_settings_apply(s) == 0);
    CHECK(ame_settings_save_file(s, "settings-combined-main.toml"));
    ame_settings_destroy(s);
    /* reload both paths and report the selections the saved rows encode. */
    s = ame_settings_create(doc, strlen(doc));
    CHECK(s != NULL);
    if (!s) return;
    CHECK(ame_settings_bind(s, "progress.stage", NULL, NULL));
    CHECK(ame_settings_bind(s, "repeat.a", NULL, NULL));
    CHECK(ame_settings_bind(s, "repeat.b", NULL, NULL));
    CHECK(ame_settings_bind(s, "repeat.c", NULL, NULL));
    CHECK(ame_settings_load_file(s, "settings-combined-copy.toml", 0, NULL, NULL) == 0);
    CHECK(ame_settings_apply(s) == 0);
    CHECK(ame_settings_effective(s, "progress.stage", &out) && out.as.i == 21);
    CHECK(ame_settings_effective(s, "repeat.b", &out) && out.as.i == 22);
    CHECK(ame_settings_effective(s, "repeat.a", &out) && out.as.i == 2);
    ame_settings_destroy(s);
    s = ame_settings_create(doc, strlen(doc));
    CHECK(s != NULL);
    if (!s) return;
    CHECK(ame_settings_bind(s, "progress.stage", NULL, NULL));
    CHECK(ame_settings_bind(s, "repeat.a", NULL, NULL));
    CHECK(ame_settings_bind(s, "repeat.b", NULL, NULL));
    CHECK(ame_settings_bind(s, "repeat.c", NULL, NULL));
    CHECK(ame_settings_load_file(s, "settings-combined-main.toml", 0, NULL, NULL) == 0);
    CHECK(ame_settings_pending(s, "progress.stage", &out) && out.as.i == 1);
    CHECK(ame_settings_pending(s, "repeat.c", &out) && out.as.i == 4);
    CHECK(ame_settings_pending(s, "repeat.b", &out) && out.as.i == 22);
    /* the mirror reached persistence only through the explicit apply of the
     * combined flow; the earlier save_to copy reports it back at default. */
    CHECK(ame_settings_pending(s, "repeat.a", &out) && out.as.i == 99);
    CHECK(ame_settings_category_at(s, 2, &c) && !strcmp(c.name, "repeat") && c.first == 3 && c.count == 1);
    ame_settings_destroy(s);
}
int main(void) {
    test_ui_metadata();
    test_reset_borrowed_name();
    const char *doc = "[[category]]\nname='display'\n"
                      "[[category.setting]]\nid='video.scale'\nlabel='Scale'\ntype='int'\ndefault="
                      "50\nmin=0\nmax=100\nstep=5\nlive=false\nsupport='supported'\n"
                      "[[category.setting]]\nid='video.gamma'\nlabel='Gamma'\ntype='float'"
                      "\ndefault=1.0\nmin=0.5\nmax=2.0\nlive=true\nsupport='supported'\n"
                      "[[category.setting]]\nid='video.mode'\nlabel='Mode'\ntype='enum'\noptions=['"
                      "a','b']\ndefault='a'\nsupport='supported'\nlive=false\n"
                      "[[category.setting]]\nid='video.title'\nlabel='Title'\ntype='string'"
                      "\ndefault='hi'\nsupport='supported'\nlive=true\n"
                      "[[category.setting]]\nid='video.future'\nlabel='Future'\ntype='bool'"
                      "\ndefault=false\nsupport='not_implemented'\nlive=true\n"
                      "[[category.setting]]\nid='video.other'\nlabel='Other'\ntype='int'\ndefault="
                      "1\nsupport='supported'\nlive=false\n"
                      "[[category.setting]]\nid='video.flag'\nlabel='Flag'\ntype='bool'\ndefault="
                      "false\nsupport='supported'\nlive=true\n"
                      "[[category.setting]]\nid='video.platform'\nlabel='Platform'\ntype='bool'"
                      "\ndefault=false\nsupport='unsupported_build'\n"
                      "[[category.setting]]\nid='video.hidden'\nlabel='Hidden'\ntype='bool'"
                      "\ndefault=false\nsupport='hidden'\n";
    ame_settings *s = ame_settings_create(doc, strlen(doc));
    CHECK(s != NULL);
    if (!s)
        return 1;
    CHECK(ame_settings_count(s) == 9);
    ame_setting_info info;
    CHECK(ame_settings_info_at(s, 0, &info));
    CHECK(!strcmp(info.id, "video.scale") && info.support == AME_SETTING_NOT_IMPLEMENTED &&
          !info.dirty);
    ame_setting_value val = vi(60), out;
    CHECK(!ame_settings_set(s, "video.scale", &val));
    CHECK(ame_settings_bind(s, "video.scale", bad, NULL));
    CHECK(ame_settings_bind(s, "video.gamma", NULL, NULL));
    CHECK(ame_settings_bind(s, "video.mode", good, NULL));
    CHECK(ame_settings_bind(s, "video.title", NULL, NULL));
    CHECK(ame_settings_bind(s, "video.other", good, NULL));
    CHECK(!ame_settings_bind(s, "video.future", NULL, NULL));
    CHECK(!ame_settings_bind(s, "video.platform", good, NULL));
    CHECK(!ame_settings_bind(s, "video.hidden", good, NULL));
    CHECK(ame_settings_info_at(s, 7, &info) && info.support == AME_SETTING_UNSUPPORTED_BUILD);
    CHECK(ame_settings_info_at(s, 8, &info) && info.support == AME_SETTING_HIDDEN);
    CHECK(ame_settings_bind(s, "video.flag", NULL, NULL));
    /* Binding and applying clean defaults never synchronize hardware. */
    CHECK(calls_good == 0 && calls_bad == 0);
    CHECK(ame_settings_apply(s) == 0);
    CHECK(calls_good == 0 && calls_bad == 0);
    ame_setting_value flag = {.type = AME_SETTING_BOOL, .as.b = true};
    CHECK(ame_settings_set(s, "video.flag", &flag));
    CHECK(ame_settings_effective(s, "video.flag", &out) && out.as.b);
    CHECK(ame_settings_info_at(s, 0, &info) && info.support == AME_SETTING_IMPLEMENTED);
    CHECK(ame_settings_set(s, "video.scale", &val));
    val = vf(1.5);
    CHECK(ame_settings_set(s, "video.gamma", &val));
    val = vs(AME_SETTING_ENUM, "b");
    CHECK(ame_settings_set(s, "video.mode", &val));
    val = vs(AME_SETTING_STRING, "changed");
    CHECK(ame_settings_set(s, "video.title", &val));
    val = vi(2);
    CHECK(ame_settings_set(s, "video.other", &val));
    CHECK(ame_settings_effective(s, "video.gamma", &out) && out.as.f == 1.5);
    CHECK(ame_settings_effective(s, "video.scale", &out) && out.as.i == 50);
    CHECK(ame_settings_apply(s) == 1);
    CHECK(calls_bad == 1 && calls_good == 2);
    CHECK(ame_settings_info_at(s, 0, &info) && info.dirty && info.last_apply_result == 42);
    CHECK(ame_settings_applied(s, "video.mode", &out) && !strcmp(out.as.s, "b"));
    CHECK(ame_settings_applied(s, "video.scale", &out) && out.as.i == 50);
    CHECK(ame_settings_revert(s));
    CHECK(ame_settings_pending(s, "video.scale", &out) && out.as.i == 50);
    CHECK(ame_settings_pending(s, "video.gamma", &out) && out.as.f == 1.5);
    val = vf(0.75);
    CHECK(ame_settings_set(s, "video.gamma", &val));
    CHECK(ame_settings_effective(s, "video.gamma", &out) && out.as.f == 0.75);
    CHECK(ame_settings_revert(s));
    CHECK(ame_settings_effective(s, "video.gamma", &out) && out.as.f == 1.5);
    char invalid_utf8[] = {(char)0xc0, (char)0xaf, 0};
    val = vs(AME_SETTING_STRING, invalid_utf8);
    CHECK(!ame_settings_set(s, "video.title", &val));
    val = vi(101);
    CHECK(!ame_settings_set(s, "video.scale", &val));
    val = vf(NAN);
    CHECK(!ame_settings_set(s, "video.gamma", &val));
    val = vs(AME_SETTING_ENUM, "c");
    CHECK(!ame_settings_set(s, "video.mode", &val));
    val = vi(7);
    CHECK(!ame_settings_set(s, "video.gamma", &val));
    CHECK(!strcmp(ame_settings_option_at(s, "video.mode", 1), "b"));
    CHECK(!ame_settings_option_at(s, "video.mode", 2));
    CHECK(!ame_settings_pending(s, "unknown", &out));
    CHECK(ame_settings_default(s, "video.scale", &out) && out.as.i == 50);
    CHECK(ame_settings_bind(s, "video.other", reentrant, NULL));
    reentrant_object = s;
    val = vi(3);
    CHECK(ame_settings_set(s, "video.other", &val));
    CHECK(ame_settings_apply(s) == 0);
    CHECK(ame_settings_applied(s, "video.other", &out) && out.as.i == 3);
    ame_settings_destroy(s);
    reject("[[category]]\nname='x'\n[[category.setting]]\nid='a'\nlabel='A'\ntype='int'\ndefault="
           "11\nmin=0\nmax=10\n");
    reject("[[category]]\nname='x'\n[[category.setting]]\nid='a'\nlabel='A'\ntype='enum'\noptions=["
           "'a']\ndefault='b'\n");
    reject("[[category]]\nname='x'\n[[category.setting]]\nid='a'\nlabel='A'\ntype='bool'\ndefault="
           "true\n[[category.setting]]\nid='a'\nlabel='B'\ntype='bool'\ndefault=false\n");
    reject(
        "[[category]]\nname='x'\n[[category.setting]]\nid='a'\nlabel='A'\ntype='wat'\ndefault=1\n");
    reject("[[category]\n");
    reject("category=[3]\n");
    reject("[[category]]\nname='x'\nsetting=[3]\n");
    reject("[[category]]\nname='x'\n[[category.setting]]\nid='x'\nlabel='x'\ntype='float'\ndefault="
           "nan\n");
    reject("[[category]]\nname='x'\n[[category.setting]]\nid='x'\nlabel='x'\ntype='int'\ndefault="
           "1\nmin=2\nmax=1\n");
    reject("[[category]]\nname='x'\n[[category.setting]]\nid='x'\nlabel='x'\ntype='enum'\noptions=["
           "'a','a']\ndefault='a'\n");
    reject("[[category]]\nname='x'\n[[category.setting]]\nid='x'\nlabel='x'\ntype='string'"
           "\ndefault=\"\\u0000\"\n");
    CHECK(!ame_settings_create(NULL, 0));
    CHECK(!ame_settings_revert(NULL));
    CHECK(ame_settings_apply(NULL) == -1);
    test_reset();
    test_combined_import_reset_save();
    test_schema();
    printf("settings data: %s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
