/* Inject failures into settings-owned allocations only. The parser's own OOM
 * paths are covered separately in test_toml. This is not an allocator API. */
#include <stddef.h>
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
#define malloc test_malloc
#define calloc test_calloc
#include "../src/settings.c"
#undef malloc
#undef calloc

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
static const char doc[] = "[[category]]\nname='text'\n"
                          "[[category.setting]]\nid='a'\nlabel='A'\ntype='string'\ndefault='one'"
                          "\nsupport='supported'\nlive=true\n"
                          "[[category.setting]]\nid='b'\nlabel='B'\ntype='string'\ndefault='two'"
                          "\nsupport='supported'\nlive=true\n";
int main(void) {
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
    ame_settings_destroy(s);
    printf("settings allocation failure: %s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
