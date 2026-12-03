/* ame-next — audio occlusion raytracer, ported from A-Monogoose-Engine
 * (docs/audio.txt: port the working 2D raytracer; reuse the engine's
 * own geometry raycast; keep the acoustic material model). */
#include "ame/audio_ray.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "ame/ame.h"
#include "ame/geometry.h"

#define AME_AURAY_INLINE 256

typedef struct {
    ame_acoustic_material mat;
    bool set;
} auray_slot;

static ame_acoustic_material g_inline_mat[AME_AURAY_INLINE];
static bool g_inline_set[AME_AURAY_INLINE];
static auray_slot *g_ext;
static int g_ext_cap;

static const ame_acoustic_material *auray_mat_get(int shape) {
    if (shape < 0)
        return NULL;
    if (shape < AME_AURAY_INLINE)
        return g_inline_set[shape] ? &g_inline_mat[shape] : NULL;
    int idx = shape - AME_AURAY_INLINE;
    if (idx < g_ext_cap && g_ext[idx].set)
        return &g_ext[idx].mat;
    return NULL;
}

void ame_audio_ray_reset(void) {
    memset(g_inline_set, 0, sizeof g_inline_set);
    free(g_ext);
    g_ext = NULL;
    g_ext_cap = 0;
}

void ame_audio_ray_material(int shape, const ame_acoustic_material *mat) {
    if (shape < 0 || shape >= AME_GEO_MAX_STATIC_CAP) {
        ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                       "ame_audio_ray_material: shape %d out of range (0..%d)",
                       shape, AME_GEO_MAX_STATIC_CAP - 1);
        ame_log(AME_LOG_WARN,
                "audio_ray: shape %d out of range (0..%d) - material ignored",
                shape, AME_GEO_MAX_STATIC_CAP - 1);
        return;
    }
    if (shape < AME_AURAY_INLINE) {
        if (mat) {
            g_inline_mat[shape] = *mat;
            g_inline_set[shape] = true;
        } else {
            g_inline_set[shape] = false;
        }
        return;
    }
    int idx = shape - AME_AURAY_INLINE;
    if (!mat) {
        if (idx < g_ext_cap)
            g_ext[idx].set = false;
        return;
    }
    if (idx >= g_ext_cap) {
        int max_ext = AME_GEO_MAX_STATIC_CAP - AME_AURAY_INLINE;
        int want = g_ext_cap > 0 ? g_ext_cap : AME_AURAY_INLINE;
        while (want <= idx && want < max_ext)
            want = want <= max_ext / 2 ? want * 2 : max_ext;
        if (want <= idx)
            want = idx + 1;
        auray_slot *grown = realloc(g_ext, sizeof *grown * (size_t)want);
        if (!grown) {
            ame_set_errorf(AME_ERR_OUT_OF_MEMORY,
                           "ame_audio_ray_material: no memory for %d shapes",
                           AME_AURAY_INLINE + want);
            ame_log(AME_LOG_WARN,
                    "audio_ray: no memory for material table (%d shapes)",
                    AME_AURAY_INLINE + want);
            return;
        }
        memset(grown + g_ext_cap, 0,
               sizeof *grown * (size_t)(want - g_ext_cap));
        g_ext = grown;
        g_ext_cap = want;
    }
    g_ext[idx].mat = *mat;
    g_ext[idx].set = true;
}

static float db_to_linear(float db) {
    return powf(10.0f, db / 20.0f);
}

static float ame_auray_clampf(float x, float lo, float hi) {
    return x < lo ? lo : (x > hi ? hi : x);
}

/* constant-power pan from an angle (cos style, as A-Mongoose) */
static void pan_gains(float pan, float *gl, float *gr) {
    float x = 0.5f * (ame_auray_clampf(pan, -1.0f, 1.0f) + 1.0f); /* 0..1 */
    float a = 1.57079632679489661923f * x;                        /* pi/2*x */
    *gl = cosf(a);
    *gr = sinf(a);
}

void ame_audio_spatial_gains(float lx, float ly, float sx, float sy,
                             float min_distance, float max_distance,
                             float *out_l, float *out_r) {
    float dx = sx - lx, dy = sy - ly;
    float dist = sqrtf(dx * dx + dy * dy);
    float min_d = min_distance > 0.0f ? min_distance : 0.1f;
    float max_d = max_distance > min_d ? max_distance : min_d + 1.0f;
    float att = dist <= min_d   ? 1.0f
                : dist >= max_d ? 0.0f
                                : 1.0f - (dist - min_d) / (max_d - min_d);
    float pan = dist > 1e-9f ? dx / dist : 0.0f;
    float gl, gr;
    pan_gains(pan, &gl, &gr);
    *out_l = gl * att;
    *out_r = gr * att;
}

