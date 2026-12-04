#include "watch_settings.h"
#include <SDL3/SDL.h>
#include <ame/fs.h>
#include <stdio.h>
#include <string.h>
static int failures;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #x);                            \
            ++failures;                                                                            \
        }                                                                                          \
    } while (0)
static const char *pref(void) { return "./biscuit_watch_test/"; }
static int write_text(const char *p, const char *s) {
    FILE *f = ame_fs_fopen(p, "wb");
    if (!f)
        return 0;
    int ok = fputs(s, f) >= 0;
    if (fclose(f))
        ok = 0;
    return ok;
}
static int same(const char *p, const char *s) {
    char b[512];
    FILE *f = fopen(p, "rb");
    if (!f)
        return 0;
    size_t n = fread(b, 1, sizeof b - 1, f);
    fclose(f);
    b[n] = 0;
    return !strcmp(b, s);
}
typedef struct WatchRace {
    BfWatchSettings *watch;
    atomic_int request;
    atomic_int observed;
} WatchRace;
static int render_reader(void *arg) {
    WatchRace *r = arg;
    for (int i = 1; i <= 1000; ++i) {
        while (atomic_load_explicit(&r->request, memory_order_acquire) != i)
            SDL_Delay(0);
        bool shown = bf_watch_visible(r->watch);
        atomic_store_explicit(&r->observed, 2 * i + (shown ? 1 : 0), memory_order_release);
    }
    return 0;
}
static void test_render_thread(BfWatchSettings *w) {
    WatchRace r = {.watch = w};
    atomic_init(&r.request, 0);
    atomic_init(&r.observed, 0);
    SDL_Thread *t = SDL_CreateThread(render_reader, "watch-reader", &r);
    CHECK(t != NULL);
    if (!t)
        return;
    for (int i = 1; i <= 1000; ++i) {
        CHECK(bf_watch_toggle(w));
        atomic_store_explicit(&r.request, i, memory_order_release);
        int expected = 2 * i + ((i % 2) == 0);
        while (atomic_load_explicit(&r.observed, memory_order_acquire) < 2 * i)
            SDL_Delay(0);
        CHECK(atomic_load_explicit(&r.observed, memory_order_relaxed) == expected);
    }
    SDL_WaitThread(t, NULL);
}
static int g_spy_applied;
static int64_t g_spy_last;
static int spy_apply(const char *id, const ame_setting_value *v, void *user) {
    (void)user;
    if (strcmp(id, "audio.master_volume") || v->type != AME_SETTING_INT)
        return 42;
    ++g_spy_applied;
    g_spy_last = v->as.i;
    return 0;
}
static void spy_bind(ame_settings *st, void *user) {
    (void)user;
    ame_settings_bind(st, "audio.master_volume", spy_apply, NULL);
}

