/* ame-next — 1D replicated motion: the two pure functions that decide
 * what a player SEES. Ported from archive B ("1D Line", motion-history.ts +
 * playout.ts); see issue #243 for why that design and not the other.
 *
 * THE MODEL IS RANGES, NOT POSITIONS. A snapshot position on its own carries
 * less information than the interval + direction that produced it: over an
 * interval the velocity is constant, so sampling a range is EXACT and there is
 * nothing left to interpolate. That is why this is smooth without a
 * position-interpolation library, and why interpolating positions (the
 * snapshot-and-blend shape) is the wrong shape for this motion.
 *
 * TWO INVARIANTS THAT ARE NOT NEGOTIABLE, both tested below with the original
 * vectors from archive B's tests/:
 *
 *   1. NO UNEARNED CATCH-UP. The playout cursor may advance at most dt per
 *      frame, and only through a confirmed flat prefix may it reclaim idle
 *      time the user ALREADY watched. It never accelerates or rewinds through
 *      moving history to chase a latency budget. Rewinding = visible
 *      rubber-band; accelerating = visible speed-up. Both are the bug class
 *      this replaces.
 *
 *   2. NO EXTRAPOLATION BY DEFAULT. Holding the last confirmed position is the
 *      default. Guessing the future overshoots an as-yet-unreceived reversal,
 *      and a reversal is exactly the motion 1D games are made of. When it is
 *      enabled it is bounded (AME_NET_EXTRAP_MAX_MS).
 *
 * TIME IS INTEGER MILLISECONDS. The original is float ms; integer ms keeps
 * interval durations exact, so "interval-duration error 0.0001 ms" stays
 * reproducible and no accumulation drift can appear from the timebase itself.
 */
#ifndef AME_NET_H
#define AME_NET_H

#include <stdbool.h>
#include <stdint.h>


#ifdef __cplusplus
extern "C" {
#endif

/* A closed motion range in server-anchored source time: position travels
 * linearly from x0 at t0 to x1 at t1. A stationary range has x0 == x1. */
typedef struct ame_net_range {
    int64_t t0;
    int64_t t1;
    float x0;
    float x1;
} ame_net_range;

/* One motion interval split at a wall hit: moving part, then the rest of the
 * interval held still at the wall. `count` is 0, 1 or 2. */
typedef struct ame_net_motion {
    ame_net_range r[2];
    int count;
    float x; /* position at `to` */
} ame_net_motion;

/* Extrapolation is off by default and, when on, may never guess further than
 * this: an unbounded guess is what turns a hiccup into a wrong turn. */
#define AME_NET_EXTRAP_MAX_MS 180

/* Integrate one input interval [from, to) at `dir` starting from `x`, splitting
 * a wall hit into a moving range and a stationary one, so "exact wall contact"
 * survives: the remaining interval is real time at zero velocity, not a gap a
 * sampler may shortcut. Caller clamps t1 >= t0 (a zero-length interval
 * produces no ranges).
 *
 * Ported vector: trace_motion(99, +1, 0, 100) on a 0..100 track at 36/s gives
 * two ranges, the first ending at 1000/36 ms (2.7778) at the wall, the second
 * stationary from there to 100 ending at x = 100.
 */
ame_net_motion ame_net_trace(float x, int dir, int64_t from, int64_t to);

/* The playout cursor: where in the confirmed history the display currently is.
 *
 *   cursor      previous cursor (ms), or a negative value to mean "not primed"
 *   dt_ms       elapsed real time since the last call
 *   desired     where the latency budget would like the cursor to be
 *   known_through  newest confirmed source time
 *   ranges/count   known history, for "is this moving?"
 *   primed      false until the initial cushion has filled
 *   idle_credit  idle time already displayed while awaiting data (see below)
 *
 * Returns the new cursor. It never decreases and never advances more than
 * dt_ms through moving history.
 *
 * Ported vectors (ranges = {0,100,15,18.6}):
 *   (0, 16, -8, 40, primed=false)                 -> 0    (cushion not filled)
 *   (0, 16,  5, 40, primed=false)                 -> 5
 *   (20, 16,-10, 100, primed=true)                -> 36   (advance dt, ignore desired)
 *   (200, 10, 400, 500)                           -> 210  (no unearned catch-up)
 *   (200, 10, 400, 500, primed, idle_credit=190)  -> 400  (reclaim shown idle)
 *   (400, 10, 100, 500)                           -> 400  (delay change cannot rewind)
 */
int64_t ame_net_advance(int64_t cursor, int64_t dt_ms, int64_t desired,
                          int64_t known_through, const ame_net_range *ranges,
                          int count, bool primed, int64_t idle_credit);

/* Sample position at source time t. Inside a range the value is exact
 * (linear); past the newest confirmed time the position HOLDS unless
 * extrapolation is explicitly enabled, and then it may advance at most
 * AME_NET_EXTRAP_MAX_MS worth of motion.
 *
 * `hold_velocity` is the confirmed velocity to extend from (units/second) and
 * is ignored when allow_extrap is false.
 */
float ame_net_sample(const ame_net_range *ranges, int count, int64_t t,
                       bool allow_extrap, float hold_velocity);

/* Measured latency budget: p95 of the last 64 committed-source ages, plus one
 * input sample interval and a display guard, clamped to [floor, ceiling].
 *
 * Rationale: an unconditional delay (the 120 ms this replaces) is wrong on a
 * clean link and too small on a bad one. Measuring costs one sorted copy of 64
 * values per update, once per second at most.
 *
 * Ported vectors: 64 observations of 8 ms -> target(40,400) = 56;
 * then 8 more at 100 ms -> 148 (p95 moves); target(40,100) clamps to 100.
 */
#define AME_NET_BUDGET_SAMPLES 64

typedef struct ame_net_budget {
    int32_t age[AME_NET_BUDGET_SAMPLES];
    int count;   /* filled slots, saturating at AME_NET_BUDGET_SAMPLES */
    int next;    /* ring write position */
} ame_net_budget;

void ame_net_budget_reset(ame_net_budget *b);
/* Non-finite, negative and absurd (> 5000 ms) ages are ignored: a clock
 * glitch must not become a permanent buffer. */
void ame_net_budget_observe(ame_net_budget *b, int64_t age_ms);
int64_t ame_net_budget_target(const ame_net_budget *b, int64_t floor_ms,
                                int64_t ceiling_ms, int64_t sample_ms);

#ifdef __cplusplus
}
#endif

#endif /* AME_NET_H */
