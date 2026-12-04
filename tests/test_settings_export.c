/* In-memory profile export is dimension-neutral and performs no I/O. */
#include "ame/settings.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); ++failures; } } while (0)
static const char defs[] =
    "[[category]]\nname='test'\n"
    "[[category.setting]]\nid=\"line\\nquote\\\"\\\\end\"\nlabel='Flag'\ntype='bool'\ndefault=true\nsupport='supported'\nlive=true\n"
    "[[category.setting]]\nid='mode'\nlabel='Mode'\ntype='enum'\noptions=['a','b']\ndefault='a'\nsupport='supported'\nlive=true\n"
    "[[category.setting]]\nid='integer'\nlabel='Integer'\ntype='int'\ndefault=0\nsupport='supported'\nlive=true\n"
    "[[category.setting]]\nid='unbound'\nlabel='Unbound'\ntype='bool'\ndefault=false\nsupport='supported'\nlive=true\n"
    "[[category.setting]]\nid='unavailable'\nlabel='Unavailable'\ntype='bool'\ndefault=false\nsupport='unsupported_build'\nlive=true\n";
static const char key[] = "line\nquote\"\\end";
int main(void) {
    ame_settings *s = ame_settings_create(defs, sizeof defs - 1);
    ame_settings *target = ame_settings_create(defs, sizeof defs - 1);
    CHECK(s && target);
    if (!s || !target) goto done;
    CHECK(ame_settings_bind(s, key, NULL, NULL));
    CHECK(ame_settings_bind(s, "mode", NULL, NULL));
    CHECK(ame_settings_bind(s, "integer", NULL, NULL));
    CHECK(ame_settings_bind(target, key, NULL, NULL));
    CHECK(ame_settings_bind(target, "mode", NULL, NULL));
    CHECK(ame_settings_bind(target, "integer", NULL, NULL));
    ame_setting_value v = {.type = AME_SETTING_BOOL, .as.b = false}, out;
    CHECK(ame_settings_set(s, key, &v));
    v = (ame_setting_value){.type = AME_SETTING_ENUM, .as.s = "b"};
    CHECK(ame_settings_set(s, "mode", &v));
    v = (ame_setting_value){.type = AME_SETTING_INT, .as.i = INT64_MIN};
    CHECK(ame_settings_set(s, "integer", &v));
    CHECK(ame_settings_apply(s) == 0);
    v = (ame_setting_value){.type = AME_SETTING_ENUM, .as.s = "a"};
    CHECK(ame_settings_set(s, "mode", &v)); /* not applied */
    const char expected[] = "[settings]\n\"line\\u000aquote\\\"\\\\end\" = false\n\"mode\" = \"b\"\n\"integer\" = -9223372036854775808\n";
    size_t n = 0;
    CHECK(ame_settings_export_toml(s, NULL, 0, &n) && n == sizeof expected - 1);
    char *buf = malloc(n + 2);
    CHECK(buf != NULL);
    if (!buf) goto done;
    memset(buf, 'Z', n + 2);
    size_t actual = 0;
    CHECK(!ame_settings_export_toml(s, buf, 0, &actual) && actual == n);
    CHECK(!ame_settings_export_toml(s, buf, n, &actual) && actual == n);
    for (size_t i = 0; i < n + 2; ++i) CHECK(buf[i] == 'Z');
    CHECK(ame_settings_export_toml(s, buf, n + 1, &actual));
    CHECK(actual == n && !memcmp(buf, expected, n + 1) && buf[n + 1] == 'Z');
    CHECK(ame_settings_stage_toml(target, buf, n, true, NULL, NULL) == 0);
    CHECK(ame_settings_pending(target, key, &out) && !out.as.b);
    CHECK(ame_settings_pending(target, "mode", &out) && !strcmp(out.as.s, "b"));
    CHECK(ame_settings_pending(target, "integer", &out) && out.as.i == INT64_MIN);
    free(buf);
done:
    ame_settings_destroy(s);
    ame_settings_destroy(target);
    printf("settings export: %s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
