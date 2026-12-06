/* ame-next — zero-dependency test framework (tests/).
 * Exit code 0 = pass, 1 = fail; ctest-friendly; no allocation. */
#ifndef AME_UTEST_H
#define AME_UTEST_H

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
/* ut_temp_path names its fixtures with the process id (see the comment
 * there): the platform's getpid. */
#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

static int ut_failures = 0;
static int ut_checks = 0;
static const char *ut_case = "";

/* FLUSHED, and that is load-bearing rather than tidy. When ctest kills a hung
 * suite it reports "***Timeout" and NOTHING ELSE: the process's stdout sat in
 * libc's buffer and was never written. So three Windows suites timed out
 * announcing no case at all, and the log could not say which assert to look at.
 * Flushing on every case banner and every result means the last line of a
 * timed-out suite names the case it was in - the difference between a bug
 * report and a mystery. Same reason every FAIL/UT_OK below ends in fflush. */
#define UT_CASE(name) do { ut_case = name; \
    printf("  case %-40s", name); fflush(stdout); } while (0)

#define UT_OK() do { printf("ok\n"); fflush(stdout); } while (0)

#define UT_ASSERT(cond) do { \
    ut_checks++; \
    if (!(cond)) { \
        ut_failures++; \
        printf("FAIL\n    %s:%d: assert failed: %s\n", __FILE__, __LINE__, #cond); \
        fflush(stdout); \
        return 1; \
    } } while (0)

#define UT_ASSERTF(cond, ...) do { \
    ut_checks++; \
    if (!(cond)) { \
        ut_failures++; \
        printf("FAIL\n    %s:%d: ", __FILE__, __LINE__); \
        printf(__VA_ARGS__); \
        printf("\n"); \
        fflush(stdout); \
        return 1; \
    } } while (0)

#define UT_ASSERT_NEAR(a, b, eps) \
    UT_ASSERTF(fabsf((float)(a) - (float)(b)) <= (eps), \
               "%s (%.6g) != %s (%.6g) within %g", #a, (double)(a), #b, (double)(b), (double)(eps))

/* WHERE DO TESTS PUT TEMPORARY FILES?
 *
 * Not "/tmp/..." (#249): that literal does not exist on Windows, so five
 * suites failed there DETERMINISTICALLY while the smoke step printed the exit
 * code and carried on - red on every run, reported by none.
 *
 * tmpfile() is the obvious answer and it is the wrong one here: it returns an
 * anonymous handle, and several of these tests need a NAMED path (the engine
 * resolves it itself through ame_fs_*, or the test re-opens the same file to
 * read back what it wrote). So this returns a real path in the platform's temp
 * directory, which is TMPDIR on POSIX and TEMP/TMP on Windows.
 *
 * The name is derived from the caller's tag, the PROCESS ID and a counter, so
 * a suite that writes several fixtures needs no bookkeeping. The pid is not
 * decoration: with a counter alone, two test binaries built from the SAME
 * source (test_audio_ray / test_audio_ray_3d, settings / settings_2d) both
 * start at counter 0 and pick the same fixture name - one truncates the
 * other's file mid-read. Measured on trunk 242b6407 with the pair run
 * concurrently: 1 in 100 pairs died on "LIST-chunk wav failed to parse"
 * (reported rate 4 in 60 on another machine). The pid closes exactly that
 * hole; the counter stays for a single suite's own files.
 *
 * Returns a pointer to the static buffer - copy it if you need two paths alive
 * at once (ut_temp_path_2 below does that). */
static inline const char *ut_temp_path(const char *tag) {
    static char buf[512];
    static unsigned n = 0;
    const char *dir = getenv("TMPDIR");
#if defined(_WIN32)
    unsigned long pid = (unsigned long)_getpid();
    if (!dir || !*dir) dir = getenv("TEMP");
    if (!dir || !*dir) dir = getenv("TMP");
#else
    unsigned long pid = (unsigned long)getpid();
#endif
    if (!dir || !*dir) dir = "/tmp";
    /* Both separators are legal on Windows; a forward slash keeps the sprintf
     * form single and works on every platform the engine builds for. */
    snprintf(buf, sizeof buf, "%s/ame_ut_%s_%lu_%u", dir, tag ? tag : "tmp",
             pid, n++);
    return buf;
}

/* Two independent paths alive at once: fill a[] and b[] from two calls before
 * using either, rather than holding two ut_temp_path() results at the same
 * time (they would be the same buffer). */
static inline void ut_temp_path_2(const char *tag1, char *a, size_t na,
                                 const char *tag2, char *b, size_t nb) {
    snprintf(a, na, "%s", ut_temp_path(tag1));
    snprintf(b, nb, "%s", ut_temp_path(tag2));
}

/* Remove a temp fixture, and on failure SAY SO. A test that silently leaks a
 * file in $TMPDIR is a test that hides a failed write from itself. */
static inline void ut_temp_remove(const char *path) {
    if (path && remove(path) != 0) {
        printf("    (warning: could not remove temp file %s)\n", path);
        fflush(stdout);
    }
}

static inline int ut_done(const char *suite) {
    if (ut_failures) {
        printf("== %s: %d FAILED check(s), %d total ==\n", suite, ut_failures, ut_checks);
        return 1;
    }
    printf("== %s: all %d checks passed ==\n", suite, ut_checks);
    return 0;
}

#endif /* AME_UTEST_H */
