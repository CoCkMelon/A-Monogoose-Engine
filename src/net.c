/* ame-next — 1D replicated motion, the pure half (see include/ame/net.h
 * for the invariants and the ported vectors).
 *
 * No allocation, no globals, no I/O, no clock reads: every function is a
 * function of its arguments. That is deliberate - this is the part that must
 * be unit-testable without a socket, so the design can be verified before a
 * transport exists.
 */
#include <ame/net.h>

#include <math.h>

/* Units/second of the reference line. Kept as a named constant rather than a
 * parameter: the wall-contact arithmetic below is derived from it, and a
 * caller passing a different speed would silently change the split point.
 * (Archive B: SPEED = 36 units/s on a 0..100 track.) */
#define NET1D_SPEED 36.0f
#define NET1D_TRACK_MIN 0.0f
#define NET1D_TRACK_MAX 100.0f

static float clamp_x(float x) {
    if (x < NET1D_TRACK_MIN) return NET1D_TRACK_MIN;
    if (x > NET1D_TRACK_MAX) return NET1D_TRACK_MAX;
    return x;
}

ame_net_motion ame_net_trace(float x, int dir, int64_t from, int64_t to) {
    ame_net_motion m;
    m.r[0].t0 = m.r[0].t1 = m.r[1].t0 = m.r[1].t1 = 0;
    m.r[0].x0 = m.r[0].x1 = m.r[1].x0 = m.r[1].x1 = 0.0f;
    m.count = 0;
    m.x = x;

    if (to <= from) return m;

    const int64_t span = to - from;
    const float end = clamp_x(x + (float)dir * NET1D_SPEED * (float)span / 1000.0f);

    /* Where inside the interval the wall was reached. If the position did not
     * change (already at the wall) the whole interval is stationary, which is
     * the same expression with hit == from. */
    int64_t hit = from;
    if (end != x) {
        /* ROUND, do not truncate: the interval is integer milliseconds, so
         * truncating the wall-contact time discards up to 1 ms of real motion
         * per interval and the dot reaches the wall early. The JS original is
         * float and never had to choose. */
        const float moved_ms = fabsf(end - x) / NET1D_SPEED * 1000.0f;
        hit = from + (int64_t)(moved_ms + 0.5f);
        if (hit > to) hit = to;
    }

    if (hit > from) {
        m.r[m.count].t0 = from;
        m.r[m.count].t1 = hit;
        m.r[m.count].x0 = x;
        m.r[m.count].x1 = end;
        m.count++;
    }
    /* The rest of the interval is REAL TIME AT ZERO VELOCITY, not a gap: a
     * sampler that skipped it would compress the pause and make the dot jump
     * when it starts moving again. */
    if (hit < to) {
        m.r[m.count].t0 = hit;
        m.r[m.count].t1 = to;
        m.r[m.count].x0 = end;
        m.r[m.count].x1 = end;
        m.count++;
    }
    m.x = end;
    return m;
}

/* Is any range overlapping (a, b) a moving one? */
static bool moving_between(const ame_net_range *r, int count, int64_t a, int64_t b) {
    for (int i = 0; i < count; i++) {
        if (r[i].t1 > a && r[i].t0 < b && r[i].x0 != r[i].x1) return true;
    }
    return false;
}

/* First moving range that ends after `cursor`, else the last index (the
 * original returns null; clamping to the newest range makes the "flat end"
 * search below fall back to the target, which is what null did). */
static int first_moving_end_after(const ame_net_range *r, int count, int64_t cursor) {
    for (int i = 0; i < count; i++) {
        if (r[i].t1 > cursor && r[i].x0 != r[i].x1) return i;
    }
    return -1;
}

int64_t ame_net_advance(int64_t cursor, int64_t dt_ms, int64_t desired,
                          int64_t known_through, const ame_net_range *ranges,
                          int count, bool primed, int64_t idle_credit) {
    /* A NULL range list is legal with count == 0 (no history yet): the guards
     * below all consult `count` first. Guarding the pair here means a caller
     * cannot hand us NULL+nonzero and have every read below fault. */
    if (!ranges) count = 0;
    if (count < 0) count = 0;

    if (cursor < 0) {
        const int64_t c = desired < known_through ? desired : known_through;
        return c < 0 ? 0 : c;
    }

    /* Never behind the cursor, never past confirmed history. */
    int64_t target = desired < known_through ? desired : known_through;
    if (target < cursor) target = cursor;

    /* The idle credit may only be spent over a confirmed FLAT prefix: idle
     * time the user already watched can be reclaimed, a pause between two
     * known movements cannot be shortened. */
    int idx = first_moving_end_after(ranges, count, cursor);
    int64_t flat_end = target;
    if (idx >= 0) {
        flat_end = ranges[idx].t0;
        if (flat_end > target) flat_end = target;
        if (flat_end < cursor) flat_end = cursor;
    }

    int64_t credit = idle_credit < 0 ? 0 : idle_credit;
    if (credit > flat_end - cursor) credit = flat_end - cursor;
    const int64_t anchor = cursor + credit;

    /* One frame of real time, capped at confirmed history. */
    int64_t step = anchor + (dt_ms < 0 ? 0 : dt_ms);

    /* Before the initial cushion has filled, and while the span we are about
     * to enter is moving history, do not run ahead of `target`. (Primed and
     * moving means the cushion exists, so real time is allowed.) */
    if (primed && moving_between(ranges, count, anchor, step)) {
        return step < known_through ? step : known_through;
    }
    return step < target ? step : target;
}

