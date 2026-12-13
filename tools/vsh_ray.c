/* ame-next - tools/vsh_ray.c: ray-traced ground truth for vshadow.
 *
 * Renders dense area-light soft shadows by brute force and diffs them
 * against ame_vshadow_field over the SAME scene, so the module's
 * silhouette rule and its per-texel travel width can be measured
 * instead of eyeballed. DETERMINISTIC: the light disk is sampled with
 * ONE fixed golden-angle spiral shared by every pixel - no jitter, no
 * RNG - so two runs print byte-identical numbers and diffs.
 *
 * Scenes:
 *   cone_fan / cone_tip   regression references (the retired casters)
 *   cone_closed           the game's cursor cone on the table
 *   cone_on_card          the same cone on a TILTED card face (45 deg)
 *   card_lift             one flat + one lifted card on the table
 *   cards                 the memory_game card grid on the table
 *
 * The ground truth brute-forces the light disk with NS fixed stratified
 * samples per pixel; "vsh" is ame_vshadow_field over the same scene;
 * the metrics are mean/max |truth - vsh| in 0..255 (SHADOW coverage:
 * 255 = fully in shadow).
 *
 * Build & run (from the repo root):
 *   gcc -O2 -DAME_3D -Iinclude tools/vsh_ray.c src/vshadow.c -lm -o vsh_ray
 *   ./vsh_ray        # writes ray_<scene>_{truth,vsh,diff}.pgm + console error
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

#define MAXT 64
static float tri[MAXT][9];
static int ntris;

static void push(const float a[3], const float b[3], const float c[3])
{
    if (ntris >= MAXT)
        return;
    memcpy(tri[ntris], a, 12);
    memcpy(tri[ntris] + 3, b, 12);
    memcpy(tri[ntris] + 6, c, 12);
    ntris++;
}

/* Moller-Trumbore any-hit */
static int hit(const float p[3], const float d[3])
{
    for (int t = 0; t < ntris; t++) {
        const float *v0 = tri[t], *v1 = tri[t] + 3, *v2 = tri[t] + 6;
        float e1[3] = { v1[0]-v0[0], v1[1]-v0[1], v1[2]-v0[2] };
        float e2[3] = { v2[0]-v0[0], v2[1]-v0[1], v2[2]-v0[2] };
        float q[3] = { d[1]*e2[2]-d[2]*e2[1], d[2]*e2[0]-d[0]*e2[2],
                       d[0]*e2[1]-d[1]*e2[0] };
        float det = e1[0]*q[0]+e1[1]*q[1]+e1[2]*q[2];
        if (det > -1e-9f && det < 1e-9f) continue;
        float inv = 1.0f / det;
        float s[3] = { p[0]-v0[0], p[1]-v0[1], p[2]-v0[2] };
        float u = (s[0]*q[0]+s[1]*q[1]+s[2]*q[2]) * inv;
        if (u < -1e-6f || u > 1.0f+1e-6f) continue;
        float r[3] = { s[1]*e1[2]-s[2]*e1[1], s[2]*e1[0]-s[0]*e1[2],
                       s[0]*e1[1]-s[1]*e1[0] };
        float v = (d[0]*r[0]+d[1]*r[1]+d[2]*r[2]) * inv;
        if (v < -1e-6f || u + v > 1.0f+1e-6f) continue;
        float tt = (e2[0]*r[0]+e2[1]*r[1]+e2[2]*r[2]) * inv;
        if (tt > 1e-4f) return 1;
    }
    return 0;
}

/* exact-ish coverage: fraction of the light disk (angular radius th)
 * visible from p. dir = light TRAVEL direction (game convention).
 * ONE fixed golden-angle spiral for every pixel - deterministic, no
 * jitter, no RNG. */
#define DISK_SAMPLES 256
static float cover(const float p[3], const float dir[3], float th)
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
    int seen = 0;
    for (int i = 0; i < DISK_SAMPLES; i++) {
        float r = sqrtf((i + 0.5f) / (float)DISK_SAMPLES) * th;
        float a = (float)i * 2.39996323f;
        float u = cosf(a) * r, v = sinf(a) * r;
        float d[3] = { L[0]+e1[0]*u+e2[0]*v, L[1]+e1[1]*u+e2[1]*v,
                       L[2]+e1[2]*u+e2[2]*v };
        n = sqrtf(d[0]*d[0]+d[1]*d[1]+d[2]*d[2]);
        d[0] /= n; d[1] /= n; d[2] /= n;
        if (!hit(p, d)) seen++;
    }
    return (float)seen / (float)DISK_SAMPLES;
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

