/* ame-next — 1D replicated motion (include/ame/net.h).
 *
 * EVERY VECTOR HERE IS COPIED FROM ARCHIVE B'S OWN SUITE
 * (tests/netcode.test.mjs, tests/low-latency.test.mjs), with the JS expected
 * values. A port is only correct if it reproduces the numbers the original
 * was accepted on; "it looks equivalent" is how a port silently changes
 * behaviour. Where a JS assertion is a RANGE (>= / <=), the C test asserts the
 * same range, not a narrower one.
 */
#include "utest.h"

#include <ame/net.h>

#include <stdlib.h>

/* --- traceMotion: wall contact ------------------------------------------ */
static int test_wall_contact(void) {
    /* JS: traceMotion(99, 1, 0, 100) -> 2 ranges; r[0].t1 = 1000/36;
     *     r[1] = {t1: 100, x0: 100, x1: 100} */
    UT_CASE("wall contact includes explicit zero velocity for the rest");
    const ame_net_motion m = ame_net_trace(99.0f, 1, 0, 100);
    UT_ASSERTF(m.count == 2, "expected 2 ranges, got %d", m.count);
    /* The JS original is float and gives 27.7778; this port keeps source time
     * in INTEGER milliseconds, so the wall-contact time is the nearest integer
     * and the tolerance is half a millisecond, not a float epsilon. The cost is
     * 1 ms of granularity; the benefit is that integration inside a range is
     * exact and nothing accumulates (see the position check below). */
    UT_ASSERTF(llabs((long long)m.r[0].t1 - 28) == 0,
               "wall contact should round to 28 ms, got %lld", (long long)m.r[0].t1);
    UT_ASSERT_NEAR((double)m.r[0].t1, 1000.0 / 36.0, 0.5);
    UT_ASSERT_NEAR(m.r[0].x0, 99.0, 1e-6);
    UT_ASSERT_NEAR(m.r[0].x1, 100.0, 1e-6);
    UT_ASSERTF(m.r[1].t1 == 100, "second range must run to the end: %lld",
               (long long)m.r[1].t1);
    UT_ASSERT_NEAR(m.r[1].x0, 100.0, 1e-6);
    UT_ASSERT_NEAR(m.r[1].x1, 100.0, 1e-6);
    UT_ASSERT_NEAR(m.x, 100.0, 1e-6);
    UT_OK();

    UT_CASE("a free interval is one moving range");
    const ame_net_motion a = ame_net_trace(15.0f, 1, 0, 100); /* 3.6 units */
    UT_ASSERTF(a.count == 1, "expected 1 range, got %d", a.count);
    UT_ASSERT_NEAR(a.r[0].x1, 18.6, 1e-4);
    UT_ASSERT_NEAR(a.x, 18.6, 1e-4);
    UT_OK();

    UT_CASE("zero-length and reversed intervals produce nothing");
    UT_ASSERT(ame_net_trace(50.0f, 1, 100, 100).count == 0);
    UT_ASSERT(ame_net_trace(50.0f, 1, 200, 100).count == 0);
    UT_OK();

    UT_CASE("already at the wall: the whole interval is stationary");
    const ame_net_motion w = ame_net_trace(100.0f, 1, 0, 50);
    UT_ASSERTF(w.count == 1, "expected 1 stationary range, got %d", w.count);
    UT_ASSERT_NEAR(w.r[0].x0, 100.0, 1e-6);
    UT_ASSERT_NEAR(w.r[0].x1, 100.0, 1e-6);
    UT_OK();
    return 0;
}

