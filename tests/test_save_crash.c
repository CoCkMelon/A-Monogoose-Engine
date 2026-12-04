/* POSIX crash-recovery probe: no power-loss durability claim. */
#define _POSIX_C_SOURCE 200809L
#include <time.h>
static time_t fixed_time(time_t *out) {
    if (out)
        *out = (time_t)0x1234;
    return (time_t)0x1234;
}
#define time fixed_time
#include "../src/save.c"
#undef time
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
static const char *pref(void) { return "./ame_save_crash/"; }
static int pipe_fd = -1;
static int write_cb(ame_save_writer *w, void *u) {
    (void)u;
    if (!ame_save_begin_section(w, "game") || !ame_save_put_i(w, "score", 42))
        return -1;
    if (pipe_fd >= 0) {
        if (fflush(w->file) != 0 || write(pipe_fd, "x", 1) != 1)
            return -1;
        for (;;)
            pause();
    }
    return 0;
}
static int read_cb(const ame_save_reader *r, int version, void *u) {
    ame_save_section s;
    (void)u;
    return version == 1 && ame_save_get_section(r, "game", &s) &&
                   ame_save_sec_get_i(&s, "score", -1) == 42
               ? 0
               : -1;
}
static int bytes(const char *path, char *out, size_t cap) {
    FILE *f = fopen(path, "rb");
    if (!f)
        return -1;
    size_t n = fread(out, 1, cap - 1, f);
    int ok = !ferror(f) && feof(f);
    fclose(f);
    out[n] = 0;
    return ok ? (int)n : -1;
}
int main(void) {
    ame_fs_ops ops = {.pref_path = pref};
    ame_fs_set_ops(&ops);
    const char *dst = "./ame_save_crash/data.toml";
    const char *stale = "./ame_save_crash/data.toml.tmp.1234.0";
    remove(dst);
    remove(stale);
    remove("./ame_save_crash/data.toml.tmp.1234.1");
    FILE *f = ame_fs_fopen("data.toml", "wb");
    if (!f)
        return 1;
    fputs("old destination", f);
    fclose(f);
    int channel[2];
    if (pipe(channel) != 0)
        return 1;
    pid_t child = fork();
    if (child < 0)
        return 1;
    ame_save_desc desc = {.version = 1, .write = write_cb, .read = read_cb};
    if (child == 0) {
        close(channel[0]);
        pipe_fd = channel[1];
        (void)ame_save_write_file("data.toml", &desc, NULL);
        _exit(2);
    }
    close(channel[1]);
    char signal_byte;
    int signaled = read(channel[0], &signal_byte, 1) == 1;
    close(channel[0]);
    kill(child, SIGKILL);
    int status = 0;
    waitpid(child, &status, 0);
    char before[256] = {0}, after[256] = {0}, old[256] = {0};
    int ok = signaled && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL &&
             bytes(dst, old, sizeof old) >= 0 && !strcmp(old, "old destination") &&
             bytes(stale, before, sizeof before) > 0;
    if (ame_save_write_file("data.toml", &desc, NULL) != 0)
        ok = 0;
    if (ame_save_read_file("data.toml", &desc, NULL, NULL, NULL) != 0)
        ok = 0;
    if (bytes(stale, after, sizeof after) < 0 || strcmp(before, after))
        ok = 0;
    remove(dst);
    remove(stale);
    ame_fs_set_ops(NULL);
    printf("save crash recovery: %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
