#ifndef BF_WEB_PERSIST_H
#define BF_WEB_PERSIST_H
#include <stdbool.h>
/* Single-threaded web bootstrap: IDBFS was mounted/populated before main.
 * The browser lock remains held through every sync and while this app lives. */
bool bf_web_persist_init(void);
bool bf_web_persist_can_write(void);
bool bf_web_persist_can_quit(void);
void bf_web_persist_notice(const char *message);
void bf_web_persist_sync(void);
void bf_web_persist_retry(void);
void bf_web_persist_shutdown(void);
void bf_web_persist_startup_failed(void);
#endif