float ame_net_sample(const ame_net_range *ranges, int count, int64_t t,
                       bool allow_extrap, float hold_velocity) {
    if (!ranges || count <= 0) return 0.0f;

    /* Exact inside a range: constant velocity means no interpolation error. */
    for (int i = 0; i < count; i++) {
        if (t >= ranges[i].t0 && t <= ranges[i].t1) {
            const int64_t span = ranges[i].t1 - ranges[i].t0;
            if (span <= 0) return ranges[i].x1;
            const float f = (float)(t - ranges[i].t0) / (float)span;
            return ranges[i].x0 + (ranges[i].x1 - ranges[i].x0) * f;
        }
    }

    /* Not inside any range, and not past the end. Two cases, and conflating
     * them with "before the newest range" was a real bug (review on #244):
     *
     *   t < ranges[0].t0     BEFORE the first confirmed range. Nothing is known
     *                        this early, so hold the earliest position known -
     *                        ranges[0].x0. The previous code returned the start
     *                        of the LAST range, i.e. the position at the newest
     *                        time, which teleports the dot forward.
     *
     *   a gap between ranges   Hold the x1 of the latest range that ended at or
     *                        before t: that is the last thing actually confirmed,
     *                        and holding it is the same policy as past the end.
     *                        A gap should not exist in a well-formed stream (a
     *                        confirmation sequence covers its span), but the
     *                        sampler must not invent motion if one does.
     */
    if (t < ranges[0].t0) return ranges[0].x0;
    const ame_net_range *newest = &ranges[count - 1];
    if (t < newest->t1) {
        /* in a gap: the last range that has finished by t */
        const ame_net_range *last = &ranges[0];
        for (int i = 0; i < count; i++)
            if (ranges[i].t1 <= t) last = &ranges[i];
        return last->x1;
    }

    /* Past the newest confirmed time: HOLD by default. Guessing overshoots an
     * unreceived reversal, and a reversal is the whole game. */
    if (!allow_extrap) return newest->x1;

    int64_t age = t - newest->t1;
    if (age > AME_NET_EXTRAP_MAX_MS) age = AME_NET_EXTRAP_MAX_MS;
    float v = hold_velocity;
    /* Do not "extrapolate" a stationary dot into motion just because a
     * velocity was passed in. */
    if (newest->x0 == newest->x1) v = 0.0f;
    return clamp_x(newest->x1 + v * (float)age / 1000.0f);
}

void ame_net_budget_reset(ame_net_budget *b) {
    if (!b) return;
    for (int i = 0; i < AME_NET_BUDGET_SAMPLES; i++) b->age[i] = 0;
    b->count = 0;
    b->next = 0;
}

void ame_net_budget_observe(ame_net_budget *b, int64_t age_ms) {
    if (!b) return;
    /* A clock glitch must not become a permanent buffer. */
    if (age_ms < 0 || age_ms > 5000) return;
    b->age[b->next] = (int32_t)age_ms;
    b->next = (b->next + 1) % AME_NET_BUDGET_SAMPLES;
    if (b->count < AME_NET_BUDGET_SAMPLES) b->count++;
}

/* Nearest-rank p95 over the samples held. Nearest rank, not interpolation:
 * with 64 integers the rank is well defined and the result is stable under
 * ties, which a "p95" that averages two neighbours is not. */
static int32_t budget_p95(const ame_net_budget *b) {
    int n = b->count;
    if (n <= 0) return 0;
    int32_t v[AME_NET_BUDGET_SAMPLES];
    for (int i = 0; i < n; i++) v[i] = b->age[i];
    for (int i = 1; i < n; i++) { /* insertion sort: n <= 64, once a second */
        const int32_t key = v[i];
        int j = i - 1;
        while (j >= 0 && v[j] > key) { v[j + 1] = v[j]; j--; }
        v[j + 1] = key;
    }
    int rank = (int)ceil(0.95 * (double)n);
    if (rank < 1) rank = 1;
    if (rank > n) rank = n;
    return v[rank - 1];
}

int64_t ame_net_budget_target(const ame_net_budget *b, int64_t floor_ms,
                                int64_t ceiling_ms, int64_t sample_ms) {
    int64_t lo = floor_ms < ceiling_ms ? floor_ms : ceiling_ms;
    int64_t hi = floor_ms < ceiling_ms ? ceiling_ms : floor_ms;
    if (!b || b->count <= 0) return lo;
    int64_t t = (int64_t)budget_p95(b) + sample_ms;
    if (t < lo) t = lo;
    if (t > hi) t = hi;
    return t;
}
