#include "ame/settings.h"
#include "ame/fs.h"
#include "ame/error.h"
#include <float.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x);                           \
            ++failures;                                                                            \
        }                                                                                          \
    } while (0)
static const char *pref(void) {
    return "./ame_settings_io_pref/";
}
static int apply_ok(const char *id, const ame_setting_value *v, void *u) {
    (void)id;
    (void)v;
    ++*(int *)u;
    return 0;
}
static int skipped;
static void diagnostic(const char *id, const char *reason, void *u) {
    (void)u;
    CHECK(id && *id && reason && *reason);
    ++skipped;
}
static void guarded_diagnostic(const char *id, const char *reason, void *user) {
    ame_settings *s = user;
    ame_setting_value v = {.type = AME_SETTING_INT, .as.i = 3};
    (void)id;
    (void)reason;
    CHECK(!ame_settings_set(s, "count", &v));
    CHECK(!ame_settings_save_file(s, "forbidden.toml"));
    size_t n = 0;
    CHECK(!ame_settings_export_toml(s, NULL, 0, &n));
    CHECK(ame_settings_stage_toml(s, "[settings]", 10, true, NULL, NULL) == -1);
    ame_settings_destroy(s); /* refused during diagnostic */
    ++skipped;
}
static const char defs[] = "[[category]]\nname='cat'\n"
                           "[[category.setting]]\nid='count'\nlabel='Count'\ntype='int'\ndefault="
                           "1\nmin=0\nmax=99\nsupport='supported'\n"
                           "[[category.setting]]\nid='name'\nlabel='Name'\ntype='string'\ndefault='"
                           "default'\nsupport='supported'\nlive=true\n"
                           "[[category.setting]]\nid='gain'\nlabel='Gain'\ntype='float'\ndefault=1."
                           "0\nsupport='supported'\nlive=true\n"
                           "[[category.setting]]\nid='future'\nlabel='Future'\ntype='bool'"
                           "\ndefault=false\nsupport='not_implemented'\nlive=true\n";