/* --- advancePlayout: the no-rewind / no-catch-up invariants -------------- */
static int test_playout(void) {
    const ame_net_range r[2] = {
        { 0, 100, 15.0f, 18.6f },
        { 100, 200, 18.6f, 15.0f },
    };

    /* JS: initial buffer honors its cushion */
    UT_CASE("initial buffer honours its cushion");
    UT_ASSERT(ame_net_advance(0, 16, -8, 40, r, 1, false, 0) == 0);
    UT_ASSERT_NEAR((double)ame_net_advance(0, 16, 5, 40, r, 1, false, 0), 5.0, 1e-9);
    UT_ASSERT_NEAR((double)ame_net_advance(20, 16, -10, 100, r, 1, true, 0), 36.0, 1e-9);
    UT_OK();

    /* JS: "playback never skips or rewinds through a stall and reversal" -
     * 25 steps of 10 ms across a 100 ms moving range, then the reversal. */
    UT_CASE("playback never skips or rewinds through stall and reversal");
    int64_t cursor = 0;
    float previous = 15.0f;
    for (int i = 0; i < 25; i++) {
        cursor = ame_net_advance(cursor, 10, 400, 100, r, 1, true, 0);
        const float x = ame_net_sample(r, 1, cursor, true, 0.0f);
        UT_ASSERTF(x >= previous - 1e-6f, "back-step: %.6f < %.6f", (double)x, (double)previous);
        UT_ASSERTF(x - previous <= 0.36f + 1e-6f, "skip: step %.6f", (double)(x - previous));
        previous = x;
    }
    UT_ASSERTF(cursor == 100, "cursor should stop at the confirmed end: %lld", (long long)cursor);
    for (int i = 0; i < 10; i++) {
        cursor = ame_net_advance(cursor, 10, 400, 200, r, 2, true, 0);
        const float x = ame_net_sample(r, 2, cursor, true, 0.0f);
        UT_ASSERT_NEAR(previous - x, 0.36, 1e-4);
        previous = x;
    }
    UT_ASSERT_NEAR(previous, 15.0, 1e-4);
    UT_ASSERTF(cursor == 200, "cursor should reach 200: %lld", (long long)cursor);
    UT_OK();

    UT_CASE("no unearned catch-up through a pause");
    UT_ASSERT(ame_net_advance(200, 10, 400, 500, r, 2, true, 0) == 210);
    UT_OK();

    UT_CASE("idle already displayed can be reclaimed");
    UT_ASSERT(ame_net_advance(200, 10, 400, 500, r, 2, true, 190) == 400);
    UT_OK();

    UT_CASE("a delay change cannot rewind");
    UT_ASSERT(ame_net_advance(400, 10, 100, 500, r, 2, true, 0) == 400);
    UT_OK();
    return 0;
}

/* --- sampling and the extrapolation default ------------------------------ */
static int test_sample(void) {
    const ame_net_range r[1] = { { 0, 100, 15.0f, 18.6f } };

    UT_CASE("inside a range the sample is exact");
    UT_ASSERT_NEAR(ame_net_sample(r, 1, 50, false, 0.0f), 16.8, 1e-4);
    UT_ASSERT_NEAR(ame_net_sample(r, 1, 0, false, 0.0f), 15.0, 1e-4);
    UT_ASSERT_NEAR(ame_net_sample(r, 1, 100, false, 0.0f), 18.6, 1e-4);
    UT_OK();

    /* BEFORE the first range nothing is confirmed yet, so hold the EARLIEST
     * position known. This returned the start of the LAST range, which
     * teleports a dot forward through history it has not been shown - found in
     * review on #244, and the example below is the reviewer's. */
    UT_CASE("before the first range the sample holds the earliest position");
    {
        const ame_net_range rr[2] = {
            { 0, 100, 15.0f, 18.6f },
            { 100, 200, 18.6f, 15.0f },
        };
        UT_ASSERT_NEAR(ame_net_sample(rr, 2, -5, false, 0.0f), 15.0, 1e-6);
        UT_ASSERT_NEAR(ame_net_sample(rr, 2, -1000, true, 36.0f), 15.0, 1e-6);
        UT_OK();
    }

    /* A gap should not exist in a well-formed confirmation stream, but a
     * sampler must not invent motion if one does: hold the last position that
     * was actually confirmed, which is the range ending at or before t. */
    UT_CASE("inside a gap the sample holds the last CONFIRMED position");
    {
        const ame_net_range gap[2] = {
            { 0, 100, 10.0f, 20.0f },
            { 150, 250, 30.0f, 40.0f },
        };
        UT_ASSERT_NEAR(ame_net_sample(gap, 2, 125, false, 0.0f), 20.0, 1e-6);
        UT_ASSERT_NEAR(ame_net_sample(gap, 2, 125, true, 36.0f), 20.0, 1e-6);
        /* and past the end it still extrapolates from the NEWEST range */
        UT_ASSERT_NEAR(ame_net_sample(gap, 2, 300, true, 36.0f), 41.8, 1e-3);
        UT_OK();
    }

    /* A NULL list is legal with count 0; a caller handing NULL must get a
     * defined answer rather than a read through it. */
    UT_CASE("a NULL or empty range list is defined, not a fault");
    UT_ASSERT_NEAR(ame_net_sample(NULL, 0, 50, true, 36.0f), 0.0, 1e-6);
    UT_ASSERT_NEAR(ame_net_sample(NULL, 5, 50, false, 0.0f), 0.0, 1e-6);
    UT_ASSERT(ame_net_advance(0, 10, 100, 200, NULL, 0, true, 0) >= 0);
    UT_OK();

    UT_CASE("past the newest confirmed time the position HOLDS by default");
    UT_ASSERT_NEAR(ame_net_sample(r, 1, 250, false, 36.0f), 18.6, 1e-6);
    UT_OK();

    UT_CASE("extrapolation is opt-in, bounded, and never invents motion from rest");
    /* t=400 is 300 ms past the newest confirmed time, so the 180 ms cap
     * applies first: 18.6 + 36 * 0.180 = 25.08, NOT the unbounded 29.4. The
     * cap is what stops a long stall from inventing a long guess. */
    UT_ASSERT_NEAR(ame_net_sample(r, 1, 400, true, 36.0f), 25.08, 1e-3);
    /* inside the cap the guess is the plain constant-velocity one */
    UT_ASSERT_NEAR(ame_net_sample(r, 1, 150, true, 36.0f), 20.4, 1e-3);
    /* a guess may not leave the track */
    const ame_net_range edge[1] = { { 0, 100, 95.0f, 99.0f } };
    UT_ASSERT_NEAR(ame_net_sample(edge, 1, 300, true, 36.0f), 100.0, 1e-4);
    const ame_net_range s[1] = { { 0, 100, 50.0f, 50.0f } };
    UT_ASSERT_NEAR(ame_net_sample(s, 1, 150, true, 36.0f), 50.0, 1e-6);
    UT_OK();
    return 0;
}

