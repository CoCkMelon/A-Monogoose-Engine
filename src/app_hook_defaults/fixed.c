/* default app_fixed (app.h): a loud failure, not a silent empty loop - a
 * FIXED-mode app that never wrote its hook must say so at the first step
 * (see README.txt for why these are archive members, not weak defs). */
#include <ame/app.h>
#include <ame/error.h>

int app_fixed(float dt) {
    (void)dt;
    ame_set_error(AME_ERR_PLATFORM,
                  "app_loop() declared AME_LOOP_FIXED but app_fixed() is not "
                  "implemented - did you write app_step() instead? (app.h)");
    ame_log_last_error();
    return 1;
}