static void add_card(float cx, float cy, float cz)
{
    float hw = 0.5f, hh = 0.5f;
    float p[4][3] = { { cx - hw, cy, cz - hh }, { cx + hw, cy, cz - hh },
                      { cx + hw, cy, cz + hh }, { cx - hw, cy, cz + hh } };
    push(p[0], p[3], p[2]); push(p[0], p[2], p[1]);
}

static void add_cone(int mode, float ax, float ay, float az,
                     float bx, float by, float bz, float r)
{
    /* mode 0 = base fan, 1 = fan + tip disc, 2 = closed shell */
    float apex[3] = { ax, ay, az }, bc[3] = { bx, by, bz };
    float rp8[8][3];
    for (int k = 0; k < 8; k++) ring_pt(rp8[k], bc, r, k, 8);
    if (mode == 2) {
        for (int k = 0; k < 8; k++)
            push(apex, rp8[k], rp8[(k + 1) % 8]);
        for (int k = 0; k < 8; k++)
            push(bc, rp8[(k + 1) % 8], rp8[k]);
    } else {
        for (int k = 0; k < 8; k++)
            push(bc, rp8[k], rp8[(k + 1) % 8]);
    }
    if (mode == 1) {
        float tp[8][3];
        for (int k = 0; k < 8; k++) ring_pt(tp[k], apex, 0.04f, k, 8);
        for (int k = 0; k < 8; k++)
            push(apex, tp[k], tp[(k + 1) % 8]);
    }
}

/* scene + receiver builder: fills the truth caster soup and configures
 * the vshadow instance identically. Returns the receiver basis via the
 * module's own ame_vshadow_basis() - the single source of truth. */
static ame_vshadow *scene(int kind, float rp[3], float rn[3])
{
    ntris = 0;
    switch (kind) {
    case 0: /* cone_fan: the retired base-fan caster */
    case 1: /* cone_tip: fan + tip disc (also retired) */
    case 2: /* cone_closed: the game's caster, table receiver */
        add_cone(2, 0, 0.02f, 0, 0, 0.32f, 0, 0.09f);
        rp[0] = 0; rp[1] = 0; rp[2] = 0;
        rn[0] = 0; rn[1] = 1; rn[2] = 0;
        break;
    case 3: /* cone_on_card: same cone, TILTED card-face receiver */
        add_cone(2, 0, 0.02f, 0, 0, 0.32f, 0, 0.09f);
        rp[0] = 0; rp[1] = -0.05f; rp[2] = 0.02f;
        rn[0] = 0; rn[1] = 0.70710678f; rn[2] = 0.70710678f;
        break;
    case 4: /* card_lift: flat + lifted card, table receiver */
        add_card(-0.75f, 0.005f, 0);
        add_card(0.75f, 0.35f, 0);
        rp[0] = 0; rp[1] = 0; rp[2] = 0;
        rn[0] = 0; rn[1] = 1; rn[2] = 0;
        break;
    default: { /* cards: the memory_game grid (corner convention) */
        for (int c = 0; c < 16; c++) {
            float x = -2.2875f + (c % 4) * 1.25f;
            float z = -2.2875f + (c / 4) * 1.25f;
            add_card(x + 0.5f, 0.005f, z + 0.5f);
        }
        rp[0] = 0; rp[1] = 0; rp[2] = 0;
        rn[0] = 0; rn[1] = 1; rn[2] = 0;
        break;
    }
    }

    ame_vshadow *vs = ame_vshadow_create();
    ame_vshadow_receiver(vs, rp, rn);
    ame_vshadow_light_dir(vs, KEY, TH);
    ame_vshadow_set_cull(vs, false);
    if (kind == 0 || kind == 1) {
        float apex[3] = { 0, 0.02f, 0 }, bc[3] = { 0, 0.32f, 0 };
        float rp8[8][3];
        for (int k = 0; k < 8; k++) ring_pt(rp8[k], bc, 0.09f, k, 8);
        for (int k = 0; k < 8; k++)
            ame_vshadow_add_tri(vs, bc, rp8[k], rp8[(k + 1) % 8]);
        if (kind == 1) {
            float tp[8][3];
            for (int k = 0; k < 8; k++) ring_pt(tp[k], apex, 0.04f, k, 8);
            for (int k = 0; k < 8; k++)
                ame_vshadow_add_tri(vs, apex, tp[k], tp[(k + 1) % 8]);
        }
    } else if (kind == 2 || kind == 3) {
        float apex[3] = { 0, 0.02f, 0 }, bc[3] = { 0, 0.32f, 0 };
        float rp8[8][3];
        for (int k = 0; k < 8; k++) ring_pt(rp8[k], bc, 0.09f, k, 8);
        for (int k = 0; k < 8; k++)
            ame_vshadow_add_tri(vs, apex, rp8[k], rp8[(k + 1) % 8]);
        for (int k = 0; k < 8; k++)
            ame_vshadow_add_tri(vs, bc, rp8[(k + 1) % 8], rp8[k]);
    } else if (kind == 4) {
        float p[4][3];
        for (int c = 0; c < 2; c++) {
            float cx = c == 0 ? -0.75f : 0.75f;
            float cy = c == 0 ? 0.005f : 0.35f;
            p[0][0] = cx - 0.5f; p[0][1] = cy; p[0][2] = -0.5f;
            p[1][0] = cx + 0.5f; p[1][1] = cy; p[1][2] = -0.5f;
            p[2][0] = cx + 0.5f; p[2][1] = cy; p[2][2] = 0.5f;
            p[3][0] = cx - 0.5f; p[3][1] = cy; p[3][2] = 0.5f;
            ame_vshadow_add_tri(vs, p[0], p[3], p[2]);
            ame_vshadow_add_tri(vs, p[0], p[2], p[1]);
        }
    } else {
        for (int c = 0; c < 16; c++) {
            float x = -2.2875f + (c % 4) * 1.25f, z = -2.2875f + (c / 4) * 1.25f;
            float p[4][3] = { { x, 0.005f, z }, { x + 1, 0.005f, z },
                              { x + 1, 0.005f, z + 1 }, { x, 0.005f, z + 1 } };
            ame_vshadow_add_tri(vs, p[0], p[3], p[2]);
            ame_vshadow_add_tri(vs, p[0], p[2], p[1]);
        }
    }
    return vs;
}

