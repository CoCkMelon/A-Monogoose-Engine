/* tools/replay_state_dump.c — print a replay's METADATA and its STATE, separately.
 *
 * WHY (issue #6). "Replays are untouched [on the web]" is prose in src/app_web.c.
 * The instrument that would make it a fact is a comparison of the same replay
 * run on two targets — native and wasm32-wasi — and the first question that
 * instrument has to answer is *what exactly is being compared*. This program
 * answers it by printing two independent values:
 *
 *   replay meta:  seed, step count, turn count, pick count, dt bits, a hash of
 *                 the INPUT SEQUENCE, whether the game finished. Metadata says
 *                 what run this was.
 *   replay state: a hash of the SIMULATION STATE, serialized field by field.
 *                 State says where the run ended up.
 *
 * WHY TWO VALUES AND NOT ONE. A single hash covering both cannot tell "the sim
 * diverged" from "the runs were different runs": N vs N+1 would "differ" for a
 * trivial reason, and a different seed would be indistinguishable from a state
 * divergence. Two comparisons, two verdicts, and a red names which one moved.
 *
 * WHY FIELD-WISE AND NOT `memcmp` OF THE STRUCT. The two targets are ILP32 and
 * LP64: a `size_t` or a pointer added to `mem_game` later would make the same
 * logical state hash differently, and padding would make it hash
 * nondeterministically. Every field is written EXPLICITLY, in a declared order,
 * as little-endian bytes, and floats are hashed as their IEEE bit pattern
 * (memcpy to uint32_t) — never as values: -0.0f == 0.0f and two NaNs compare
 * !=, so a value-based hash is blind to states a replay test exists to catch.
 *
 * WHAT IT DOES NOT COVER. The field list below is hand-maintained; adding a
 * field to `mem_game` without adding it here narrows what "state" means and no
 * compiler will say so. Coverage is review-enforced, and the honest form of
 * that is this comment plus the schema note in tools/replay_parity_check.sh.
 *
 * THE REPLAY IS THE FIXTURE'S OWN: the scripted policy in
 * examples/memory_game/mem_policy.h, driven exactly as tests/test_mem_sim.c
 * drives it (a `turns` counter, not `g.turn` — passing `g.turn` makes the
 * policy periodic and the game never finishes; measured, not theorised).
 *
 * COMPILE-TIME VARIANT (the controls; no CLI arguments, because the wasm
 * harness runs the module with a fixed argv):
 *   -DREPLAY_SEED=1234        seed
 *   -DREPLAY_CAP=200000       hard step cap; a completed game ends earlier
 *   -DREPLAY_MUTATE_INPUT=1   change ONE pick to a different legal card: the
 *                             sensitivity control — state MUST change
 *   -DREPLAY_LABEL="plain"    the variant name printed in the meta line
 *
 * Exit code is 0 unless the sim refuses a legal pick; the checker does the
 * judging, so a failing comparison is never confused with a failing build.
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>

#include "mem_sim.h"
#include "mem_policy.h"

#ifndef REPLAY_SEED
#define REPLAY_SEED 1234u
#endif
#ifndef REPLAY_CAP
#define REPLAY_CAP 200000
#endif
#ifndef REPLAY_MUTATE_INPUT
#define REPLAY_MUTATE_INPUT 0
#endif
#ifndef REPLAY_LABEL
#define REPLAY_LABEL "plain"
#endif

/* The pick index the mutation control changes. Early, so the altered input is
 * consumed by the game rather than landing after it is over. */
#define REPLAY_MUTATE_AT 7

/* --- FNV-1a 32, fed byte by byte in a declared order ----------------------- */
typedef struct { uint32_t h; } hasher;
static void h_init(hasher *x) { x->h = 2166136261u; }
static void h_byte(hasher *x, uint8_t b) { x->h = (x->h ^ b) * 16777619u; }
static void h_u32(hasher *x, uint32_t v) {
    /* EXPLICIT little-endian: the byte order is part of the schema, not of the
     * target. wasm and x86-64 agree today; writing it down means a big-endian
     * port is a schema decision rather than a mystery mismatch. */
    h_byte(x, (uint8_t)(v & 0xffu));
    h_byte(x, (uint8_t)((v >> 8) & 0xffu));
    h_byte(x, (uint8_t)((v >> 16) & 0xffu));
    h_byte(x, (uint8_t)((v >> 24) & 0xffu));
}
static void h_int(hasher *x, int v) { h_u32(x, (uint32_t)v); }
static uint32_t bits_of_float(float f) {
    uint32_t u;
    memcpy(&u, &f, sizeof u);   /* the DECLARED float policy: bit identity */
    return u;
}
static void h_float(hasher *x, float f) { h_u32(x, bits_of_float(f)); }

