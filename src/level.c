#include "ame/level.h"
#include "ame/error.h"
#include "ame/geometry.h"
#include "ame/math.h"
#include "ame/prefab.h"
#include <stdlib.h>
#include <string.h>

#if AME_DIM != 3

ame_error_code ame_level_bake(const ame_mesh *m, int proxy_cells,
                              ame_level_stats *out) {
    (void)m; (void)proxy_cells; (void)out;
    ame_set_error(AME_ERR_INVALID_ARGUMENT,
                  "ame_level_bake: the level bake is 3D-only "
                  "(AME_2D has no greybox mesh tiers)");
    return AME_ERR_INVALID_ARGUMENT;
}

#else /* AME_DIM == 3 */

static int str_pref(const char *s, const char *pfx) {
    size_t n = strlen(pfx);
    return strncmp(s, pfx, n) == 0;
}

/* the group's point cloud: the verts its triangles reference (duplicates
 * are fine - the proxies bound and split a cloud) */
static float *group_cloud(const ame_mesh *m, const ame_mesh_group *g,
                          int *count_out) {
    int n = g->idx_count;
    if (n <= 0)
        return NULL;
    float *cloud = (float *)malloc((size_t)n * 3 * sizeof(float));
    if (!cloud)
        return NULL;
    for (int i = 0; i < n; i++) {
        unsigned vi = m->idx[g->first_idx + i];
        if ((int)vi >= m->vert_count) {
            free(cloud);
            return NULL;
        }
        cloud[i * 3 + 0] = m->verts[vi].pos[0];
        cloud[i * 3 + 1] = m->verts[vi].pos[1];
        cloud[i * 3 + 2] = m->verts[vi].pos[2];
    }
    *count_out = n;
    return cloud;
}

static void cloud_bounds(const float *cloud, int n, float c[3], float h[3]) {
    float mn[3], mx[3];
    for (int i = 0; i < 3; i++) {
        mn[i] = 1e30f;
        mx[i] = -1e30f;
    }
    for (int i = 0; i < n; i++)
        for (int k = 0; k < 3; k++) {
            float v = cloud[i * 3 + k];
            if (v < mn[k]) mn[k] = v;
            if (v > mx[k]) mx[k] = v;
        }
    for (int i = 0; i < 3; i++) {
        c[i] = (mn[i] + mx[i]) * 0.5f;
        h[i] = (mx[i] - mn[i]) * 0.5f;
    }
}

