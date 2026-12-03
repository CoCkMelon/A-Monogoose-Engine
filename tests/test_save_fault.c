/* Exercise save-owned allocation and flush failures without changing parser allocations. */
#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
static int fail_alloc, fail_flush;
static void *injected_malloc(size_t n) { return fail_alloc ? NULL : malloc(n); }
static int injected_fflush(FILE *f) {
    if (fail_flush) {
        errno = EIO;
        return EOF;
    }
    return fflush(f);
}
#define malloc injected_malloc
#define fflush injected_fflush
#include "../src/save.c"
#undef malloc
#undef fflush
#include <string.h>
static int failures;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x);                                   \
            ++failures;                                                                            \
        }                                                                                          \
    } while (0)
static const char *pref(void) { return "./ame_save_fault/"; }
static int write_cb(ame_save_writer *w, void *p) {
    (void)p;
    return ame_save_begin_section(w, "p") && ame_save_put_i(w, "n", 4) ? 0 : -1;
}
static int calls;
static int read_cb(const ame_save_reader *r, int v, void *p) {
    (void)r;
    (void)v;
    (void)p;
    calls++;
    return 0;
}
static int same(const char *p, const char *s) {
    char b[64] = {0};
    FILE *f = fopen(p, "rb");
    if (!f)
        return 0;
    (void)fread(b, 1, sizeof b - 1, f);
    fclose(f);
    return !strcmp(b, s);
}
int main(void) {
    ame_fs_ops ops = {.pref_path = pref};
    ame_fs_set_ops(&ops);
    const char *path = "data.toml";
    FILE *f = ame_fs_fopen(path, "wb");
    CHECK(f != NULL);
    if (!f)
        return 1;
    fputs("old", f);
    fclose(f);
    ame_save_desc d = {.version = 1, .write = write_cb, .read = read_cb};
    fail_flush = 1;
    CHECK(ame_save_write_file(path, &d, NULL) == -1);
    fail_flush = 0;
    CHECK(same("./ame_save_fault/data.toml", "old"));
    fail_alloc = 1;
    CHECK(ame_save_write_file(path, &d, NULL) == -1);
    fail_alloc = 0;
    CHECK(same("./ame_save_fault/data.toml", "old"));
    CHECK(ame_save_write_file(path, &d, NULL) == 0);
    fail_alloc = 1;
    CHECK(ame_save_read_file(path, &d, NULL, NULL, NULL) == -1);
    fail_alloc = 0;
    CHECK(calls == 0);
    CHECK(ame_save_read_file(path, &d, NULL, NULL, NULL) == 0 && calls == 1);
    remove("./ame_save_fault/data.toml");
    ame_fs_set_ops(NULL);
    return failures ? 1 : 0;
}
