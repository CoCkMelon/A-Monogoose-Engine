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
    printf("settings data: %s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
