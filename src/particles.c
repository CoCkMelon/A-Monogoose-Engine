/* ame-next — particles: batched camera-facing quads, one single pass */
#include "ame/particles.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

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
    pt_view s, d;
    int src_cap = pt_cap(src);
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

void pt_reset(ame_particles *p) {
    /* pt_reset IS THE INITIALISER, because that is how it is used: apps (and
     * tests/test_particles.c) write `ame_particles p; pt_reset(&p);` on an
     * UNINITIALISED struct. Before the pool could be reserved that was
     * complete - count was the only field that mattered. Now heap/cap/tag
     * exist, and leaving them as stack garbage would make pt_cap() depend on
     * whatever was in that memory (it compares tag against PT_TAG, so a
     * lucky stack could route spawns through a garbage pointer).
     *
     * So: if the tag is not ours, this is a pool that was never reserved and
     * has never been touched - initialise the whole struct, which is defined
     * behaviour for every caller and costs nothing for a pool that is already
     * in use. If the tag IS ours the pool owns a heap, and emptying must not
     * free it (pt_free does that), so only count is reset. */
    if (p->tag != PT_TAG)
        memset(p, 0, sizeof *p);
    p->count = 0;
}

bool pt_spawn(ame_particles *p, float x, float y, float z,
              float vx, float vy, float vz, float ttl,
              float size0, float size1,
              const uint8_t col0[4], const uint8_t col1[4]) {
    /* the cap is the pool's, not the header's: pt_cap() answers inline-vs-heap
     * in one place, so the two storage layouts cannot disagree about full */
    if (p->count >= pt_cap(p) || ttl <= 0.0f)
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
    if (dt <= 0.0f)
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
    /* billboard basis from the camera (right/up in world space).
     * audit fix: looking straight down/up makes f PARALLEL to up ->
     * cross = 0 -> every billboard degenerates to a point (particles
     * silently vanish). Fall back to a world axis. */
    ame_v3 f = ame_v3_norm(ame_v3_sub(cam->look, cam->pos));
    ame_v3 cr = ame_v3_cross(f, cam->up);
    if (cr.x * cr.x + cr.y * cr.y + cr.z * cr.z < 1e-8f)
        cr = ame_v3_(1, 0, 0);
    ame_v3 r = ame_v3_norm(cr);
    ame_v3 u = ame_v3_cross(r, f);
    pt_view v;
    pt_layout(p, &v);
    int drawn = 0;
    for (int i = 0; i < p->count; i++) {
        float age = 1.0f - v.life[i] / v.ttl[i]; /* 0 spawn .. 1 death */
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
        rp_push_quad(&q);
        drawn++;
    }
    return drawn;
}
