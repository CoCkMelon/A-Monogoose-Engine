/* Inject failures into settings-owned allocations only. The parser's own OOM
 * paths are covered separately in test_toml. This is not an allocator API. */
#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
static int allocation, fail_at;
static void *test_malloc(size_t n) {
    if (++allocation == fail_at)
        return NULL;
    return malloc(n);
}
static void *test_calloc(size_t n, size_t size) {
    if (++allocation == fail_at)
        return NULL;
    return calloc(n, size);
}
static int fail_write_at, writes;
static size_t test_fwrite(const void *ptr, size_t size, size_t count, FILE *f) {
    if (++writes == fail_write_at) {
        errno = EIO;
        return 0;
    }
    return fwrite(ptr, size, count, f);
}
static int fail_flush;
static int test_fflush(FILE *f) {
    if (fail_flush) {
        errno = EIO;
        return EOF;
    }
    return fflush(f);
}
#define malloc test_malloc
#define calloc test_calloc
#define fflush test_fflush
#define fwrite test_fwrite
#include "../src/settings.c"
#undef malloc
#undef calloc
#undef fflush
#undef fwrite

#include <stdio.h>
static int failures;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x);                           \
            ++failures;                                                                            \
        }                                                                                          \
    } while (0)
static void inject(int n) {
    allocation = 0;
    fail_at = n;
}
static const char doc[] = "[[category]]\nname='text'\nlabel='Text settings'\n"
                          "[[category.setting]]\nid='a'\nlabel='A'\ntype='string'\ndefault='one'"
                          "\nsupport='supported'\nlive=true\nkeywords=['font','size']\n"
                          "[[category.setting]]\nid='b'\nlabel='B'\ntype='string'\ndefault='two'"
                          "\nsupport='supported'\nlive=true\n";
