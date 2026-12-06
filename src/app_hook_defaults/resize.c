/* default app_resize (app.h): a game without a resize hook is legal for
 * non-camera apps; the runtime needs to know the hook is absent (it then
 * applies the aspect sync itself and a camera app fails loudly - see
 * app_runtime.c's boot). This default REPORTS that it ran, through the
 * note function the runtime owns (README.txt). */
#include <ame/app.h>

/* internal, one call, defined in app_runtime.c (compiled into every app
 * target per build.txt rule 7) */
void app_runtime_note_default_resize(void);

void app_resize(int w, int h) {
    (void)w;
    (void)h;
    app_runtime_note_default_resize();
}
