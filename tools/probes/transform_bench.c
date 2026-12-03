/* Does the per-vertex CPU transform loop in src/render.c:3219-3245 cost
 * anything at the batch sizes this engine actually reaches?
 *
 * This reproduces the loop's arithmetic exactly (same column-major matrix
 * layout, same 4 verts per quad, same multiply-add order) and times it for
 * quad counts from 1k to 100k. It is a CPU-only measurement - it says what
 * the loop costs to run, which is the number that decides whether GPU-side
 * transformation is worth anything at all.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct { float pos[3], nrm[3], uv[2], col[4], layer; int lit; } vertex;

static double now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

int main(void) {
    const int counts[] = {1000, 5000, 20000, 100000};
    float M[16];
    for (int i = 0; i < 16; i++) M[i] = (i % 5 == 0) ? 1.0f : 0.001f * (float)i;

    for (unsigned c = 0; c < sizeof counts / sizeof counts[0]; c++) {
        int quads = counts[c];
        vertex *verts = malloc(sizeof(vertex) * (size_t)quads * 4);
        const float src[3] = { 1.5f, -2.25f, 0.75f };
        const float nrm[3] = { 0.0f, 0.0f, 1.0f };

        /* warm the pages so the first timed run is not a page-fault test */
        memset(verts, 0, sizeof(vertex) * (size_t)quads * 4);

        const int reps = 200;
        double t0 = now();
        for (int r = 0; r < reps; r++) {
            for (int q = 0; q < quads; q++) {
                vertex *v = &verts[q * 4];
                for (int k = 0; k < 4; k++) {
                    /* the exact arithmetic from the push path */
                    float p[3] = { src[0], src[1], src[2] };
                    float n[3] = { nrm[0], nrm[1], nrm[2] };
                    float tp[3], tn[3];
                    for (int r2 = 0; r2 < 3; r2++) {
                        tp[r2] = M[r2] * p[0] + M[4 + r2] * p[1]
                               + M[8 + r2] * p[2] + M[12 + r2];
                        tn[r2] = M[r2] * n[0] + M[4 + r2] * n[1]
                               + M[8 + r2] * n[2];
                    }
                    p[0] = tp[0]; p[1] = tp[1]; p[2] = tp[2];
                    n[0] = tn[0]; n[1] = tn[1]; n[2] = tn[2];
                    v[k].pos[0] = p[0]; v[k].pos[1] = p[1]; v[k].pos[2] = p[2];
                    v[k].nrm[0] = n[0]; v[k].nrm[1] = n[1]; v[k].nrm[2] = n[2];
                    v[k].layer = (float)k;
                }
            }
        }
        double dt = now() - t0;
        double per_frame_us = dt / reps * 1e6;
        printf("%7d quads (%7d verts): %8.1f us/frame  (%.2f ms)  %5.1f%% of a 16.67 ms budget\n",
               quads, quads * 4, per_frame_us, per_frame_us / 1000.0,
               per_frame_us / 16670.0 * 100.0);
        free(verts);
    }
    return 0;
}
