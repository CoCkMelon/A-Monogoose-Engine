#ifndef BF_SIM_H
#define BF_SIM_H

/* Shared Biscuit Fuel sim state. Jam modules (physics/entities/triggers)
 * talk through this — not the engine. */

#include "dialogue_manager.h"
#include "entities/car.h"
#include "entities/human.h"
#include "gameplay.h"
#include "physics.h"

#include "pools.h"

#include <ame/ame.h>
#include <ame/mesh.h>

/* A spinlock, not a pthread mutex and not an SDL one:
 *  - pthread_mutex_t does not exist on Windows (this broke the native Windows
 *    build of test_biscuit_sim);
 *  - SDL_CreateMutex would violate the project's own boundary rule - the
 *    "game-side SDL boundary gate" in ci.yml fails the build if ANY .c under
 *    examples/ mentions SDL_ at all, and game code must stay engine-shaped.
 * <stdatomic.h> is standard C23, needs no platform code and no extra link, and
 * matches the engine's existing locking precedent (src/error.c and src/text.c
 * both guard with atomic_flag). The critical sections here are a handful of
 * field writes with no calls into SDL, audio or GL inside them, so spinning is
 * appropriate - this is not a wait-on-IO lock. */
#include <stdatomic.h>
#include <stdint.h>

/* The whole sim locks through these two, so the platform move is one line at
 * each of the 30 call sites instead of a per-site #ifdef. Both take the flag by
 * pointer and tolerate NULL so a call before sim_ensure() stays a no-op rather
 * than a crash - the same behaviour the old `if (m)` guard gave. */
static inline void bf_lock(atomic_flag *f) {
    if (f)
        while (atomic_flag_test_and_set_explicit(f, memory_order_acquire))
            ; /* spin: critical sections are short field writes only */
}
static inline void bf_unlock(atomic_flag *f) {
    if (f)
        atomic_flag_clear_explicit(f, memory_order_release);
}

typedef struct BfSim {
    atomic_flag mu;
    int inited;
    int input_ok;
    int mode;
    CarBody car;
    CarWheel wheel[N_W];
    Player human;
    int accel, yaw, move, boost;
    int won;
    float cam_x, cam_y;
    float spawn_x, spawn_y;
    float spawn_pt_x[BF_MAX_SPAWN], spawn_pt_y[BF_MAX_SPAWN];
    char spawn_id[BF_MAX_SPAWN][AME_MESH_NAME_MAX];
    int n_spawn, spawn_i;
    PhysWorld world;
    bf_fuel_slots fuel_pool; /* trunk pool template slots (pools.h) */
    bf_mine_slots mine_pool;
    ame_handle fuel_h[BF_MAX_FUEL], mine_h[BF_MAX_MINE];
    float fuel_x[BF_MAX_FUEL], fuel_y[BF_MAX_FUEL], fuel_amt[BF_MAX_FUEL];
    char fuel_id[BF_MAX_FUEL][AME_MESH_NAME_MAX];
    uint8_t fuel_present[BF_MAX_FUEL]; /* marker existed even after pickup */
    uint8_t fuel_kind[BF_MAX_FUEL]; /* 0 biscuit, 1 jump cookie */
    float mine_x[BF_MAX_MINE], mine_y[BF_MAX_MINE];
    float saw_x[BF_MAX_SAW], saw_y[BF_MAX_SAW], saw_r[BF_MAX_SAW], saw_a[BF_MAX_SAW];
    int n_saw;
    float goal_x, goal_y, goal_w, goal_h;
} BfSim;

extern BfSim G;

void sim_ensure(void);
void sim_push_ev(uint16_t kind, float x, float y);
void sim_teleport_unlocked(float x, float y);

#endif
