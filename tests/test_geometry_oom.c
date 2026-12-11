/* OOM fault injection for the memoised query scratch (#264). Exactly one
 * allocation feeds ame_geo_raycast()/ame_geo_overlap_world() per call site -
 * geo_cand_get()'s realloc - so injecting there makes both OOM branches
 * reachable and pins their contract: 0 / false with AME_ERR_OUT_OF_MEMORY
 * set, never a value that lies about the world. The world's own growth
 * allocations use malloc/calloc and are not injected here. */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
static int reallocs, fail_at;
static void *test_realloc(void *p, size_t n) {
    if (++reallocs == fail_at)
        return NULL;
    return realloc(p, n);
}
#define realloc test_realloc
#include "../src/geometry.c"
#undef realloc

static int failures;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x);                           \
            ++failures;                                                                            \
        }                                                                                          \
    } while (0)

/* White-box: drop the memoised scratch so the next query must allocate. */
static void drop_scratch(void) {
    free(geo_cand);
    geo_cand = NULL;
    geo_cand_words = 0;
}

int main(void) {
    CHECK(ame_geo_init(16));
    ame_aabb b;
    for (int i = 0; i < AME_DIM; i++) {
        b.c[i] = 0.0f;
        b.h[i] = 1.0f;
    }
    CHECK(ame_geo_add_aabb(b, AME_GEO_FLAG_SOLID) >= 0);
    ame_geo_rebuild_broadphase();

    ame_aabb q;
    for (int i = 0; i < AME_DIM; i++) {
        q.c[i] = 0.0f;
        q.h[i] = 2.0f;
    }
    int hits[AME_GEO_MAX_HITS];
    CHECK(ame_geo_overlap_world(q, hits, AME_GEO_MAX_HITS) == 1);

    ame_ray r;
    for (int i = 0; i < AME_DIM; i++) {
        r.o[i] = 0.0f;
        r.d[i] = 0.0f;
    }
    r.o[0] = -5.0f;
    r.d[0] = 1.0f;
    r.tmax = 100.0f;
    ame_hit hit;
    CHECK(ame_geo_raycast(r, &hit));

    /* scratch allocation fails: overlap_world reports 0 with the OOM error
     * (the return is a count; `return false` here was #264's second bug) */
    drop_scratch();
    reallocs = 0;
    fail_at = 1;
    ame_clear_error();
    CHECK(ame_geo_overlap_world(q, hits, AME_GEO_MAX_HITS) == 0);
    CHECK(ame_last_error_code() == AME_ERR_OUT_OF_MEMORY);

    /* same for raycast's bool result */
    drop_scratch();
    reallocs = 0;
    fail_at = 1;
    ame_clear_error();
    CHECK(!ame_geo_raycast(r, &hit));
    CHECK(ame_last_error_code() == AME_ERR_OUT_OF_MEMORY);

    /* recovery: with the failure lifted, queries work again */
    fail_at = 0;
    CHECK(ame_geo_overlap_world(q, hits, AME_GEO_MAX_HITS) == 1);
    CHECK(ame_geo_raycast(r, &hit));

    /* a healthy second query allocates nothing at all */
    reallocs = 0;
    fail_at = 1;
    CHECK(ame_geo_overlap_world(q, hits, AME_GEO_MAX_HITS) == 1);
    CHECK(reallocs == 0);

    ame_geo_shutdown();
    printf("geometry oom: %s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
