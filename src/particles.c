/* ame-next — particles: batched camera-facing quads, one single pass */
#include "ame/particles.h"

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "ame/error.h"
#include "ame/math.h"
#include "ame/render.h"

/* THE HEAP IS ONE PACKED BLOCK, in the same field order as the struct, so a
 * reserve is a single allocation and a reserve failure cannot leave a pool
 * that is half-heap and half-inline. Offsets are computed from the END of the
 * block backwards so the alignment of each field comes from the field itself
 * (float arrays first, then the two uint8 arrays, then nothing) - no padding
 * guesswork, no per-field malloc. */
typedef struct {
    float    *px, *py, *pz;
    float    *vx, *vy, *vz;
    float    *life, *ttl, *size0, *size1;
    /* c0/c1 are the INLINE fields' shape: one array of 4-byte colours, indexed
     * c0[4*i+k]. Declaring them uint8_t* and stepping by 4*n silently aliased
     * the heap when 4*n was not 4-byte aligned (n=3000: offsets 1000 off), so
     * px/py/pz read back the same value. Alignment is the layout's job here,
     * not the caller's. */
    uint8_t  (*c0)[4], (*c1)[4];
    uint8_t  *base;      /* what was malloc'd */
    size_t    bytes;
} pt_view;

/* THE SIZE OF A PACKED BLOCK for n particles: 10 float arrays then the two
 * 4-byte-per-particle colour arrays. One function, because the reserve has to
 * allocate EXACTLY what the layout will index - an earlier version sized the
 * allocation from a temporary struct whose heap was still NULL, got the inline
 * branch, allocated 0 bytes, and wrote past it (ASan: heap-buffer-overflow on
 * the first spawn into a reserved pool). */
static size_t pt_bytes(int n) {
    size_t un = (size_t)n;
    return 10 * un * sizeof(float) + 2 * 4 * un;
}

static void pt_layout(const ame_particles *p, pt_view *v) {
    if (p->tag == PT_TAG && p->heap && p->cap > 0) {
        size_t n = (size_t)p->cap;
        size_t bytes  = pt_bytes(p->cap);
        uint8_t *base = (uint8_t *)p->heap;
        float *f = (float *)base;
        v->px = f; v->py = f + n; v->pz = f + 2 * n;
        v->vx = f + 3 * n; v->vy = f + 4 * n; v->vz = f + 5 * n;
        v->life = f + 6 * n; v->ttl = f + 7 * n;
        v->size0 = f + 8 * n; v->size1 = f + 9 * n;
        /* computed from the TAIL so the colour arrays are 4-byte aligned: a
         * structure with two uint8_t[4] per particle is exactly 8*n bytes, so
         * this cannot collide with the float region above it. */
        v->c1 = (uint8_t (*)[4])(base + bytes - 4 * n);
        v->c0 = (uint8_t (*)[4])(base + bytes - 8 * n);
        v->base = base;
        v->bytes = bytes;
    } else {
        /* ONE cast, here, with the reason: pt_draw() takes a const pool and
         * only reads, but a single layout function has to serve the readers
         * and the writers. Narrowing that would mean two layout functions
         * that could drift apart - the exact failure this struct exists to
         * avoid - so the const is dropped once, at the boundary. */
        ame_particles *m = (ame_particles *)p;
        v->px = m->px; v->py = m->py; v->pz = m->pz;
        v->vx = m->vx; v->vy = m->vy; v->vz = m->vz;
        v->life = m->life; v->ttl = m->ttl;
        v->size0 = m->size0; v->size1 = m->size1;
        v->c0 = m->c0; v->c1 = m->c1;
        v->base = NULL;
        v->bytes = 0;
    }
}

static int pt_cap(const ame_particles *p) {
    return p->tag == PT_TAG && p->heap && p->cap > 0 ? p->cap : AME_PT_MAX;
}

/* 1M particles is 48 MB of SoA state: refused rather than attempted, the same
 * way text_layout_reserve refuses 65536 elements. */
#define PT_CAP_MAX 1048576