/* --- the state schema ------------------------------------------------------
 * EVERY field of mem_game and mem_card, in a fixed order. See the header for
 * why this list is hand-maintained and what that costs. */
static void hash_state(hasher *x, const mem_game *g) {
    h_int(x, g->count);
    h_int(x, g->cols);
    h_int(x, g->rows);
    h_int(x, (int)g->phase);
    h_int(x, g->turn);
    h_int(x, g->score[0]);
    h_int(x, g->score[1]);
    h_int(x, g->first);
    h_int(x, g->second);
    h_float(x, g->phase_t);
    h_int(x, g->picks);
    h_byte(x, (uint8_t)(g->resolved ? 1 : 0));
    h_byte(x, (uint8_t)(g->was_match ? 1 : 0));
    h_byte(x, (uint8_t)(g->net_mirror ? 1 : 0));
    h_float(x, g->over_t);
    h_u32(x, g->rng);
    h_float(x, g->t);
    for (int i = 0; i < g->count; i++) {
        h_byte(x, g->card[i].pair);
        h_byte(x, g->card[i].state);
        h_byte(x, g->card[i].matched);
        h_float(x, g->card[i].angle);
        h_float(x, g->card[i].matched_at);
    }
}
static uint32_t state_of(const mem_game *g) {
    hasher x; h_init(&x); hash_state(&x, g); return x.h;
}

int main(void) {
    mem_game g;
    hasher inputs; h_init(&inputs);
    mem_reset(&g, 4, 4, REPLAY_SEED);
    const float dt = 0.001f;             /* the sim's step, fixed by the fixture */
    const int slot_dt_bits = (int)bits_of_float(dt);

    int steps = 0, turns = 0, picks_made = 0;

    printf("replay build: variant=%s mutate=%d seed=%u cap=%d dt_bits=0x%08x\n",
           REPLAY_LABEL, REPLAY_MUTATE_INPUT, (unsigned)REPLAY_SEED, REPLAY_CAP,
           bits_of_float(dt));

    while (!mem_over(&g) && steps < REPLAY_CAP) {
        if (g.phase == MEM_PHASE_PICK1 || g.phase == MEM_PHASE_PICK2) {
            int slot = (g.phase == MEM_PHASE_PICK1) ? 0 : 1;
            /* the `turns` counter, and NOT g.turn: see the header. */
            int i = mem_policy_pick(&g, turns, slot);
            if (REPLAY_MUTATE_INPUT && picks_made == REPLAY_MUTATE_AT) {
                /* the control: a DIFFERENT legal card. Still legal, so the sim
                 * cannot reject it — the state has to change because the game
                 * saw a different input, not because it refused one. */
                int next = mem_policy_pick(&g, turns + 1, slot);
                if (next >= 0 && next != i)
                    i = next;
            }
            if (i < 0)
                break;
            if (!mem_pick(&g, i)) {
                printf("replay: the sim rejected a legal pick at step %d\n", steps);
                return 1;
            }
            h_byte(&inputs, (uint8_t)i);
            picks_made++;
        }
        int before_turn = g.turn;
        mem_step(&g, dt);
        steps++;
        /* A checkpoint at every turn boundary: the game's own phase structure makes
         * this the natural interval, and the first differing checkpoint in a
         * red names the turn the two targets stopped agreeing. */
        if (g.phase == MEM_PHASE_PICK1 && before_turn != g.turn) {
            turns++;
            printf("replay checkpoint: steps=%d turn=%d state=0x%08x\n",
                   steps, turns, state_of(&g));
        }
    }

    printf("replay meta: seed=%u steps=%d turns=%d picks=%d dt_bits=0x%08x "
           "inputs=0x%08x over=%d variant=%s\n",
           (unsigned)REPLAY_SEED, steps, turns, picks_made, slot_dt_bits,
           inputs.h, mem_over(&g) ? 1 : 0, REPLAY_LABEL);
    printf("replay state: steps=%d cards=%d state=0x%08x\n",
           steps, g.count, state_of(&g));
    return 0;
}