ame_error_code ame_level_bake(const ame_mesh *m, int proxy_cells,
                              ame_level_stats *out) {
    ame_level_stats st;
    memset(&st, 0, sizeof st);
    if (!m) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "ame_level_bake: mesh is NULL");
        return AME_ERR_INVALID_ARGUMENT;
    }
    if (m->group_count <= 0) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "ame_level_bake: the mesh has no groups "
                      "(a level is authored as named tiers)");
        return AME_ERR_INVALID_ARGUMENT;
    }
    if (proxy_cells <= 0)
        proxy_cells = 4;
    if (proxy_cells > 64)
        proxy_cells = 64;

    for (int gi = 0; gi < m->group_count; gi++) {
        const ame_mesh_group *g = &m->groups[gi];
        const char *name = g->name;

        if (g->first_vert < 0) {
            /* POINT marker -> prefab spawn (the tiers route spawns; a
             * K_col_/T_ point is an authoring locator, not a spawn) */
            if (str_pref(name, "K_col_") || str_pref(name, "T_"))
                continue;
            ame_handle h = ame_prefab_spawn(name, name, g->point, 0.0f);
            if (ame_handle_valid(h))
                st.spawned++;
            else
                st.unclaimed++;
            continue;
        }

        bool is_col = str_pref(name, "K_col_");
        bool is_trg = !is_col && str_pref(name, "T_");
        if (!is_col && !is_trg)
            continue; /* visual-only */

        int n = 0;
        float *cloud = group_cloud(m, g, &n);
        if (!cloud) {
            ame_set_error(AME_ERR_INVALID_ARGUMENT,
                          "ame_level_bake: group has no usable geometry");
            goto fail;
        }
        float c[3], h[3];
        cloud_bounds(cloud, n, c, h);

        if (is_trg) {
            ame_aabb b;
            for (int i = 0; i < 3; i++) {
                b.c[i] = c[i];
                b.h[i] = h[i] + 1e-4f;
            }
            int id = ame_geo_add_aabb(b, AME_GEO_FLAG_TRIGGER);
            if (id < 0) {
                free(cloud);
                ame_set_error(AME_ERR_INVALID_ARGUMENT,
                              "ame_level_bake: trigger volume add failed");
                goto fail;
            }
            st.triggers++;
            free(cloud);
            continue;
        }

        /* K_col_: the kind PREFIX picks the primitive ("box"/"sph", so a
         * level can name K_col_box_floor), anything else - including
         * "cyl"/"cap" until geometry.h grows those world adders - bakes
         * mesh proxies (the S17 census kept world adders at AABB+sphere
         * on purpose). */
        const char *kind = name + 6; /* after "K_col_" */
        int id = -1;
        if (str_pref(kind, "box")) {
            ame_aabb b;
            for (int i = 0; i < 3; i++) {
                b.c[i] = c[i];
                b.h[i] = h[i] + 1e-4f;
            }
            id = ame_geo_add_aabb(b, AME_GEO_FLAG_SOLID);
          } else if (str_pref(kind, "sph")) {
              /* the RADIUS of the point set, NOT the AABB's half-diagonal.
               * For a sphere of radius R the AABB half-extents are (R,R,R),
               * so the half-diagonal is sqrt(3)*R - a collider inflated by
               * ~73%, and every K_col_sph in every level is that fat. The
               * max distance from the centre is R for ANY tessellation (a
               * low-poly sphere has no vertex on the axis extremes, so the
               * AABB under-measures it) and never over-measures it. */
              ame_sphere s;
              for (int i = 0; i < 3; i++)
                  s.c[i] = c[i];
              float r2 = 0.0f;
              for (int v = 0; v < n; v++) {
                  const float *p = cloud + (size_t)v * 3;
                  float d2 = 0.0f;
                  for (int i = 0; i < 3; i++) {
                      float dd = p[i] - c[i];
                      d2 += dd * dd;
                  }
                  if (d2 > r2)
                      r2 = d2;
              }
              s.r = sqrtf(r2) + 1e-4f;
              id = ame_geo_add_sphere(s, AME_GEO_FLAG_SOLID);
        } else {
            int added = ame_geo_add_mesh_proxies(cloud, n,
                                                 3 * sizeof(float),
                                                 proxy_cells);
            free(cloud);
            if (added <= 0) {
                ame_set_error(AME_ERR_INVALID_ARGUMENT,
                              "ame_level_bake: mesh proxy bake failed");
                goto fail;
            }
            st.proxies += added;
            continue;
        }
        free(cloud);
        if (id < 0) {
            ame_set_error(AME_ERR_INVALID_ARGUMENT,
                          "ame_level_bake: collider add failed");
            goto fail;
        }
        st.proxies++;
    }

    /* one rebuild closes the load: queries read a consistent world */
    ame_geo_rebuild_broadphase();
    if (out)
        *out = st;
    return AME_ERR_OK;

fail:
    /* The world may ALREADY hold this bake's earlier groups: their
     * colliders, triggers and spawns are IN (there is no removal API for
     * a shape), so the broadphase must be rebuilt before the caller sees
     * the failure. Without this the world keeps a shape list the
     * broadphase does not match, and every query against it answers from
     * a stale grid - silently, with no error anywhere. */
    ame_geo_rebuild_broadphase();
    return AME_ERR_INVALID_ARGUMENT;
}

#endif /* AME_DIM */