/* --- the measured latency budget ---------------------------------------- */
static int test_budget(void) {
    ame_net_budget b;
    ame_net_budget_reset(&b);

    UT_CASE("measured buffer shrinks on clean links and covers source-age tails");
    for (int i = 0; i < 64; i++) ame_net_budget_observe(&b, 8);
    /* JS: target(40, 400) = 56 with 8 ms ages and a 40 ms sample interval;
     * the port passes the sample interval explicitly (8 + 40 here). */
    UT_ASSERT(ame_net_budget_target(&b, 40, 400, 48) == 56);
    for (int i = 0; i < 8; i++) ame_net_budget_observe(&b, 100);
    UT_ASSERTF(ame_net_budget_target(&b, 40, 400, 48) == 148,
               "p95 must follow the tail: got %lld",
               (long long)ame_net_budget_target(&b, 40, 400, 48));
    UT_ASSERT(ame_net_budget_target(&b, 40, 100, 48) == 100);
    UT_OK();

    UT_CASE("a clock glitch cannot become a permanent buffer");
    ame_net_budget_reset(&b);
    for (int i = 0; i < 64; i++) ame_net_budget_observe(&b, 10);
    ame_net_budget_observe(&b, -5);
    ame_net_budget_observe(&b, 999999);
    UT_ASSERTF(ame_net_budget_target(&b, 0, 1000, 0) == 10,
               "out-of-range ages must be ignored: got %lld",
               (long long)ame_net_budget_target(&b, 0, 1000, 0));
    UT_OK();

    UT_CASE("no samples falls back to the floor, never to zero");
    ame_net_budget_reset(&b);
    UT_ASSERT(ame_net_budget_target(&b, 40, 400, 48) == 40);
    UT_OK();
    return 0;
}

int main(void) {
    printf("=== test_net_1d ===\n");
    if (test_wall_contact()) return 1;
    if (test_playout()) return 1;
    if (test_sample()) return 1;
    if (test_budget()) return 1;
    printf("test_net_1d: %d checks, %d failures\n", ut_checks, ut_failures);
    return ut_failures ? 1 : 0;
}
