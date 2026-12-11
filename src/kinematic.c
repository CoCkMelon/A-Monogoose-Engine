/* ame-next — kinematic character controller (kinematic.h, S17 / WP5).
 *
 * Assembly on the geometry module only: ame_geo_shape_capsule{,_contact} for
 * exact per-shape tests, ame_geo_overlap_world for candidates, flags via
 * ame_geo_shape_flags. No solver, no allocation, fixed iteration counts
 * everywhere - the same inputs give the same trajectory (test_kinematic).
 *
 * Movement, per ame_kin_step:
 *   1. velocity update: gravity / jump / wish (conformed to the ground plane
 *      when grounded on a walkable slope; slope-parallel slide when not).
 *   2. k_move: the velocity delta in substeps of <= radius/2, each substep a
 *      bisection sweep + slide against the contact normals, with the classic
 *      step-up retry (raise, move, drop) when a grounded substep is blocked.
 *   3. ground probe + snap-down: a short down-sweep (step_height + skin while
 *      grounded, so stairs and slopes stay glued; skin only while airborne,
 *      so ledges and cliffs still fall).
 */
#include <ame/error.h>
#include <ame/kinematic.h>

#include <float.h>
#include <math.h>
#include <string.h>

#define K_SWEEP_ITERS 15   /* bisection depth: substep/2^15 resolution */
#define K_SLIDE_ITERS 4    /* slide planes per substep */
#define K_MAX_CAND    32   /* solid candidates resolved per sweep */

/* y (axis 1) is UP in both dimensions (geometry.h/AME_DIM convention). */
#define K_UP 1

static ame_capsule k_capsule(const ame_kin_desc *d, const float pos[AME_DIM]) {
    ame_capsule c;
    c.r = d->radius;
    for (int i = 0; i < AME_DIM; i++) {
        c.seg.a[i] = pos[i];
        c.seg.b[i] = pos[i];
    }
    c.seg.a[K_UP] = pos[K_UP] + d->radius;
    c.seg.b[K_UP] = pos[K_UP] + d->height - d->radius;
    return c;
}

static void k_add3(float o[AME_DIM], const float a[AME_DIM], const float b[AME_DIM]) {
    for (int i = 0; i < AME_DIM; i++)
        o[i] = a[i] + b[i];
}

static void k_mad(float o[AME_DIM], const float a[AME_DIM],
                  const float b[AME_DIM], float s) {
    for (int i = 0; i < AME_DIM; i++)
        o[i] = a[i] + b[i] * s;
}

static float k_dot(const float a[AME_DIM], const float b[AME_DIM]) {
    float s = 0.0f;
    for (int i = 0; i < AME_DIM; i++)
        s += a[i] * b[i];
    return s;
}

/* the capsule's AABB at pos (bounds only - exact for the axis-aligned
 * capsule in both dimensions) */
static ame_aabb k_bounds(const ame_kin_desc *d, const float pos[AME_DIM]) {
    ame_aabb b;
    for (int i = 0; i < AME_DIM; i++) {
        b.c[i] = pos[i];
        b.h[i] = d->radius;
    }
    b.c[K_UP] = pos[K_UP] + d->height * 0.5f;
    b.h[K_UP] = d->height * 0.5f;
    return b;
}

/* union of the bounds at a and b, padded by pad */
static ame_aabb k_swept_bounds(const ame_kin_desc *d,
                               const float a[AME_DIM], const float b[AME_DIM],
                               float pad) {
    ame_aabb ba = k_bounds(d, a), bb = k_bounds(d, b), o;
    for (int i = 0; i < AME_DIM; i++) {
        float mn = ba.c[i] - ba.h[i] < bb.c[i] - bb.h[i]
                       ? ba.c[i] - ba.h[i] : bb.c[i] - bb.h[i];
        float mx = ba.c[i] + ba.h[i] > bb.c[i] + bb.h[i]
                       ? ba.c[i] + ba.h[i] : bb.c[i] + bb.h[i];
        o.c[i] = (mn + mx) * 0.5f;
        o.h[i] = (mx - mn) * 0.5f + pad;
    }
    return o;
}