static void compare(const char *tag, int kind, int res, float half)
{
    static uint8_t T[512 * 512], V[512 * 512], D[512 * 512];
    float rp[3], rn[3], bu[3], bv[3];
    ame_vshadow *vs = scene(kind, rp, rn);
    ame_vshadow_basis(vs, bu, bv);

    /* --- ground truth on the receiver grid ------------------------- */
    float du = 2.0f * half / res;
    for (int j = 0; j < res; j++) {
        float v = -half + ((float)j + 0.5f) * du;
        for (int i = 0; i < res; i++) {
            float u = -half + ((float)i + 0.5f) * du;
            float p[3] = { rp[0] + bu[0]*u + bv[0]*v,
                           rp[1] + bu[1]*u + bv[1]*v,
                           rp[2] + bu[2]*u + bv[2]*v };
            T[j * res + i] =
                (uint8_t)((1.0f - cover(p, KEY, TH)) * 255.0f + 0.5f);
        }
    }

    /* --- vshadow: same casters through the module ------------------ */
    if (!ame_vshadow_build(vs) ||
        !ame_vshadow_field(vs, res, res, half, half, rp, V)) {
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
           tag, sae / (res * res), mae, res, half, DISK_SAMPLES);
    char name[128];
    snprintf(name, sizeof name, "ray_%s_truth.pgm", tag); pgm(name, res, res, T);
    snprintf(name, sizeof name, "ray_%s_vsh.pgm", tag);   pgm(name, res, res, V);
    snprintf(name, sizeof name, "ray_%s_diff.pgm", tag);  pgm(name, res, res, D);
}

int main(void)
{
    compare("cone_fan", 0, 384, 0.75f);
    compare("cone_tip", 1, 384, 0.75f);
    compare("cone_closed", 2, 384, 0.75f);
    compare("cone_on_card", 3, 384, 0.75f);
    compare("card_lift", 4, 384, 1.6f);
    compare("cards", 5, 256, 3.0f);
    return 0;
}
