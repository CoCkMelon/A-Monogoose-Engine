#pragma once

/* Application/user-facing configuration. Adjust here without touching core logic. */

#define APP_WINDOW_TITLE "Biscuit Fuel"
#define APP_DEFAULT_WIDTH 1280
#define APP_DEFAULT_HEIGHT 720

/* Ortho camera looking down -Z onto XY. Height in world units. */
#define APP_CAMERA_HEIGHT 5.4f

/* Sim sub-step. Not a 1000 Hz thread — main iterate still owns the loop. */
#define APP_FIXED_DT 0.004f
#define APP_MAX_SUBSTEPS 12

#define APP_START_CAR_X 0.0f
#define APP_START_CAR_Y 1.15f

#define GAME_SPAWN_ACTIVATE_RADIUS 2.8f
#define CAR_HOP_IMPULSE 9.5f

/* Unity-like Debug.DrawLine overlay (track segs, wheel circles). */
#ifndef APP_DEBUG_DRAW
#define APP_DEBUG_DRAW 1
#endif

/* Dev-path level OBJ (levels.txt TWO PATHS): the runtime reader loads
   this for iteration/hot reload; the baked level_gen arrays are the cook
   fallback. Override with BF_LEVEL_OBJ for a different export. */
#ifndef BF_LEVEL_OBJ
#define BF_LEVEL_OBJ "assets/level/biscuit.obj"
#endif

#include <stdlib.h>
static inline const char *bf_level_obj_path(void)
{
    const char *e = getenv("BF_LEVEL_OBJ");
    return (e && e[0]) ? e : BF_LEVEL_OBJ;
}

/* Where `--selftest` writes its BMP. Relative to the process working
   directory, so the self-test works in any checkout; pass a path to
   `--selftest <file>` to override it. */
#define APP_SELFTEST_BMP "biscuit.bmp"
