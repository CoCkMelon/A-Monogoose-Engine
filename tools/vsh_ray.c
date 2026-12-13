/* vsh_ray.c - ground-truth area-light raytracer vs ame_vshadow_field.
 *
 * Purpose (user directive): "implement raytracer to compare
 * implementation with what soft shadow should look like". For each
 * scene we compute, on the same receiver grid:
 *   truth:  fraction of the light DISK visible at each sample (exact
 *           soft shadow for a directional light of angular radius
 *           theta = the game's penumbra slope), by ray-casting
 *           stratified disk samples at the casters;
 *   vsh:    ame_vshadow_field() for the same casters/light;
 *   diff:   |truth - vsh| x4.
 * Scenes: the cursor cone (the fan caster the game uses today, plus a
 * fan+tip variant) and the memory_game card grid at contact height.
 */
#include "ame/vshadow.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

/* ame_set_error stub: standalone tool, not linked against the engine */
void ame_set_error(ame_error_code code, const char *msg)
{
    (void)code;
    (void)msg;
}

typedef struct { float v[3][3]; } tri;
static tri tris[512];
static int ntris;
static void push(const float a[3], const float b[3], const float c[3])
{
    memcpy(tris[ntris].v[0], a, 12); memcpy(tris[ntris].v[1], b, 12);
    memcpy(tris[ntris].v[2], c, 12); ntris++;
}

/* Moller-Trumbore any-hit (double sided, like the game's set_cull(false)) */
static int hit(const float o[3], const float d[3])
{
    for (int i = 0; i < ntris; i++) {
        const float *A = tris[i].v[0], *B = tris[i].v[1], *C = tris[i].v[2];
        float e1[3] = { B[0]-A[0], B[1]-A[1], B[2]-A[2] };
        float e2[3] = { C[0]-A[0], C[1]-A[1], C[2]-A[2] };
        float p[3] = { d[1]*e2[2]-d[2]*e2[1], d[2]*e2[0]-d[0]*e2[2],
                       d[0]*e2[1]-d[1]*e2[0] };
        float det = e1[0]*p[0] + e1[1]*p[1] + e1[2]*p[2];
        if (det > -1e-9f && det < 1e-9f) continue;
        float inv = 1.0f / det;
        float t[3] = { o[0]-A[0], o[1]-A[1], o[2]-A[2] };
        float u = (t[0]*p[0]+t[1]*p[1]+t[2]*p[2]) * inv;
        if (u < -1e-6f || u > 1.0f+1e-6f) continue;
        float q[3] = { t[1]*e1[2]-t[2]*e1[1], t[2]*e1[0]-t[0]*e1[2],
                       t[0]*e1[1]-t[1]*e1[0] };
        float v = (d[0]*q[0]+d[1]*q[1]+d[2]*q[2]) * inv;
        if (v < -1e-6f || u + v > 1.0f+1e-6f) continue;
        float tt = (e2[0]*q[0]+e2[1]*q[1]+e2[2]*q[2]) * inv;
        if (tt > 1e-4f) return 1;
    }
    return 0;
}

static float frand(unsigned *s)
{
    *s = *s * 1664525u + 1013904223u;
    return (float)(*s >> 8) / 16777216.0f;
}

/* exact-ish coverage: fraction of the light disk (angular radius th)
 * visible from p. dir = light TRAVEL direction (game convention). */