/* does the capsule at `pos` touch anything that OPPOSES `dir`? A resting
 * touch is tangential (think a floor under horizontal walking) and must NOT
 * block - only a contact whose push-out normal fights the motion counts.
 * (touch counts along that normal: the sweep bisection straddles the
 * first-touch transition of a BLOCKING contact.) */
static bool k_block_any(const ame_kin_desc *d, const float pos[AME_DIM],
                        const int *cand, int ncand, const float dir[AME_DIM]) {
    ame_capsule c = k_capsule(d, pos);
    for (int j = 0; j < ncand; j++) {
        float n[AME_DIM], depth;
        if (!ame_geo_shape_capsule_contact(cand[j], c, n, &depth))
            continue;
        if (-k_dot(n, dir) > 1e-6f) /* opposes the motion */
            return true;
    }
    return false;
}

/* the blocking contact at `pos`: the candidate whose push-out normal MOST
 * opposes `dir` (ties go to the lowest candidate order - deterministic).
 * Only opposing contacts count (the k_block_any rule): a resting touch -
 * the floor under horizontal walking - is not "the blocker" of a wall hit.
 * False when nothing opposes. */
static bool k_blocker(const ame_kin_desc *d, const float pos[AME_DIM],
                      const int *cand, int ncand,
                      const float dir[AME_DIM],
                      int *shape_out, float n_out[AME_DIM], float *depth_out) {
    ame_capsule c = k_capsule(d, pos);
    float best = -FLT_MAX;
    bool any = false;
    for (int j = 0; j < ncand; j++) {
        float n[AME_DIM], depth;
        if (!ame_geo_shape_capsule_contact(cand[j], c, n, &depth))
            continue;
        float opposed = -k_dot(n, dir); /* positive = fights the motion */
        if (opposed <= 1e-6f)
            continue; /* tangential/resting: not this sweep's blocker */
        if (!any || opposed > best) {
            any = true;
            best = opposed;
            *shape_out = cand[j];
            for (int i = 0; i < AME_DIM; i++)
                n_out[i] = n[i];
            *depth_out = depth;
        }
    }
    return any;
}

/* collect the SOLID candidates near the swept capsule */
static int k_solids(const ame_kin_desc *d, const float pos[AME_DIM],
                    const float delta[AME_DIM], int *solid) {
    float end[AME_DIM];
    k_add3(end, pos, delta);
    ame_aabb box = k_swept_bounds(d, pos, end, d->skin);
    int cand[K_MAX_CAND];
    int ncand = ame_geo_overlap_world(box, cand, K_MAX_CAND);
    if (ncand > K_MAX_CAND)
        ncand = K_MAX_CAND; /* the grid's ascending order; documented cap */
    int ns = 0;
    for (int j = 0; j < ncand; j++)
        if (ame_geo_shape_flags(cand[j]) & AME_GEO_FLAG_SOLID)
            solid[ns++] = cand[j];
    return ns;
}

/* how far the capsule may move `delta` from `pos` before a SOLID blocks it.
 * Returns the reachable fraction in [0,1]; the blocking contact (if any) is
 * filled through blocker_* (shape -1 = clear). Bisection, fixed iterations. */
