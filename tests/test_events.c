/* tests — event queue (src/events.c, events.txt). HEADLESS, logic-thread
 * semantics only: bounded ring, drop-oldest overflow, fixed per-kind
 * handler table, drain-once-per-step dispatch order, re-entrancy guard,
 * diagnostic counters.
 *
 * Cases mined from B-rewrite tests/test_events.c (da69fb2), rewritten
 * against trunk's API: B called ame_events_reset/subscribe/push/drain with
 * ame_ref_none() and AME_EV_* kind names; trunk is events_init/clear,
 * EV_* kinds, AME_EV_QUEUE_CAP, plus three counters B did not have.
 */
#include <stdio.h>
#include <string.h>

#include <ame/events.h>

#include "utest.h"

/* --- recorders ------------------------------------------------------------ */
#define MAX_SEEN 512
static int   seen_kinds[MAX_SEEN];
static float seen_x[MAX_SEEN];
static float seen_rel[MAX_SEEN];
static uint32_t seen_flags[MAX_SEEN];
static ame_ref seen_a[MAX_SEEN];
static int   seen_n;

static void rec_reset(void) {
    seen_n = 0;
}

static void record(const ame_event *e, void *user) {
    int *hits = (int *)user;
    if (hits)
        (*hits)++;
    if (seen_n < MAX_SEEN) {
        seen_kinds[seen_n] = e->kind;
        seen_x[seen_n] = e->p[0];
        seen_rel[seen_n] = e->rel_speed;
        seen_flags[seen_n] = e->flags;
        seen_a[seen_n] = e->a;
        seen_n++;
    }
}

/* handler that pushes one follow-up event, once only */
static int pusher_fired;
static void pusher(const ame_event *e, void *user) {
    (void)e;
    (void)user;
    if (pusher_fired)
        return;
    pusher_fired = 1;
    float p[AME_DIM] = { 99.0f };
    events_push(EV_OVERLAP_EXIT, AME_REF_INVALID, AME_REF_INVALID, p, NULL,
                0.0f, 0);
}

/* handler that tries to drain from inside a drain (must be a no-op) */
static int nested_drain_returned;
static void reentrant(const ame_event *e, void *user) {
    (void)e;
    (void)user;
    uint32_t before = events_dispatched_count();
    events_drain();
    if (events_dispatched_count() == before)
        nested_drain_returned = 1;
}

/* increments the caller's counter; records nothing */
static void count_only(const ame_event *e, void *user) {
    (void)e;
    *(int *)user += 1;
}

