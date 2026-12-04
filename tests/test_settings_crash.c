/* POSIX crash-recovery probe: no power-loss durability claim. */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <time.h>
#include <unistd.h>
static int pipe_fd = -1;
static time_t fixed_time(time_t *out) {
    if (out)
        *out = (time_t)0x1234;
    return (time_t)0x1234;
}
static int blocking_flush(FILE *f) {
    int result = fflush(f);
    if (!result && pipe_fd >= 0) {
        if (write(pipe_fd, "x", 1) != 1)
            return EOF;
        for (;;)
            pause();
    }
    return result;
}
#define time fixed_time
#define fflush blocking_flush
#include "../src/settings.c"
#undef fflush
#undef time
#include <signal.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
static const char *pref(void) { return "./ame_settings_crash/"; }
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
    static const char defs[] = "[[category]]\nname='test'\n"
                               "[[category.setting]]\nid='enabled'\nlabel='Enabled'\ntype='bool'\n"
                               "default=true\nsupport='supported'\nlive=true\n";
    ame_fs_ops ops = {.pref_path = pref};
    ame_fs_set_ops(&ops);
    ame_settings *s = ame_settings_create(defs, sizeof defs - 1);
    if (!s || !ame_settings_bind(s, "enabled", NULL, NULL))
        return 1;
    const char *dst = "./ame_settings_crash/data.toml";
    const char *stale = "./ame_settings_crash/data.toml.tmp.1234.0";
    remove(dst);
    remove(stale);
    remove("./ame_settings_crash/data.toml.tmp.1234.1");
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
    if (child == 0) {
        close(channel[0]);
        pipe_fd = channel[1];
        (void)ame_settings_save_file(s, "data.toml");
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
    if (!ame_settings_save_file(s, "data.toml"))
        ok = 0;
    if (ame_settings_load_file(s, "data.toml", 0, NULL, NULL) != 0)
        ok = 0;
    if (bytes(stale, after, sizeof after) < 0 || strcmp(before, after))
        ok = 0;
    remove(dst);
    remove(stale);
    ame_settings_destroy(s);
    ame_fs_set_ops(NULL);
    printf("settings crash recovery: %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
