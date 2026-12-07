#ifndef BF_PHYSICS_H
#define BF_PHYSICS_H

/*
 * World collision + strut constraints. No Box2D, no 1000 Hz thread.
 * CarBody AABB resolves walls/ceiling only (floors=0); wheels are circles
 * vs AABB boxes and vs one-sided track segments (bezier level).
 *
 * Segments are sorted by min-x once after the level loads. Circle queries
 * binary-search the first candidate and walk while seg.minx <= cx+r
 * (and skip when seg.maxx < cx-r). O(log N + K) instead of O(N) per wheel.
 */

#include "entities/car.h"

enum { PHYS_MAX_PLAT = 48, PHYS_MAX_SEG = 512 };

typedef struct PhysPlat {
    float cx, cy, hw, hh;
} PhysPlat;

typedef struct PhysSeg {
    float x0, y0, x1, y1;
    float nx, ny; /* driveable-side unit normal */
    float minx, maxx; /* precomputed bounds for broadphase */
} PhysSeg;

typedef struct PhysWorld {
    PhysPlat plat[PHYS_MAX_PLAT];
    int n;
    PhysSeg seg[PHYS_MAX_SEG];
    float max_maxx[PHYS_MAX_SEG]; /* prefix max of seg[0..i].maxx */
    int n_seg;
    int segs_sorted;
} PhysWorld;

void phys_world_clear(PhysWorld *w);
void phys_add_plat(PhysWorld *w, float cx, float cy, float width, float height);
void phys_add_seg(PhysWorld *w, float x0, float y0, float x1, float y1,
                  float nx, float ny);
/* Call once after the level's segments are loaded. */
void phys_world_prepare(PhysWorld *w);

void phys_body_axes(const CarBody *c, float *fx, float *fy, float *ux, float *uy);
void phys_attach_of(const CarBody *c, const CarWheel *w,
                    float *ax, float *ay, float *avx, float *avy);
void phys_apply_force_at(CarBody *c, float px, float py, float fx, float fy, float dt);

int phys_circle_world(PhysWorld *w, float *x, float *y, float *vx, float *vy, float r,
                      int *grounded, float *nx, float *ny);
int phys_circle_segs(PhysWorld *w, float *x, float *y, float *vx, float *vy, float r,
                     int *grounded, float *nx, float *ny);
int phys_aabb_world(PhysWorld *w, float *x, float *y, float *vx, float *vy,
                    float hw, float hh, int *grounded, int *wall, int floors);

void phys_strut_forces(CarBody *car, CarWheel *wheels, int n, float dt);
void phys_strut_lateral(CarBody *car, CarWheel *wheels, int n);
void phys_strut_limits(CarBody *car, CarWheel *wheels, int n);

#endif
