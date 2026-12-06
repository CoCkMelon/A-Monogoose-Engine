/* test_fs - the pref-path wrap (ame/fs.h): cwd/pref/asset resolution,
 * write-under-pref, absolute pass-through, ops override + restore. */
#include "ame/fs.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fail;
#define CHECK(cond)                                                            \
    do {                                                                       \
        if (!(cond)) {                                                         \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);             \
            g_fail = 1;                                                        \
        }                                                                      \
    } while (0)

static int content_is(const char *path, const char *expect)
{
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    char buf[128] = { 0 };
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    int ok = !ferror(f) && n == strlen(expect) && memcmp(buf, expect, n) == 0;
    fclose(f);
    return ok;
}

static int file_exists(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    fclose(f);
    return 1;
}

static int write_content(const char *path, const char *text)
{
    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    size_t n = strlen(text);
    int ok = fwrite(text, 1, n, f) == n;
    return fclose(f) == 0 && ok;
}

#ifndef __EMSCRIPTEN__
static void sync_seen(int ok, void *user)
{
    int *called = user;
    *called = ok ? 1 : -1;
}
#endif

/* This suite has its own CHECK harness and does not include utest.h, so it
 * carries its own temp-path helper. Same contract as ut_temp_path() there:
 * a REAL path in the platform's temp directory, because "/tmp/..." does not
 * exist on Windows (#249). */
static const char *fs_temp_path(const char *tag) {
    static char buf[512];
    static unsigned n = 0;
    const char *dir = getenv("TMPDIR");
#if defined(_WIN32)
    if (!dir || !*dir) dir = getenv("TEMP");
    if (!dir || !*dir) dir = getenv("TMP");
#endif
    if (!dir || !*dir) dir = "/tmp";
    snprintf(buf, sizeof buf, "%s/ame_fs_%s_%u", dir, tag, n++);
    return buf;
}

/* Both of these must be REAL absolute paths on the platform under test (#249):
 * the case below deliberately asserts that an absolute path passes through
 * ame_fs_write_path() untouched, so hard-coding "/tmp/x" would make the test
 * vacuous on Windows - it would be exercising a RELATIVE path there, and the
 * pass-through claim would never run. */
static char fs_pref_dir[512];
static char fs_abs_probe[512];

static const char *fake_pref(void)
{
    return fs_pref_dir;
}

static int fake_asset(const char *rel, const char *dst)
{
    if (strcmp(rel, "virtual.txt") != 0)
        return -1;
    FILE *f = fopen(dst, "wb");
    if (!f)
        return -1;
    fputs("asset!", f);
    fclose(f);
    return 0;
}

