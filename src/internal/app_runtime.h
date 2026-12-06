/* internal — the shared app runtime (#134 Phase 2). Not installed.
 *
 * The "one C implementation" behind the thin per-target bootstraps
 * (build.txt rule): loop policy + step machinery, the audio pump, the
 * platform-backend selection, the capture-mode shots. app_sdl.c drives
 * it push-style (SDL_AppIterate), app_sdlpull.c pull-style (its own loop);
 * the frame body is identical either way.
 */
#ifndef AME_APP_RUNTIME_H
#define AME_APP_RUNTIME_H

#include <ame/app_platform.h>

/* boot: log file, env (window + AME_APP_BACKEND + capture knobs), the
 * platform backend, input/audio bring-up, app_init(), the resize sync,
 * the loop resolution. Returns 0 on success.
 * chain/chain_len: the bootstrap's preference order for the UNSET case
 * (AME_APP_BACKEND overrides) - each glue names the kinds its event
 * drive model can use, and the last entry should be the dummy fallback. */
int app_runtime_boot(int argc, char **argv,
                     const ame_app_backend_kind *chain, int chain_len);

/* one frame: steps + error drain + app_render + swap + shot capture.
 * Returns 1 to keep going, 0 when the app is done. */
int app_runtime_frame(void);

/* the WM redraw path (resize/expose during a push event): a fresh frame
 * NOW - the glitch fix lives in the runtime so both bootstraps share it */
void app_runtime_present(void);

void app_runtime_shutdown(void);

/* the event layer's view of runtime state */
float app_runtime_mouse_scale(void);  /* window px per point (HiDPI) */
void app_runtime_set_mouse_scale(float scale); /* resize path updates it */
bool app_runtime_expose_redraw(void); /* false in offscreen capture */
/* the platform window through the runtime's handle (the glue has none) */
bool app_runtime_window_size_px(int *w, int *h);
float app_runtime_window_scale(void); /* px per point; 0 on failure */

#endif /* AME_APP_RUNTIME_H */
