/* ame-next - the capture-mode shot flow (Stage 0 exit for EVERY app).
 *
 * Moved out of src/app_runtime.c unchanged: the web bootstrap
 * (src/app_web.c) has its own single-threaded frame body and never
 * called the desktop runtime's - so the web build had NO shot flow at
 * all, and W3c.2c's parity gate (tools/web_capture_parity_check.sh)
 * could not capture a frame. One flow, both bootstraps, one flip point
 * (src/internal/capture_shot.h is the contract).
 *
 * Env recipe (docs/env.txt):
 *   AME_SHOT_PPM     the file to write (P6); absent = never capture
 *   AME_SHOT_FRAMES  frame counter to capture at (default 5, min 1)
 *   AME_SHOT_NOFLIP  keep the readback's own row order (see the write)
 */
#include "internal/capture_shot.h"

#include <ame/error.h>
#include <ame/render.h>

#include <SDL3/SDL.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_shot_left = -1;
static char g_shot_path[256];
#ifdef _WIN32
static FILE *ame_shot_fopen(const char *path, const char *mode) {
    FILE *f = NULL;
    return fopen_s(&f, path, mode) == 0 ? f : NULL;
}
#define AME_SHOT_FOPEN(p, m) ame_shot_fopen((p), (m))
#else
#define AME_SHOT_FOPEN(p, m) fopen((p), (m))
#endif

static uint8_t *g_shot_rgba, *g_shot_row;
static int g_shot_wait;

void capture_shot_init(void) {
    const char *p = SDL_getenv("AME_SHOT_PPM");
    if (p && p[0]) {
        snprintf(g_shot_path, sizeof g_shot_path, "%s", p);
        const char *fr = SDL_getenv("AME_SHOT_FRAMES");
        g_shot_left = fr ? (int)SDL_strtol(fr, NULL, 0) : 5;
        if (g_shot_left < 1)
            g_shot_left = 1;
    } else {
        g_shot_left = 1000 * 1000; /* never */
    }
}

static void capture_shot_release(void) {
    free(g_shot_rgba);
    free(g_shot_row);
    g_shot_rgba = NULL;
    g_shot_row = NULL;
    g_shot_wait = 0;
}

bool capture_shot_if_due(int w, int h) {
    if (g_shot_left <= 0 || !g_shot_path[0])
        return false;
    if (g_shot_left > 1) {
        g_shot_left--;
        return false;
    }
    if (w <= 0 || h <= 0) {
        g_shot_left = 0;
        return false;
    }
    /* RGBA8 read + flip to top-down RGB rows = P6 PPM */
    if (!g_shot_rgba) {
        g_shot_rgba = (uint8_t *)malloc((size_t)w * h * 4);
        g_shot_row = (uint8_t *)malloc((size_t)w * 3);
        if (!g_shot_rgba || !g_shot_row) {
            ame_set_error(AME_ERR_OUT_OF_MEMORY, "engine shot: out of memory");
            ame_log_last_error();
            capture_shot_release();
            g_shot_left = 0;
            return true;
        }
    }
    if (!rp_read_pixels(g_shot_rgba, w, h)) {
        if (ame_last_error_code() == AME_ERR_ASYNC_PENDING) {
            /* the map lands between frames: wait, bounded and named */
            if (++g_shot_wait > 240) {
                ame_set_error(AME_ERR_PLATFORM,
                              "engine shot: the readback never completed "
                              "(240 frames)");
                ame_log_last_error();
                capture_shot_release();
                g_shot_left = 0;
                return true;
            }
            return false; /* NOT done: the app stays alive to poll */
        }
        ame_log_last_error();
        capture_shot_release();
        g_shot_left = 0;
        return true;
    }
    uint8_t *rgba = g_shot_rgba;
    uint8_t *row = g_shot_row;
    g_shot_left = 0;
    {
        FILE *f = AME_SHOT_FOPEN(g_shot_path, "wb");
        if (f) {
            fprintf(f, "P6\n%d %d\n255\n", w, h);
            /* default: flip GL bottom-origin rows to top-down.
             * AME_SHOT_NOFLIP=1 cancels it for TOP-LEFT-origin offscreen
             * pbuffers, whose reads already come back top-down. */
            int noflip = SDL_getenv("AME_SHOT_NOFLIP") != NULL;
            for (int y = noflip ? 0 : h - 1;
                 noflip ? y < h : y >= 0;
                 noflip ? y++ : y--) {
                for (int x = 0; x < w; x++) {
                    const uint8_t *px = rgba + ((size_t)y * w + x) * 4;
                    row[x * 3 + 0] = px[0];
                    row[x * 3 + 1] = px[1];
                    row[x * 3 + 2] = px[2];
                }
                fwrite(row, 3, (size_t)w, f);
            }
            fclose(f);
            ame_log(AME_LOG_INFO, "engine shot -> %s", g_shot_path);
        } else {
            /* a capture that silently fails is the audit's worst case:
             * the run looked done and the artifact was never there */
            ame_set_errorf(AME_ERR_FILE_OPEN,
                           "engine shot: cannot open '%s' for writing",
                           g_shot_path);
            ame_log_last_error();
        }
    }
    capture_shot_release();
    return true;
}
