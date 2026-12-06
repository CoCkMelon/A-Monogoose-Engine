/* internal — the SDL input adapter (#134 Phase 2). Not installed.
 *
 * Everything that feeds the platform-neutral input atomics (in_on_*)
 * from SDL: keys, mouse, wheel, touch, gamepads, sensors, IME. The
 * bootstraps own the policy around it (window events, redraw, the click
 * notification contract); this TU is the producer half, extracted from
 * app_sdl.c so pull-mode backends can drive the SAME translation.
 */
#ifndef AME_INPUT_SDL_H
#define AME_INPUT_SDL_H

#include <ame/input.h>

typedef union SDL_Event SDL_Event; /* SDL3 forward decl: pointers only */

/* the vtable handed to in_set_backend() (sensors + rumble) */
const ame_input_backend *in_sdl_backend(void);

/* translate one SDL event into in_on_* calls - the input half of the
 * bootstrap's event switch. mouse_scale is window px per POINT (HiDPI:
 * mouse coordinates arrive in points, hit-testing runs in pixels).
 * No-op when asyncinput owns the buttons (SDL does windowing only). */
void in_sdl_event(const SDL_Event *event, float mouse_scale);

/* close gamepads/sensors and clear the backend (app quit) */
void in_sdl_shutdown(void);

#endif /* AME_INPUT_SDL_H */
