/* test_prefab_ship — the SHIP configuration of the prefab surface (#219).
 *
 * Built with AME_PREFAB_DEBUG=0 (and linking src/prefab.c compiled the
 * same way). What this pins:
 *
 *   1. The flag really arrives stripped: the name-registry surface is
 *      GONE from the header - a reference to ame_prefab_spawn() or any
 *      other name-taking entry point would not compile here. This file
 *      compiles, and it makes no such reference: ship gameplay is the
 *      cook-path pattern of examples/biscuit - integer kinds from a
 *      baked table into the game's own pools, no strings consulted for
 *      resolution.
 *   2. src/prefab.c compiles as an empty TU under the strip (it is
 *      listed in this target's sources; an empty translation unit is
 *      ISO-legal here because the TU keeps an anchor).
 *
 * The complementary NEGATIVE proof - that using the name API with the
 * flag off really is a compile error - is asserted at CONFIGURE time in
 * tests/CMakeLists.txt (a try_compile probe that must fail). Together
 * they make "resolution happens ONCE at load time" a build property,
 * not a convention.
 */
#include <ame/prefab.h>

#if AME_PREFAB_DEBUG
#error "test_prefab_ship must build with AME_PREFAB_DEBUG=0"
#endif

#include <stdio.h>

#include "utest.h"

/* the cook path (examples/biscuit build_course): markers are integer
 * kinds in a baked table, spawned straight into game pools */
enum { LEVEL_MK_FUEL = 1, LEVEL_MK_MINE = 2 };

typedef struct {
    int kind;
    float x, y, a;
} LevelMarker;

static int g_fuel, g_mine;

static void cook_spawn(const LevelMarker *m)
{
    switch (m->kind) {
    case LEVEL_MK_FUEL: g_fuel++; break;
    case LEVEL_MK_MINE: g_mine++; break;
    default: break;
    }
}

int main(void)
{
    printf("=== test_prefab_ship (AME_PREFAB_DEBUG=0: names compiled out) ===\n");

    UT_CASE("ship gameplay is integer kinds into game pools (#219)");
    {
        const LevelMarker tier[] = {
            { LEVEL_MK_FUEL, 1.0f, 0.0f, 0.0f },
            { LEVEL_MK_MINE, 2.0f, 0.0f, 0.0f },
            { LEVEL_MK_FUEL, 3.0f, 0.0f, 0.0f },
        };
        for (int i = 0; i < 3; i++)
            cook_spawn(&tier[i]);
        UT_ASSERT(g_fuel == 2 && g_mine == 1);
        UT_OK();
    }

    return ut_done("test_prefab_ship");
}
