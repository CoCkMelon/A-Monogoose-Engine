/* ame-next — events queue implementation (events.txt). One .c owns state. */
#include <ame/events.h>

#include <stdlib.h>
#include <string.h>

/* THE HARD CEILING on a grown ring: 1M events is 40 MB. Refused loudly rather
 * than attempted, the same way text_layout_reserve refuses 65536 elements. */
#define EV_RING_MAX 1048576

typedef struct {
    /* Inline default (the ring, before events_init_cap grows it). An app that
     * never calls events_init_cap pays nothing and behaves exactly as before. */
    ame_event ring[AME_EV_QUEUE_CAP];
    ame_event *heap;      /* non-NULL only after events_init_cap grew the ring */
    uint32_t cap;         /* ring length in force; 0 == the inline ring */
    uint32_t tag;         /* EV_RING_TAG when .heap is live */
    uint32_t head; /* pop index */
    uint32_t tail; /* push index */
    uint32_t count;
    uint32_t overflow;
    uint32_t pushed;
    uint32_t dispatched;
    struct { ame_ev_fn fn; void *user; } subs[EV_KIND_COUNT][AME_EV_MAX_SUBS];
    int sub_count[EV_KIND_COUNT];
    bool draining;
} events_state;

static events_state S;

/* Written by events_init_cap and nowhere else. The queue is static and zeroed,
 * so a plain pointer WOULD have been safe here - the tag is kept anyway because
 * this is the file whose ring the #48 text bug taught us not to trust, and one
 * word buys the same code shape in both places. */
#define EV_RING_TAG 0x45565251u   /* "EVRQ" */

/* The ring the queue actually uses, and its length. EVERY accessor below goes
 * through these two: there is no other place in this file that indexes a
 * ring, so "did I use the heap or the inline array" can only be answered here. */
static ame_event *ev_ring(void) {
    return S.tag == EV_RING_TAG && S.heap ? S.heap : S.ring;
}
static uint32_t ev_cap(void) {
    /* S.cap is the EFFECTIVE ring length once events_init_cap has run -
     * including custom sizes at or below the inline array, which the app
     * asked for and must get ("AME_EV_QUEUE_CAP is the DEFAULT and nothing
     * else"). 0 means "never sized" and the inline default applies. */
    return S.cap ? S.cap : AME_EV_QUEUE_CAP;
}

uint32_t events_capacity(void) { return ev_cap(); }

void events_init(void) {
    /* keep the sized ring: init means "empty and reset", not "forget the size"
     * - an app calls events_init_cap once at startup and events_init on every
     * restart, and losing the size on the second call was a real trap here. */
    ame_event *heap = S.tag == EV_RING_TAG ? S.heap : NULL;
    uint32_t cap = S.cap;
    memset(&S, 0, sizeof S);
    S.heap = heap;
    S.cap = cap;
    S.tag = heap ? EV_RING_TAG : 0;
}

bool events_init_cap(int n) {
    if (n < 0) {
        ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                       "events_init_cap: %d is negative", n);
        return false;
    }
    uint32_t want = n == 0 ? AME_EV_QUEUE_CAP : (uint32_t)n;
    if (want > EV_RING_MAX) {
        ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                       "events_init_cap: %u events is %zu bytes, past the %d "
                       "limit (a queue is drained every fixed step; a queue "
                       "nobody drains is a leak with extra steps)",
                       want, (size_t)want * sizeof(ame_event), EV_RING_MAX);
        return false;
    }
    ame_event *fresh = NULL;
    if (want > AME_EV_QUEUE_CAP) {
        fresh = malloc((size_t)want * sizeof *fresh);
        if (!fresh) {
            /* leave the previous queue EXACTLY as it was: a half-applied cap
             * would silently keep dropping events at the old size */
            ame_set_errorf(AME_ERR_OUT_OF_MEMORY,
                           "events_init_cap: no memory for %u events", want);
            return false;
        }
    }
    /* RESIZING KEEPS THE QUEUE (header contract). The events already queued
     * are carried to the new ring; if the new size cannot hold them all, the
     * OLDEST are dropped - the same drop-oldest rule as overflow ("same
     * policy at every size"), counted in events_overflow_count(). The carry
     * goes through one temporary snapshot because the old ring may BE the
     * inline array the new ring reuses (shrink-to-inline). */
    uint32_t old_count = S.count;
    uint32_t keep = old_count < want ? old_count : want;
    uint32_t dropped = old_count - keep;
    ame_event *snap = NULL;
    if (keep > 0) {
        snap = malloc((size_t)keep * sizeof *snap);
        if (!snap) {
            free(fresh);
            ame_set_errorf(AME_ERR_OUT_OF_MEMORY,
                           "events_init_cap: no memory to carry %u queued "
                           "events across the resize", keep);
            return false;
        }
        uint32_t old_cap = ev_cap();
        uint32_t skip = old_count - keep; /* the oldest `skip` are dropped */
        for (uint32_t i = 0; i < keep; i++)
            snap[i] = ev_ring()[(S.head + skip + i) % old_cap];
    }
    if (S.tag == EV_RING_TAG)
        free(S.heap);
    S.heap = fresh;
    S.cap = want; /* the effective length: every requested size, including
                   * custom sizes below the inline default */
    S.tag = fresh ? EV_RING_TAG : 0;
    for (uint32_t i = 0; i < keep; i++)
        ev_ring()[i] = snap[i];
    free(snap);
    S.head = 0;
    S.tail = keep % ev_cap();
    S.count = keep;
    S.overflow += dropped;
    return true;
}

