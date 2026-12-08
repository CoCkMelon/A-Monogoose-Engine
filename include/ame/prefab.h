/* ame-next — prefab registry: object name -> spawn callback (levels.txt).
 *
 * Unity's Instantiate without an ECS: a name (or a name PREFIX) maps to a
 * builder that returns a handle into a pool THE GAME owns. The registry
 * holds no entities, no components, no state beyond the table.
 *
 * Marker authoring (levels.txt MARKERS) puts a kind prefix plus a stable
 * id in the DCC object name - "E_slime_01", "C_cookie_03", "K_col_wall".
 * ame_prefab_register_prefix() binds a kind ("E_", "C_", "K_col_") to one
 * builder; ame_prefab_spawn() then resolves a loaded object name to it.
 * An exact registration always beats a prefix, and the LONGEST matching
 * prefix wins ("K_col_" over "K_"), so kinds can nest.
 *
 * Resolution happens ONCE at load time; games keep the returned handles
 * and never look names up per frame. That guarantee is now ENFORCED, not
 * merely documented (issue #219): see AME_PREFAB_DEBUG below.
 *
 * MARKER TRANSFORMS CARRY POSITION + YAW AND NOTHING ELSE (#219
 * corollary). The builder signature is the contract: pos is the object
 * origin in world units (may be NULL for name-only spawns), angle is the
 * authored yaw in radians. No scale, no roll, no pitch, no matrix. An
 * authoring path that needs more bakes it into the kind (a "big" prefix)
 * or into the generated tunables twin - it does not grow this signature
 * silently, and a game hand-rolling a richer spawn to avoid saying so is
 * exactly the string-at-runtime drift the registry exists to prevent.
 */
#ifndef AME_PREFAB_H
#define AME_PREFAB_H

#include <ame/ame.h>

