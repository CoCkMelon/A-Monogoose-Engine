/* default app_step (app.h): the VARIABLE-mode twin of fixed.c - a loud
 * failure at the first step (README.txt). */
#include <ame/app.h>
#include <ame/error.h>

int app_step(float dt) {
    (void)dt;
    ame_set_error(AME_ERR_PLATFORM,
                  "app_loop() declared AME_LOOP_VARIABLE but app_step() is not "
                  "implemented - did you write app_fixed() instead? (app.h)");
    ame_log_last_error();
    return 1;
}