static float k_sweep(const ame_kin_desc *d, const float pos[AME_DIM],
                     const float delta[AME_DIM],
                     int *shape_out, float n_out[AME_DIM], float *depth_out) {
    *shape_out = -1;
    *depth_out = 0.0f;
    for (int i = 0; i < AME_DIM; i++)
        n_out[i] = 0.0f;
    int solid[K_MAX_CAND];
    int ns = k_solids(d, pos, delta, solid);
    float end[AME_DIM];
    k_add3(end, pos, delta);
    if (ns == 0 || !k_block_any(d, end, solid, ns, delta)) {
        *shape_out = -1;
        return 1.0f;
    }
    float lo = 0.0f, hi = 1.0f; /* pose(lo*delta) clear, pose(hi*delta) hit */
    for (int it = 0; it < K_SWEEP_ITERS; it++) {
        float t = (lo + hi) * 0.5f;
        float p[AME_DIM];
        k_mad(p, pos, delta, t);
        if (k_block_any(d, p, solid, ns, delta))
            hi = t;
        else
            lo = t;
    }
    float p[AME_DIM];
    k_mad(p, pos, delta, lo);
    if (!k_blocker(d, p, solid, ns, delta, shape_out, n_out, depth_out)) {
        /* the touch is only present at `hi` (grazing at the skin): take it */
        k_mad(p, pos, delta, hi);
        if (!k_blocker(d, p, solid, ns, delta, shape_out, n_out, depth_out))
            *shape_out = -1;
    }
    return lo;
}

/* substepped move-and-slide of `delta` from k->pos. Fills *flags with the
 * AME_KIN_WALL/STEPPED/CEILING bits that fired. */
static void k_move(ame_kin *k, const ame_kin_desc *d,
                   const float delta[AME_DIM], unsigned *flags) {
    float total = 0.0f;
    for (int i = 0; i < AME_DIM; i++)
        total += delta[i] * delta[i];
    total = sqrtf(total);
    float slice_len = d->radius * 0.5f;
    if (slice_len < d->skin)
        slice_len = d->skin;
    int slices = total > slice_len ? (int)ceilf(total / slice_len) : 1;
    if (slices > 64)
        slices = 64; /* one actor cannot exceed 32 radii of one-step travel */
    float slice[AME_DIM];
    for (int i = 0; i < AME_DIM; i++)
        slice[i] = delta[i] / (float)slices;

    for (int s = 0; s < slices; s++) {
        float want[AME_DIM], done[AME_DIM];
        for (int i = 0; i < AME_DIM; i++) {
            want[i] = slice[i];
            done[i] = 0.0f;
        }
        bool blocked = false;
        /* THIS slice's wall contact. It is OR-ed into *flags at the END
         * of the slice, not during the slide: the step-up retry below may
         * consume this slice's wall (the actor climbed it), and it must
         * not be able to consume an EARLIER slice's wall. */
        bool slice_wall = false;

        for (int iter = 0; iter < K_SLIDE_ITERS; iter++) {
            if (k_dot(want, want) < 1e-12f)
                break;
            int shape;
            float n[AME_DIM], depth;
            float t = k_sweep(d, k->pos, want, &shape, n, &depth);
            if (t > 0.0f) {
                k_mad(k->pos, k->pos, want, t);
                for (int i = 0; i < AME_DIM; i++)
                    done[i] += want[i] * t;
            }
            if (shape < 0 || t >= 1.0f)
                break;
            blocked = true;
            if (depth > 0.0f) /* de-penetrate along the contact normal */
                k_mad(k->pos, k->pos, n, depth);
            float wn = k_dot(want, n);
            if (wn < 0.0f) { /* slide: project the remainder onto the plane */
                for (int i = 0; i < AME_DIM; i++)
                    want[i] -= n[i] * wn;
            } else {
                break;
            }
            if (fabsf(n[K_UP]) < 0.5f)          /* mostly horizontal = wall */
                slice_wall = true;
            else if (n[K_UP] < -0.5f)           /* pushing down = ceiling   */
                *flags |= AME_KIN_CEILING;
        }

        /* STEP-UP retry (classic raise-move-drop): a grounded blocked substep
         * is retried from raised-by-step_height toward the slice's remaining
         * horizontal target; accepted only when it gets CLOSER to that target
         * and the drop lands no lower than the slide ended. Everything else
         * reverts. */
        if (blocked && k->grounded && d->step_height > 0.0f) {
            float want_h[AME_DIM], save[AME_DIM];
            float want2 = 0.0f;
            for (int i = 0; i < AME_DIM; i++) {
                save[i] = k->pos[i];
                want_h[i] = (i == K_UP) ? 0.0f : slice[i] - done[i];
                if (i != K_UP)
                    want2 += want_h[i] * want_h[i];
            }
            if (want2 > 1e-12f) {
                float up[AME_DIM] = {0};
                up[K_UP] = d->step_height;
                int shape;
                float n[AME_DIM], depth;
                float tu = k_sweep(d, k->pos, up, &shape, n, &depth);
                if (tu > 0.0f)
                    k_mad(k->pos, k->pos, up, tu);
                float th = k_sweep(d, k->pos, want_h, &shape, n, &depth);
                if (th > 0.0f) {
                    k_mad(k->pos, k->pos, want_h, th);
                    if (shape >= 0 && depth > 0.0f)
                        k_mad(k->pos, k->pos, n, depth);
                }
                /* the retry's OWN horizontal move: a contact here is a
                 * wall in THIS slice. (The up-sweep's contact is a ceiling
                 * and the down-sweep's is the floor - neither is a wall.) */
                if (shape >= 0 && th < 1.0f && fabsf(n[K_UP]) < 0.5f)
                    slice_wall = true;
                float down[AME_DIM] = {0};
                down[K_UP] = -(d->step_height * tu) - d->skin;
                float td = k_sweep(d, k->pos, down, &shape, n, &depth);
                if (td > 0.0f)
                    k_mad(k->pos, k->pos, down, td);
                float err2 = 0.0f;
                for (int i = 0; i < AME_DIM; i++) {
                    if (i == K_UP)
                        continue;
                    float e = k->pos[i] - (save[i] + want_h[i]);
                    err2 += e * e;
                }
                /* a STEP leaves the actor HIGHER: a retry that merely
                 * creeps forward and drops back to the same floor is the
                 * step-too-high overshoot, not a climb. */
                if (err2 < want2 * 0.999f
                    && k->pos[K_UP] >= save[K_UP] + 1e-3f) {
                    *flags |= AME_KIN_STEPPED;
                    /* the step consumed THIS slice's wall - but only this
                     * slice's: an earlier slice's wall is still a wall. */
                    slice_wall = false;
                } else {
                    for (int i = 0; i < AME_DIM; i++)
                        k->pos[i] = save[i];
                }
            }
        }
        /* the wall bit belongs to the slice that hit it */
        if (slice_wall)
            *flags |= AME_KIN_WALL;
    }
}