static float cover(const float p[3], const float dir[3], float th, int ns,
                   unsigned seed)
{
    float L[3] = { -dir[0], -dir[1], -dir[2] };
    float n = sqrtf(L[0]*L[0]+L[1]*L[1]+L[2]*L[2]);
    L[0] /= n; L[1] /= n; L[2] /= n;
    float up[3] = { 0, 1, 0 }, e1[3], e2[3];
    if (fabsf(L[1]) > 0.9f) { up[0] = 1; up[1] = 0; up[2] = 0; }
    e1[0] = up[1]*L[2]-up[2]*L[1]; e1[1] = up[2]*L[0]-up[0]*L[2];
    e1[2] = up[0]*L[1]-up[1]*L[0];
    n = sqrtf(e1[0]*e1[0]+e1[1]*e1[1]+e1[2]*e1[2]);
    e1[0] /= n; e1[1] /= n; e1[2] /= n;
    e2[0] = L[1]*e1[2]-L[2]*e1[1]; e2[1] = L[2]*e1[0]-L[0]*e1[2];
    e2[2] = L[0]*e1[1]-L[1]*e1[0];
    float rot = frand(&seed) * 6.2831853f;
    int seen = 0;
    for (int i = 0; i < ns; i++) {
        float r = sqrtf((i + 0.5f) / (float)ns) * th;
        float a = (float)i * 2.39996323f + rot;
        float u = cosf(a) * r, v = sinf(a) * r;
        float d[3] = { L[0]+e1[0]*u+e2[0]*v, L[1]+e1[1]*u+e2[1]*v,
                       L[2]+e1[2]*u+e2[2]*v };
        n = sqrtf(d[0]*d[0]+d[1]*d[1]+d[2]*d[2]);
        d[0] /= n; d[1] /= n; d[2] /= n;
        if (!hit(p, d)) seen++;
    }
    return (float)seen / (float)ns;
}

static void pgm(const char *path, int w, int h, const uint8_t *px)
{
    FILE *f = fopen(path, "wb");
    fprintf(f, "P5\n%d %d\n255\n", w, h);
    fwrite(px, 1, (size_t)w * h, f);
    fclose(f);
    printf("  wrote %s\n", path);
}

static const float KEY[3] = { -0.35f, -0.9f, -0.25f };
static const float TH = 0.13f; /* the game's key-light slope */

static void ring_pt(float o[3], const float c[3], float r, int k, int n)
{
    float a = (float)k * (6.2831853f / (float)n);
    o[0] = c[0] + cosf(a) * r; o[1] = c[1]; o[2] = c[2] + sinf(a) * r;
}

