/* ame-next — kinematic character controller (physics.txt v0, S17 / WP5).
 *
 * A capsule ACTOR that moves itself: swept move-and-slide against the static
 * geometry world, ground probe, step-up, slope limit, gravity. No solver, no
 * bodies, no callbacks - pure assembly on the geometry queries (plan-3d-puzzle
 * decision 2: "assembly on top of it, not a new dependency and not a spec
 * change"). Driven from app_fixed with the step's exact dt.
 *
 * Dimension-safe like geometry: AME_DIM decides 2D (x,y) or 3D (x,y,z); UP is
 * always axis 1 (y). The actor's pos is its FEET - the base centre of the
 * capsule - so a marker position drops straight in. Pure C, no allocation,
 * deterministic: the same inputs give the same trajectory (test_kinematic).
 *
 * Solid statics thinner than radius/2 can be tunneled at high speed: motion
 * is swept in substeps of at most radius/2 per bisection. Greybox and baked
 * colliders are thick; a thin fence wants a thicker collision proxy.
 *
 * Only AME_GEO_FLAG_SOLID statics block the actor: triggers and hazards are
 * volumes the GAME tests and reacts to (physics.txt - no callbacks here).
 */
#ifndef AME_KINEMATIC_H
#define AME_KINEMATIC_H

#include <ame/ame.h>
#include <ame/geometry.h>

#ifdef __cplusplus
extern "C" {
#endif

/* SETUP (the two-layer rule): one struct literal, built once per actor
 * kind. Validated by ame_kin_make. */
typedef struct {
    float radius;      /* capsule radius (> 0) */
    float height;      /* total standing height, > 2*radius */
    float step_height; /* max climbable step, >= 0 */
    float slope_deg;   /* max walkable slope, degrees from horizontal (0, 90] */
    float gravity;     /* downward accel while airborne, >= 0 (0 = none) */
    float max_fall;    /* terminal fall speed clamp, > 0 */
    float skin;        /* contact skin width, > 0; a tiny default is legal */
} ame_kin_desc;

/* HOT: the actor's own state. Plain struct, app-owned (a field of a pooled
 * entity, or a plain global in a small app). */
typedef struct {
    float pos[AME_DIM]; /* FEET: base centre of the capsule */
    float vel[AME_DIM]; /* world velocity (m/s); vel[1] is vertical */
    bool  grounded;     /* a walkable-or-not contact under the actor */
    bool  walkable;     /* the ground contact is within the slope limit */
    float ground_n[AME_DIM]; /* unit contact normal of the ground */
} ame_kin;

/* what the last ame_kin_step did - for anim states and event wiring */
enum {
    AME_KIN_LANDED  = 1u << 0, /* touched down this step */
    AME_KIN_LEFT    = 1u << 1, /* left the ground this step */
    AME_KIN_WALL    = 1u << 2, /* a wall stopped horizontal motion */
    AME_KIN_STEPPED = 1u << 3, /* climbed a step */
    AME_KIN_CEILING = 1u << 4, /* hit a ceiling going up */
    AME_KIN_SLID    = 1u << 5, /* an unwalkable slope slid the actor */
};

/* constructor (the two-layer rule): validate the descriptor and place the
 * actor at pos (feet), at rest. AME_ERR_OK == 0; on error the out is left
 * untouched and the diagnostic names the offending field (#218 style). */
ame_error_code ame_kin_make(ame_kin *out, const ame_kin_desc *d,
                            const float pos[AME_DIM]);

/* ONE FIXED STEP (dt = exactly 1/hz, loop.txt STEP POLICY - never a render
 * frame's dt). wish = the desired HORIZONTAL velocity in m/s, computed by the
 * game from input (its vertical component is ignored); on the ground it is
 * conformed to the slope, in the air it steers the horizontal velocity.
 * jump_y = an upward speed to apply this step (<= 0 = none). Returns the
 * AME_KIN_* flags that fired this step. */
unsigned ame_kin_step(ame_kin *k, const ame_kin_desc *d,
                      const float wish[AME_DIM], float jump_y, float dt);

#ifdef __cplusplus
}
#endif

#endif /* AME_KINEMATIC_H */
