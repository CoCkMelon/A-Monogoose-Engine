/* memory_game — the scripted "forgetful human" policy, in ONE place.
 *
 * Two callers must agree about what a replay of this game IS: the unit test
 * (tests/test_mem_sim.c) and the replay-parity dumper (tools/replay_state_dump.c,
 * which the native-vs-wasm state diff runs). It lived in the test first; a copy
 * in the dumper would be a second description of the same fixture, and the two
 * could drift while both looked green.
 *
 * The policy is deliberately dumb and deterministic: it walks the closed set by
 * a function of (turn, slot), so every pair is eventually found and there is no
 * RNG on the input side - the only randomness in a replay is the seeded shuffle.
 */
#ifndef MEM_POLICY_H
#define MEM_POLICY_H

#include "mem_sim.h"

static int mem_policy_pick(mem_game *g, int turn, int slot) {
    int idx[MEM_MAX_CARDS], n = 0;
    for (int i = 0; i < g->count; i++)
        if (!g->card[i].matched && g->card[i].state == MEM_CARD_DOWN)
            idx[n++] = i;
    if (n == 0)
        return -1;
    return idx[(turn * 5 + slot * 3) % n];
}

#endif