int main(void) {
    const float p0[AME_DIM] = { 1.5f };
    const float n0[AME_DIM] = { 0.0f };

    /* --- 1. counters start clean; a full push/drain round trip ---------- */
    UT_CASE("init -> subscribe -> push -> drain dispatches once");
    events_init();
    UT_ASSERT(events_pushed_count() == 0);
    UT_ASSERT(events_dispatched_count() == 0);
    UT_ASSERT(events_overflow_count() == 0);
    rec_reset();
    int hits = 0;
    UT_ASSERT(events_subscribe(EV_OVERLAP_ENTER, record, &hits));
    ame_ref a = { .pool = 1, .idx = 7, .gen = 3 };
    ame_ref b = { .pool = 2, .idx = 9, .gen = 5 };
    events_push(EV_OVERLAP_ENTER, a, b, p0, n0, 3.5f, 0x8u);
    UT_ASSERT(events_pushed_count() == 1);
    UT_ASSERT(events_dispatched_count() == 0); /* nothing runs until drain */
    events_drain();
    UT_ASSERT(hits == 1);
    UT_ASSERT(events_dispatched_count() == 1);
    UT_ASSERT(seen_n == 1);
    UT_ASSERT(seen_kinds[0] == EV_OVERLAP_ENTER);
    UT_ASSERT_NEAR(seen_x[0], 1.5f, 1e-6f);
    UT_ASSERT_NEAR(seen_rel[0], 3.5f, 1e-6f);
    UT_ASSERT(seen_flags[0] == 0x8u);
    /* the (pool, index, generation) triple survives the round trip */
    UT_ASSERT(seen_a[0].pool == a.pool);
    UT_ASSERT(seen_a[0].idx == a.idx);
    UT_ASSERT(seen_a[0].gen == a.gen);
    UT_OK();

    /* --- 2. a second drain with an empty ring is a no-op ---------------- */
    UT_CASE("drain on an empty queue does not re-dispatch");
    events_drain();
    UT_ASSERT(hits == 1);
    UT_ASSERT(events_dispatched_count() == 1);
    UT_OK();

    /* --- 3. dispatch order == push order, across interleaved kinds ------ */
    UT_CASE("mixed kinds dispatch in push order");
    events_init();
    rec_reset();
    UT_ASSERT(events_subscribe(EV_OVERLAP_ENTER, record, NULL));
    UT_ASSERT(events_subscribe(EV_IMPACT, record, NULL));
    for (int i = 0; i < 6; i++) {
        float q[AME_DIM] = { (float)i };
        events_push((i & 1) ? EV_IMPACT : EV_OVERLAP_ENTER, AME_REF_INVALID,
                    AME_REF_INVALID, q, NULL, 0.0f, 0);
    }
    events_drain();
    UT_ASSERT(seen_n == 6);
    UT_ASSERT(seen_kinds[0] == EV_OVERLAP_ENTER);
    UT_ASSERT(seen_kinds[1] == EV_IMPACT);
    UT_ASSERT(seen_kinds[5] == EV_IMPACT);
    for (int i = 0; i < 6; i++)
        UT_ASSERT_NEAR(seen_x[i], (float)i, 1e-6f);
    UT_OK();

    /* --- 4. two handlers on ONE kind both run, in subscription order ---- */
    UT_CASE("per-kind handler table runs every subscriber");
    events_init();
    int h1 = 0, h2 = 0;
    UT_ASSERT(events_subscribe(EV_HAZARD, record, &h1));
    UT_ASSERT(events_subscribe(EV_HAZARD, record, &h2));
    events_push(EV_HAZARD, AME_REF_INVALID, AME_REF_INVALID, p0, n0, 0.0f, 0);
    events_drain();
    UT_ASSERT(h1 == 1 && h2 == 1);
    UT_OK();

    /* --- 5. handler table capacity ------------------------------------- */
    UT_CASE("AME_EV_MAX_SUBS subscribers per kind, then false");
    events_init();
    for (int i = 0; i < AME_EV_MAX_SUBS; i++)
        UT_ASSERTF(events_subscribe(EV_IMPACT, count_only, &h1),
                   "subscriber %d of %d rejected", i + 1, AME_EV_MAX_SUBS);
    UT_ASSERT(!events_subscribe(EV_IMPACT, count_only, &h1)); /* table full */
    /* a DIFFERENT kind still has room */
    UT_ASSERT(events_subscribe(EV_HAZARD, count_only, &h1));
    UT_ASSERT(!events_subscribe(EV_IMPACT, NULL, &h1));      /* no fn */
    UT_ASSERT(!events_subscribe((ame_ev_kind)EV_KIND_COUNT, count_only, &h1));
    UT_ASSERT(!events_subscribe((ame_ev_kind)-1, count_only, &h1));

    /* EVERY refusal must be DIAGNOSABLE. A bare `false` made the one case an
     * app hits at scale - the per-kind table filling up - indistinguishable
     * from a typo in the kind, with nothing in the log: a handler that never
     * fires reads downstream as "the feature does not work". */
    ame_clear_error();
    UT_ASSERT(!events_subscribe(EV_IMPACT, count_only, &h1)); /* still full */
    UT_ASSERTF(ame_last_error_detail()[0] != '\0',
               "a full handler table must say so, got no diagnostic");
    UT_ASSERTF(strstr(ame_last_error_detail(), "AME_EV_MAX_SUBS") != NULL,
               "the diagnostic must name the cap: '%s'",
               ame_last_error_detail());

    ame_clear_error();
    UT_ASSERT(!events_subscribe(EV_IMPACT, NULL, &h1));
    UT_ASSERTF(strstr(ame_last_error_detail(), "null handler") != NULL,
               "a null handler must be named: '%s'",
               ame_last_error_detail());

    ame_clear_error();
    UT_ASSERT(!events_subscribe((ame_ev_kind)-1, count_only, &h1));
    UT_ASSERTF(strstr(ame_last_error_detail(), "out of range") != NULL,
               "a bad kind must be named: '%s'", ame_last_error_detail());

    /* and a SUCCESSFUL subscribe must not leave a stale error behind */
    ame_clear_error();
    UT_ASSERT(events_subscribe(EV_OVERLAP_EXIT, count_only, &h1));
    UT_ASSERT(ame_last_error_detail()[0] == '\0');
    UT_OK();

    /* --- 6. overflow: bounded ring drops the OLDEST -------------------- */
    UT_CASE("overflow drops oldest and counts the loss");
    events_init();
    rec_reset();
    UT_ASSERT(events_subscribe(EV_IMPACT, record, NULL));
    int total = AME_EV_QUEUE_CAP + 4;
    for (int i = 0; i < total; i++) {
        float q[AME_DIM] = { (float)i };
        events_push(EV_IMPACT, AME_REF_INVALID, AME_REF_INVALID, q, NULL, 0.0f,
                    0);
    }
    UT_ASSERT(events_pushed_count() == (uint32_t)total);
    UT_ASSERT(events_overflow_count() == 4u);
    events_drain();
    UT_ASSERT(seen_n == AME_EV_QUEUE_CAP);
    UT_ASSERT_NEAR(seen_x[0], 4.0f, 1e-6f);                    /* oldest gone */
    UT_ASSERT_NEAR(seen_x[AME_EV_QUEUE_CAP - 1], (float)(total - 1), 1e-6f);
    UT_ASSERT(events_dispatched_count() == (uint32_t)AME_EV_QUEUE_CAP);
    UT_OK();

    /* --- 7. NULL point/normal pointers are tolerated ------------------- */
    UT_CASE("NULL p / NULL n push zeroed vectors");
    events_init();
    rec_reset();
    UT_ASSERT(events_subscribe(EV_OVERLAP_EXIT, record, NULL));
    events_push(EV_OVERLAP_EXIT, AME_REF_INVALID, AME_REF_INVALID, NULL, NULL,
                0.0f, 0);
    events_drain();
    UT_ASSERT(seen_n == 1);
    UT_ASSERT_NEAR(seen_x[0], 0.0f, 1e-6f);
    UT_OK();

    /* --- 8. invalid kind is dropped, not counted ----------------------- */
    UT_CASE("out-of-range kind is ignored");
    events_init();
    events_push((ame_ev_kind)EV_KIND_COUNT, AME_REF_INVALID, AME_REF_INVALID,
                p0, n0, 0.0f, 0);
    UT_ASSERT(events_pushed_count() == 0);
    events_drain();
    UT_ASSERT(events_dispatched_count() == 0);
    UT_OK();

    /* --- 9. clear() drops queued events but keeps the counters -------- */
    UT_CASE("events_clear drops the queue, keeps diagnostics");
    events_init();
    int ch = 0;
    UT_ASSERT(events_subscribe(EV_IMPACT, count_only, &ch));
    events_push(EV_IMPACT, AME_REF_INVALID, AME_REF_INVALID, p0, n0, 0.0f, 0);
    events_clear();
    events_drain();
    UT_ASSERT(ch == 0);
    UT_ASSERT(events_pushed_count() == 1u);      /* push still counted */
    UT_ASSERT(events_dispatched_count() == 0u);
    UT_OK();

    /* --- 10. a push from inside a handler is drained by the SAME call --
     * events.txt: handlers may modify gameplay state; the drain loop runs
     * until the ring is empty, so a follow-up pushed by a handler is
     * dispatched before drain() returns. Pinned as the current contract. */
    UT_CASE("handler-pushed event is drained in the same pass");
    events_init();
    rec_reset();
    pusher_fired = 0;
    UT_ASSERT(events_subscribe(EV_IMPACT, pusher, NULL));
    UT_ASSERT(events_subscribe(EV_OVERLAP_EXIT, record, NULL));
    events_push(EV_IMPACT, AME_REF_INVALID, AME_REF_INVALID, p0, n0, 0.0f, 0);
    events_drain();
    UT_ASSERT(seen_n == 1);
    UT_ASSERT(seen_kinds[0] == EV_OVERLAP_EXIT);
    UT_ASSERT(events_dispatched_count() == 2u);
    UT_OK();

    /* --- 11. re-entrant drain() is a guarded no-op -------------------- */
    UT_CASE("drain() called from a handler does not recurse");
    events_init();
    nested_drain_returned = 0;
    UT_ASSERT(events_subscribe(EV_HAZARD, reentrant, NULL));
    events_push(EV_HAZARD, AME_REF_INVALID, AME_REF_INVALID, p0, n0, 0.0f, 0);
    events_push(EV_HAZARD, AME_REF_INVALID, AME_REF_INVALID, p0, n0, 0.0f, 0);
    events_drain();
    UT_ASSERT(nested_drain_returned == 1);
    UT_ASSERT(events_dispatched_count() == 2u); /* not re-dispatched */
    UT_OK();

    /* --- 12. init() forgets subscribers (fixed tables, no leak) ------- */
    UT_CASE("events_init resets the subscriber tables");
    events_init();
    int ih = 0;
    UT_ASSERT(events_subscribe(EV_IMPACT, count_only, &ih));
    events_init();
    events_push(EV_IMPACT, AME_REF_INVALID, AME_REF_INVALID, p0, n0, 0.0f, 0);
    events_drain();
    UT_ASSERT(ih == 0);
    UT_OK();

    /* --- 13. the queue length is the APP's --------------------------- */
    UT_CASE("events_init_cap sizes the ring, and detaching restores 256");
    {
        /* The ruling: a hard cap is settable by the app. Before this, the only
         * way to hold more than 256 events was to recompile the engine. The
         * two halves of the claim are "the bigger ring HOLDS more" and "the
         * overflow counter does not move while it does" - a version that grew
         * the array but still compared against the old constant passes every
         * existing test and fails both of these. */
        events_init();
        UT_ASSERTF(events_capacity() == AME_EV_QUEUE_CAP,
                   "a plain events_init must keep the default 256 (reads %u)",
                   events_capacity());

        const int BIG = 1000;   /* ~4x the default, ~40 KB of ring */
        UT_ASSERTF(events_init_cap(BIG), "events_init_cap(%d) failed: %s",
                   BIG, ame_last_error());
        UT_ASSERTF(events_capacity() == (uint32_t)BIG,
                   "capacity reads %u after asking for %d",
                   events_capacity(), BIG);

        /* push exactly one more than the OLD cap: all of it must survive */
        const int total = AME_EV_QUEUE_CAP + 4;
        int got = 0;
        for (int i = 0; i < total; i++)
            events_push(EV_OVERLAP_ENTER, AME_REF_INVALID, AME_REF_INVALID,
                        p0, n0, (float)i, 0);
        events_subscribe(EV_OVERLAP_ENTER, count_only, &got);
        events_drain();
        fprintf(stderr, "\n  cap %d: pushed %d, dispatched %d, overflow %u\n",
                BIG, total, got, events_overflow_count());
        UT_ASSERTF(got == total,
                   "%d events pushed into a %d ring but only %d dispatched: "
                   "the ring grew and the overflow check did not",
                   total, BIG, got);
        UT_ASSERTF(events_overflow_count() == 0u,
                   "nothing was dropped, yet the overflow counter says %u",
                   events_overflow_count());

        /* fill it past the new cap: drop-oldest still applies, at the NEW size,
         * and the count is exactly how far past it we went.
         * events_init() here, not init_cap(BIG): init clears the SUBSCRIBERS
         * (the previous phase already registered count_only, and a second
         * registration on the same counter would double every dispatch) while
         * keeping the size - which is the behaviour asserted two blocks down. */
        events_init();
        UT_ASSERTF(events_capacity() == (uint32_t)BIG,
                   "init() after init_cap(%d) must keep the sized ring", BIG);
        got = 0;
        for (int i = 0; i < BIG + 7; i++)
            events_push(EV_OVERLAP_ENTER, AME_REF_INVALID, AME_REF_INVALID,
                        p0, n0, (float)i, 0);
        events_subscribe(EV_OVERLAP_ENTER, count_only, &got);
        events_drain();
        UT_ASSERTF(got == BIG && events_overflow_count() == 7u,
                   "a %d ring must hold %d and drop exactly 7 (dispatched %d, "
                   "overflow %u)", BIG, BIG, got, events_overflow_count());

        /* init() resets, but does NOT silently drop the size the app asked for
         * - an app calls init_cap once and init on every restart */
        events_init();
        UT_ASSERTF(events_capacity() == (uint32_t)BIG,
                   "events_init() forgot the size: capacity reads %u, not %d "
                   "(apps call init_cap at startup and init on restart)",
                   events_capacity(), BIG);
        UT_ASSERTF(events_pushed_count() == 0u && events_overflow_count() == 0u,
                   "init() must still reset the counters");

        /* n = 0 detaches back to the inline default */
        UT_ASSERTF(events_init_cap(0), "events_init_cap(0) failed");
        UT_ASSERTF(events_capacity() == AME_EV_QUEUE_CAP,
                   "cap 0 must mean the default 256, reads %u",
                   events_capacity());

        /* refusals leave the queue exactly as it was */
        ame_clear_error();
        UT_ASSERTF(!events_init_cap(-5), "a negative size must be refused");
        UT_ASSERTF(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT,
                   "and refused for the right reason");
        ame_clear_error();
        UT_ASSERTF(!events_init_cap(100000000),
                   "an absurd queue (100M events) must be refused, not "
                   "attempted");
        UT_ASSERTF(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT,
                   "an absurd size is an app bug");
        UT_ASSERTF(events_capacity() == AME_EV_QUEUE_CAP,
                   "a refused init_cap must leave the queue untouched (reads "
                   "%u)", events_capacity());
        events_init();
    }

    /* --- 12. every requested size is honoured, and resizing KEEPS the
     * queue (the header contract: "AME_EV_QUEUE_CAP is the DEFAULT and
     * nothing else"; "resizing KEEPS the events already queued") ----- */
    UT_CASE("init_cap honours small sizes exactly, and resizing keeps the queue");
    {
        const float p[AME_DIM] = { 0.0f };
        const float n[AME_DIM] = { 0.0f };

        /* a custom size BELOW the inline default is the size in force */
        events_init();
        UT_ASSERTF(events_init_cap(4), "events_init_cap(4) failed: %s",
                   ame_last_error());
        UT_ASSERTF(events_capacity() == 4u,
                   "capacity reads %u after asking for 4", events_capacity());

        /* one past the small ring: drop-oldest at the NEW size, newest kept */
        for (int i = 0; i < 6; i++)
            events_push(EV_OVERLAP_ENTER, AME_REF_INVALID, AME_REF_INVALID,
                        p, n, (float)i, 0);
        UT_ASSERTF(events_overflow_count() == 2u,
                   "6 pushes into a 4-ring must overflow exactly 2 (got %u)",
                   events_overflow_count());
        rec_reset();
        events_subscribe(EV_OVERLAP_ENTER, record, NULL);
        events_drain();
        UT_ASSERTF(seen_n == 4, "a 4-ring must dispatch 4, got %d", seen_n);
        UT_ASSERTF(seen_n == 4 && seen_rel[0] == 2.0f && seen_rel[1] == 3.0f
                   && seen_rel[2] == 4.0f && seen_rel[3] == 5.0f,
                   "drop-oldest must leave the NEWEST 4 in push order");

        /* a GROW with a backlog carries every queued event */
        events_init();
        UT_ASSERT(events_init_cap(8));
        for (int i = 0; i < 5; i++)
            events_push(EV_OVERLAP_ENTER, AME_REF_INVALID, AME_REF_INVALID,
                        p, n, (float)i, 0);
        UT_ASSERTF(events_init_cap(300), "grow failed: %s", ame_last_error());
        rec_reset();
        events_subscribe(EV_OVERLAP_ENTER, record, NULL);
        events_drain();
        UT_ASSERTF(seen_n == 5,
                   "a grow must carry all 5 queued events, got %d", seen_n);

        /* a SHRINK that cannot hold the backlog drops the OLDEST (the same
         * drop-oldest rule as overflow) and counts them */
        events_init();
        UT_ASSERT(events_init_cap(8));
        for (int i = 0; i < 6; i++)
            events_push(EV_OVERLAP_ENTER, AME_REF_INVALID, AME_REF_INVALID,
                        p, n, (float)i, 0);
        UT_ASSERTF(events_init_cap(2), "shrink failed: %s", ame_last_error());
        UT_ASSERTF(events_capacity() == 2u,
                   "capacity reads %u after asking for 2", events_capacity());
        rec_reset();
        events_subscribe(EV_OVERLAP_ENTER, record, NULL);
        events_drain();
        UT_ASSERTF(seen_n == 2 && seen_rel[0] == 4.0f && seen_rel[1] == 5.0f,
                   "a shrink must keep the NEWEST 2 of 6 in push order (got "
                   "%d)", seen_n);
        UT_ASSERTF(events_overflow_count() == 4u,
                   "the 4 dropped by the shrink must be counted (got %u)",
                   events_overflow_count());
        events_init();
    }

    return ut_done("events");
}