bool pt_reserve(ame_particles *p, int n) {
    if (!p) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT, "pt_reserve: NULL pool");
        return false;
    }
    if (n < 0) {
        ame_set_errorf(AME_ERR_INVALID_ARGUMENT, "pt_reserve: %d is negative",
                       n);
        return false;
    }
    if (n == 0) {                 /* detach: back to the inline arrays */
        if (p->tag == PT_TAG)
            free(p->heap);
        p->heap = NULL;
        p->cap = 0;
        p->tag = 0;
        p->count = 0;
        return true;
    }
    if (n > PT_CAP_MAX) {
        ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                       "pt_reserve: %d particles needs %zu bytes, past the "
                       "%d limit (a bigger scalar array stops being the right "
                       "answer around 20k: below that it is a pool, above it "
                       "is a fill-rate problem)", n,
                       (size_t)n * 48, PT_CAP_MAX);
        return false;
    }
    size_t bytes = pt_bytes(n);
    void *fresh = calloc(1, bytes);
    if (!fresh) {
        ame_set_errorf(AME_ERR_OUT_OF_MEMORY,
                       "pt_reserve: no memory for %d particles (%zu bytes)",
                       n, bytes);
        return false;
    }
    /* free the OLD heap only after the new one exists, and only if we own it */
    if (p->tag == PT_TAG)
        free(p->heap);
    p->heap = fresh;
    p->cap = n;
    p->tag = PT_TAG;
    p->count = 0;                 /* contents are not carried across a reserve */
    return true;
}

void pt_free(ame_particles *p) {
    if (!p)
        return;
    if (p->tag == PT_TAG)
        free(p->heap);
    p->heap = NULL;
    p->cap = 0;
    p->tag = 0;
    p->count = 0;
}

bool pt_copy(ame_particles *dst, const ame_particles *src) {
    if (!dst || !src) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT, "pt_copy: NULL pool");
        return false;
    }
    /* Self-copy: every memcpy below would get identical dst and src, which the
     * restrict qualifiers on memcpy make undefined. It happens to be harmless
     * in practice and no sanitiser in CI flags it (measured: ASan/UBSan silent,
     * while the same binary's ASan DOES report memcpy-param-overlap for the
     * out-of-range case below), so it is answered explicitly rather than left
     * to the implementation. */
    if (dst == src)
        return true;
    pt_view s, d;
    int src_cap = pt_cap(src);
    /* Bound the copy by the SOURCE's capacity before touching dst. Without this
     * the twelve memcpys below size themselves from src->count alone, and a
     * count that never came from pt_spawn/pt_step is copied verbatim:
     * measured with count = 116391984 (a value an uninitialised Release stack
     * actually held for a pool) -> SIGSEGV in Debug -O0 and Release -O3, and
     * ASan memcpy-param-overlap, from a 465567936-byte memcpy out of a
     * 98328-byte struct. count = -1 wraps to (size_t)(-1) * 4 and ASan reports
     * negative-size-param. Refusing here also leaves dst untouched, including
     * its capacity, so a bad copy cannot reallocate the destination. */
    if (src->count < 0 || src->count > src_cap) {
        ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                       "pt_copy: source count %d is outside 0..%d, so the "
                       "pool is corrupt or was never initialised (use "
                       "pt_init before pt_reset/pt_spawn)",
                       src->count, src_cap);
        return false;
    }
    /* dst keeps its own capacity when it already has one that is big enough;
     * otherwise it takes the source's (which may be the inline default) */
    if (pt_cap(dst) < src_cap) {
        if (src->tag == PT_TAG && src->heap) {
            if (!pt_reserve(dst, src_cap))
                return false;
        } else {
            pt_free(dst);        /* fall back to inline: always big enough */
        }
    }
    pt_layout(src, &s);
    pt_layout(dst, &d);
    memcpy(d.px, s.px, sizeof(float) * (size_t)src->count);
    memcpy(d.py, s.py, sizeof(float) * (size_t)src->count);
    memcpy(d.pz, s.pz, sizeof(float) * (size_t)src->count);
    memcpy(d.vx, s.vx, sizeof(float) * (size_t)src->count);
    memcpy(d.vy, s.vy, sizeof(float) * (size_t)src->count);
    memcpy(d.vz, s.vz, sizeof(float) * (size_t)src->count);
    memcpy(d.life, s.life, sizeof(float) * (size_t)src->count);
    memcpy(d.ttl, s.ttl, sizeof(float) * (size_t)src->count);
    memcpy(d.size0, s.size0, sizeof(float) * (size_t)src->count);
    memcpy(d.size1, s.size1, sizeof(float) * (size_t)src->count);
    memcpy(d.c0, s.c0, sizeof(*d.c0) * (size_t)src->count);
    memcpy(d.c1, s.c1, sizeof(*d.c1) * (size_t)src->count);
    dst->count = src->count;
    return true;
}

/* How many particles this pool can hold: the reserved capacity when it owns a
 * heap, AME_PT_MAX otherwise. pt_cap() has always answered this internally but
 * is static, so an app that wanted to bound-check its own count had to
 * replicate the tag/heap/cap gate - i.e. depend on what PT_TAG means. */
int pt_capacity(const ame_particles *p) {
    return p ? pt_cap(p) : 0;
}

const float *pt_field_ptr(const ame_particles *p, pt_field f) {
    if (!p || f < PT_F_PX || f > PT_F_SIZE1)
        return NULL;
    pt_view v;
    pt_layout(p, &v);
    const float *tab[10] = { v.px, v.py, v.pz, v.vx, v.vy, v.vz,
                             v.life, v.ttl, v.size0, v.size1 };
    return tab[f];
}