bool ame_audio_ray_compute(const ame_audio_ray_cfg *cfg, float *out_l,
                           float *out_r) {
    if (!cfg || !out_l || !out_r)
        return false;

    /* distance rolloff + pan (the cheap path, then occlusion costs) */
    float gl, gr;
    ame_audio_spatial_gains(cfg->listener[0], cfg->listener[1],
                            cfg->source[0], cfg->source[1],
                            cfg->min_distance, cfg->max_distance, &gl, &gr);

    float dx = cfg->source[0] - cfg->listener[0];
    float dy = cfg->source[1] - cfg->listener[1];
    float dist = sqrtf(dx * dx + dy * dy);

    /* air absorption (dB, linear in distance) */
    float gain = 1.0f;
    if (cfg->air_absorption_db_per_meter > 0.0f)
        gain *= db_to_linear(-cfg->air_absorption_db_per_meter * dist);

    /* occlusion: test the listener->source SEGMENT against every static
     * shape, each shape counted ONCE (like A-Mongoose's raycast-all);
     * every crossing costs its material loss. Pure primitive tests, no
     * world walk needed (nearest-hit marching would re-count a thin
     * wall at entry and exit). */
    float extra_db = 0.0f;
    float one_minus_mono = 1.0f;
    if (dist > 1e-9f) {
        ame_ray r;
        memset(&r, 0, sizeof r);
        r.o[0] = cfg->listener[0];
        r.o[1] = cfg->listener[1];
        r.d[0] = dx / dist;
        r.d[1] = dy / dist;
        r.tmax = dist;
        /* audit fix: candidate shapes come from the broadphase (the
         * segment's AABB) and each is tested EXACTLY by its own kind -
         * spheres were previously occluded by their bounding BOX,
         * over-charging transmission loss near corners */
        ame_aabb seg_box;
        memset(&seg_box, 0, sizeof seg_box);
        {
            float lo[2], hi[2];
            lo[0] = r.o[0] < cfg->source[0] ? r.o[0] : cfg->source[0];
            hi[0] = r.o[0] < cfg->source[0] ? cfg->source[0] : r.o[0];
            lo[1] = r.o[1] < cfg->source[1] ? r.o[1] : cfg->source[1];
            hi[1] = r.o[1] < cfg->source[1] ? cfg->source[1] : r.o[1];
            seg_box.c[0] = 0.5f * (lo[0] + hi[0]);
            seg_box.c[1] = 0.5f * (lo[1] + hi[1]);
            seg_box.h[0] = 0.5f * (hi[0] - lo[0]);
            seg_box.h[1] = 0.5f * (hi[1] - lo[1]);
        }
        /* The broadphase takes the buffer SIZE and returns the TOTAL, so an
         * occlusion pass can no longer silently miss occluders past
         * AME_GEO_MAX_HITS - which would under-charge transmission loss and
         * quietly make a wall permeable. Ask for one count; if the fit-inline
         * guess was too small, ask again with an exact heap buffer. The
         * second call cannot overflow: it is sized from a count taken over the
         * SAME immutable static world (the world is level data, never mutated
         * during play), so it is an exact size, not a guess. Bounded by the
         * world size either way. */
        int inline_cand[AME_GEO_MAX_HITS];
        int *cand = inline_cand;
        int n = ame_geo_overlap_world(seg_box, cand, AME_GEO_MAX_HITS);
        if (n > AME_GEO_MAX_HITS) {
            int *heap = malloc(sizeof *heap * (size_t)n);
            if (heap) {
                int n2 = ame_geo_overlap_world(seg_box, heap, n);
                cand = heap;
                n = n2 < n ? n2 : n;
            }
            else {
                /* Out of memory while widening the set: keep the truncated
                 * one, but SAY SO. A missing occluder makes a wall permeable,
                 * which is a wrong answer, not a slow one. */
                ame_log(AME_LOG_WARN,
                        "audio_ray: %d occluders overlap the segment but only "
                        "%d fit and no memory to widen - transmission loss is "
                        "under-charged for this source", n, AME_GEO_MAX_HITS);
                n = AME_GEO_MAX_HITS;
            }
        }
        ame_hit h;
        for (int ci = 0; ci < n; ci++) {
            int shape = cand[ci];
            if (!ame_geo_ray_shape(shape, r, &h) || h.t >= dist * 0.999f)
                continue; /* not crossed by the segment */
            float add_db = 0.0f, mono = 0.0f;
            const ame_acoustic_material *sm = auray_mat_get(shape);
            if (sm) {
                add_db = sm->transmission_loss_db;
                mono = sm->mono_collapse;
            } else if (cfg->occlusion_db > 0.0f) {
                add_db = cfg->occlusion_db; /* fallback, as A-Mongoose */
                mono = 0.3f;
            }
            extra_db += add_db;
            one_minus_mono *=
                1.0f - ame_auray_clampf(mono, 0.0f, 1.0f);
        }
        if (cand != inline_cand)
            free(cand);
    }
    gain *= db_to_linear(-extra_db);

    /* mono collapse: blend toward the mid signal (occlusion kills
     * stereo width = high-frequency localization cues) */
    float mono_total = 1.0f - one_minus_mono;
    if (mono_total > 0.0001f) {
        float mid = 0.5f * (gl + gr);
        gl += (mid - gl) * mono_total;
        gr += (mid - gr) * mono_total;
    }

    *out_l = gl * gain;
    *out_r = gr * gain;
    return true;
}
