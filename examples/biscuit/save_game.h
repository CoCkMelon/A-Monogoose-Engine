#ifndef BF_SAVE_GAME_H
#define BF_SAVE_GAME_H
/* Game-owned adapter: caller serializes these operations with simulation and
 * level reload, and restores only onto a freshly bf_reset() course. Filesystem
 * writes are explicit and do not sync browser storage. */
int bf_save_progress(const char *path);
int bf_restore_progress(const char *path);
#endif
