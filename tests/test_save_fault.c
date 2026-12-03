#define _POSIX_C_SOURCE 200809L
/* Exercise save-owned allocation and flush failures without changing parser allocations. */
#include <ame/fs.h>
#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
static int fail_replace;
static char failed_raw_temp[1024];
static int injected_replace(const char *tmp, const char *dst) {
    if (!fail_replace)
        return ame_fs_replace_file(tmp, dst);
    snprintf(failed_raw_temp, sizeof failed_raw_temp, "%s", tmp);
    errno = EIO;
    return -1;
}
#ifndef _WIN32
#include <unistd.h>
static int deny_temp_open, open_calls;
static FILE *injected_fopen(const char *path, const char *mode) {
    if (deny_temp_open && !strcmp(mode, "wbx")) {
        ++open_calls;
        errno = EACCES;
        return NULL;
    }
    return fopen(path, mode);
}
#endif
static time_t frozen_time(time_t *out) {
    if (out)
        *out = (time_t)0x1234;
    return (time_t)0x1234;
}
static int fail_alloc, fail_flush;
static void *injected_malloc(size_t n) { return fail_alloc ? NULL : malloc(n); }
static int injected_fflush(FILE *f) {
    if (fail_flush) {
        errno = EIO;
        return EOF;
    }
    return fflush(f);
}
#define time frozen_time
#define ame_fs_replace_file injected_replace
#ifndef _WIN32
#define fopen injected_fopen
#endif
#define malloc injected_malloc
#define fflush injected_fflush
#include "../src/save.c"
#undef time
#undef ame_fs_replace_file
#ifndef _WIN32
#undef fopen
#endif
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
    /* Force a real collision and then all 128 candidates. Exclusive opens
     * must never truncate or remove foreign files; only EEXIST is retried. */
    char raw[1024], resolved[1024], file[1024], candidate[64];
    CHECK(ame_fs_write_path("reserved.tmp.1234.0", file, sizeof file) != NULL);
    FILE *foreign = fopen(file, "wb");
    CHECK(foreign != NULL);
    if (foreign) {
        fputs("foreign", foreign);
        fclose(foreign);
    }
    FILE *owned = ame_persist_open_temp("reserved", raw, sizeof raw, resolved, sizeof resolved);
    CHECK(owned != NULL && !strcmp(raw, "reserved.tmp.1234.1"));
    if (owned)
        fclose(owned);
    CHECK(same(file, "foreign"));
    remove(resolved);
    remove(file);
    for (unsigned i = 2; i < 2 + AME_PERSIST_TEMP_ATTEMPTS; ++i) {
        snprintf(candidate, sizeof candidate, "reserved.tmp.1234.%x", i);
        CHECK(ame_fs_write_path(candidate, file, sizeof file) != NULL);
        foreign = fopen(file, "wb");
        CHECK(foreign != NULL);
        if (foreign) {
            fputs("foreign", foreign);
            fclose(foreign);
        }
    }
    errno = 0;
    owned = ame_persist_open_temp("reserved", raw, sizeof raw, resolved, sizeof resolved);
    CHECK(!owned && errno == EEXIST);
    if (owned)
        fclose(owned);
    for (unsigned i = 2; i < 2 + AME_PERSIST_TEMP_ATTEMPTS; ++i) {
        snprintf(candidate, sizeof candidate, "reserved.tmp.1234.%x", i);
        CHECK(ame_fs_write_path(candidate, file, sizeof file) != NULL);
        CHECK(same(file, "foreign"));
        remove(file);
    }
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
    /* Collision probes consumed 0..129; this failed flush owned 130. */
    CHECK(ame_fs_write_path("data.toml.tmp.1234.82", file, sizeof file) != NULL);
    FILE *failed_temp = fopen(file, "rb");
    CHECK(failed_temp == NULL);
    if (failed_temp)
        fclose(failed_temp);
    char tiny[4];
    errno = 0;
    CHECK(!ame_persist_open_temp("reserved", tiny, sizeof tiny, resolved, sizeof resolved) &&
          errno == ENAMETOOLONG);
#ifndef _WIN32
    deny_temp_open = 1;
    open_calls = 0;
    CHECK(!ame_persist_open_temp("reserved", raw, sizeof raw, resolved, sizeof resolved) &&
          errno == EACCES && open_calls == 1);
    deny_temp_open = 0;
#endif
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
#ifndef _WIN32
    FILE *victim = ame_fs_fopen("victim", "wb");
    CHECK(victim != NULL);
    if (victim) {
        fputs("safe", victim);
        fclose(victim);
    }
    /* Next serial is 0x87: an attacker-controlled symlink is a collision,
     * never followed or deleted, and the following candidate is ours. */
    const char *link = "./ame_save_fault/reserved.tmp.1234.87";
    remove(link);
    CHECK(symlink("victim", link) == 0);
    owned = ame_persist_open_temp("reserved", raw, sizeof raw, resolved, sizeof resolved);
    CHECK(owned && !strcmp(raw, "reserved.tmp.1234.88"));
    if (owned)
        fclose(owned);
    CHECK(same("./ame_save_fault/victim", "safe") && same(link, "safe"));
    remove(resolved);
    remove(link);
    remove("./ame_save_fault/victim");
#endif
    char previous[512] = {0};
    FILE *before_replace = fopen("./ame_save_fault/data.toml", "rb");
    CHECK(before_replace != NULL);
    if (before_replace) {
        (void)fread(previous, 1, sizeof previous - 1, before_replace);
        fclose(before_replace);
    }
    fail_replace = 1;
    CHECK(ame_save_write_file(path, &d, NULL) == AME_SAVE_ERROR);
    fail_replace = 0;
    CHECK(same("./ame_save_fault/data.toml", previous));
    CHECK(failed_raw_temp[0] && ame_fs_write_path(failed_raw_temp, file, sizeof file));
    failed_temp = fopen(file, "rb");
    CHECK(failed_temp == NULL);
    if (failed_temp)
        fclose(failed_temp);
    remove("./ame_save_fault/data.toml");
    ame_fs_set_ops(NULL);
    return failures ? 1 : 0;
}