#ifdef __cplusplus
extern "C" {
#endif

/* BUILD SPLIT (#219). AME_PREFAB_DEBUG = 1 (the default) is the dev/
 * authoring configuration: the name table, the name-resolving spawn (the
 * "verbose" path - it resolves strings and every refusal names one) and
 * the match query all exist. Define AME_PREFAB_DEBUG=0 for a SHIP
 * configuration: the string table and every name-taking entry point
 * compile out ENTIRELY - calling them is a compile error, which is the
 * point. The "resolution happens ONCE at load time" rule stops being a
 * convention a code review has to notice and becomes a property of the
 * build. Ship gameplay refers to markers by integer kind id through
 * baked tables and its own pools (examples/biscuit's cook path is the
 * reference: a switch on LevelMarker.kind, no strings consulted for
 * resolution). The baked marker-id strings that survive into ship are
 * IDENTITY for saves and diagnostics, never lookup keys.
 *
 * This flag guards the API surface only. It has no opinion about phases
 * or loops: prefab.c stays free of app/SDL state (test_prefab links it
 * standalone), so "load time" remains a documented calling window, not a
 * runtime check. */
#ifndef AME_PREFAB_DEBUG
#define AME_PREFAB_DEBUG 1
#endif

#if AME_PREFAB_DEBUG

/* Returns a handle into the game's own pool; AME_HANDLE_INVALID to
 * reject the instance (unknown kind, pool full, ...).
 * pos/angle carry the marker transform (Unity's Instantiate takes one):
 * pos is the object origin in world units, angle the authored yaw in
 * radians; pos may be NULL for name-only spawns. THE TRANSFORM STOPS
 * THERE - position + yaw, nothing else (see the header top). */
typedef ame_handle (*ame_prefab_fn)(void *user, const char *instance_name,
                                    const float pos[3], float angle);

/* Pre-flight predicate (#219): "would this builder accept this
 * instance?" WITHOUT touching anything. 0 = accept, nonzero = refuse.
 * It receives exactly what the builder would, so a capacity check that
 * knows the game's pools (via user) can make a mid-load reject
 * predictable BEFORE any of them have been mutated. NULL on a
 * registration means "no pre-check" and always accepts. */
typedef int (*ame_prefab_validate_fn)(void *user, const char *instance_name,
                                      const float pos[3], float angle);

/* Drops every registered key. Safe at any time by design: the registry holds
 * borrowed (non-owned) keys, so resetting between levels is the CONTRACT, not
 * a phase violation - a loader that owns its strings must keep them alive
 * until the next ame_prefab_reset(). Listed in state-audit.txt #5 and left
 * unenforced because there is no phase to violate: only staleness, which the
 * docs cover. */
void ame_prefab_reset(void);

/* 0 on success, -1 on bad args / duplicate key / full registry.
 * Keys are BORROWED (string literals in practice): they must outlive
 * the registry, i.e. until the next ame_prefab_reset().
 * validate may be NULL (see ame_prefab_validate_fn above). */
int ame_prefab_register(const char *name, ame_prefab_fn fn,
                        ame_prefab_validate_fn validate, void *user);
int ame_prefab_register_prefix(const char *prefix, ame_prefab_fn fn,
                               ame_prefab_validate_fn validate, void *user);

/* The registry key that would match this object name (exact first, then
 * longest prefix); NULL when nothing matches.
 *
 * LOAD-TIME ONLY (#219). This query exists so a loader can tell "marker
 * tier member" from "plain geometry group" before it starts spawning.
 * Per-frame use is the banned pattern of levels.txt BANNED: a runtime
 * that needs a kind out of a name at frame N has lost the handle it was
 * supposed to keep. It is compiled out of ship builds with the rest of
 * the name surface (AME_PREFAB_DEBUG=0), and a game that needs kind
 * information at runtime keeps the integer id, not the string. */
const char *ame_prefab_match(const char *object_name);

/* Resolves object_name and calls the builder with instance_name (the
 * full object name, so the game can keep stable ids). AME_HANDLE_INVALID
 * when nothing matches, the validator refuses, or the builder rejects.
 *
 * Order per instance: resolve -> validate (if any) -> builder. A
 * validator refusal calls NO builder and mutates NOTHING - the
 * abort-safe half of #219's pre-flight; run ame_prefab_preflight() over
 * a whole tier first for the all-or-nothing half.
 *
 * EVERY REFUSAL SETS A DIAGNOSTIC (errors.txt: "a low-level failure sets
 * the error and returns"), and it names the offending string:
 *
 *   - nothing matched -> AME_ERR_NOT_FOUND, "prefab: no kind matches
 *     object name '<name>'". This is an AUTHORING error: a typo in a DCC
 *     marker name, or a kind the game forgot to register. Before, both
 *     refusals collapsed into one silent AME_HANDLE_INVALID and the
 *     author only saw "my level is missing objects".
 *   - the validator refused -> the VALIDATOR'S OWN diagnostic when it set
 *     one; a silent validator gets AME_ERR_INVALID_ARGUMENT naming the
 *     kind key and the instance (same rule as the builder below).
 *   - the builder refused -> the BUILDER'S OWN diagnostic when it set
 *     one. Only the builder knows why it said no (pool full, unknown
 *     sub-kind), so a builder that cares should raise its own code and
 *     the engine will not overwrite it. A silent builder still gets a
 *     diagnostic: AME_ERR_INVALID_ARGUMENT naming the kind key and the
 *     instance.
 *
 * A successful spawn sets no diagnostic, and does not erase an earlier
 * failure either (errors.txt RULE).
 *
 * ame_prefab_match() is a QUERY and stays silent: its NULL is a
 * legitimate answer, not a failure. */
ame_handle ame_prefab_spawn(const char *object_name,
                           const char *instance_name, const float pos[3],
                           float angle);

/* PRE-FLIGHT (#219): resolve + run the validator for ONE marker without
 * calling any builder. 0 = the instance would be accepted; -1 = it would
 * not, with the same diagnostic rules as ame_prefab_spawn() above.
 *
 * The loader loop this exists for: walk the marker tier calling this for
 * every instance FIRST, and nothing has been spawned when the tier
 * fails - no half-built level, no "rejected on marker 37 of 40". Spawn
 * still runs the validator itself (it cannot know a loader skipped the
 * pre-flight), so the guarantee is not opt-in.
 *
 * Preflight answers "would the VALIDATOR accept". The builder may still
 * refuse at spawn for state only it can see (pool full mid-run); a
 * validator that checks capacity makes that predictable too. */
int ame_prefab_preflight(const char *object_name, const char *instance_name,
                         const float pos[3], float angle);

/* MARKER-NAME GRAMMAR CHECK (levels.txt MARKERS v1, issue #221).
 *
 * The v1 identity is "one kind letter, underscore, stable id":
 *
 *     P_player   E_slime_01   T_door_keyred   S_spawn_p1
 *     G_goal     C_cookie_03  K_col_wall
 *
 * and the name carries ONLY that - never health, speeds, timers,
 * dialogue ids or any other tunable. This check turns the prose into an
 * executable contract at LOAD time:
 *
 *   1. LENGTH   1..63 bytes (the Blender ID-name cap, AME_MESH_NAME_MAX
 *               intent). An over-long name fails HERE, with the name in
 *               the message, instead of silently at 63 bytes in the DCC.
 *   2. CHARS    [A-Za-z0-9_] only - names are identifiers, not labels
 *               (same reasoning as obj.c's group-name rule). This kills
 *               the jam's "[Loop]" and "TriggerDialogue:intro" shapes.
 *   3. SHAPE    exactly "K_rest..." - the first segment is ONE uppercase
 *               kind letter, segments are separated by '_', none empty.
 *               This kills data-shaped names like "Fuel120" and "Mine3"
 *               (a kind word with a number glued on: exactly what the
 *               jam parsed BACK out of names) and structural names like
 *               "BoxCollider_floor" (a multi-hump prefix is a label, not
 *               a kind letter).
 *
 * 0 = valid. -1 = invalid, with a diagnostic (errors.txt) naming the
 * object AND the rule it broke - a silent rejection would just move the
 * jam's "my level is missing objects" to a new place.
 *
 * ame_prefab_validate_names() additionally enforces UNIQUENESS across a
 * batch: the full name IS the marker identity, so a repeated name (a
 * duplicated stable id - "E_slime_01" twice) is an authoring bug, not
 * last-one-wins. It validates each name first, then the duplicates, and
 * reports the FIRST failure only (one diagnostic per call).
 *
 * Deliberately NOT folded into ame_prefab_spawn(): spawn's contract
 * (#218) is that a name which resolves NOTHING gets AME_ERR_NOT_FOUND
 * naming the string - a typo like "Turet_01" is a resolve failure and
 * must keep saying so. The grammar check is what the LEVEL LOADER runs
 * over its marker tier before spawning (see examples/biscuit and
 * tests/assets/marker_names.obj for the reference use).
 *
 * Authoring/load-time surface like the rest of this block: compiled out
 * of ship builds (AME_PREFAB_DEBUG=0), where names were already
 * validated at bake time. */
int ame_prefab_validate_name(const char *name);
int ame_prefab_validate_names(const char *const *names, int count);

#endif /* AME_PREFAB_DEBUG */

#ifdef __cplusplus
}
#endif

#endif /* AME_PREFAB_H */
