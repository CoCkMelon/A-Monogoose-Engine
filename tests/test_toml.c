/* Internal TOML dependency smoke/regression tests, not the settings API. */
#include "../src/internal/toml_private.h"
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); failures++; } } while (0)

static toml_result_t parse(const char *s) { return toml_parse(s, (int)strlen(s)); }

/* Exercise cleanup on allocation failure. These option changes are confined to
 * this single-threaded test, and restored only after each result is freed. */
static int alloc_count, fail_at, live_allocs;
static void *failing_realloc(void *ptr, size_t size)
{
    if (++alloc_count == fail_at) return NULL;
    void *p = realloc(ptr, size);
    if (p && !ptr) ++live_allocs;
    return p;
}
static void failing_free(void *ptr)
{
    if (ptr) --live_allocs;
    free(ptr);
}
static void check_oom(const char *text)
{
    toml_option_t opt = toml_default_option();
    opt.mem_realloc = failing_realloc;
    opt.mem_free = failing_free;
    toml_set_option(opt);
    int reached_success = 0;
    for (int i = 1; i < 1000; ++i) {
        alloc_count = 0; fail_at = i; live_allocs = 0;
        toml_result_t r = parse(text);
        if (r.ok) reached_success = 1;
        else CHECK(r.errmsg[0]);
        toml_free(r);
        CHECK(live_allocs == 0);
        if (reached_success) break;
    }
    CHECK(reached_success);
    toml_set_option(toml_default_option());
}

static void must_reject(const char *s)
{
    toml_result_t r = parse(s);
    if (r.ok) { fprintf(stderr, "accepted invalid input: %s\n", s); failures++; }
    else CHECK(r.errmsg[0] != '\0');
    toml_free(r);
}

int main(void)
{
    const char *doc =
        "title = \"hello\\nworld\"\n"
        "[display]\nwidth = 1920\nscale = 1.25\nenabled = true\n"
        "pos = [12.5, -3.0]\n"
        "[\"quoted.section\"]\n\"strange.key\" = 'literal'\n"
        "[[settings]]\nid = \"one\"\ndefault = 9223372036854775807\n"
        "[[settings]]\nid = \"two\"\ndefault = -9223372036854775808\n";
    toml_result_t r = parse(doc);
    CHECK(r.ok);
    if (r.ok) {
        toml_datum_t title = toml_get(r.toptab, "title");
        CHECK(title.type == TOML_STRING && title.u.str.len == 11 && strcmp(title.u.s, "hello\nworld") == 0);
        toml_datum_t display = toml_get(r.toptab, "display");
        CHECK(display.type == TOML_TABLE);
        toml_datum_t width = toml_get(display, "width");
        CHECK(width.type == TOML_INT64 && width.u.int64 == 1920);
        toml_datum_t scale = toml_get(display, "scale");
        CHECK(scale.type == TOML_FP64 && scale.u.fp64 == 1.25);
        toml_datum_t enabled = toml_get(display, "enabled");
        CHECK(enabled.type == TOML_BOOLEAN && enabled.u.boolean);
        toml_datum_t pos = toml_get(display, "pos");
        CHECK(pos.type == TOML_ARRAY && pos.u.arr.size == 2);
        if (pos.type == TOML_ARRAY && pos.u.arr.size == 2) {
            CHECK(pos.u.arr.elem[0].type == TOML_FP64 && pos.u.arr.elem[0].u.fp64 == 12.5);
            CHECK(pos.u.arr.elem[1].type == TOML_FP64 && pos.u.arr.elem[1].u.fp64 == -3.0);
        }
        CHECK(toml_get(display, "missing").type == TOML_UNKNOWN);
        toml_datum_t q = toml_get(r.toptab, "quoted.section");
        toml_datum_t v = toml_get(q, "strange.key");
        CHECK(v.type == TOML_STRING && strcmp(v.u.s, "literal") == 0);
        toml_datum_t settings = toml_get(r.toptab, "settings");
        CHECK(settings.type == TOML_ARRAY && settings.u.arr.size == 2);
        if (settings.type == TOML_ARRAY && settings.u.arr.size == 2) {
            toml_datum_t a = toml_get(settings.u.arr.elem[0], "default");
            toml_datum_t b = toml_get(settings.u.arr.elem[1], "default");
            CHECK(a.type == TOML_INT64 && a.u.int64 == INT64_MAX);
            CHECK(b.type == TOML_INT64 && b.u.int64 == INT64_MIN);
        }
    } else fprintf(stderr, "unexpected parse failure: %s\n", r.errmsg);
    toml_free(r);

    must_reject("x = [1, 2\n");
    must_reject("x = 1\nx = 2\n");
    must_reject("x = 01\n");
    must_reject("x = 9223372036854775808\n");
    must_reject("x = \"bad\\q\"\n");
    must_reject("[bad\nname = 1\n");
    const char invalid_utf8[] = { 'x',' ','=',' ','\"',(char)0xc0,(char)0xaf,'\"','\n',0 };
    must_reject(invalid_utf8); /* must reject even without calling global setter */
    check_oom(doc);
    const char nul_input[] = { 'x',' ','=',' ','1','\n',0,'y',' ','=',' ','2','\n' };
    r = toml_parse(nul_input, (int)sizeof nul_input);
    CHECK(!r.ok && r.errmsg[0]);
    toml_free(r);
    char deep[256]; int n = 0;
    memcpy(deep, "x = ", 4); n = 4;
    for (int i = 0; i < 40; ++i) deep[n++] = '[';
    deep[n++] = '1';
    for (int i = 0; i < 40; ++i) deep[n++] = ']';
    deep[n++] = '\n'; deep[n] = 0;
    must_reject(deep);

    /* Deliberately documents 1.1 rather than pretending strict 1.0. */
    r = parse("x = \"\\x41\"\n");
    CHECK(r.ok);
    if (r.ok) { toml_datum_t x = toml_get(r.toptab, "x"); CHECK(x.type == TOML_STRING && strcmp(x.u.s, "A") == 0); }
    toml_free(r);

    r = parse("x = 1\ny = \"\\u0000z\"\n");
    CHECK(r.ok);
    if (r.ok) { toml_datum_t y = toml_get(r.toptab, "y"); CHECK(y.type == TOML_STRING && y.u.str.len == 2 && y.u.str.ptr[0] == 0 && y.u.str.ptr[1] == 'z'); }
    toml_free(r);
    printf("TOML private dependency: %s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
