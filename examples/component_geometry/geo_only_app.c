/* component_geometry — geometry without the world around it.
 *
 * Links ame_comp_geometry_2d (which pulls only core: error + fs) and NOTHING
 * else. No renderer, no audio device, no text atlas, no SDL window. If
 * geometry.c ever reaches for the renderer or the umbrella becomes required,
 * this target stops linking.
 *
 * The shape is a headless level check - the tool a content pipeline actually
 * wants: build the static world, rebuild the broadphase, and answer queries.
 */
#include <ame/ame.h>
#include <ame/geometry.h>
#include <stdio.h>

int main(void) {
    ame_clear_error();

    /* a deliberately small world proves capacity is the caller's, not a
     * compile-time constant */
    if (!ame_geo_init(16)) {
        printf("component_geometry: init refused: %s\n",
               ame_last_error_detail());
        return 1;
    }
    printf("component_geometry: capacity=%d\n", ame_geo_capacity());

    /* 5 colliders on a line, plus a hazard */
    for (int i = 0; i < 5; i++) {
        ame_aabb b = { .c = { (float)i * 2.0f, 0.0f }, .h = { 0.4f, 0.4f } };
        if (ame_geo_add_aabb(b, AME_GEO_FLAG_SOLID) != i)
            return 1;
    }
    ame_aabb hz = { .c = { 4.0f, 0.0f }, .h = { 0.6f, 0.6f } };
    if (ame_geo_add_aabb(hz, AME_GEO_FLAG_SOLID | AME_GEO_FLAG_HAZARD) != 5)
        return 1;
    ame_geo_rebuild_broadphase();

    /* overlap query: a box covering everything must report the TOTAL */
    ame_aabb all = { .c = { 4.0f, 0.0f }, .h = { 100.0f, 100.0f } };
    int hits[AME_GEO_MAX_HITS];
    int n = ame_geo_overlap_world(all, hits, AME_GEO_MAX_HITS);
    printf("component_geometry: overlap query -> %d shapes\n", n);
    if (n != 6) {
        printf("component_geometry: FAILED, expected 6\n");
        return 1;
    }

    /* and a SMALLER buffer still reports the total (the #56 contract) */
    int two[2];
    int n2 = ame_geo_overlap_world(all, two, 2);
    printf("component_geometry: 2-slot buffer -> reports %d total\n", n2);
    if (n2 != 6)
        return 1;

    /* raycast through the row */
    ame_ray r;
    r.o[0] = -5.0f; r.o[1] = 0.0f;
    r.d[0] = 1.0f;  r.d[1] = 0.0f;
    r.tmax = 100.0f;
    ame_hit hit;
    if (!ame_geo_raycast(r, &hit)) {
        printf("component_geometry: FAILED, ray missed the row\n");
        return 1;
    }
    printf("component_geometry: raycast first hit t=%.2f (shape 0 expected)\n",
           (double)hit.t);

    ame_geo_shutdown();
    printf("component_geometry: ok (no renderer, no audio, no text linked)\n");
    return 0;
}