ame_error_code ame_kin_make(ame_kin *out, const ame_kin_desc *d,
                            const float pos[AME_DIM]) {
    if (!out || !d || !pos) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT, "ame_kin_make: null argument");
        return AME_ERR_INVALID_ARGUMENT;
    }
    if (!(d->radius > 0.0f)) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "ame_kin_make: radius must be > 0");
        return AME_ERR_INVALID_ARGUMENT;
    }
    if (!(d->height > 2.0f * d->radius)) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "ame_kin_make: height must exceed 2*radius");
        return AME_ERR_INVALID_ARGUMENT;
    }
    if (!(d->step_height >= 0.0f)) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "ame_kin_make: step_height must be >= 0");
        return AME_ERR_INVALID_ARGUMENT;
    }
    if (!(d->slope_deg > 0.0f) || !(d->slope_deg <= 90.0f)) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "ame_kin_make: slope_deg must be in (0, 90]");
        return AME_ERR_INVALID_ARGUMENT;
    }
    if (!(d->gravity >= 0.0f)) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "ame_kin_make: gravity must be >= 0");
        return AME_ERR_INVALID_ARGUMENT;
    }
    if (!(d->max_fall > 0.0f)) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "ame_kin_make: max_fall must be > 0");
        return AME_ERR_INVALID_ARGUMENT;
    }
    if (!(d->skin > 0.0f)) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "ame_kin_make: skin must be > 0");
        return AME_ERR_INVALID_ARGUMENT;
    }
    memset(out, 0, sizeof *out);
    for (int i = 0; i < AME_DIM; i++)
        out->pos[i] = pos[i];
    out->ground_n[K_UP] = 1.0f;
    return AME_ERR_OK;
}