void events_clear(void) {
    S.head = S.tail = S.count = 0;
}

bool events_subscribe(ame_ev_kind kind, ame_ev_fn fn, void *user) {
    /* Every refusal sets a diagnostic. Returning a bare `false` left the ONE
     * thing an app is likely to hit at scale - the per-kind table filling up -
     * with no way to tell it from a bad argument, and nothing in the log. A
     * subscriber that silently did not register means an event handler that
     * never fires, which reads downstream as "the feature does not work". */
    if (kind < 0 || kind >= EV_KIND_COUNT) {
        ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                       "events_subscribe: kind %d is out of range (0..%d)",
                       (int)kind, EV_KIND_COUNT - 1);
        return false;
    }
    if (!fn) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "events_subscribe: null handler");
        return false;
    }
    if (S.sub_count[kind] >= AME_EV_MAX_SUBS) {
        ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                       "events_subscribe: kind %d already has %d subscribers "
                       "(AME_EV_MAX_SUBS) - this handler did NOT register",
                       (int)kind, AME_EV_MAX_SUBS);
        return false;
    }
    int i = S.sub_count[kind]++;
    S.subs[kind][i].fn = fn;
    S.subs[kind][i].user = user;
    return true;
}

void events_push(ame_ev_kind kind, ame_ref a, ame_ref b,
                 const float p[AME_DIM], const float n[AME_DIM],
                 float rel_speed, uint32_t flags) {
    if ((unsigned)kind >= EV_KIND_COUNT)
        return;
    uint32_t cap = ev_cap();
    if (S.count >= cap) {
        /* drop-oldest: deterministic, bounded */
        S.head = (S.head + 1) % cap;
        S.count--;
        S.overflow++;
    }
    ame_event *e = &ev_ring()[S.tail];
    e->kind = (uint8_t)kind;
    e->a = a;
    e->b = b;
    for (int i = 0; i < AME_DIM; i++) {
        e->p[i] = p ? p[i] : 0.0f;
        e->n[i] = n ? n[i] : 0.0f;
    }
    e->rel_speed = rel_speed;
    e->flags = flags;
    S.tail = (S.tail + 1) % ev_cap();
    S.count++;
    S.pushed++;
}

void events_drain(void) {
    if (S.draining)
        return; /* no re-entrancy into the same drain */
    S.draining = true;
    while (S.count > 0) {
        ame_event ev = ev_ring()[S.head];
        S.head = (S.head + 1) % ev_cap();
        S.count--;
        S.dispatched++;
        for (int i = 0; i < S.sub_count[ev.kind]; i++) {
            /* handler may subscribe/unsubscribe? no: fixed during drain walk
             * snapshot the slot now */
            ame_ev_fn fn = S.subs[ev.kind][i].fn;
            void *user = S.subs[ev.kind][i].user;
            if (fn)
                fn(&ev, user);
        }
    }
    S.draining = false;
}

uint32_t events_overflow_count(void)   { return S.overflow; }
uint32_t events_pushed_count(void)     { return S.pushed; }
uint32_t events_dispatched_count(void) { return S.dispatched; }
