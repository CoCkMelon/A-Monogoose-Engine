/* ame-next — step policy + sim clock (time.h, loop.txt STEP POLICY).
 *
 * Deliberately arithmetic-only: no SDL, no threads, no globals. One ame_time
 * per app, driven by whichever bootstrap owns the loop. */
#include <ame/time.h>

#include <limits.h>
#include <math.h>

ame_loop_desc ame_loop_defaults(void) {
    ame_loop_desc d;
    d.mode = AME_LOOP_FIXED;
    d.hz = AME_TIME_DEFAULT_HZ;
    d.max_steps = AME_TIME_DEFAULT_MAX_STEPS;
    d.hitch_max = AME_TIME_DEFAULT_HITCH_MAX;
    return d;
}

int ame_time_cap_for_frame(double hz, double min_frame_hz) {
    if (!isfinite(hz) || hz <= 0.0)
        hz = AME_TIME_DEFAULT_HZ;
    if (hz < 1.0)
        hz = 1.0;                    /* same floor ame_time_configure() uses */
    if (!isfinite(min_frame_hz) || min_frame_hz <= 0.0)
        min_frame_hz = 30.0;
    /* steps in one frame, plus the accumulator's carry */
    double need = hz / min_frame_hz + 1.0;
    if (!(need > (double)AME_TIME_DEFAULT_MAX_STEPS))
        return AME_TIME_DEFAULT_MAX_STEPS;   /* also catches NaN */
    if (need >= (double)INT_MAX)
        return INT_MAX;
    return (int)need;
}

void ame_time_init(ame_time *t) {
    if (!t)
        return;
    t->variable = 0;
    t->step = 1.0 / AME_TIME_DEFAULT_HZ;
    t->max_steps = AME_TIME_DEFAULT_MAX_STEPS;
    t->hitch_max = AME_TIME_DEFAULT_HITCH_MAX;
    t->acc = 0.0;
    t->delta = 0.0;
    t->unscaled_delta = 0.0;
    t->time = 0.0;
    t->unscaled_time = 0.0;
    t->scale = 1.0f;
    t->frame = 0;
    t->dropped = 0;
    t->wakes = 0;
}

void ame_time_configure(ame_time *t, const ame_loop_desc *d) {
    if (!t)
        return;
    if (!d) {
        t->variable = 0;
        t->step = 1.0 / AME_TIME_DEFAULT_HZ;
        t->max_steps = AME_TIME_DEFAULT_MAX_STEPS;
        t->hitch_max = AME_TIME_DEFAULT_HITCH_MAX;
        return;
    }
    t->variable = (d->mode == AME_LOOP_VARIABLE) ? 1 : 0;
    double hz = isfinite(d->hz) && d->hz > 0.0 ? d->hz : AME_TIME_DEFAULT_HZ;
    /* Retain the established minimum rate for positive sub-1-Hz inputs. */
    if (hz < 1.0)
        hz = 1.0;
    t->step = 1.0 / hz;
    t->max_steps = d->max_steps > 0 ? d->max_steps : AME_TIME_DEFAULT_MAX_STEPS;
    t->hitch_max = isfinite(d->hitch_max) && d->hitch_max > 0.0
                 ? d->hitch_max : AME_TIME_DEFAULT_HITCH_MAX;
}

void ame_time_set_scale(ame_time *t, float scale) {
    if (!t)
        return;
    t->scale = !isfinite(scale) || scale < 0.0f ? 0.0f : scale;
}

int ame_time_plan(ame_time *t, double real_dt) {
    if (!t)
        return 0;
    if (!isfinite(real_dt) || real_dt < 0.0)
        real_dt = 0.0;
    if (real_dt > t->hitch_max)
        real_dt = t->hitch_max;      /* stalled window: gate, never teleport */
    t->wakes++;
    t->unscaled_delta = real_dt;
    t->unscaled_time += real_dt;

    if (t->scale <= 0.0f) {          /* paused: no sim time, no steps */
        t->acc = 0.0;
        t->delta = 0.0;
        return 0;
    }

    double scaled = real_dt * (double)t->scale;
    if (t->variable) {
        /* one step per wake, dt from the clock (scaled, hitched above) */
        t->delta = scaled;
        return scaled > 0.0 ? 1 : 0;
    }

    t->acc += scaled;
    double due = t->acc / t->step;
    int n;
    if (due >= (double)t->max_steps + 1.0) {
        /* Gate before ANY conversion to int. Count floor(due)-max_steps,
         * saturating both an unrepresentable count and its accumulated sum.
         * 2^64 is exactly representable as double; UINT64_MAX is not.
         * In the narrow range [2^64, 2^64+max_steps), the dropped count
         * still fits, so compute it from the representable excess. */
        uint64_t dropped;
        if (due >= 0x1p64) {
            double excess = due - 0x1p64;
            if (excess >= (double)t->max_steps)
                dropped = UINT64_MAX;
            else
                dropped = UINT64_MAX - ((uint64_t)t->max_steps - (uint64_t)excess - 1);
        } else {
            dropped = (uint64_t)due - (uint64_t)t->max_steps;
        }
        if (UINT64_MAX - t->dropped < dropped)
            t->dropped = UINT64_MAX;
        else
            t->dropped += dropped;
        n = t->max_steps;
        t->acc = 0.0;                /* discard backlog, never burst-catch-up */
    } else {
        /* due < max_steps+1 <= INT_MAX+1, so this conversion is in range. */
        n = (int)due;
        t->acc -= (double)n * t->step;
    }
    t->delta = t->step;              /* dt stays EXACTLY the step: determinism */
    return n;
}

void ame_time_commit(ame_time *t) {
    if (!t)
        return;
    t->time += t->delta;
    t->frame++;
}