unsigned ame_kin_step(ame_kin *k, const ame_kin_desc *d,
                      const float wish[AME_DIM], float jump_y, float dt) {
    if (!k || !d || !wish) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "ame_kin_step: null argument");
        return 0;
    }
    if (!(dt > 0.0f)) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "ame_kin_step: dt must be > 0 (fixed step, loop.txt)");
        return 0;
    }
    unsigned flags = 0;
    bool was_grounded = k->grounded;
    float slope_cos = cosf(d->slope_deg * 3.14159265358979f / 180.0f);

    /* --- 1. velocity --------------------------------------------------- */
    bool jumped = false;
    if (jump_y > 0.0f && k->grounded) {
        k->vel[K_UP] = jump_y;
        k->grounded = false;
        k->walkable = false;
        jumped = true;
    }
    if (k->grounded && k->walkable && !jumped) {
        /* wish conformed to the ground plane: slopes carry the actor */
        float wn = k_dot(wish, k->ground_n);
        for (int i = 0; i < AME_DIM; i++)
            k->vel[i] = wish[i] - k->ground_n[i] * wn;
    } else if (k->grounded && !k->walkable && !jumped) {
        /* unwalkable: no wish control at all - the actor slides along the
         * slope under the slope-parallel gravity already in vel */
        float gvec[AME_DIM] = {0};
        gvec[K_UP] = -d->gravity;
        float gn = k_dot(gvec, k->ground_n);
        for (int i = 0; i < AME_DIM; i++)
            k->vel[i] += (gvec[i] - k->ground_n[i] * gn) * dt;
        flags |= AME_KIN_SLID;
    } else {
        /* airborne (or just jumped): full horizontal steer, gravity below */
        for (int i = 0; i < AME_DIM; i++)
            if (i != K_UP)
                k->vel[i] = wish[i];
        k->vel[K_UP] -= d->gravity * dt;
        if (k->vel[K_UP] < -d->max_fall)
            k->vel[K_UP] = -d->max_fall;
    }

    /* --- 2. move ------------------------------------------------------- */
    float delta[AME_DIM];
    for (int i = 0; i < AME_DIM; i++)
        delta[i] = k->vel[i] * dt;
    k_move(k, d, delta, &flags);
    if (flags & AME_KIN_CEILING) /* a bump stops the rise */
        k->vel[K_UP] = 0.0f;

    /* --- 3. ground probe + snap ---------------------------------------- */
    float probe = d->skin * 2.0f;
    if (was_grounded && !jumped && k->vel[K_UP] <= 0.0f)
        probe = d->step_height + d->skin * 2.0f; /* glue stairs and slopes */
    float down[AME_DIM] = {0};
    down[K_UP] = -probe;
    int shape;
    float n[AME_DIM], depth;
    float t = k_sweep(d, k->pos, down, &shape, n, &depth);
    bool on_ground = false;
    if (shape >= 0) {
        if (t > 0.0f)
            k_mad(k->pos, k->pos, down, t);
        if (depth > 0.0f)
            k_mad(k->pos, k->pos, n, depth);
        on_ground = n[K_UP] > 0.0f;
    }
    if (on_ground) {
        for (int i = 0; i < AME_DIM; i++)
            k->ground_n[i] = n[i];
        k->walkable = n[K_UP] >= slope_cos;
    } else {
        for (int i = 0; i < AME_DIM; i++)
            k->ground_n[i] = 0.0f;
        k->ground_n[K_UP] = 1.0f;
        k->walkable = false;
    }
    k->grounded = on_ground;

    if (on_ground && !was_grounded)
        flags |= AME_KIN_LANDED;
    if (!on_ground && was_grounded)
        flags |= AME_KIN_LEFT;

    /* on walkable ground the contact owns the vertical velocity */
    if (on_ground && k->walkable && k->vel[K_UP] < 0.0f)
        k->vel[K_UP] = 0.0f;
    return flags;
}