static void compare(const char *tag, int res, float half, int truth_kind,
                    int vsh_kind, int ns)
{
    ntris = 0;
    /* scene geometry (shared by truth) */
    float apex[3] = { 0, 0.02f, 0 }, bc[3] = { 0, 0.32f, 0 };
    const float R = 0.09f;
    float rp8[8][3];
    for (int k = 0; k < 8; k++) ring_pt(rp8[k], bc, R, k, 8);
    if (truth_kind == 0) { /* solid cone: side surface */
        for (int k = 0; k < 8; k++)
            push(apex, rp8[k], rp8[(k + 1) % 8]);
    } else { /* card grid at contact height (memory_game layout) */
        for (int c = 0; c < 16; c++) {
            float x = -2.2875f + (c % 4) * 1.25f, z = -2.2875f + (c / 4) * 1.25f;
            float p[4][3] = { { x, 0.005f, z }, { x + 1, 0.005f, z },
                              { x + 1, 0.005f, z + 1 }, { x, 0.005f, z + 1 } };
            push(p[0], p[3], p[2]); push(p[0], p[2], p[1]);
        }
    }

    /* --- ground truth on the field grid ---------------------------- */
    static uint8_t T[512 * 512], V[512 * 512], D[512 * 512];
    float du = 2.0f * half / res;
    for (int j = 0; j < res; j++) {
        float v = -half + ((float)j + 0.5f) * du;
        for (int i = 0; i < res; i++) {
            float u = -half + ((float)i + 0.5f) * du;
            float p[3] = { u, 0.0f, -v }; /* basis: bu=+X, bv=-Z */
            unsigned s = (unsigned)(i * 73856093u ^ j * 19349663u);
            T[j * res + i] = (uint8_t)((1.0f - cover(p, KEY, TH, ns, s)) * 255.0f + 0.5f);
        }
    }

    /* --- vshadow: same casters through the module ------------------ */
    ame_vshadow *vs = ame_vshadow_create();
    float o[3] = { 0, 0, 0 }, up[3] = { 0, 1, 0 };
    ame_vshadow_receiver(vs, o, up);
    ame_vshadow_light_dir(vs, KEY, TH);
    ame_vshadow_set_cull(vs, false);
    if (vsh_kind == 0) { /* the game's fan caster */
        for (int k = 0; k < 8; k++)
            ame_vshadow_add_tri(vs, bc, rp8[k], rp8[(k + 1) % 8]);
    } else if (vsh_kind == 1) { /* fan + a small disc at the tip */
        for (int k = 0; k < 8; k++)
            ame_vshadow_add_tri(vs, bc, rp8[k], rp8[(k + 1) % 8]);
        float tp[8][3];
        for (int k = 0; k < 8; k++) ring_pt(tp[k], apex, 0.04f, k, 8);
        for (int k = 0; k < 8; k++)
            ame_vshadow_add_tri(vs, apex, tp[k], tp[(k + 1) % 8]);
    } else if (vsh_kind == 3) { /* closed cone: 8 sides + 8 cap */
        for (int k = 0; k < 8; k++)
            ame_vshadow_add_tri(vs, apex, rp8[k], rp8[(k + 1) % 8]);
        for (int k = 0; k < 8; k++)
            ame_vshadow_add_tri(vs, bc, rp8[(k + 1) % 8], rp8[k]);
    } else { /* card grid */
        for (int c = 0; c < 16; c++) {
            float x = -2.2875f + (c % 4) * 1.25f, z = -2.2875f + (c / 4) * 1.25f;
            float p[4][3] = { { x, 0.005f, z }, { x + 1, 0.005f, z },
                              { x + 1, 0.005f, z + 1 }, { x, 0.005f, z + 1 } };
            ame_vshadow_add_tri(vs, p[0], p[3], p[2]);
            ame_vshadow_add_tri(vs, p[0], p[2], p[1]);
        }
    }
    if (!ame_vshadow_build(vs) ||
        !ame_vshadow_field(vs, res, res, half, half, o, V)) {
        printf("vshadow failed\n"); exit(1);
    }
    ame_vshadow_destroy(vs);

    double sae = 0; int mae = 0;
    for (int i = 0; i < res * res; i++) {
        int d = abs((int)T[i] - (int)V[i]);
        sae += d; if (d > mae) mae = d;
        D[i] = (uint8_t)(d * 4 > 255 ? 255 : d * 4);
    }
    printf("%s: mean|err| %.2f/255  max %d  (%d^2, half %.2f, %d samples)\n",
           tag, sae / (res * res), mae, res, half, ns);
    char name[128];
    snprintf(name, sizeof name, "ray_%s_truth.pgm", tag); pgm(name, res, res, T);
    snprintf(name, sizeof name, "ray_%s_vsh.pgm", tag);   pgm(name, res, res, V);
    snprintf(name, sizeof name, "ray_%s_diff.pgm", tag);  pgm(name, res, res, D);
}

/* Build & run (from the repo root):
 *   gcc -O2 -DAME_3D -Iinclude tools/vsh_ray.c src/vshadow.c -lm -o vsh_ray
 *   ./vsh_ray        # writes ray_<scene>_{truth,vsh,diff}.pgm + console error
 * Scenes: cone_fan/cone_tip/cone_closed (cursor cone casters) and cards
 * (the memory_game card grid). The ground truth brute-forces the light
 * disk with 64 stratified samples per pixel; "vsh" is ame_vshadow_field
 * over the same scene; the metrics are mean/max |truth - vsh| in 0..255
 * (SHADOW coverage: 255 = fully in shadow).
 */
int main(void)
{
    compare("cone_fan", 384, 0.75f, 0, 0, 64);
    compare("cone_tip", 384, 0.75f, 0, 1, 64);
    compare("cone_closed", 384, 0.75f, 0, 3, 64);
    compare("cards", 256, 3.0f, 1, 2, 64);
    return 0;
}