int main(void)
{
    /* absolute paths for this platform, resolved BEFORE any case runs */
    snprintf(fs_abs_probe, sizeof fs_abs_probe, "%s", fs_temp_path("abs"));
    snprintf(fs_pref_dir, sizeof fs_pref_dir, "%s/", fs_temp_path("pref"));

    /* builtin pref path always resolves (env or ./) */
    char builtin[1024];
    const char *pref = ame_fs_pref_path();
    CHECK(pref && pref[0]);
    snprintf(builtin, sizeof(builtin), "%s", pref);

    /* absolute paths pass through untouched, both directions */
    char buf[512];
    CHECK(ame_fs_write_path(fs_abs_probe, buf, sizeof(buf)) == buf);
    CHECK(strcmp(buf, fs_abs_probe) == 0);
    CHECK(ame_fs_read_path(fs_abs_probe, buf, sizeof(buf)) == buf);
    CHECK(strcmp(buf, fs_abs_probe) == 0);

    /* with ops installed: cwd wins over pref for reads */
    const ame_fs_ops ops = { fake_pref, fake_asset };
    ame_fs_set_ops(&ops);
    CHECK(ame_fs_pref_path() != NULL);
    CHECK(strcmp(ame_fs_pref_path(), fs_pref_dir) == 0);
    FILE *cwd = fopen("ame_fs_cwd_probe.txt", "wb");
    CHECK(cwd != NULL);
    if (cwd) {
        fputs("cwd", cwd);
        fclose(cwd);
    }
    CHECK(ame_fs_read_path("ame_fs_cwd_probe.txt", buf, sizeof(buf)) == buf);
    CHECK(strcmp(buf, "ame_fs_cwd_probe.txt") == 0);
    remove("ame_fs_cwd_probe.txt");

    /* mkpath() must create EVERY missing segment, not give up at the first
     * one it cannot make (#249). The pref below does not exist and is three
     * levels deep; on Windows the walk used to stop at the bare drive letter
     * ("C:"), fail, and return -1 having created nothing - so the very first
     * nested write after an absolute pref was ENOENT while Linux passed the
     * same code. */
    {
        char deep[1024];
        snprintf(deep, sizeof deep, "%s/a/b/c", fs_pref_dir);
        char file[1200];
        snprintf(file, sizeof file, "%s/probe.bin", deep);
        FILE *d = fopen(file, "wb");
        CHECK(d == NULL); /* sanity: the directory truly does not exist yet */
        CHECK(ame_fs_write_path("a/b/c/probe.bin", buf, sizeof buf) == buf);
        d = fopen(file, "wb");
        CHECK(d != NULL);
        if (d)
            fclose(d);
        CHECK(file_exists(file));
        remove(file);
        remove(deep);
    }

    /* relative writes land under pref and read back through the wrap */
    FILE *w = ame_fs_fopen("sub/ame_fs_probe.bin", "wb");
    CHECK(w != NULL);
    if (w) {
        fputs("ame-fs 42", w);
        fclose(w);
    }
    FILE *r = ame_fs_fopen("sub/ame_fs_probe.bin", "rb");
    CHECK(r != NULL);
    if (r) {
        char got[32] = { 0 };
        CHECK(fread(got, 1, sizeof(got) - 1, r) == 9);
        CHECK(strcmp(got, "ame-fs 42") == 0);
        fclose(r);
    }
    /* the resolved write path really is under the pref dir */
    CHECK(ame_fs_write_path("sub/ame_fs_probe.bin", buf, sizeof(buf)) == buf);
    CHECK(strstr(buf, fs_pref_dir) == buf);
    remove(buf);

    /* packaged-asset fallback: miss in cwd AND pref -> ops extract */
    FILE *a = ame_fs_fopen("virtual.txt", "rb");
    CHECK(a != NULL);
    if (a) {
        char got[16] = { 0 };
        CHECK(fread(got, 1, sizeof(got) - 1, a) == 6);
        CHECK(strcmp(got, "asset!") == 0);
        fclose(a);
    }
    CHECK(ame_fs_read_path("virtual.txt", buf, sizeof(buf)) == buf);
    CHECK(strstr(buf, fs_pref_dir) == buf);
    remove(buf);

    /* A complete sibling temp file replaces a destination under pref, even
     * when cwd contains a tempting same-name file: both names use WRITE path
     * resolution, never the cwd-first read/packaged-asset resolver. */
    {
        char tmp[1024], dst[1024], missing[1024];
        CHECK(ame_fs_write_path("ame_replace_candidate.tmp", tmp, sizeof tmp) != NULL);
        CHECK(ame_fs_write_path("ame_replace_value.toml", dst, sizeof dst) != NULL);
        CHECK(ame_fs_write_path("ame_replace_missing.tmp", missing, sizeof missing) != NULL);
        remove(missing);
        CHECK(write_content(dst, "old"));
        CHECK(write_content(tmp, "new"));
        CHECK(write_content("ame_replace_candidate.tmp", "cwd sentinel"));
        CHECK(ame_fs_replace_file("ame_replace_candidate.tmp", "ame_replace_value.toml") == 0);
        CHECK(content_is(dst, "new"));
        CHECK(!file_exists(tmp));
        CHECK(content_is("ame_replace_candidate.tmp", "cwd sentinel"));
        CHECK(ame_fs_replace_file("ame_replace_missing.tmp", "ame_replace_value.toml") < 0);
        CHECK(content_is(dst, "new"));
        CHECK(ame_fs_replace_file(NULL, "ame_replace_value.toml") < 0);
        CHECK(ame_fs_replace_file("", "ame_replace_value.toml") < 0);
        CHECK(ame_fs_replace_file("ame_replace_value.toml", "ame_replace_value.toml") < 0);
        CHECK(ame_fs_replace_file("ame_replace_value.toml", "") < 0);
        CHECK(content_is(dst, "new"));
        CHECK(write_content(tmp, "must survive failure"));
        CHECK(ame_fs_replace_file(tmp, ame_fs_pref_path()) < 0);
        CHECK(content_is(tmp, "must survive failure"));
        CHECK(content_is(dst, "new"));
        CHECK(write_content(tmp, "absolute replacement"));
        CHECK(ame_fs_replace_file(tmp, dst) == 0);
        CHECK(content_is(dst, "absolute replacement"));
        CHECK(!file_exists(tmp));
        remove(dst);
        CHECK(write_content(tmp, "new destination"));
        CHECK(ame_fs_replace_file(tmp, dst) == 0);
        CHECK(content_is(dst, "new destination"));
        CHECK(!file_exists(tmp));
        char too_long[1200];
        memset(too_long, 'x', sizeof too_long - 1);
        too_long[sizeof too_long - 1] = '\0';
        CHECK(ame_fs_replace_file(too_long, dst) < 0);
        CHECK(content_is(dst, "new destination"));
        remove(dst);
        remove("ame_replace_candidate.tmp");
    }

#ifndef __EMSCRIPTEN__
    /* Native has no browser sync; completion is immediate but is not fsync. */
    int sync_status = 0;
    ame_fs_sync(sync_seen, &sync_status);
    CHECK(sync_status == 1);
    ame_fs_sync(NULL, NULL);
#endif

    /* NULL ops restore the builtin provider */
    ame_fs_set_ops(NULL);
    CHECK(strcmp(ame_fs_pref_path(), builtin) == 0);

    if (g_fail) {
        printf("test_fs: FAIL\n");
        return 1;
    }
    printf("test_fs: ok\n");
    return 0;
}
