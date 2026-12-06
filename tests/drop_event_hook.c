/* tests — the game's event hook, captured.
 *
 * This is a SEPARATE translation unit on purpose. src/app_sdl.c defines a
 * WEAK app_event (the "optional callback" default from include/ame/app.h),
 * and the desktop bootstrap TU in test_drop_scale.c includes that source
 * directly - so the weak definition and the strong one would be in the
 * same TU, which is a redefinition error. Across TUs the standard ELF
 * rule applies: a strong definition overrides a weak one. The test's
 * bootstrap therefore calls THIS app_event, and the test reads what it
 * captured.
 */
#include <ame/app.h>

ame_ev g_drop_ev;
int g_drop_seen;

int app_event(const ame_ev *event)
{
    g_drop_ev = *event;
    g_drop_seen++;
    return 1;
}