const uint8_t (*pt_colors(const ame_particles *p, int which))[4] {
    if (!p || (which != 0 && which != 1))
        return NULL;
    pt_view v;
    pt_layout(p, &v);
    return which ? (const uint8_t (*)[4])v.c1 : (const uint8_t (*)[4])v.c0;
}

/* The INITIALISER, and the only safe way to start a pool that was not
 * zero-initialised at its declaration. Reads nothing, so it is defined
 * behaviour on any memory - unlike pt_reset(), which must read p->tag to tell
 * "owns a heap" from "owns nothing" and therefore needs a defined pool.
 *
 * `ame_particles p = { 0 };` and `memset(&p, 0, sizeof p);` are equivalent and
 * both fine; this exists so the 98 KB struct has one obvious entry point and so
 * the contract is in the header rather than in a comment at each call site.
 * Does NOT free a heap the pool already owns - that is pt_free(). */
void pt_init(ame_particles *p) {
    if (!p)
        return;
    memset(p, 0, sizeof *p);
}

void pt_reset(ame_particles *p) {
    /* PRECONDITION: p is already defined - pt_init()'d, zero-initialised
     * (`ame_particles p = { 0 };` or a memset), or previously passed through
     * pt_reset()/pt_free(). pt_reset is NOT an initialiser and cannot be one:
     * the branch below reads p->tag to decide, and reading an indeterminate
     * value is undefined behaviour that no amount of cleverness in this
     * function can define away.
     *
     * Why that matters concretely. ame_particles is 98 KB with tag/heap/cap in
     * its TAIL, so two pools declared at the same frame depth put their tag
     * words in the SAME stack slot. Measured at -O0: a prior pool that was
     * pt_reserve()'d and not pt_free()'d leaves tag == PT_TAG plus a live
     * pointer there, the next pool's pt_reset() takes the branch below, skips
     * the memset, and the new pool silently inherits the old one's heap block
     * and capacity - 8 of 2048 spawns accepted, written through the inherited
     * pointer instead of its own inline arrays. Freeing the first pool first
     * (the control) gives 2048 of 2048. Use pt_init() to start a pool.
     *
     * Given a DEFINED pool the behaviour is unchanged and is what the tests
     * assert: if the tag is not ours the pool owns no heap, so zeroing the
     * whole struct is free and harmless; if the tag IS ours the pool owns a
     * heap and emptying must not free it (pt_free does that), so only count is
     * reset. */
    if (p->tag != PT_TAG)
        memset(p, 0, sizeof *p);
    p->count = 0;
}

bool pt_spawn(ame_particles *p, float x, float y, float z,
              float vx, float vy, float vz, float ttl,
              float size0, float size1,
              const uint8_t col0[4], const uint8_t col1[4]) {
    if (!p || !col0 || !col1) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT, "pt_spawn: NULL argument");
        return false;
    }
    /* the cap is the pool's, not the header's: pt_cap() answers inline-vs-heap
     * in one place, so the two storage layouts cannot disagree about full */
    if (p->count >= pt_cap(p) || !(ttl > 0.0f) || !isfinite(ttl))
        return false; /* drop: visible, never a silent overflow */
    int i = p->count++;
    pt_view v;
    pt_layout(p, &v);
    v.px[i] = x; v.py[i] = y; v.pz[i] = z;
    v.vx[i] = vx; v.vy[i] = vy; v.vz[i] = vz;
    v.life[i] = ttl;
    v.ttl[i] = ttl;
    v.size0[i] = size0;
    v.size1[i] = size1;
    memcpy(v.c0[i], col0, 4);
    memcpy(v.c1[i], col1, 4);
    return true;
}

void pt_step(ame_particles *p, float dt,
             float gx, float gy, float gz, float drag) {
    if (!p || !(dt > 0.0f) || !isfinite(dt))
        return;
    float keep = 1.0f - drag * dt;
    if (keep < 0.0f)
        keep = 0.0f;
    pt_view v;
    pt_layout(p, &v);
    for (int i = 0; i < p->count; ) {
        v.vx[i] = v.vx[i] * keep + gx * dt;
        v.vy[i] = v.vy[i] * keep + gy * dt;
        v.vz[i] = v.vz[i] * keep + gz * dt;
        v.px[i] += v.vx[i] * dt;
        v.py[i] += v.vy[i] * dt;
        v.pz[i] += v.vz[i] * dt;
        v.life[i] -= dt;
        if (v.life[i] <= 0.0f) {
            /* swap-with-last: the pool stays dense; per-particle update
             * is independent, so removal order cannot change behavior */
            int last = --p->count;
            if (i != last) {
                v.px[i] = v.px[last]; v.py[i] = v.py[last];
                v.pz[i] = v.pz[last];
                v.vx[i] = v.vx[last]; v.vy[i] = v.vy[last];
                v.vz[i] = v.vz[last];
                v.life[i] = v.life[last]; v.ttl[i] = v.ttl[last];
                v.size0[i] = v.size0[last]; v.size1[i] = v.size1[last];
                memcpy(v.c0[i], v.c0[last], 4);
                memcpy(v.c1[i], v.c1[last], 4);
            }
            continue; /* re-visit the swapped-in particle at index i */
        }
        i++;
    }
}

