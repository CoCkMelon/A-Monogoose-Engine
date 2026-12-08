/* ame-next — level bake: a loaded ame_mesh becomes the WORLD (S18 / WP6).
 *
 * The OBJ tier names (mesh.h / levels.txt) are the authoring contract:
 *   K_col_*  geometry groups -> SOLID colliders. The kind after the
 *            prefix picks the shape: "box"/"sph" prefixes add the named
 *            primitive from the group's bounds (K_col_box_floor,
 *            K_col_sph_boulder); anything else (including cyl/cap
 *            until geometry.h grows those world adders) adds mesh
 *            proxies via ame_geo_add_mesh_proxies - the baked-collider
 *            route the spec names.
 *   T_*      geometry groups -> TRIGGER volumes (never SOLID; the cast
 *            in follow.c and the actor sweeps skip them, the actor's
 *            trigger mask reports touches = "trigger volumes -> events").
 *   any other POINT marker (first_vert < 0) -> ame_prefab_spawn through
 *            the registered name/prefix table: "marker spawns -> prefab".
 * Visual-only groups (no K_col_/T_ prefix, with faces) contribute
 * nothing here - the renderer owns them.
 *
 * ONE mesh is the level's single source: the same group that draws the
 * wall bakes the wall. ame_level_bake is authoring-time/setup assembly
 * (per levels.txt MARKERS: names resolve at load, never per frame).
 *
 * 3D only, like follow.h - a 2D build refuses at the call.
 */
#ifndef AME_LEVEL_H
#define AME_LEVEL_H

#include "ame.h"
#include "mesh.h"

#ifdef __cplusplus
extern "C" {
#endif

/* what the bake did, for the load report and the tests */
typedef struct {
    int proxies;   /* SOLID shapes added (primitives + mesh proxies) */
    int triggers;  /* trigger volumes added */
    int spawned;   /* markers spawned through the prefab registry */
    int unclaimed; /* markers that matched no prefab name/prefix */
} ame_level_stats;

/* Bake `m` into the live geometry world and the prefab registry.
 * `proxy_cells` is ame_geo_add_mesh_proxies' cells_per_axis for the
 * fallback route (clamped to [1, 64]; 0 means 4). `out` may be NULL.
 * A shape-add failure aborts with the underlying error (the world is
 * authoritative state: a half-baked level is refused, not kept).
 * Refuses on AME_2D ("the level bake is 3D-only"), a NULL mesh, or a
 * mesh with no groups. */
ame_error_code ame_level_bake(const ame_mesh *m, int proxy_cells,
                              ame_level_stats *out);

#ifdef __cplusplus
}
#endif

#endif /* AME_LEVEL_H */
