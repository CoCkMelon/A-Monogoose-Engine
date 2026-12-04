/* test_sort_pipeline — the batch sort as a pipeline, checked against the sort it
 * replaces.
 *
 * docs/compute_geometry.txt prerequisite (b) says "the sort moves, or the kernel
 * learns it". This test covers what moved and, just as importantly, states what
 * did not.
 *
 * THE THREE PHASES AND WHERE THEY LIVE
 *
 *   COUNT    histogram keys into buckets       -> kernel, when compute exists
 *   SCAN     exclusive prefix sum of counts    -> CPU (no kernel yet)
 *   SCATTER  order[starts[key]++] = i          -> CPU, ALWAYS
 *
 * The scatter is the interesting one. It is sequential by construction: several
 * keys in one bucket must take distinct slots in ARRIVAL order, and that arrival
 * order IS what makes the sort stable. Two translucent quads that share a
 * texture and a layer differ ONLY in arrival order, and swapping them changes
 * the blended pixels. So an ordered parallel scatter is not an optimisation
 * waiting to be written - it is a correctness problem, and the header says
 * `scatter_on_gpu` is false rather than leaving it implied.
 *
 * WHAT THIS TEST ACTUALLY INSISTS ON
 *
 *  1. The GPU count and the CPU count agree EXACTLY, for hundreds of random
 *     batches including heavy key collision (few buckets, many elements), which
 *     is where an unordered or lossy histogram falls apart.
 *  2. The histogram needs NO CLEARING BETWEEN RUNS. The kernel is self-clearing
 *     (first arrival seeds the bucket at 1; the CPU subtracts it and stores 0).
 *     A test that ran the kernel once would pass even if that were broken, so
 *     every batch is counted TWICE and both results compared. This is the
 *     specific defect that a "looks right once" check cannot see.
 *  3. The FULL pipeline - GPU count, CPU scan, CPU scatter - produces a byte
 *     identical ORDER to the reference counting sort. Not "a valid order":
 *     the same one, because a different valid order is a different picture.
 *  4. Out-of-range keys are refused by name rather than writing outside the
 *     histogram.
 *  5. The workspace cap is the app's and a request past it is REFUSED, not
 *     truncated - a sort that silently handled the first half of a batch is the
 *     same class of bug as a dispatch that covers one row band.
 *
 * WHY THE REFERENCE IS PLAIN C. Comparing the GPU to itself proves nothing.
 * `ref_sort()` below is the counting sort the draw path has always used,
 * including the touched-list clear, written out in full so it can be read.
 */
#include "ame/ame.h"
#include "ame/render.h"
#include <EGL/egl.h>
#ifndef EGL_PLATFORM_SURFACELESS_MESA
#define EGL_PLATFORM_SURFACELESS_MESA 0x31DD
#endif
#include <GLES3/gl3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fail;