int pt_draw(const ame_particles *p, const ame_camera *cam,
            int tex, float layer) {
    if (!p || !cam
        || (cam->kind != AME_CAM_ORTHO2D && cam->kind != AME_CAM_PERSP3D)) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "pt_draw: NULL pool or invalid camera");
        return 0;
    }
    if (p->count < 0 || p->count > pt_cap(p)) {
        ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                       "pt_draw: pool count %d outside 0..%d",
                       p->count, pt_cap(p));
        return 0;
    }
    if (p->count == 0)
        return 0;

    /* Billboard basis from the camera (right/up in world space).
     * ORTHO2D always faces -Z in XY; look/up are unused by 2D cameras.
     * PERSP3D mirrors ame_m4_look_at(): when cam->up is zero or parallel
     * to forward (including along +/-X), pick an orthogonal fallback up
     * axis before computing right/up so billboards never collapse. */
    ame_v3 r, u;
    if (cam->kind == AME_CAM_ORTHO2D) {
        r = ame_v3_(1, 0, 0);
        u = ame_v3_(0, 1, 0);
    } else {
        ame_v3 diff = ame_v3_sub(cam->look, cam->pos);
        if (ame_v3_len(diff) <= 1e-12f) {
            ame_set_error(AME_ERR_INVALID_ARGUMENT,
                          "pt_draw: perspective camera requires look != pos");
            return 0;
        }
        ame_v3 f = ame_v3_norm(diff);
        ame_v3 up = cam->up;
        ame_v3 cr = ame_v3_cross(f, up);
        if (cr.x * cr.x + cr.y * cr.y + cr.z * cr.z < 1e-8f) {
            up = fabsf(f.z) < 0.9f ? ame_v3_(0, 0, 1) : ame_v3_(0, 1, 0);
            cr = ame_v3_cross(f, up);
        }
        r = ame_v3_norm(cr);
        u = ame_v3_cross(r, f);
    }

    pt_view v;
    pt_layout(p, &v);
    int drawn = 0;
    for (int i = 0; i < p->count; i++) {
        float age = v.ttl[i] > 0.0f ? (1.0f - v.life[i] / v.ttl[i]) : 1.0f;
        if (age < 0.0f)
            age = 0.0f;
        float size = v.size0[i] + (v.size1[i] - v.size0[i]) * age;
        float tint[4];
        for (int k = 0; k < 4; k++)
            tint[k] = ((float)v.c0[i][k]
                       + ((float)v.c1[i][k] - (float)v.c0[i][k]) * age)
                      / 255.0f;
        float h = size * 0.5f;
        ame_v3 c = ame_v3_(v.px[i], v.py[i], v.pz[i]);
        ame_v3 ro = ame_v3_scale(r, h), uo = ame_v3_scale(u, h);
        ame_v3 a = ame_v3_sub(c, ame_v3_add(ro, uo)); /* left-bottom  */
        ame_v3 b = ame_v3_add(c, ame_v3_sub(ro, uo)); /* right-bottom */
        ame_v3 d = ame_v3_add(c, ame_v3_add(ro, uo)); /* right-top    */
        ame_v3 e = ame_v3_add(c, ame_v3_sub(uo, ro)); /* left-top     */
        ame_rp_quad q;
        q.tex = tex;
        q.p0[0] = a.x; q.p0[1] = a.y; q.p0[2] = a.z;
        q.p1[0] = b.x; q.p1[1] = b.y; q.p1[2] = b.z;
        q.p2[0] = d.x; q.p2[1] = d.y; q.p2[2] = d.z;
        q.p3[0] = e.x; q.p3[1] = e.y; q.p3[2] = e.z;
        q.u0 = 0; q.v0 = 0; q.u1 = 1; q.v1 = 1;
        q.tint[0] = tint[0]; q.tint[1] = tint[1];
        q.tint[2] = tint[2]; q.tint[3] = tint[3];
        q.layer = layer;
        ame_clear_error();
        rp_push_quad(&q);
        if (ame_last_error_code() != AME_ERR_OK)
            break;
        drawn++;
    }
    return drawn;
}
