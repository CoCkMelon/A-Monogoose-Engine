/* ame-next — geometry / collision-query module (physics.txt).
 *
 * v0 has NO rigid-body physics: this module is pure geometry —
 * intersections, raycasts, overlap/containment, static-world queries with a
 * uniform-grid broadphase. Actors move themselves; games test shapes and
 * react in their own code. No solver, no bodies, no callbacks.
 *
 * Dimension-safe: AME_DIM decides 2D (x,y) or 3D (x,y,z); the SAME functions
 * exist in both builds. Pure C, no allocation, deterministic ordering.
 *
 * Static world: built once at level load (geo_add_static_*), then
 * geo_rebuild_broadphase(); never mutated during play. Dynamic shapes are
 * passed by value to the query functions.
 */
#ifndef AME_GEOMETRY_H
#define AME_GEOMETRY_H

#include <ame/ame.h>

#ifdef __cplusplus
extern "C" {
#endif

/* THE STATIC WORLD SIZE IS THE APP'S (caps ruling).
 *
 * AME_GEO_MAX_STATIC is the DEFAULT. The world costs 40 KB per 1024 shapes and
 * is written ONCE, at level load (setup data), so unlike the text/particle
 * pools the cost is not per frame - but the grid that indexes it is
 * AME_GEO_GRID_CELLS^DIM cells x (shapes/64) bitsets, and at the default that
 * is 4096 x 16 x 8 = 512 KB in 2D. A level that wants 8000 colliders cannot
 * have them, and the old answer was "recompile the engine".
 *
 *   ame_geo_init(n)   size the world for n static shapes; 0 = the default 1024
 *
 * The CELL COUNT IS FIXED at AME_GEO_GRID_CELLS per axis whatever n is. That is
 * deliberate: the grid only picks a cell from the extent, so a fixed cell count
 * prunes the same way at any n - more shapes means more per cell, not a finer
 * grid. Keeping it fixed is also what makes the bitset width the only thing
 * that follows n, which keeps the rebuild simple and the pruning identical.
 *
 * EVERYTHING IS ALLOCATED AT INIT, because a static world is level data:
 * ame_geo_add_*() returns -1 when full (visible, never a silent drop) and
 * ame_geo_overlap_world() takes the size of YOUR buffer and reports the total
 * it found, so an app can size its own output and never needs
 * AME_GEO_MAX_HITS as a compile-time fact. */
#define AME_GEO_MAX_STATIC 1024   /* the DEFAULT world size */

/* the hard ceiling: 1M shapes is 40 MB of shape data plus 512 MB of cells -
 * refused rather than attempted */
#define AME_GEO_MAX_STATIC_CAP 1048576

/* size the static world (0 = the default). Clears it. False on failure, with
 * the previous world EXACTLY as it was. */
bool ame_geo_init(int max_static);
/* the world size in force */
int ame_geo_capacity(void);
/* release any heap the world holds (the world is engine state, not yours) */
void ame_geo_shutdown(void);

/* the DEFAULT hit buffer size, used for the inline buffers below and by the
 * engine's own callers (audio occlusion). Not a limit on anything: the
 * functions take the buffer size, so an app with a larger buffer gets more. */
#define AME_GEO_MAX_HITS    64

/* user flags per static shape (events.txt composes EV_HAZARD from these) */
enum {
    AME_GEO_FLAG_SOLID   = 1u << 0,
    AME_GEO_FLAG_HAZARD  = 1u << 1,
    AME_GEO_FLAG_TRIGGER = 1u << 2,
};

typedef struct { float c[AME_DIM]; float h[AME_DIM]; } ame_aabb; /* center+half */
typedef struct { float c[AME_DIM]; float r; }          ame_sphere; /* circle in 2D */
typedef struct { float a[AME_DIM]; float b[AME_DIM]; } ame_seg;

typedef struct {
    float o[AME_DIM]; /* origin */
    float d[AME_DIM]; /* direction: any length - t is measured in |d|
                       * units for BOTH primitives (tmax scales too) */
    float tmax;       /* max distance along d (in units of |d|) */
} ame_ray;

/* capsule = segment + radius (2D: stadium). Spec physics.txt shape set. */
typedef struct {
    ame_seg seg;
    float   r;
} ame_capsule;

/* oriented box: u[i] is the i-th LOCAL AXIS as a world vector
 * (u[i][j] = component j); h = half extents along the local axes. */
typedef struct {
    float c[AME_DIM];
    float h[AME_DIM];
    float u[AME_DIM][AME_DIM];
} ame_obb;

typedef struct {
    float t;              /* hit distance along d (FLT_MAX = none) */
    float p[AME_DIM];     /* hit point */
    float n[AME_DIM];     /* hit normal */
    int   shape;          /* index into static world, -1 = none */
    uint32_t flags;       /* static shape flags */
} ame_hit;

/* --- primitive-vs-primitive (pure, no world state) ------------------------ */

bool ame_geo_aabb_overlap(ame_aabb a, ame_aabb b);
bool ame_geo_sphere_overlap(ame_sphere a, ame_sphere b);
bool ame_geo_aabb_sphere_overlap(ame_aabb b, ame_sphere s);
bool ame_geo_point_in_aabb(const float p[AME_DIM], ame_aabb b);
bool ame_geo_point_in_sphere(const float p[AME_DIM], ame_sphere s);
float ame_geo_dist(const float a[AME_DIM], const float b[AME_DIM]);
/* closest point on segment a to point p; out set, returns sq distance */
float ame_geo_seg_closest_pt(ame_seg s, const float p[AME_DIM], float out[AME_DIM]);

/* --- distance queries (spec: "overlap, distance, containment") ------------ */
/* squared point-AABB distance (0 when inside) */
float ame_geo_point_aabb_dist2(const float p[AME_DIM], ame_aabb b);
/* signed point-sphere distance: negative inside, |d| = surface dist */
float ame_geo_point_sphere_dist(const float p[AME_DIM], ame_sphere s);

/* --- capsule (spec shape) -------------------------------------------------- */
bool  ame_geo_capsule_overlap_sphere(ame_capsule c, ame_sphere s);
bool  ame_geo_capsule_overlap_aabb(ame_capsule c, ame_aabb b);
/* squared point-capsule surface distance */
float ame_geo_capsule_point_dist2(ame_capsule c, const float p[AME_DIM]);

/* --- oriented box (spec shape) ---------------------------------------------- */
/* identity-axis helper so an AABB can join OBB tests */
ame_obb ame_geo_obb_from_aabb(ame_aabb b);
bool    ame_geo_point_in_obb(const float p[AME_DIM], ame_obb o);
/* separating-axis test (2D: 4 axes; 3D: 15 axes incl. cross products) */
bool    ame_geo_obb_overlap(ame_obb a, ame_obb b);

/* segment-segment intersection (2D): true if they cross, out = point */
#if AME_DIM == 2
bool ame_geo_seg_intersect(ame_seg a, ame_seg b, float out[2]);
#endif

/* ray vs primitives: fills hit (t=FLT_MAX when missed); returns true on
 * hit. t is in |d| units for BOTH (any direction length). A ray that
 * STARTS INSIDE reports t=0; the normal then opposes the dominant
 * travel axis (embedded normal - documented, deterministic). */
bool ame_geo_ray_aabb(ame_ray r, ame_aabb b, ame_hit *out);
bool ame_geo_ray_sphere(ame_ray r, ame_sphere s, ame_hit *out);

/* --- static world (built once per level, queried every step) -------------- */

void  ame_geo_reset(void);
/* add a static shape; returns its index (>= 0) or -1 when the table is full */
int   ame_geo_add_aabb(ame_aabb box, uint32_t flags);
int   ame_geo_add_sphere(ame_sphere s, uint32_t flags);
/* compute bounds over everything added and build the uniform grid */
void  ame_geo_rebuild_broadphase(void);

ame_aabb ame_geo_static_aabb(int i); /* bounds of static shape i */

/* nearest raycast against the static world (broadphase + exact tests) */
bool ame_geo_raycast(ame_ray r, ame_hit *out);

/* exact ray test against ONE static shape (dispatches sphere/aabb) -
 * segment walks (audio occlusion & friends) use this so spheres are
 * NEVER tested as their bounding box */
bool  ame_geo_ray_shape(int shape, ame_ray r, ame_hit *out);

/* exact capsule test against ONE static shape (the capsule half of the
 * per-shape dispatch ame_geo_ray_shape does for rays - the S17 kinematic
 * controller sweeps with it, so spheres are NEVER tested as their bounding
 * box). False for an out-of-range shape. */
bool  ame_geo_shape_capsule(int shape, ame_capsule c);

/* the static shape's user flags (AME_GEO_FLAG_*, 0 for out of range) - the
 * per-shape accessor the S17 controller filters SOLID blockers with */
uint32_t ame_geo_shape_flags(int shape);

/* closest contact between the capsule and ONE static shape. True while the
 * shapes touch or penetrate (depth >= 0); n is the unit direction that
 * PUSHES THE CAPSULE OUT of the shape, depth the overlap along n (0 = exact
 * touch). Well-defined from inside a box too (least-penetration axis) - a
 * recovery path for a bad spawn, not a normal resting state. False when they
 * are separated (depth would be negative). S17 slides and de-penetrates from
 * this. */
bool  ame_geo_shape_capsule_contact(int shape, ame_capsule c,
                                    float n[AME_DIM], float *depth);

/* collect the static shapes overlapping `box` into YOUR buffer
 * (ascending index order — deterministic). `max` is how many entries
 * out_indices can hold; max <= 0 with a buffer returns 0.
 *
 * RETURNS THE TOTAL NUMBER FOUND, which is the contract that makes this
 * sizeable from the caller side: if the return EXCEEDS `max`, the query
 * overflowed your buffer and the first `max` entries were kept. Silently
 * dropping the rest would be the old AME_GEO_MAX_HITS behaviour, and an
 * occlusion or hazard pass that quietly sees 64 of 200 overlapping shapes
 * is wrong in a way nothing reports - so check the return.
 *
 * The engine asks for a single count. When it does not fit in the inline
 * buffer the query RESTARTS with an exact heap buffer sized from that count
 * (bounded by the world size), so the count it acts on is always complete. */
int   ame_geo_overlap_world(ame_aabb box, int *out_indices, int max);

/* mesh -> primitive proxies (spec: "approximation of an arbitrary mesh
 * by PRIMITIVES"): bounds the point cloud, splits it into a
 * cells-per-axis grid and adds ONE static AABB per occupied cell
 * (shrunk to that cell's contents). Returns proxies added, 0 on bad
 * args. Baked-model collision proxies + the future RT broad-phase both
 * feed from this. */
int   ame_geo_add_mesh_proxies(const float *verts, int vert_count,
                               int vstride_bytes, int cells_per_axis);

/* how many static shapes are in the world */
int   ame_geo_static_count(void);

#ifdef __cplusplus
}
#endif

#endif /* AME_GEOMETRY_H */