static void test_index_reset_oom(void) {
    const char *text = "[[category]]\nname='same'\n"
        "[[category.setting]]\nid='a'\nlabel='A'\ntype='string'\ndefault='a0'\nsupport='supported'\nlive=true\n"
        "[[category.setting]]\nid='b'\nlabel='B'\ntype='string'\ndefault='b0'\nsupport='supported'\nlive=true\n"
        "[[category]]\nname='same'\n"
        "[[category.setting]]\nid='c'\nlabel='C'\ntype='string'\ndefault='c0'\nsupport='supported'\nlive=true\n";
    inject(0);
    ame_settings *s = ame_settings_create(text, strlen(text));
    CHECK(s != NULL);
    if (!s) return;
    CHECK(ame_settings_bind(s, "a", NULL, NULL));
    CHECK(ame_settings_bind(s, "b", NULL, NULL));
    CHECK(ame_settings_bind(s, "c", NULL, NULL));
    ame_setting_value v = {.type=AME_SETTING_STRING, .as.s="changed"}, out;
    CHECK(ame_settings_set(s, "a", &v));
    CHECK(ame_settings_set(s, "b", &v));
    CHECK(ame_settings_set(s, "c", &v));
    for (int n = 1; n <= 3; ++n) {
        inject(n);
        CHECK(!ame_settings_reset_category_at(s, 0));
        CHECK(ame_last_error_code() == AME_ERR_OUT_OF_MEMORY);
        CHECK(ame_settings_pending(s, "a", &out) && !strcmp(out.as.s, "changed"));
        CHECK(ame_settings_pending(s, "b", &out) && !strcmp(out.as.s, "changed"));
        CHECK(ame_settings_pending(s, "c", &out) && !strcmp(out.as.s, "changed"));
    }
    inject(0);
    CHECK(ame_settings_reset_category_at(s, 0));
    CHECK(ame_settings_pending(s, "a", &out) && !strcmp(out.as.s, "a0"));
    CHECK(ame_settings_pending(s, "b", &out) && !strcmp(out.as.s, "b0"));
    CHECK(ame_settings_pending(s, "c", &out) && !strcmp(out.as.s, "changed"));
    ame_settings_destroy(s);
}
int main(void) {
    test_index_reset_oom();
    int saw_success = 0;
    for (int n = 1; n < 100; ++n) {
        inject(n);
        ame_clear_error();
        ame_settings *s = ame_settings_create(doc, sizeof doc - 1);
        if (s) {
            saw_success = 1;
            ame_settings_destroy(s);
            break;
        }
        CHECK(ame_last_error_code() == AME_ERR_OUT_OF_MEMORY);
    }
    CHECK(saw_success);
    inject(0);
    ame_settings *s = ame_settings_create(doc, sizeof doc - 1);
    CHECK(s != NULL);
    if (!s)
        return 1;
    /* Metadata getters must remain usable under allocator failure. */
    inject(1);
    ame_setting_category cat;
    CHECK(ame_settings_category_count(s) == 1);
    CHECK(ame_settings_category_at(s, 0, &cat));
    CHECK(!strcmp(cat.name, "text") && !strcmp(cat.label, "Text settings") && cat.count == 2);
    CHECK(ame_settings_keyword_count(s, "a") == 2);
    CHECK(!strcmp(ame_settings_keyword_at(s, "a", 1), "size"));
    CHECK(allocation == 0);
    inject(0);
    CHECK(ame_settings_bind(s, "a", NULL, NULL));
    CHECK(ame_settings_bind(s, "b", NULL, NULL));
    ame_setting_value v = {.type = AME_SETTING_STRING, .as.s = "new-a"}, out;
    inject(1);
    CHECK(!ame_settings_set(s, "a", &v));
    CHECK(ame_last_error_code() == AME_ERR_OUT_OF_MEMORY);
    CHECK(ame_settings_pending(s, "a", &out) && !strcmp(out.as.s, "one"));
    inject(0);
    CHECK(ame_settings_set(s, "a", &v));
    v.as.s = "new-b";
    CHECK(ame_settings_set(s, "b", &v));
    /* Reset must stage the entire selection before changing either row. */
    for (int n = 1; n <= 3; ++n) {
        inject(n);
        CHECK(!ame_settings_reset(s, "text"));
        CHECK(ame_last_error_code() == AME_ERR_OUT_OF_MEMORY);
        CHECK(ame_settings_pending(s, "a", &out) && !strcmp(out.as.s, "new-a"));
        CHECK(ame_settings_pending(s, "b", &out) && !strcmp(out.as.s, "new-b"));
    }
    inject(0);
    CHECK(ame_settings_reset(s, "text"));
    CHECK(ame_settings_pending(s, "a", &out) && !strcmp(out.as.s, "one"));
    CHECK(ame_settings_pending(s, "b", &out) && !strcmp(out.as.s, "two"));
    v.as.s = "new-a"; CHECK(ame_settings_set(s, "a", &v));
    v.as.s = "new-b"; CHECK(ame_settings_set(s, "b", &v));
    /* allocate staging table + first string, fail while cloning second */
    inject(3);
    CHECK(!ame_settings_revert(s));
    CHECK(ame_settings_pending(s, "a", &out) && !strcmp(out.as.s, "new-a"));
    CHECK(ame_settings_pending(s, "b", &out) && !strcmp(out.as.s, "new-b"));
    /* failure to stage first applied string does not block the second */
    inject(1);
    CHECK(ame_settings_apply(s) == 1);
    ame_setting_info info;
    CHECK(ame_settings_info_at(s, 0, &info) && info.dirty && info.last_apply_result == -1);
    CHECK(ame_settings_applied(s, "a", &out) && !strcmp(out.as.s, "one"));
    CHECK(ame_settings_applied(s, "b", &out) && !strcmp(out.as.s, "new-b"));
    inject(0);
    CHECK(ame_settings_apply(s) == 0);
    CHECK(ame_settings_applied(s, "a", &out) && !strcmp(out.as.s, "new-a"));
    /* A preset/profile span stages all selected values before commit. */
    const char preset[] = "[settings]\na='preset-a'\nb='preset-b'\n";
    for (int n = 1; n <= 3; ++n) {
        inject(n);
        CHECK(ame_settings_stage_toml(s, preset, sizeof preset - 1, true, NULL, NULL) == -1);
        CHECK(ame_last_error_code() == AME_ERR_OUT_OF_MEMORY);
        CHECK(ame_settings_pending(s, "a", &out) && !strcmp(out.as.s, "new-a"));
        CHECK(ame_settings_pending(s, "b", &out) && !strcmp(out.as.s, "new-b"));
    }
    inject(0);
    CHECK(ame_settings_stage_toml(s, preset, sizeof preset - 1, true, NULL, NULL) == 0);
    CHECK(ame_settings_pending(s, "a", &out) && !strcmp(out.as.s, "preset-a"));
    CHECK(ame_settings_pending(s, "b", &out) && !strcmp(out.as.s, "preset-b"));
    CHECK(ame_settings_revert(s));
    /* Profile export is allocation-free, even with allocation failure armed. */
    inject(1);
    size_t export_len = 0;
    char exported[256];
    CHECK(ame_settings_export_toml(s, NULL, 0, &export_len));
    CHECK(ame_settings_export_toml(s, exported, sizeof exported, &export_len));
    CHECK(allocation == 0 && strstr(exported, "new-a") && strstr(exported, "new-b"));
    inject(0);
    /* Fail each settings-owned load allocation (read, staging, two strings).
     * Neither first nor second pending value may change on a fatal failure. */
    ame_fs_ops fsops = {0};
    ame_fs_set_ops(&fsops);
    char path[1024];
    CHECK(ame_fs_write_path("settings_oom_values.toml", path, sizeof path) != NULL);
    FILE *file = fopen(path, "wb");
    CHECK(file != NULL);
    if (file) {
        fputs("[settings]\na='loaded-a'\nb='loaded-b'\n", file);
        fclose(file);
    }
    for (int n = 1; n <= 4; ++n) {
        inject(n);
        CHECK(ame_settings_load_file(s, "settings_oom_values.toml", 0, NULL, NULL) == -1);
        CHECK(ame_settings_pending(s, "a", &out) && !strcmp(out.as.s, "new-a"));
        CHECK(ame_settings_pending(s, "b", &out) && !strcmp(out.as.s, "new-b"));
    }
    inject(0);
    CHECK(ame_settings_load_file(s, "settings_oom_values.toml", 0, NULL, NULL) == 0);
    CHECK(ame_settings_pending(s, "a", &out) && !strcmp(out.as.s, "loaded-a"));
    CHECK(ame_settings_pending(s, "b", &out) && !strcmp(out.as.s, "loaded-b"));
    /* A mid-stream encoder failure must never replace the old file. */
    writes = 0;
    fail_write_at = 5;
    CHECK(!ame_settings_save_file(s, "settings_oom_values.toml"));
    fail_write_at = 0;
    CHECK(writes >= 5);
    FILE *unchanged = fopen(path, "rb");
    CHECK(unchanged != NULL);
    if (unchanged) {
        char buffer[128] = {0};
        size_t len = fread(buffer, 1, sizeof buffer - 1, unchanged);
        CHECK(len > 0 && !strcmp(buffer, "[settings]\na='loaded-a'\nb='loaded-b'\n"));
        fclose(unchanged);
    }
    /* Failed flush never replaces the previous destination. */
    fail_flush = 1;
    CHECK(!ame_settings_save_file(s, "settings_oom_values.toml"));
    fail_flush = 0;
    FILE *old = fopen(path, "rb");
    CHECK(old != NULL);
    if (old) {
        char buffer[128] = {0};
        size_t len = fread(buffer, 1, sizeof buffer - 1, old);
        CHECK(len > 0 && !strcmp(buffer, "[settings]\na='loaded-a'\nb='loaded-b'\n"));
        fclose(old);
    }
    char temp[1024];
    CHECK(ame_fs_write_path("settings_oom_values.toml.tmp", temp, sizeof temp) != NULL);
    FILE *stale = fopen(temp, "rb");
    CHECK(stale == NULL);
    if (stale)
        fclose(stale);
    remove(path);
    ame_fs_set_ops(NULL);
    ame_settings_destroy(s);
    printf("settings allocation failure: %s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
