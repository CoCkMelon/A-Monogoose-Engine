/* particles: pool semantics WITHOUT any GL (pure module) */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ame/particles.h"
#include "utest.h"

int main(void) {

    ame_particles p;
    /* pt_init(), not pt_reset(): pt_reset reads p->tag to decide whether the
     * pool owns a heap, so it needs a pool that is already defined. Every other
     * pool in this repo is zeroed at its declaration (see the memset at the
     * pt_reserve case, and tests/test_render.c's `&(ame_particles){ 0 }`); this
     * was the only one relying on pt_reset to define it. */
    pt_init(&p);
    UT_ASSERT(p.count == 0);

    UT_CASE("spawn fills the dense front; overflow drops visibly");
    {
        uint8_t c0[4] = { 255, 255, 255, 255 }, c1[4] = { 0, 0, 0, 0 };
        int ok = 0;
        for (int i = 0; i < AME_PT_MAX + 5; i++)
            ok += pt_spawn(&p, 0, 0, 0, 1, 1, 1, 1.0f, 1, 0, c0, c1) ? 1 : 0;
        UT_ASSERT(ok == AME_PT_MAX);
        UT_ASSERT(p.count == AME_PT_MAX);
        UT_ASSERT(!pt_spawn(&p, 0, 0, 0, 0, 0, 0, 0, 1, 0, c0, c1));
        pt_reset(&p);
    }

    UT_CASE("step integrates; ttl expiry swap-removes exactly the dead");
    {
        uint8_t c0[4] = { 255, 255, 255, 255 }, c1[4] = { 0, 0, 0, 0 };
        /* three particles, distinct velocities and ttls */
        pt_spawn(&p, 0, 0, 0, 1, 0, 0, 10.0f, 1, 1, c0, c1); /* long  */
        pt_spawn(&p, 0, 0, 0, 0, 2, 0, 0.5f, 1, 1, c0, c1);  /* short */
        pt_spawn(&p, 0, 0, 0, 0, 0, 3, 10.0f, 1, 1, c0, c1); /* long  */
        UT_ASSERT(p.count == 3);
        pt_step(&p, 1.0f, 0, -10.0f, 0, 0.0f);
        UT_ASSERT(p.count == 2); /* the 0.5 s one died */
        /* survivors: velocities (1,-10,0)-integrated and (0,-10,3).
         * Find them by velocity x/z signature - identity survives the
         * swap-with-last removal. */
        int saw_x = 0, saw_z = 0;
        for (int i = 0; i < p.count; i++) {
            if (p.vx[i] > 0.9f && p.vx[i] < 1.1f)
                saw_x = 1;
            if (p.vz[i] > 2.9f && p.vz[i] < 3.1f)
                saw_z = 1;
            UT_ASSERTF(p.vy[i] < -9.9f && p.vy[i] > -10.1f,
                       "gravity applied (vy=%f)", p.vy[i]);
            UT_ASSERTF(p.py[i] < -9.9f && p.py[i] > -10.1f,
                       "position integrated (py=%f)", p.py[i]);
        }
        UT_ASSERT(saw_x && saw_z);
        /* both survivors live ~9 more seconds */
        pt_step(&p, 9.0f, 0, 0, 0, 0.0f);
        UT_ASSERT(p.count == 0);
    }

    UT_CASE("deterministic: identical spawns + steps => identical state");
    {
        pt_reset(&p);
        uint8_t c0[4] = { 200, 100, 50, 255 }, c1[4] = { 10, 20, 30, 0 };
        for (int i = 0; i < 64; i++)
            pt_spawn(&p, (float)i, 0.5f * i, -0.25f * i,
                     0.1f * i, -0.2f * i, 0.3f * (i % 7),
                     0.3f + 0.05f * (i % 11), 0.08f, 0.01f, c0, c1);
        ame_particles q = p; /* copy */
        for (int k = 0; k < 40; k++) {
            pt_step(&p, 1.0f / 60.0f, 0, -1.7f, 0, 0.12f);
            pt_step(&q, 1.0f / 60.0f, 0, -1.7f, 0, 0.12f);
        }
        UT_ASSERT(p.count == q.count);
        UT_ASSERT(memcmp(p.px, q.px, sizeof p.px) == 0);
        UT_ASSERT(memcmp(p.py, q.py, sizeof p.py) == 0);
        UT_ASSERT(memcmp(p.pz, q.pz, sizeof p.pz) == 0);
        UT_ASSERT(memcmp(p.life, q.life, sizeof p.life) == 0);
        UT_ASSERT(p.count > 0 && p.count < 64); /* some died, some live */
        printf("    alive after 40/60s steps: %d/64\n", p.count);
    }

    UT_CASE("pt_reset initialises a POISONED pool (uninitialised stack)");
    {
        /* CI caught this and this sandbox did not: a pool declared
         * `ame_particles p;` and only half-set read count=2032 on the runner
         * and 0 here, because the stack happened to be clean locally. The
         * struct has heap/cap/tag now, so "uninitialised" is a real hazard and
         * pt_reset must define it away rather than hope the stack is zeroed.
         * 0xA5 is chosen because it is neither 0 nor PT_TAG - so this case covers
     * a DEFINED non-PT_TAG poison and, by its own choice of value, does NOT
     * cover the one that breaks pt_reset. The next case does. */
        ame_particles poi;
        memset(&poi, 0xA5, sizeof poi);
        pt_reset(&poi);
        UT_ASSERTF(poi.count == 0, "pt_reset left count=%d", poi.count);
        UT_ASSERTF(poi.tag != PT_TAG && poi.heap == NULL,
                   "pt_reset kept poisoned pool fields (tag %08x heap %p): "
                   "spawns would route through a garbage pointer",
                   poi.tag, poi.heap);
        uint8_t c0[4] = { 1, 2, 3, 255 }, c1[4] = { 4, 5, 6, 0 };
        UT_ASSERTF(pt_spawn(&poi, 1.0f, 2.0f, 3.0f, 0, 0, 0, 1.0f, 1, 0,
                            c0, c1),
                   "spawn into a reset poisoned pool failed");
        UT_ASSERTF(poi.count == 1 && pt_field_ptr(&poi, PT_F_PY)[0] == 2.0f,
                   "the poisoned pool did not store correctly (count %d)",
                   poi.count);
        /* and a SECOND reset on a reserved pool must empty it, not free it */
        UT_ASSERTF(pt_reserve(&poi, 4000), "reserve on the poisoned pool");
        pt_spawn(&poi, 0, 0, 0, 0, 0, 0, 1.0f, 1, 0, c0, c1);
        pt_reset(&poi);
        UT_ASSERTF(poi.count == 0 && poi.tag == PT_TAG && poi.cap == 4000,
                   "pt_reset on a RESERVED pool must empty it and keep the "
                   "storage (count %d cap %d tag %08x)",
                   poi.count, poi.cap, poi.tag);
        pt_free(&poi);
    }

    /* --- the pool size is the APP's ---------------------------------- */
    /* UT_ASSERT* `return 1` on failure, which would leak whatever the pool
     * had reserved - and leak on precisely the run someone is debugging, so
     * ASan would blame pt_reserve for the test's mistake. These variants free
     * first and report the same way. */
#define POOL_ASSERT(cond) do { \
    ut_checks++; \
    if (!(cond)) { \
        ut_failures++; \
        printf("FAIL\n    %s:%d: assert failed: %s\n", __FILE__, __LINE__, #cond); \
        pt_free(&r); \
        return 1; \
    } } while (0)
#define POOL_ASSERTF(cond, ...) do { \
    ut_checks++; \
    if (!(cond)) { \
        ut_failures++; \
        printf("FAIL\n    %s:%d: ", __FILE__, __LINE__); \
        printf(__VA_ARGS__); \
        printf("\n"); \
        pt_free(&r); \
        return 1; \
    } } while (0)

    UT_CASE("pt_reserve holds more than 2048, and detach restores it");
    {
        /* Same ruling as text/events/audio. The pool is SoA with every array
         * INLINE in the struct (98 KB at the default), so this is the
         * caller-allocated shape (#48): inline default that costs nothing,
         * plus app-owned storage.
         *
         * The two halves that must both be true: a bigger pool HOLDS more
         * (spawn 3000, count 3000) and the default still refuses at 2048. A
         * version that grew the allocation but kept comparing against
         * AME_PT_MAX passes every old test and fails both. */
        ame_particles r;
        memset(&r, 0, sizeof r);   /* explicit: a stack pool must be zeroed
                                    * before it is used, and NOT relying on a
                                    * zeroed stack is exactly the bug CI caught
                                    * here (it read count=2032 on the runner
                                    * and 0 in this sandbox) */
        /* EVERY assert inside this block frees first: UT_ASSERTF returns on
         * failure, so a bare `pt_free(&r)` at the end leaks exactly on the
         * path where someone is debugging. (ASan caught that: a 144 KB
         * direct leak attributed to pt_reserve when the test was the
         * problem.) */
        uint8_t c0[4] = { 255, 0, 0, 255 }, c1[4] = { 0, 0, 255, 0 };
        int spawned = 0;
        for (int i = 0; i < AME_PT_MAX + 4; i++)
            if (pt_spawn(&r, 0, 0, 0, 0, 0, 0, 1.0f, 1, 0, c0, c1))
                spawned++;
        POOL_ASSERTF(spawned == AME_PT_MAX && r.count == AME_PT_MAX,
                   "the inline default must stop at %d (spawned %d, count %d)",
                   AME_PT_MAX, spawned, r.count);

        const int BIG = 3000;
        POOL_ASSERTF(pt_reserve(&r, BIG), "pt_reserve(%d) failed: %s",
                   BIG, ame_last_error());
        POOL_ASSERTF(r.cap == BIG && r.tag == PT_TAG,
                   "reserve did not take (cap %d, tag %08x)", r.cap, r.tag);
        POOL_ASSERTF(r.count == 0,
                   "reserve must not carry contents across (count %d)", r.count);
        int k = 0;
        for (int i = 0; i < BIG; i++)
            if (pt_spawn(&r, (float)i, 2.0f * i, -1.0f, 0, 0, 0,
                         10.0f, 1, 0, c0, c1))
                k++;
        fprintf(stderr, "\n  reserve(%d): spawned %d, count %d\n",
                BIG, k, r.count);
        POOL_ASSERTF(k == BIG && r.count == BIG,
                   "a %d pool stored %d particles (count %d): the cap is still "
                   "the header constant", BIG, k, r.count);

        /* THE FIELD VALUES, not just the count. A heap layout that aliased
         * two fields still stores and reports BIG particles; it just reads
         * the wrong numbers back. (The first version of the accessor did
         * exactly that: every field returned heap[0], so px, py and pz were
         * the same float. Only comparing the values catches it.) */
        POOL_ASSERTF(pt_field_ptr(&r, PT_F_PX)[BIG - 1] == (float)(BIG - 1),
                   "last particle's px reads %g, wanted %d",
                   pt_field_ptr(&r, PT_F_PX)[BIG - 1], BIG - 1);
        POOL_ASSERTF(pt_field_ptr(&r, PT_F_PY)[7] == 14.0f,
                   "py reads %g, wanted 14 (fields must not alias)",
                   pt_field_ptr(&r, PT_F_PY)[7]);
        POOL_ASSERTF(pt_field_ptr(&r, PT_F_PZ)[7] == -1.0f,
                   "pz reads %g, wanted -1 (fields must not alias)",
                   pt_field_ptr(&r, PT_F_PZ)[7]);
        /* and the COLOURS: c0/c1 are two-dimensional, the field that used to
         * be indexed with the wrong stride and aliased at n=3000 */
        POOL_ASSERTF(pt_colors(&r, 0)[5][0] == 255 && pt_colors(&r, 1)[5][2] == 255,
                   "colours read %u,%u,%u / %u,%u,%u (wanted 255,0,0 / 0,0,255)",
                   pt_colors(&r, 0)[5][0], pt_colors(&r, 0)[5][1],
                   pt_colors(&r, 0)[5][2], pt_colors(&r, 1)[5][0],
                   pt_colors(&r, 1)[5][1], pt_colors(&r, 1)[5][2]);

        /* step and draw must both work on the heap layout: pt_step is a
         * read-modify write over every field, pt_draw reads colour+size */
        for (int i = 0; i < 30; i++)
            pt_step(&r, 1.0f / 60.0f, 0, -9.8f, 0, 0.0f);
        POOL_ASSERTF(r.count == BIG, "pt_step dropped particles that are still "
                   "alive (%d of %d): the heap swap-with-last is wrong",
                   r.count, BIG);
        POOL_ASSERTF(pt_field_ptr(&r, PT_F_VY)[BIG - 1] < 0.0f,
                   "gravity did not reach the last heap particle (vy %g)",
                   pt_field_ptr(&r, PT_F_VY)[BIG - 1]);

        /* DEEP COPY: the struct-copy idiom in the determinism case above
         * aliases a heap pointer, so pt_copy must exist and must NOT alias */
        ame_particles cp;
        memset(&cp, 0, sizeof cp);
        POOL_ASSERTF(pt_copy(&cp, &r), "pt_copy failed: %s", ame_last_error());
        POOL_ASSERTF(cp.heap && cp.heap != r.heap,
                   "pt_copy shared the buffer (dst %p src %p)",
                   cp.heap, r.heap);
        POOL_ASSERTF(cp.count == r.count, "pt_copy copied %d of %d",
                   cp.count, r.count);
        pt_step(&cp, 1.0f / 60.0f, 0, -1000.0f, 0, 0.0f); /* separate pools */
        POOL_ASSERTF(pt_field_ptr(&r, PT_F_VY)[0]
                         > pt_field_ptr(&cp, PT_F_VY)[0],
                   "stepping the copy changed the source: they share storage");
        pt_free(&cp);
        POOL_ASSERTF(cp.heap == NULL && cp.tag == 0 && cp.count == 0,
                   "pt_free must leave a clean struct");

        /* detach: the inline 2048 binds again */
        POOL_ASSERTF(pt_reserve(&r, 0), "detach failed");
        POOL_ASSERTF(r.heap == NULL && r.cap == 0 && r.tag == 0,
                   "detach left heap %p cap %d tag %08x",
                   r.heap, r.cap, r.tag);
        spawned = 0;
        for (int i = 0; i < BIG; i++)
            if (pt_spawn(&r, 0, 0, 0, 0, 0, 0, 1.0f, 1, 0, c0, c1))
                spawned++;
        POOL_ASSERTF(spawned == AME_PT_MAX,
                   "after detaching, the inline cap must bind again (got %d)",
                   spawned);

        /* refusals leave the pool alone */
        ame_clear_error();
        POOL_ASSERTF(!pt_reserve(&r, -1), "a negative size must be refused");
        POOL_ASSERTF(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT,
                   "and refused for the right reason");
        ame_clear_error();
        POOL_ASSERTF(!pt_reserve(&r, 100000000),
                   "100M particles (4.8 GB) must be refused, not attempted");
        POOL_ASSERTF(r.heap == NULL && r.count == AME_PT_MAX,
                   "a refused reserve must leave the pool untouched");
        pt_free(&r);
    }

    UT_CASE("pt_init defines a pool whose slot holds PT_TAG; pt_reset cannot");
    {
        /* ame_particles is 98 KB with tag/heap/cap in its TAIL, so two pools at
         * the same frame depth share a tag slot. Measured at -O0: &a.tag and
         * &b.tag were the SAME address, a reserved-and-not-freed pool a left
         * tag == PT_TAG plus a live pointer there, b's pt_reset skipped its
         * memset, and b accepted 8 of 2048 spawns - written through a's heap
         * block, not b's inline arrays (pt_field_ptr(PX)[0] was 100.0 while
         * b.px[0] stayed 0.0). Freeing a first, the control, gave 2048 of 2048.
         * This case builds those bits deliberately instead of hoping for them. */
        /* the sizing helper in src/particles.c is static, so size this
         * locally. The block is never INDEXED - only its address matters,
         * and it must be a real allocation so pt_free()/free() are valid
         * and LSan sees no leak. 4096 is generous for a fabricated cap 8. */
        void *blk = malloc(4096);
        UT_ASSERTF(blk != NULL, "no memory for the fabricated heap block");
        ame_particles owns;
        memset(&owns, 0xA5, sizeof owns);
        owns.tag = PT_TAG;          /* a pool that genuinely owns blk */
        owns.heap = blk;
        owns.cap = 8;
        owns.count = 8;
        pt_reset(&owns);
        UT_ASSERTF(owns.count == 0 && owns.heap == blk && owns.cap == 8,
                   "pt_reset must KEEP storage a defined pool owns (count %d "
                   "cap %d heap %p) - and that is exactly why it cannot tell "
                   "this from an undefined pool holding the same bits",
                   owns.count, owns.cap, (void *)owns.heap);
        pt_free(&owns);             /* releases blk through the tag */
        UT_ASSERTF(owns.heap == NULL && owns.tag == 0 && owns.cap == 0,
                   "pt_free must clear the pool it released");

        /* the identical bits, now treated as an UNDEFINED pool: pt_init reads
         * nothing, so it is defined behaviour and the pool comes up empty with
         * the inline capacity. It does not free blk2 - the caller owns it. */
        void *blk2 = malloc(4096);
        UT_ASSERTF(blk2 != NULL, "no memory for the second fabricated block");
        ame_particles q;
        memset(&q, 0xA5, sizeof q);
        q.tag = PT_TAG;
        q.heap = blk2;
        q.cap = 8;
        q.count = 8;
        pt_init(&q);
        free(blk2);
        UT_ASSERTF(q.tag == 0 && q.heap == NULL && q.cap == 0 && q.count == 0,
                   "pt_init left garbage behind: tag %08x heap %p cap %d count %d",
                   q.tag, (void *)q.heap, q.cap, q.count);
        UT_ASSERTF(pt_capacity(&q) == AME_PT_MAX,
                   "a pt_init'd pool must report the inline capacity, got %d",
                   pt_capacity(&q));
        uint8_t c0[4] = { 1, 2, 3, 255 }, c1[4] = { 4, 5, 6, 0 };
        int spawned = 0;
        for (int i = 0; i < AME_PT_MAX; i++)
            if (pt_spawn(&q, 1.0f, 2.0f, 3.0f, 0, 0, 0, 1.0f, 1, 0, c0, c1))
                spawned++;
        UT_ASSERTF(spawned == AME_PT_MAX,
                   "a pt_init'd pool accepted %d of %d spawns - 8 would mean it "
                   "inherited the fabricated capacity and wrote through a freed "
                   "pointer", spawned, AME_PT_MAX);
        UT_ASSERTF(pt_field_ptr(&q, PT_F_PX)[0] == 1.0f && q.px[0] == 1.0f,
                   "the spawns must land in THIS pool's inline array");
    }

    UT_CASE("pt_copy refuses a count outside 0..capacity and leaves dst alone");
    {
        ame_particles src, dst;
        pt_init(&src);
        pt_init(&dst);
        uint8_t c0[4] = { 1, 2, 3, 255 }, c1[4] = { 4, 5, 6, 0 };
        UT_ASSERTF(pt_spawn(&src, 1.0f, 0, 0, 0, 0, 0, 1.0f, 1, 0, c0, c1),
                   "spawn into src");
        UT_ASSERTF(pt_spawn(&dst, 7.0f, 0, 0, 0, 0, 0, 1.0f, 1, 0, c0, c1),
                   "spawn into dst");
        /* the value an uninitialised Release stack actually held for a pool in
         * the probe that found this: 465567936 bytes memcpy'd out of a
         * 98328-byte struct, SIGSEGV in Debug -O0 and Release -O3, and ASan
         * memcpy-param-overlap. */
        int bad[4] = { AME_PT_MAX + 1, 116391984, -1, -2147483647 - 1 };
        for (int i = 0; i < 4; i++) {
            src.count = bad[i];
            ame_clear_error();
            UT_ASSERTF(!pt_copy(&dst, &src),
                       "count %d must be refused, not memcpy'd", bad[i]);
            UT_ASSERTF(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT,
                       "count %d refused for the wrong reason: %d (%s)",
                       bad[i], ame_last_error_code(),
                       ame_error_name(ame_last_error_code()));
        }
        src.count = 1;
        UT_ASSERTF(dst.count == 1 && pt_field_ptr(&dst, PT_F_PX)[0] == 7.0f,
                   "four refused copies must leave dst untouched (count %d "
                   "px %.1f)", dst.count, pt_field_ptr(&dst, PT_F_PX)[0]);
        UT_ASSERTF(pt_capacity(&dst) == AME_PT_MAX,
                   "and must not have reallocated it (%d)", pt_capacity(&dst));
        ame_clear_error();
        UT_ASSERTF(pt_copy(&dst, &src), "the same copy with count 1 succeeds");
        UT_ASSERTF(ame_last_error_code() == AME_ERR_OK,
                   "a good copy must not leave an error behind: %d",
                   ame_last_error_code());
        UT_ASSERTF(dst.count == 1 && pt_field_ptr(&dst, PT_F_PX)[0] == 1.0f,
                   "and must actually copy (px %.1f)",
                   pt_field_ptr(&dst, PT_F_PX)[0]);
        /* capacity is the bound, not AME_PT_MAX: a reserved pool may hold more */
        UT_ASSERTF(pt_reserve(&src, 4000), "reserve 4000 on src");
        src.count = 3000;
        UT_ASSERTF(pt_copy(&dst, &src),
                   "count 3000 is inside a 4000 capacity and must be accepted");
        UT_ASSERTF(dst.count == 3000 && pt_capacity(&dst) == 4000,
                   "dst took the source's capacity (count %d cap %d)",
                   dst.count, pt_capacity(&dst));
        src.count = 4001;
        ame_clear_error();
        UT_ASSERTF(!pt_copy(&dst, &src),
                   "count 4001 is outside src's 4000 and must be refused");
        src.count = 0;
        pt_free(&src);
        pt_free(&dst);
    }

    UT_CASE("pt_copy of a pool onto itself is a no-op that returns true");
    {
        ame_particles p;
        pt_init(&p);
        uint8_t c0[4] = { 9, 8, 7, 255 }, c1[4] = { 1, 2, 3, 0 };
        for (int i = 0; i < 3; i++)
            UT_ASSERTF(pt_spawn(&p, (float)i, 0, 0, 0, 0, 0, 1.0f, 1, 0, c0, c1),
                       "spawn %d", i);
        float px1 = pt_field_ptr(&p, PT_F_PX)[1];
        ame_clear_error();
        /* every memcpy in pt_copy would get identical dst and src, which the
         * restrict qualifiers make undefined. Measured: no sanitiser in CI
         * flags it (ASan/UBSan silent, while the same binary's ASan DOES report
         * memcpy-param-overlap for the out-of-range case above), so it is
         * answered explicitly rather than left to the implementation. */
        UT_ASSERTF(pt_copy(&p, &p), "self-copy must return true");
        UT_ASSERTF(ame_last_error_code() == AME_ERR_OK,
                   "self-copy must not set an error: %d (%s)",
                   ame_last_error_code(),
                   ame_error_name(ame_last_error_code()));
        UT_ASSERTF(p.count == 3 && pt_field_ptr(&p, PT_F_PX)[1] == px1,
                   "self-copy must preserve contents (count %d px1 %.1f)",
                   p.count, pt_field_ptr(&p, PT_F_PX)[1]);
    }

    UT_CASE("pt_capacity reports inline, reserved, freed, and NULL");
    {
        ame_particles p;
        pt_init(&p);
        UT_ASSERTF(pt_capacity(&p) == AME_PT_MAX,
                   "an inline pool must report %d, got %d", AME_PT_MAX,
                   pt_capacity(&p));
        UT_ASSERTF(pt_reserve(&p, 4000), "reserve 4000");
        UT_ASSERTF(pt_capacity(&p) == 4000, "a reserved pool must report 4000, "
                   "got %d", pt_capacity(&p));
        pt_free(&p);
        UT_ASSERTF(pt_capacity(&p) == AME_PT_MAX,
                   "after pt_free it is the inline default again, got %d",
                   pt_capacity(&p));
        UT_ASSERTF(pt_capacity(NULL) == 0,
                   "NULL must report 0 rather than dereference, got %d",
                   pt_capacity(NULL));
        /* and it must agree with what pt_spawn actually accepts */
        int spawned = 0;
        uint8_t c0[4] = { 1, 1, 1, 255 }, c1[4] = { 2, 2, 2, 0 };
        while (pt_spawn(&p, 0, 0, 0, 0, 0, 0, 1.0f, 1, 0, c0, c1))
            spawned++;
        UT_ASSERTF(spawned == pt_capacity(&p),
                   "pt_capacity said %d but pt_spawn accepted %d - an app "
                   "bounding its own loop by pt_capacity would be wrong",
                   pt_capacity(&p), spawned);

        UT_ASSERT(!pt_spawn(NULL, 0, 0, 0, 0, 0, 0, 1.0f, 1, 0, c0, c1));
        pt_reset(&p);
        UT_ASSERT(!pt_spawn(&p, 0, 0, 0, 0, 0, 0, 1.0f, 1, 0, NULL, c1));
        UT_ASSERT(!pt_spawn(&p, 0, 0, 0, 0, 0, 0, 1.0f, 1, 0, c0, NULL));
        UT_ASSERT(p.count == 0);
    }


    UT_CASE("NaN/Inf ttl or dt rejected without corrupting pool (#203)");
    {
        ame_particles q;
        pt_init(&q);
        uint8_t c0[4] = { 10, 20, 30, 255 }, c1[4] = { 0, 0, 0, 0 };
        UT_ASSERT(!pt_spawn(&q, 0, 0, 0, 0, 0, 0, NAN, 1.0f, 1.0f, c0, c1));
        UT_ASSERT(!pt_spawn(&q, 0, 0, 0, 0, 0, 0, INFINITY, 1.0f, 1.0f, c0, c1));
        UT_ASSERT(q.count == 0);
        UT_ASSERT(pt_spawn(&q, 1.0f, 2.0f, 3.0f, 0, 0, 0, 1.0f, 1.0f, 1.0f, c0, c1));
        pt_step(&q, NAN, 0, -10.0f, 0, 0.5f);
        pt_step(&q, INFINITY, 0, -10.0f, 0, 0.5f);
        UT_ASSERT(q.count == 1 && q.px[0] == 1.0f && q.py[0] == 2.0f && q.life[0] == 1.0f);
    }

    UT_OK();
    return ut_done("test_particles");
}
