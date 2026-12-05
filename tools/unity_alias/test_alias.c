/* Proves the alias header is a pure rename, not a wrapper.
 *
 * Three properties, each of which would break if the aliases were functions:
 *   1. both spellings of a lifecycle hook resolve to the SAME symbol
 *   2. the Unity names disappear at preprocessing (no extra symbols, no ABI)
 *   3. aliased types are the engine's own types, not convertible lookalikes
 */
#include <ame/ame_all.h>
#include <ame/prefab.h>   /* not in ame_all: prefabs are opt-in */
#include <ame/unity.h>
#include <stddef.h>

/* The check links WITHOUT the engine library, so supply the one symbol Setup()
 * calls. This does not weaken the test: the properties under test are the
 * preprocessor rename and the pointer identity, neither of which involves the
 * engine's implementation. */
ame_loop_desc ame_loop_defaults(void)
{
    return (ame_loop_desc){ .mode = AME_LOOP_VARIABLE };
}

int Awake(void)                { return 0; }               /* == app_init   */
ame_loop_desc Setup(void)      { return ame_loop_defaults(); } /* == app_loop */
int FixedUpdate(float dt)      { (void)dt; return 0; }     /* == app_fixed  */
int OnRender(void)             { return 0; }               /* == app_render */

/* property 1: the address under both spellings must be the same pointer */
static int (*const p_engine)(void) = app_init;
static int (*const p_unity)(void)  = Awake;

/* property 3: aliased types are the engine's types */
static ame_prefab_fn builder = NULL;
static Vector3 probe(void) { return MakeVector3(1.0f, 2.0f, 3.0f); }

int main(void)
{
    ame_v3 v = probe();
    if (p_engine != p_unity) return 1;
    if (v.x != 1.0f || v.y != 2.0f || v.z != 3.0f) return 2;
    if (builder != NULL) return 3;
    (void)RegisterPrefabPrefix;   /* resolvable */
    (void)SpawnPrefab;
    (void)Held;
    return 0;
}