static int write_resolved(const char *rel, const char *text) {
    FILE *f = ame_fs_fopen(rel, "wb");
    if (!f)
        return 0;
    int ok = fputs(text, f) >= 0;
    if (fclose(f) != 0)
        ok = 0;
    return ok;
}
static int file_equals(const char *path, const char *text) {
    FILE *f = fopen(path, "rb");
    if (!f)
        return 0;
    char buf[4096];
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    int good = !ferror(f);
    fclose(f);
    buf[n] = 0;
    return good && !strcmp(buf, text);
}
static ame_settings *make(int *calls) {
    ame_settings *s = ame_settings_create(defs, strlen(defs));
    CHECK(s != NULL);
    if (!s)
        return NULL;
    CHECK(ame_settings_bind(s, "count", apply_ok, calls));
    CHECK(ame_settings_bind(s, "name", NULL, NULL));
    CHECK(ame_settings_bind(s, "gain", NULL, NULL));
    return s;
}
static void test_profile_stage(void) {
    int calls = 0;
    ame_settings *s = make(&calls);
    if (!s) return;
    ame_setting_value v = {.type = AME_SETTING_STRING, .as.s = "existing"}, out;
    CHECK(ame_settings_set(s, "name", &v));
    const char valid[] = "[settings]\ncount=7\ngain=2.5\n" "trailing-invalid-bytes";
    size_t valid_len = sizeof valid - sizeof "trailing-invalid-bytes";
    CHECK(ame_settings_stage_toml(s, valid, valid_len, true, diagnostic, NULL) == 0);
    CHECK(calls == 0);
    CHECK(ame_settings_pending(s, "count", &out) && out.as.i == 7);
    CHECK(ame_settings_effective(s, "count", &out) && out.as.i == 1);
    CHECK(ame_settings_effective(s, "gain", &out) && out.as.f == 2.5);
    CHECK(ame_settings_pending(s, "name", &out) && !strcmp(out.as.s, "existing"));
    const char bad[] = "[settings]\ncount=8\nname='profile'\nunknown=1\nfuture=true\ngain=9\n";
    skipped = 0;
    CHECK(ame_settings_stage_toml(s, bad, sizeof bad - 1, true, guarded_diagnostic, s) == 3);
    CHECK(skipped == 3);
    CHECK(ame_settings_pending(s, "count", &out) && out.as.i == 7);
    CHECK(ame_settings_pending(s, "name", &out) && !strcmp(out.as.s, "existing"));
    CHECK(ame_settings_pending(s, "gain", &out) && out.as.f == 2.5);
    skipped = 0;
    CHECK(ame_settings_stage_toml(s, bad, sizeof bad - 1, false, diagnostic, NULL) == 3);
    CHECK(skipped == 3);
    CHECK(ame_settings_pending(s, "count", &out) && out.as.i == 8);
    CHECK(ame_settings_pending(s, "name", &out) && !strcmp(out.as.s, "profile"));
    CHECK(ame_settings_pending(s, "gain", &out) && out.as.f == 2.5);
    const char extra[] = "[settings]\ncount=9\n[extra]\nx=1\n";
    CHECK(ame_settings_stage_toml(s, extra, sizeof extra - 1, true, NULL, NULL) == 1);
    CHECK(ame_settings_pending(s, "count", &out) && out.as.i == 8);
    CHECK(ame_settings_stage_toml(s, "[settings]\ncount=", 17, true, NULL, NULL) == -1);
    CHECK(ame_settings_stage_toml(s, NULL, 0, true, NULL, NULL) == -1);
    CHECK(ame_settings_stage_toml(s, "", (size_t)INT_MAX + 1, true, NULL, NULL) == -1);
    CHECK(ame_settings_pending(s, "count", &out) && out.as.i == 8);
    CHECK(ame_settings_apply(s) == 0 && calls == 1);
    CHECK(ame_settings_applied(s, "count", &out) && out.as.i == 8);
    ame_settings_destroy(s);
}
static void test_profile_export(void) {
    int calls = 0;
    ame_fs_ops ops = {.pref_path = pref, .asset_to_file = NULL};
    ame_fs_set_ops(&ops);
    ame_settings *s = make(&calls), *target = make(&calls);
    if (!s || !target) goto done;
    ame_setting_value value = {.type = AME_SETTING_STRING,
        .as.s = "quote \" slash \\\n\\t\001 snow ☃"}, out;
    CHECK(ame_settings_set(s, "name", &value));
    value = (ame_setting_value){.type = AME_SETTING_INT, .as.i = 42};
    CHECK(ame_settings_set(s, "count", &value));
    value = (ame_setting_value){.type = AME_SETTING_FLOAT, .as.f = -0.0};
    CHECK(ame_settings_set(s, "gain", &value));
    CHECK(ame_settings_apply(s) == 0);
    value = (ame_setting_value){.type = AME_SETTING_INT, .as.i = 61};
    CHECK(ame_settings_set(s, "count", &value)); /* must not export pending */
    size_t n = 0, n2 = 0;
    CHECK(!ame_settings_export_toml(NULL, NULL, 0, &n));
    CHECK(!ame_settings_export_toml(s, NULL, 1, &n));
    CHECK(!ame_settings_export_toml(s, NULL, 0, NULL));
    CHECK(ame_settings_export_toml(s, NULL, 0, &n) && n > 0);
    char *buf = malloc(n + 2);
    CHECK(buf != NULL);
    if (!buf) goto done;
    memset(buf, 'X', n + 2);
    CHECK(!ame_settings_export_toml(s, buf, n, &n2) && n2 == n);
    for (size_t i = 0; i < n + 2; ++i) CHECK(buf[i] == 'X');
    CHECK(ame_settings_export_toml(s, buf, n + 1, &n2) && n2 == n);
    CHECK(buf[n] == '\0' && buf[n + 1] == 'X' && strlen(buf) == n);
    CHECK(strstr(buf, "future") == NULL);
    CHECK(ame_settings_save_file(s, "export-compare.toml"));
    CHECK(file_equals("./ame_settings_io_pref/export-compare.toml", buf));
    CHECK(ame_settings_stage_toml(target, buf, n, true, diagnostic, NULL) == 0);
    CHECK(ame_settings_pending(target, "count", &out) && out.as.i == 42);
    CHECK(ame_settings_pending(target, "name", &out) &&
          !strcmp(out.as.s, "quote \" slash \\\n\\t\001 snow ☃"));
    CHECK(ame_settings_pending(target, "gain", &out) && out.as.f == 0.0 && signbit(out.as.f));
    free(buf);
    remove("./ame_settings_io_pref/export-compare.toml");
    /* Check textual equivalence to the existing file writer for float extremes. */
    const double nums[] = {0.0, -0.0, 1.0, 1.25, 1e20, 1e-20, DBL_MAX, DBL_MIN, DBL_TRUE_MIN};
    for (size_t i = 0; i < sizeof nums / sizeof nums[0]; ++i) {
        value = (ame_setting_value){.type = AME_SETTING_FLOAT, .as.f = nums[i]};
        CHECK(ame_settings_set(s, "gain", &value));
        CHECK(ame_settings_apply(s) == 0);
        CHECK(ame_settings_export_toml(s, NULL, 0, &n));
        buf = malloc(n + 1);
        CHECK(buf != NULL);
        if (!buf) break;
        CHECK(ame_settings_export_toml(s, buf, n + 1, &n2));
        CHECK(ame_settings_save_file(s, "export-compare.toml"));
        CHECK(file_equals("./ame_settings_io_pref/export-compare.toml", buf));
        CHECK(ame_settings_stage_toml(target, buf, n, true, NULL, NULL) == 0);
        CHECK(ame_settings_pending(target, "gain", &out) && out.as.f == nums[i]);
        if (nums[i] == 0.0) CHECK(signbit(out.as.f) == signbit(nums[i]));
        free(buf);
    }
    remove("./ame_settings_io_pref/export-compare.toml");
    /* Every non-NUL ASCII control and DEL must survive escaping and parsing. */
    char controls[33];
    for (int i = 1; i <= 31; ++i) controls[i - 1] = (char)i;
    controls[31] = 0x7f;
    controls[32] = 0;
    value = (ame_setting_value){.type = AME_SETTING_STRING, .as.s = controls};
    CHECK(ame_settings_set(s, "name", &value));
    CHECK(ame_settings_apply(s) == 0);
    CHECK(ame_settings_export_toml(s, NULL, 0, &n));
    buf = malloc(n + 1);
    CHECK(buf != NULL);
    if (buf) {
        CHECK(ame_settings_export_toml(s, buf, n + 1, &n2));
        CHECK(ame_settings_save_file(s, "export-compare.toml"));
        CHECK(file_equals("./ame_settings_io_pref/export-compare.toml", buf));
        CHECK(ame_settings_stage_toml(target, buf, n, true, NULL, NULL) == 0);
        CHECK(ame_settings_pending(target, "name", &out) && !strcmp(out.as.s, controls));
        free(buf);
    }
    remove("./ame_settings_io_pref/export-compare.toml");
    /* A multi-megabyte sizing query and encode do not truncate offsets. */
    size_t biglen = 2u * 1024u * 1024u;
    char *big = malloc(biglen + 1);
    CHECK(big != NULL);
    if (big) {
        memset(big, 'x', biglen);
        big[biglen] = 0;
        value.as.s = big;
        CHECK(ame_settings_set(s, "name", &value));
        CHECK(ame_settings_apply(s) == 0);
        CHECK(ame_settings_export_toml(s, NULL, 0, &n) && n > biglen);
        buf = malloc(n + 1);
        CHECK(buf != NULL);
        if (buf) {
            CHECK(ame_settings_export_toml(s, buf, n + 1, &n2) && n == n2);
            CHECK(ame_settings_stage_toml(target, buf, n, true, NULL, NULL) == 0);
            CHECK(ame_settings_pending(target, "name", &out) && !strcmp(out.as.s, big));
            free(buf);
        }
        free(big);
    }
done:
    ame_settings_destroy(s);
    ame_settings_destroy(target);
    ame_fs_set_ops(NULL);
}
int main(void) {
    ame_fs_ops ops = {.pref_path = pref, .asset_to_file = NULL};
    ame_fs_set_ops(&ops);
    int calls = 0;
    ame_settings *s = make(&calls);
    if (!s)
        return 1;
    /* cwd collision must never shadow writable user state. */
    FILE *decoy = fopen("ame_settings_values.toml", "wb");
    CHECK(decoy != NULL);
    if (decoy) {
        fputs("[settings]\ncount = 77\n", decoy);
        fclose(decoy);
    }
    CHECK(ame_settings_load_file(s, "ame_settings_values.toml", 0, diagnostic, NULL) == -2);
    ame_setting_value v = {.type = AME_SETTING_INT, .as.i = 42};
    CHECK(ame_settings_set(s, "count", &v));
    v = (ame_setting_value){.type = AME_SETTING_STRING, .as.s = "quoted \"slash\\\n\t\001 snow ☃"};
    CHECK(ame_settings_set(s, "name", &v));
    v = (ame_setting_value){.type = AME_SETTING_FLOAT, .as.f = 2.0};
    CHECK(ame_settings_set(s, "gain", &v));
    CHECK(ame_settings_apply(s) == 0);
    CHECK(calls == 1);
    CHECK(ame_settings_save_file(s, "ame_settings_values.toml"));
    CHECK(file_equals("ame_settings_values.toml", "[settings]\ncount = 77\n"));
    ame_settings_destroy(s);
    calls = 0;
    s = make(&calls);
    CHECK(s != NULL);
    CHECK(ame_settings_load_file(s, "ame_settings_values.toml", 0, diagnostic, NULL) == 0);
    CHECK(ame_settings_applied(s, "count", &v) && v.as.i == 1);
    CHECK(ame_settings_pending(s, "count", &v) && v.as.i == 42);
    CHECK(ame_settings_pending(s, "name", &v) &&
          !strcmp(v.as.s, "quoted \"slash\\\n\t\001 snow ☃"));
    CHECK(ame_settings_pending(s, "gain", &v) && v.as.f == 2.0);
    CHECK(ame_settings_apply(s) == 0 && calls == 1);
    CHECK(write_resolved("ame_settings_values.toml",
                         "[settings]\ncount = 200\nname = 'okay'\nfuture = true\nunknown = 9\n"));
    skipped = 0;
    CHECK(ame_settings_load_file(s, "ame_settings_values.toml", 0, diagnostic, NULL) == 3 &&
          skipped == 3);
    CHECK(ame_settings_pending(s, "count", &v) && v.as.i == 42);
    CHECK(ame_settings_pending(s, "name", &v) && !strcmp(v.as.s, "okay"));
    const char extra[] = "[settings]\nname='still okay'\nunknown=8\n[extra]\nx=1\n";
    CHECK(write_resolved("ame_settings_values.toml", extra));
    skipped = 0;
    CHECK(ame_settings_load_file(s, "ame_settings_values.toml", sizeof extra - 1,
                                 guarded_diagnostic, s) == 2 &&
          skipped == 2);
    CHECK(ame_settings_pending(s, "name", &v) && !strcmp(v.as.s, "still okay"));
    CHECK(ame_settings_load_file(s, "ame_settings_values.toml", sizeof extra - 2, NULL, NULL) ==
          -1);
    CHECK(write_resolved("ame_settings_values.toml", "[settings]\nname = 'bad\n"));
    CHECK(ame_settings_load_file(s, "ame_settings_values.toml", 0, diagnostic, NULL) == -1);
    CHECK(ame_settings_pending(s, "name", &v) && !strcmp(v.as.s, "still okay"));
    CHECK(ame_settings_load_file(s, "ame_settings_values.toml", 4, diagnostic, NULL) == -1);
    CHECK(ame_settings_pending(s, "name", &v) && !strcmp(v.as.s, "still okay"));
    CHECK(write_resolved("ame_settings_values.toml", "previous"));
    /* A legacy stale temp is preserved but no longer blocks saving. */
    CHECK(write_resolved("ame_settings_values.toml.tmp", "existing temp"));
    CHECK(ame_settings_save_file(s, "ame_settings_values.toml"));
    CHECK(!file_equals("./ame_settings_io_pref/ame_settings_values.toml", "previous"));
    CHECK(file_equals("./ame_settings_io_pref/ame_settings_values.toml.tmp", "existing temp"));
    remove("./ame_settings_io_pref/ame_settings_values.toml.tmp");
    CHECK(write_resolved("ame_settings_values.toml", "previous"));
    CHECK(!ame_settings_save_file(s, "ame_settings_values.toml/no-destination"));
    CHECK(file_equals("./ame_settings_io_pref/ame_settings_values.toml", "previous"));
    /* A successfully written temp cannot replace a directory; its contents
     * remain intact and failed-temp cleanup must not delete the destination. */
    CHECK(write_resolved("blocked/keep", "sentinel"));
    CHECK(!ame_settings_save_file(s, "blocked"));
    CHECK(file_equals("./ame_settings_io_pref/blocked/keep", "sentinel"));
    FILE *failed_temp = fopen("./ame_settings_io_pref/blocked.tmp", "rb");
    CHECK(failed_temp == NULL);
    if (failed_temp)
        fclose(failed_temp);
    v = (ame_setting_value){.type = AME_SETTING_INT, .as.i = 61};
    CHECK(ame_settings_set(s, "count", &v));
    CHECK(ame_settings_save_file(s, "ame_settings_values.toml"));
    CHECK(!file_equals("./ame_settings_io_pref/ame_settings_values.toml", "previous"));
    /* Saving never persists pending edits, even when live or dirty. */
    ame_settings *saved = make(&calls);
    CHECK(saved != NULL);
    if (saved) {
        CHECK(ame_settings_load_file(saved, "ame_settings_values.toml", 0, diagnostic, NULL) == 0);
        CHECK(ame_settings_pending(saved, "count", &v) && v.as.i == 42);
        CHECK(ame_settings_pending(saved, "name", &v) &&
              !strcmp(v.as.s, "quoted \"slash\\\n\t\001 snow ☃"));
        ame_settings_destroy(saved);
    }
    /* Every emitted float must parse as float and round-trip, including
     * integral notation, extreme magnitudes, subnormals and signed zero. */
    const double nums[] = {0.0, -0.0, 1.0, 1.25, 1e20, 1e-20, DBL_MAX, DBL_MIN, DBL_TRUE_MIN};
    for (size_t i = 0; i < sizeof nums / sizeof nums[0]; ++i) {
        v = (ame_setting_value){.type = AME_SETTING_FLOAT, .as.f = nums[i]};
        CHECK(ame_settings_set(s, "gain", &v));
        CHECK(ame_settings_apply(s) == 0);
        CHECK(ame_settings_save_file(s, "ame_settings_values.toml"));
        ame_settings *fresh = make(&calls);
        CHECK(fresh != NULL);
        if (fresh) {
            CHECK(ame_settings_load_file(fresh, "ame_settings_values.toml", 0, diagnostic, NULL) ==
                  0);
            CHECK(ame_settings_pending(fresh, "gain", &v) && v.as.f == nums[i]);
            if (nums[i] == 0.0)
                CHECK(signbit(v.as.f) == signbit(nums[i]));
            ame_settings_destroy(fresh);
        }
    }
    remove("./ame_settings_io_pref/blocked/keep");
    ame_settings_destroy(s);
    CHECK(write_resolved("ame_settings_defs.toml", defs));
    ame_settings *from_file = ame_settings_create_file("ame_settings_defs.toml", 0);
    CHECK(from_file != NULL);
    ame_settings_destroy(from_file);
    CHECK(!ame_settings_create_file("ame_settings_defs.toml", 4));
    remove("ame_settings_values.toml");
    remove("./ame_settings_io_pref/ame_settings_values.toml");
    remove("./ame_settings_io_pref/ame_settings_defs.toml");
    ame_fs_set_ops(NULL);
    test_profile_stage();
    test_profile_export();
    printf("settings persistence: %s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
