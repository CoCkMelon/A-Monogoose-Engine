/* ame-next — zero-dependency test framework (tests/).
 * Exit code 0 = pass, 1 = fail; ctest-friendly; no allocation. */
#ifndef AME_UTEST_H
#define AME_UTEST_H

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

static inline int ut_done(const char *suite) {
    if (ut_failures) {
        printf("== %s: %d FAILED check(s), %d total ==\n", suite, ut_failures, ut_checks);
        return 1;
    }
    printf("== %s: all %d checks passed ==\n", suite, ut_checks);
    return 0;
}

#endif /* AME_UTEST_H */