int main(void) {
    const char *file = "watch.toml";
    ame_fs_ops ops = {.pref_path = pref};
    ame_fs_set_ops(&ops);
    remove("./biscuit_watch_test/watch.toml");
    remove("./biscuit_watch_test/watch.toml.tmp");
    FILE *decoy = fopen(file, "wb");
    CHECK(decoy);
    if (decoy) {
        fputs("cwd sentinel", decoy);
        fclose(decoy);
    }
    BfWatchSettings a;
    CHECK(bf_watch_settings_init(&a, file, NULL, NULL) == -2 && bf_watch_visible(&a) && a.writable);
    /* Export and strict import are explicit in-memory actions. */
    size_t profile_len = 0;
    CHECK(bf_watch_export_profile(&a, NULL, 0, &profile_len) && profile_len > 0);
    char profile[1024] = {0};
    CHECK(bf_watch_export_profile(&a, profile, sizeof profile, &profile_len));
    CHECK(strstr(profile, "\"debug.watch\" = true"));
    const char bad_profile[] = "[settings]\n\"debug.watch\"=false\nfuture=1\n";
    CHECK(bf_watch_import_profile(&a, bad_profile, sizeof bad_profile - 1) == 1);
    CHECK(bf_watch_visible(&a));
    ame_setting_value pending;
    CHECK(ame_settings_pending(a.settings, "debug.watch", &pending) && pending.as.b);
    const char off_profile[] = "[settings]\n\"debug.watch\"=false\n";
    CHECK(bf_watch_import_profile(&a, off_profile, sizeof off_profile - 1) == 0);
    CHECK(!bf_watch_visible(&a));
    BfWatchSettings still_default;
    CHECK(bf_watch_settings_init(&still_default, file, NULL, NULL) == -2 && bf_watch_visible(&still_default));
    bf_watch_settings_shutdown(&still_default);
    CHECK(bf_watch_import_profile(&a, profile, profile_len) == 0 && bf_watch_visible(&a));
    const char broken[] = "[settings]\n\"debug.watch\"=[";
    CHECK(bf_watch_import_profile(&a, broken, sizeof broken - 1) == -1);
    CHECK(bf_watch_visible(&a));
    test_render_thread(&a);
    CHECK(bf_watch_visible(&a));
    CHECK(bf_watch_toggle(&a) && !bf_watch_visible(&a));
    CHECK(bf_watch_save(&a, file));
    CHECK(same(file, "cwd sentinel"));
    CHECK(bf_watch_toggle(&a) && bf_watch_visible(&a)); /* no save after edit */
    bf_watch_settings_shutdown(&a);
    BfWatchSettings b;
    CHECK(bf_watch_settings_init(&b, file, NULL, NULL) == 0 && !bf_watch_visible(&b));
    CHECK(bf_watch_reset(&b) && bf_watch_visible(&b));
    /* Reset is live but does not write until explicitly saved. */
    BfWatchSettings before_save;
    CHECK(bf_watch_settings_init(&before_save, file, NULL, NULL) == 0 && !bf_watch_visible(&before_save));
    bf_watch_settings_shutdown(&before_save);
    CHECK(write_text("watch.toml.tmp", "stale temp"));
    CHECK(bf_watch_save(&b, file));
    CHECK(same("./biscuit_watch_test/watch.toml.tmp", "stale temp"));
    remove("./biscuit_watch_test/watch.toml.tmp");
    bf_watch_settings_shutdown(&b);
    BfWatchSettings c;
    CHECK(bf_watch_settings_init(&c, file, NULL, NULL) == 0 && bf_watch_visible(&c));
    bf_watch_settings_shutdown(&c);
    const char *unknown = "[settings]\n\"debug.watch\"=false\nfuture=2\n";
    CHECK(write_text(file, unknown));
    BfWatchSettings d;
    CHECK(bf_watch_settings_init(&d, file, NULL, NULL) == 1 && !bf_watch_visible(&d) && !d.writable);
    CHECK(bf_watch_reset(&d) && bf_watch_visible(&d));
    CHECK(bf_watch_import_profile(&d, off_profile, sizeof off_profile - 1) == 0);
    CHECK(!bf_watch_visible(&d) && !d.writable);
    CHECK(!bf_watch_save(&d, file));
    CHECK(same("./biscuit_watch_test/watch.toml", unknown));
    bf_watch_settings_shutdown(&d);
    const char *invalid = "[settings]\n\"debug.watch\"='wrong'\n";
    CHECK(write_text(file, invalid));
    BfWatchSettings e;
    CHECK(bf_watch_settings_init(&e, file, NULL, NULL) == 1 && bf_watch_visible(&e) && !e.writable);
    CHECK(!bf_watch_save(&e, file));
    CHECK(same("./biscuit_watch_test/watch.toml", invalid));
    bf_watch_settings_shutdown(&e);
    const char *malformed = "[settings]\n\"debug.watch\"=[\n";
    CHECK(write_text(file, malformed));
    BfWatchSettings f;
    CHECK(bf_watch_settings_init(&f, file, NULL, NULL) == -1 && bf_watch_visible(&f) && !f.writable);
    CHECK(bf_watch_toggle(&f) && !bf_watch_visible(&f));
    CHECK(!bf_watch_save(&f, file));
    CHECK(same("./biscuit_watch_test/watch.toml", malformed));
    bf_watch_settings_shutdown(&f);
    remove(file);
    remove("./biscuit_watch_test/watch.toml");
    /* catalog drift: the embedded boot fallback must match the source file.
     * Line endings are normalized on both sides first: git may check the
     * file out CRLF on Windows (no .gitattributes pins it), and checkout
     * normalization is not catalog drift - content divergence is. */
    {
        size_t len = 0;
        const char *embed = bf_watch_settings_embedded_defs(&len);
        FILE *cf = fopen(BF_CATALOG_PATH, "rb");
        CHECK(cf != NULL);
        if (cf) {
            static char catbuf[8192], norm[8192], enorm[8192];
            size_t n = fread(catbuf, 1, sizeof catbuf, cf);
            fclose(cf);
            size_t k = 0;
            for (size_t i = 0; i < n; ++i)
                if (catbuf[i] != '\r')
                    norm[k++] = catbuf[i];
            size_t ek = 0;
            for (size_t i = 0; embed && i < len; ++i)
                if (embed[i] != '\r')
                    enorm[ek++] = embed[i];
            CHECK(embed && k == ek && !memcmp(norm, enorm, k));
        }
    }
    /* bind hook: app appliers bind before load and run on apply only */
    {
        g_spy_applied = 0;
        g_spy_last = 0;
        BfWatchSettings g;
        CHECK(bf_watch_settings_init(&g, file, spy_bind, NULL) == -2);
        CHECK(g_spy_applied == 0); /* nothing dirty on a clean default */
        ame_setting_value v = {.type = AME_SETTING_INT, .as.i = 55};
        CHECK(ame_settings_set(g.settings, "audio.master_volume", &v));
        CHECK(ame_settings_apply(g.settings) == 0);
        CHECK(g_spy_applied == 1 && g_spy_last == 55);
        /* preset-style strict staging runs the same applier path */
        const char preset[] = "[settings]\n'audio.master_volume' = 40\n";
        CHECK(ame_settings_stage_toml(g.settings, preset, sizeof preset - 1, true,
                                      NULL, NULL) == 0);
        CHECK(g_spy_applied == 1);
        CHECK(ame_settings_apply(g.settings) == 0);
        CHECK(g_spy_applied == 2 && g_spy_last == 40);
        bf_watch_settings_shutdown(&g);
    }
    ame_fs_set_ops(NULL);
    printf("Biscuit settings: %s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