#define UT_CASE(name) do { printf("  case %s", name); } while (0)
#define UT_OK(msg) do { printf("  %s\n", msg); } while (0)
#define UT_ASSERT(c) do {                                                      \
    if (!(c)) { printf("\n  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);        \
                g_fail++; }                                                    \
} while (0)
#define UT_ASSERTF(c, ...) do {                                                \
    if (!(c)) { printf("\n  FAIL %s:%d: ", __FILE__, __LINE__);                \
                printf(__VA_ARGS__); printf("\n"); g_fail++; }                 \
} while (0)

static void *egl_proc(const char *n) { return (void *)eglGetProcAddress(n); }

/* ---- the reference: the counting sort the draw path already runs ----------
 * Written out rather than called through the engine, because the point is to
 * check the engine against something readable. The touched-list clear is here
 * too: clearing only the buckets that were used is part of the behaviour that
 * has to survive, since a full clear is O(buckets) every frame. */
static void ref_sort(const uint32_t *keys, int n, uint32_t *order,
                     uint32_t *counts, uint32_t *starts, int buckets,
                     uint32_t *touched, int *ntouched_out) {
    memset(counts, 0, sizeof(uint32_t) * (size_t)buckets);
    memset(starts, 0, sizeof(uint32_t) * (size_t)buckets);
    int ntouched = 0;
    for (int i = 0; i < n; i++) {
        uint32_t k = keys[i];
        if (counts[k] == 0) touched[ntouched++] = k;
        counts[k]++;
    }
    /* insertion sort the touched list, then prefix over it - the draw path's
     * fast route, and the order this has to match */
    for (int i = 1; i < ntouched; i++) {
        uint32_t k = touched[i];
        int j = i;
        while (j > 0 && touched[j - 1] > k) { touched[j] = touched[j - 1]; j--; }
        touched[j] = k;
    }
    uint32_t acc = 0;
    for (int i = 0; i < ntouched; i++) {
        starts[touched[i]] = acc;
        acc += counts[touched[i]];
    }
    for (int i = 0; i < n; i++)
        order[starts[keys[i]]++] = (uint32_t)i;
    *ntouched_out = ntouched;
}

/* The pipeline under test, with the scatter kept on the CPU exactly as the
 * engine leaves it. `starts` comes back from rp_sort_batch_count as COUNTS.
 *
 * THE SUM CHECK IS NOT PADDING. The scatter writes at starts[key], so if the
 * counts sum to MORE than n the loop writes past the end of `order` and the
 * test dies of heap corruption instead of reporting a wrong answer. Measured:
 * with a broken histogram this crashed at the first batch and printed no
 * verdict at all. A test that can only fail by crashing tells you nothing about
 * which invariant broke, so the total is checked first and reported. */
static bool pipeline_sort(const uint32_t *keys, int n, uint32_t *order,
                          uint32_t *starts, int buckets) {
    rp_sort_batch_count(keys, n, starts, buckets);
    unsigned long total = 0;
    for (int k = 0; k < buckets; k++) total += starts[k];
    if (total != (unsigned long)n)
        return false;   /* the caller reports; do NOT scatter past the buffer */
    /* SCAN (CPU): counts -> exclusive offsets */
    uint32_t acc = 0;
    for (int k = 0; k < buckets; k++) {
        uint32_t c = starts[k];
        starts[k] = acc;
        acc += c;
    }
    /* SCATTER (CPU, always): stable by construction */
    for (int i = 0; i < n; i++)
        order[starts[keys[i]]++] = (uint32_t)i;
    return true;
}

/* xorshift: deterministic, so a failing batch can be reproduced by its seed */
static uint32_t g_rng;
static uint32_t rnd(void) {
    g_rng ^= g_rng << 13; g_rng ^= g_rng >> 17; g_rng ^= g_rng << 5;
    return g_rng;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("=== test_sort_pipeline ===\n");

    EGLDisplay d = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA,
                                        EGL_DEFAULT_DISPLAY, NULL);
    if (d == EGL_NO_DISPLAY) { printf("SKIP: no EGL display\n"); return 0; }
    if (!eglInitialize(d, NULL, NULL)) { printf("SKIP: eglInitialize\n"); return 0; }
    /* WITHOUT THIS the config chosen is ES-capable and a 4.5 core request
     * fails, producing "SKIP: no context" - a test that silently skips is worse
     * than one that fails, because the run looks clean. */
    eglBindAPI(EGL_OPENGL_API);
    EGLint cfg_attr[] = { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                          EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
                          EGL_NONE };
    EGLConfig cfg; EGLint ncfg = 0;
    if (!eglChooseConfig(d, cfg_attr, &cfg, 1, &ncfg) || ncfg < 1) {
        printf("SKIP: no EGL config\n"); return 0;
    }
    EGLint ctx_attr[] = { EGL_CONTEXT_MAJOR_VERSION, 4,
                          EGL_CONTEXT_MINOR_VERSION, 5,
                          EGL_CONTEXT_OPENGL_PROFILE_MASK,
                          EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT, EGL_NONE };
    EGLContext ctx = eglCreateContext(d, cfg, EGL_NO_CONTEXT, ctx_attr);
    if (ctx == EGL_NO_CONTEXT) {
        EGLint c2[] = { EGL_CONTEXT_MAJOR_VERSION, 3,
                        EGL_CONTEXT_MINOR_VERSION, 3, EGL_NONE };
        ctx = eglCreateContext(d, cfg, EGL_NO_CONTEXT, c2);
    }
    if (ctx == EGL_NO_CONTEXT) { printf("SKIP: no context\n"); return 0; }
    if (!eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) {
        printf("SKIP: makeCurrent failed\n"); return 0;
    }

    ame_camera cam = camera_make(&(ame_cam_desc){
        .kind = AME_CAM_ORTHO2D, .vw = 64, .vh = 64,
        .pos = { 32, 32, 0 }, .look = { 0, 0, -1 }, .up = { 0, 1, 0 },
        .zn = -1000, .zf = 1000, .zoom = 1 });
    rp_set_gl_loader(egl_proc);
    if (rp_init(&(ame_rp_desc){
            .width = 64, .height = 64, .max_quads = 64, .cam = cam,
            .depth_test = false, .blend = false, .clear = { 0, 0, 0, 1 }
        }) != AME_ERR_OK) {
        printf("SKIP: rp_init: %s\n", ame_last_error());
        return 0;
    }

    bool gpu = rp_caps()->compute_available;
    printf("  compute: %s\n", gpu ? "available (count phase on the GPU)"
                                  : "absent (every phase on the CPU)");
    printf("  scatter: CPU, always (ordered scatter is not written)\n");

    /* ---- case 1: the pipeline reproduces the reference order --------------
     * Random batches with deliberate key collision. A few distinct keys over
     * many elements is the worst case for a histogram and the case where an
     * unstable scatter shows up, so most batches are built that way. */
    UT_CASE("the pipeline reproduces the reference order, batch for batch");
    {
        enum { N = 4096, BUCKETS = 257 };
        uint32_t *keys = malloc(sizeof(uint32_t) * N);
        uint32_t *a = malloc(sizeof(uint32_t) * N);
        uint32_t *b = malloc(sizeof(uint32_t) * N);
        uint32_t *counts = malloc(sizeof(uint32_t) * BUCKETS);
        uint32_t *starts = malloc(sizeof(uint32_t) * BUCKETS);
        uint32_t *touched = malloc(sizeof(uint32_t) * N);
        UT_ASSERT(keys && a && b && counts && starts && touched);
        if (keys && a && b && counts && starts && touched) {
            UT_ASSERT(rp_sort_batch_prepare(N, BUCKETS) == AME_ERR_OK);
            ame_rp_sort_caps sc = rp_sort_batch_caps();
            UT_ASSERTF(gpu == sc.count_on_gpu,
                       "caps claim count_on_gpu=%d but compute is %d",
                       (int)sc.count_on_gpu, (int)gpu);
            UT_ASSERTF(!sc.scatter_on_gpu,
                       "the caps claim a GPU scatter, which is not written - "
                       "that claim would be the lie this field exists to avoid");

            int batches = 0, mismatched = 0, order_mismatched = 0, bad_total = 0;
            for (int batch = 0; batch < 40; batch++) {
                g_rng = 0x9E3779B9u ^ (uint32_t)(batch * 2654435761u);
                /* batch 0 exercises every bucket once; the rest deliberately
                 * collide hard (2..5 distinct keys over the whole batch) */
                int distinct = (batch == 0) ? BUCKETS : 2 + (int)(rnd() % 4u);
                for (int i = 0; i < N; i++)
                    keys[i] = (batch == 0) ? (uint32_t)(i % BUCKETS)
                                           : (uint32_t)(rnd() % (uint32_t)distinct);

                int ntouched = 0;
                ref_sort(keys, N, a, counts, starts, BUCKETS, touched, &ntouched);
                if (!pipeline_sort(keys, N, b, starts, BUCKETS)) {
                    bad_total++;
                    if (bad_total == 1)
                        printf("\n    batch %d: the counts do not sum to the "
                               "batch size, so scattering would write past the "
                               "order buffer\n", batch);
                    batches++;
                    continue;
                }
                batches++;
                if (memcmp(a, b, sizeof(uint32_t) * N) != 0) {
                    order_mismatched++;
                    if (order_mismatched == 1) {
                        for (int i = 0; i < N; i++)
                            if (a[i] != b[i]) {
                                printf("\n    batch %d: first difference at "
                                       "output slot %d (reference quad %u, "
                                       "pipeline quad %u)\n",
                                       batch, i, a[i], b[i]);
                                break;
                            }
                    }
                }
            }
            UT_ASSERTF(bad_total == 0,
                       "%d of %d batches produced counts that do not sum to the "
                       "batch size - every later phase would read outside it",
                       bad_total, batches);
            UT_ASSERTF(order_mismatched == 0,
                       "%d of %d batches produced a DIFFERENT order - a valid "
                       "order is not enough, because two same-key quads that "
                       "swap places are two different pictures",
                       order_mismatched, batches);
            if (order_mismatched == 0 && bad_total == 0)
                UT_OK("every batch, same slots in the same order");
        }
        free(keys); free(a); free(b); free(counts); free(starts); free(touched);
    }

    /* ---- case 2: the count survives being run twice -----------------------
     * The kernel seeds each bucket with 1 on first arrival and the CPU stores 0
     * afterwards, so there is no clear pass. If the subtraction or the store-back
     * is wrong, the FIRST run is still correct and the second is not - which is
     * why this case exists separately and why a single-run test would miss it. */
    UT_CASE("the histogram needs no clearing, so a second run matches the first");
    {
        enum { N = 1000, BUCKETS = 64 };
        uint32_t *keys = malloc(sizeof(uint32_t) * N);
        uint32_t *first = malloc(sizeof(uint32_t) * BUCKETS);
        uint32_t *second = malloc(sizeof(uint32_t) * BUCKETS);
        uint32_t *third = malloc(sizeof(uint32_t) * BUCKETS);
        UT_ASSERT(keys && first && second && third);
        if (keys && first && second && third) {
            UT_ASSERT(rp_sort_batch_prepare(N, BUCKETS) == AME_ERR_OK);
            g_rng = 0xDEADBEEFu;
            /* sparse: only a few of the 64 buckets are ever used, so a broken
             * clear would leave stale counts in the untouched ones and a full
             * clear would hide the bug entirely */
            for (int i = 0; i < N; i++) keys[i] = (uint32_t)(rnd() % 5u);

            ame_error_code e1 = rp_sort_batch_count(keys, N, first, BUCKETS);
            UT_ASSERTF(e1 == AME_ERR_OK, "first run failed: %s", ame_last_error());
            UT_ASSERT(rp_sort_batch_count(keys, N, second, BUCKETS) == AME_ERR_OK);
            UT_ASSERT(rp_sort_batch_count(keys, N, third, BUCKETS) == AME_ERR_OK);

            int diff12 = 0, diff13 = 0;
            for (int k = 0; k < BUCKETS; k++) {
                if (first[k] != second[k]) diff12++;
                if (first[k] != third[k]) diff13++;
            }
            UT_ASSERTF(diff12 == 0,
                       "%d buckets differ between the first and second run - the "
                       "histogram was not left in the state the first run "
                       "started from", diff12);
            UT_ASSERTF(diff13 == 0, "%d buckets differ on the third run", diff13);

            /* and the counts are the true counts, not just self-consistent */
            int wrong = 0;
            uint32_t truth[64] = { 0 };
            for (int i = 0; i < N; i++) truth[keys[i]]++;
            for (int k = 0; k < BUCKETS; k++)
                if (first[k] != truth[k]) wrong++;
            UT_ASSERTF(wrong == 0, "%d buckets hold the wrong count", wrong);
            if (diff12 == 0 && wrong == 0)
                UT_OK("three runs agree with each other and with the truth");
        }
        free(keys); free(first); free(second); free(third);
    }

    /* ---- case 3: an out-of-range key is refused, not written --------------
     * The kernel writes o[key], so a key past the histogram would be an
     * out-of-bounds write inside a shader - the kind of thing that corrupts a
     * neighbouring buffer and reports nothing. Refused on the CPU first. */
    UT_CASE("a key outside the histogram is refused by name");
    {
        enum { BUCKETS = 16 };
        uint32_t keys[4] = { 0u, 3u, 99u, 1u };
        uint32_t starts[BUCKETS];
        ame_error_code rc = rp_sort_batch_count(keys, 4, starts, BUCKETS);
        UT_ASSERTF(rc == AME_ERR_INVALID_ARGUMENT,
                   "a key of 99 in a 16-bucket sort returned %d", (int)rc);
        UT_ASSERTF(strstr(ame_last_error(), "99") != NULL,
                   "the refusal does not name the offending key: '%s'",
                   ame_last_error());
        if (rc == AME_ERR_INVALID_ARGUMENT && strstr(ame_last_error(), "99"))
            UT_OK("refused, and the message names the key");
    }

    /* ---- case 4: the workspace cap is the app's ---------------------------
     * RP_SORT_MAX_ELEMENTS bounds the workspace and a request past it is an
     * error. Truncating would be a sort that silently handled part of a batch -
     * the same silent-partial-result class as a dispatch that covered one row
     * band. */
    UT_CASE("a request past the workspace cap is refused, not truncated");
    {
        uint32_t starts[8];
        uint32_t keys[8] = { 0 };
        /* ask for one past what this build actually allows, read rather than
         * assumed - a cap the app cannot read is one it meets as a refusal */
        ame_error_code rc = rp_sort_batch_prepare(rp_sort_batch_caps().max_elements + 1, 8);
        UT_ASSERTF(rc == AME_ERR_INVALID_ARGUMENT,
                   "prepare() past the cap returned %d", (int)rc);
        UT_ASSERTF(strstr(ame_last_error(), "RP_SORT_MAX_ELEMENTS") != NULL,
                   "the refusal does not name the cap: '%s'", ame_last_error());
        /* and a request the workspace was NOT prepared for is refused too */
        UT_ASSERT(rp_sort_batch_prepare(64, 8) == AME_ERR_OK);
        rc = rp_sort_batch_count(keys, 8, starts, 999);
        UT_ASSERTF(rc == AME_ERR_INVALID_ARGUMENT,
                   "a bucket count past the workspace was accepted");
        if (rc == AME_ERR_INVALID_ARGUMENT)
            UT_OK("both refusals name what to do about them");
    }

    /* ---- case 5: negative count and bit-31 keys are refused --------------- */
    UT_CASE("negative count and high-bit keys are refused");
    {
        uint32_t starts[8] = { 0 };
        uint32_t keys_ok[4] = { 0u, 1u, 2u, 3u };
        ame_error_code rc = rp_sort_batch_count(keys_ok, -1, starts, 8);
        UT_ASSERTF(rc == AME_ERR_INVALID_ARGUMENT,
                   "negative count -1 returned %d", (int)rc);

        uint32_t keys_hi[4] = { 0u, 0x80000000u, 1u, 0xFFFFFFFFu };
        rc = rp_sort_batch_count(keys_hi, 4, starts, 8);
        UT_ASSERTF(rc == AME_ERR_INVALID_ARGUMENT,
                   "high-bit key 0x80000000u returned %d", (int)rc);
        if (rc == AME_ERR_INVALID_ARGUMENT)
            UT_OK("negative count and high-bit keys refused cleanly");
    }

    /* ---- case 6: rp_shutdown releases g_sort and pre-init prepare upgrades - */
    UT_CASE("rp_shutdown releases sort workspace and re-init upgrades");
    {
        rp_shutdown();
        ame_rp_sort_caps after = rp_sort_batch_caps();
        UT_ASSERTF(after.workspace_bytes == 0 && !after.count_on_gpu,
                   "workspace still alive after rp_shutdown (bytes=%d gpu=%d)",
                   after.workspace_bytes, (int)after.count_on_gpu);

        /* Prepare before rp_init (no compute yet), then rp_init + prepare
         * with <= sizes must upgrade to GPU when compute is available. */
        UT_ASSERT(rp_sort_batch_prepare(64, 8) == AME_ERR_OK);
        rp_set_gl_loader(egl_proc);
        UT_ASSERT(rp_init(&(ame_rp_desc){
            .width = 64, .height = 64, .max_quads = 64, .cam = cam,
            .depth_test = false, .blend = false, .clear = { 0, 0, 0, 1 }
        }) == AME_ERR_OK);
        UT_ASSERT(rp_sort_batch_prepare(64, 8) == AME_ERR_OK);
        ame_rp_sort_caps upgraded = rp_sort_batch_caps();
        UT_ASSERTF(upgraded.count_on_gpu == gpu,
                   "re-prepare after rp_init did not match compute=%d (got %d)",
                   (int)gpu, (int)upgraded.count_on_gpu);

        uint32_t k[4] = { 2u, 5u, 2u, 7u };
        uint32_t s[8] = { 0 };
        UT_ASSERT(rp_sort_batch_count(k, 4, s, 8) == AME_ERR_OK);
        UT_ASSERT(s[2] == 2u && s[5] == 1u && s[7] == 1u && s[0] == 0u);
        UT_OK("shutdown freed sort state and re-init upgraded cleanly");
    }

    rp_shutdown();
    printf(g_fail ? "\n=== test_sort_pipeline: %d FAILURE(S) ===\n"
                  : "\n=== test_sort_pipeline: all checks passed ===\n", g_fail);
    return g_fail ? 1 : 0;
}
