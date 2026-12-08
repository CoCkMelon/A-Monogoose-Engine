/* tests — level bake (level.h, S18 / WP6), built per-dimension:
 * test_level_2d (the 3D-only refusal) and test_level_3d (the bake).
 * Pins the WP6 contract end to end: OBJ tiers -> colliders (primitives
 * + mesh proxies), T_ groups -> trigger volumes, point markers ->
 * prefab spawns. */
#include "utest.h"
#include <string.h>
#include <ame/ame.h>
#include <ame/geometry.h>
#include <ame/level.h>
#include <ame/mesh.h>
#include <ame/obj.h>
#include <ame/prefab.h>

#if AME_DIM != 3

static int l_refusal(void) {
    UT_CASE("the level bake is 3D-only; 2D builds refuse");
    ame_mesh m;
    ame_mesh_init(&m);
    ame_level_stats st;
    ame_clear_error();
    UT_ASSERT(ame_level_bake(&m, 0, &st) == AME_ERR_INVALID_ARGUMENT);
    UT_ASSERT(strstr(ame_last_error_detail(), "3D-only") != NULL);
    UT_OK();
    return 0;
}

int main(void) {
    if (l_refusal()) return 1;
    return ut_done("test_level");
}

#else /* AME_DIM == 3 */

static int g_spawned;
static float g_last_pos[3];
static float g_last_angle;

static ame_handle capture_spawn(void *user, const char *instance_name,
                                const float pos[3], float angle) {
    (void)user;
    (void)instance_name;
    g_spawned++;
    if (pos) {
        g_last_pos[0] = pos[0];
        g_last_pos[1] = pos[1];
        g_last_pos[2] = pos[2];
    }
    g_last_angle = angle;
    /* a fake-but-valid handle: gen != 0 */
    ame_handle h;
    memset(&h, 0, sizeof h);
    h.idx = 1;
    h.gen = 1;
    return h;
}

/* one hand-built level: a box collider, a sphere collider, a plain
 * mesh-proxy wall, a trigger zone, a visual-only group, and two point
 * markers */
static const char LEVEL_OBJ[] =
    "o K_col_box_longname\n"   /* kind is a PREFIX: "box..." -> primitive */
    "v -1 0 -1\nv 1 0 -1\nv 1 0 1\nv -1 0 1\n"
    "f 1 2 3\nf 1 3 4\n"
    "o K_col_sph\n"
    "v 5 1 5\nv 7 1 5\nv 6 1 7\n"
    "f 5 6 7\n"
    "o K_col_wallplain\n"
    "v -4 0 -4\nv -2 0 -4\nv -3 0 -2\n"
    "f 8 9 10\n"
    "o T_zone\n"
    "v 2 0 -2\nv 4 0 -2\nv 4 0 -4\nv 2 0 -4\n"
    "f 11 12 13\nf 11 13 14\n"
    "o Vis_only\n"
    "v 9 0 0\nv 10 0 0\nv 9 0 1\n"
    "f 15 16 17\n"
    "o E_slime_01\n"
    "v 3 0 3\n"
    "o C_cookie_03\n"
    "v -3 0 2\n";

static int l_bake(void) {
    UT_CASE("bake: K_col_ -> primitives + mesh proxies, T_ -> triggers");
    UT_ASSERT(ame_geo_init(32));
    ame_mesh m;
    UT_ASSERT(ame_obj_parse(LEVEL_OBJ, &m) == 0);
    UT_ASSERT(m.group_count == 7);

    ame_prefab_reset();
    g_spawned = 0;
    UT_ASSERT(ame_prefab_register_prefix("E_", capture_spawn, NULL, NULL) == 0);
    UT_ASSERT(ame_prefab_register_prefix("C_", capture_spawn, NULL, NULL) == 0);

    int before = ame_geo_static_count();
    ame_level_stats st;
    UT_ASSERT(ame_level_bake(&m, 0, &st) == AME_ERR_OK);
    /* box + sph = 2 primitives; wallplain = at least 1 mesh proxy */
    UT_ASSERT(st.proxies >= 3);
    UT_ASSERT(st.triggers == 1);
    UT_ASSERT(st.spawned == 2);
    UT_ASSERT(st.unclaimed == 0);
    UT_ASSERT(g_spawned == 2);
    UT_ASSERT_NEAR(g_last_pos[0], -3.0f, 1e-5f); /* the C_ marker's centroid */
    UT_ASSERT(ame_geo_static_count() == before + st.proxies + st.triggers);

    UT_CASE("the baked flags route correctly (trigger != solid)");
    /* around the box centre: SOLID. Around the zone: TRIGGER, not SOLID */
    ame_aabb probe;
    probe.c[0] = 0; probe.c[1] = 0; probe.c[2] = 0;
    probe.h[0] = probe.h[1] = probe.h[2] = 0.4f;
    int hits[64];
    int n = ame_geo_overlap_world(probe, hits, 64);
    UT_ASSERT(n >= 1);
    bool solid = false;
    for (int i = 0; i < n && i < 64; i++)
        if (ame_geo_shape_flags(hits[i]) & AME_GEO_FLAG_SOLID)
            solid = true;
    UT_ASSERT(solid);
    probe.c[0] = 3; probe.c[2] = -3;
    n = ame_geo_overlap_world(probe, hits, 64);
    UT_ASSERT(n >= 1);
    bool trg = false, tsolid = false;
    for (int i = 0; i < n && i < 64; i++) {
        uint32_t fl = ame_geo_shape_flags(hits[i]);
        if (fl & AME_GEO_FLAG_TRIGGER) trg = true;
        if (fl & AME_GEO_FLAG_SOLID) tsolid = true;
    }
    UT_ASSERT(trg && !tsolid);

    UT_CASE("a marker with no prefab is counted unclaimed, not dropped");
    ame_geo_shutdown();
    UT_ASSERT(ame_geo_init(8));
    ame_mesh m2;
    UT_ASSERT(ame_obj_parse("o K_col_box\nv 0 0 0\nv 1 0 0\nv 0 0 1\nf 1 2 3\n"
                            "o Z_nomatch\nv 5 0 5\n", &m2) == 0);
    ame_prefab_reset();
    UT_ASSERT(ame_level_bake(&m2, 0, &st) == AME_ERR_OK);
    UT_ASSERT(st.spawned == 0);
    UT_ASSERT(st.unclaimed == 1);

    UT_CASE("a nameless tier refuses: a level is authored as named groups");
    ame_mesh m3;
    UT_ASSERT(ame_obj_parse("v 0 0 0\nv 1 0 0\nv 0 0 1\nf 1 2 3\n", &m3) == 0);
    ame_clear_error();
    UT_ASSERT(ame_level_bake(&m3, 0, &st) == AME_ERR_INVALID_ARGUMENT);
    UT_ASSERT(strstr(ame_last_error_detail(), "no groups") != NULL);

    ame_geo_shutdown();
    ame_mesh_free(&m);
    ame_mesh_free(&m2);
    ame_mesh_free(&m3);
    UT_OK();
    return 0;
}

int main(void) {
    if (l_bake()) return 1;
    return ut_done("test_level");
}

#endif /* AME_DIM */
