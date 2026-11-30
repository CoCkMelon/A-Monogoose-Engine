/* ame-next — particles: batched camera-facing quads, ONE single pass.
 *
 * Stage 2 capability that deliberately needs NO multipass: every
 * particle is one unlit textured quad pushed through the ordinary
 * rp batch (spec render.txt rule 5 - one clear + one batch + present).
 *
 * HOT state (spec principles): a fixed SoA pool owned by the caller,
 * plain functions, no builders, no allocation. The module contains NO
 * randomness: spawn parameters come from the caller (games derive
 * them deterministically, e.g. from sim events), so given identical
 * spawns + dt sequence the particle state is REPRODUCIBLE bit-for-
 * bit - screenshots and replays stay deterministic.
 */
#ifndef AME_PARTICLES_H
#define AME_PARTICLES_H

#include <stdbool.h>
#include <stdint.h>
#include "ame/camera.h"

#ifdef __cplusplus
extern "C" {
#endif

/* THE POOL SIZE IS THE APP'S (caps ruling).
 *
 * AME_PT_MAX is the DEFAULT and nothing else. The pool is SoA with every array
 * INLINE in this struct, so the default costs 98 KB per ame_particles
 * (2048 x 48 B, measured) - fine as a `static` at file scope, a stack-killer
 * the moment anyone writes `ame_particles p;` inside a function, and
 * immovable for an app that wants 20k sparks.
 *
 * Same shape as the text cap (#48), because the storage is the caller's:
 *
 *   p->px[] etc.          the inline 2048. Every existing app works unchanged
 *                         and pays one branch.
 *   pt_reserve(&p, n)     attach room for n particles (heap). 0 detaches.
 *   pt_free(&p)           release the heap (the struct itself is yours).
 *   PT_EL(t, p, arr, i)   READ a field through this when you reserve.
 *
 * PT_EL is a two-operand ternary, so it costs nothing on the default path
 * (p->heap is NULL) - and, like text_el(), it is NOT an lvalue: `PT_EL(...) = x`
 * does not compile. That is fine for readers (an app inspecting or drawing a
 * pool); the engine's own writers go through an internal packed view. If you
 * need to write to a reserved pool, use pt_spawn/pt_step, or attach storage
 * with pt_reserve and keep your own arrays.
 *
 * COPYING IS THE TRAP. `ame_particles q = p;` was a safe value copy before
 * this and still is for every app that does not reserve. Once p owns a heap,
 * a plain struct copy gives two structs pointing at ONE buffer: write through
 * either and both change, and freeing both is a double free. Use pt_copy(&dst,
 * &src) whenever the source may have reserved; it allocates for dst and
 * deep-copies the live range. Plain copies stay correct (and allocation-free)
 * for the inline case, which is why the struct copy in test_particles still
 * means what it says.
 *
 * pt_spawn returns FALSE at the cap - visible, never a silent overflow - and
 * that is unchanged at every size. For 50-100k particles (fireworks, embers)
 * stop duplicating fields here and take a stride-32 "particle lane" SIMD path
 * later; a bigger scalar array is the right answer north of 20k, not 1M. */
#define AME_PT_MAX 2048

typedef struct {
    /* SoA hot state (spec data.txt: fixed pools, SoA preferred).
     * These are the INLINE default; when .heap is live the arrays above are
     * unused and every access must go through PT_EL. */
    float px[AME_PT_MAX], py[AME_PT_MAX], pz[AME_PT_MAX];
    float vx[AME_PT_MAX], vy[AME_PT_MAX], vz[AME_PT_MAX];
    float life[AME_PT_MAX];  /* seconds remaining               */
    float ttl[AME_PT_MAX];   /* total lifetime (fade denominator) */
    float size0[AME_PT_MAX]; /* size at spawn                    */
    float size1[AME_PT_MAX]; /* size at death                    */
    uint8_t c0[AME_PT_MAX][4]; /* rgba at spawn                 */
    uint8_t c1[AME_PT_MAX][4]; /* rgba at death                 */
    int count;               /* alive particles (dense front)    */
    /* App-owned storage attached by pt_reserve(). Tag-gated like the text
     * layout (#48): callers declare these structs uninitialised, so a bare
     * pointer would be garbage on entry. */
    void *heap;
    int   cap;               /* capacity in force; 0 == the inline 2048 */
    uint32_t tag;            /* PT_TAG when .heap is live */
} ame_particles;

#define PT_TAG 0x50545251u   /* "PTRQ" */

/* READING A RESERVED POOL.
 *
 * There is deliberately no PT_EL(t, p, arr, i) macro. The obvious version -
 * `p->heap ? ((t*)p->heap)[i] : p->arr[i]` - compiles, runs, and reads heap[0]
 * for EVERY field, because the heap branch has no way to know which field's
 * offset `arr` means. It was written, it passed review, and it returned the
 * same value for px, py and pz until a test compared them.
 *
 * So the heap is addressed by NAME through an accessor instead: pick the
 * field, get a pointer to its array, index it. Works identically for the
 * inline and reserved layouts, and the compiler checks the field name.
 *
 *   pt_field_ptr(&p, PT_F_PY)[i]      a float field
 *   pt_colors(&p, 0)[i][k]            c0 (0) or c1 (1), rgba
 */
typedef enum {
    PT_F_PX = 0, PT_F_PY, PT_F_PZ,
    PT_F_VX, PT_F_VY, PT_F_VZ,
    PT_F_LIFE, PT_F_TTL, PT_F_SIZE0, PT_F_SIZE1
} pt_field;

const float *pt_field_ptr(const ame_particles *p, pt_field f);
const uint8_t (*pt_colors(const ame_particles *p, int which))[4];

/* attach room for n particles (heap), or detach with 0. False on allocation
 * failure, with the pool EXACTLY as it was. Contents are not preserved: the
 * live range is not copied, so call this between waves, not mid-step. */
bool pt_reserve(ame_particles *p, int n);
void pt_free(ame_particles *p);
/* deep copy: dst gets its own storage when src owns a heap.
 * False (pool untouched, including its capacity) if either is NULL or if
 * src->count is outside 0..pt_capacity(src) - a count that did not come from
 * pt_spawn/pt_step would otherwise size twelve memcpys by itself. Copying a
 * pool onto itself is a no-op that returns true. */
bool pt_copy(ame_particles *dst, const ame_particles *src);

/* INITIALISE a pool. Reads nothing, so it is defined behaviour on any memory,
 * including a stack slot a previous pool left PT_TAG in. `ame_particles p = {0};`
 * is equivalent. Does not free a heap the pool already owns - see pt_free. */
void pt_init(ame_particles *p);
/* reset to empty (does not zero the arrays - count is the truth).
 *
 * NOT an initialiser: it reads p->tag to tell a pool that owns a heap from one
 * that does not, so the pool must already be defined - pt_init()'d,
 * zero-initialised, or previously reset/freed. Calling it on an uninitialised
 * `ame_particles p;` is undefined behaviour, and not merely theoretical: the
 * struct is 98 KB with tag/heap/cap in its tail, so two pools at the same frame
 * depth share a tag slot, and a prior pool that was reserved and not freed makes
 * pt_reset keep that heap. Measured: the second pool then accepts 8 of 2048
 * spawns and writes them through the inherited pointer. */
void pt_reset(ame_particles *p);
/* capacity in force: the reserved size, or AME_PT_MAX for the inline default */
int pt_capacity(const ame_particles *p);

/* append one particle; false (dropped, never silent overflow) if the
 * pool is full or ttl <= 0 */
bool pt_spawn(ame_particles *p, float x, float y, float z,
              float vx, float vy, float vz, float ttl,
              float size0, float size1,
              const uint8_t col0[4], const uint8_t col1[4]);

/* integrate: v += g*dt; v *= max(0, 1 - drag*dt); pos += v*dt;
 * life -= dt; expired particles are removed (swap-with-last, so the
 * alive set stays dense). Pure arithmetic - deterministic. */
void pt_step(ame_particles *p, float dt,
             float gx, float gy, float gz, float drag);

/* draw every alive particle as a camera-facing quad into the rp batch
 * (unlit; fades size0->size1 and col0->col1 across the lifetime).
 * Returns the number of quads pushed. */
int pt_draw(const ame_particles *p, const ame_camera *cam,
            int tex, float layer);

#ifdef __cplusplus
}
#endif
#endif /* AME_PARTICLES_H */
