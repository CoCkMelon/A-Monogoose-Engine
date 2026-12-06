/* default app_event (app.h): a game that does not handle events says so by
 * not defining this hook. The click/drop/quit notifications are dropped -
 * exactly the contract the weak fallback had (see README.txt). */
#include <ame/app.h>

int app_event(const ame_ev *event) {
    (void)event;
    return 0;
}
