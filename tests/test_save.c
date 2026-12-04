#include "ame/error.h"
#include "ame/fs.h"
#include "ame/save.h"
#include <locale.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static int failures;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x);                           \
            ++failures;                                                                            \
        }                                                                                          \
    } while (0)
#if defined(AME_2D)
#define PREF "./ame_save_test_2d/"
#define DECOY "ame_game_save_2d.toml"
#else
#define PREF "./ame_save_test_3d/"
#define DECOY "ame_game_save_3d.toml"
#endif
static const char *pref(void) { return PREF; }
typedef struct game {
    int64_t score;
    bool unlocked;
    char level[128];
    float position[3];
    int count;
    int rebuilds;
    int reads;
} game;
static int write_game(ame_save_writer *w, void *user) {
    game *g = user;
    if (!ame_save_begin_section(w, "player") || !ame_save_put_i(w, "score", g->score) ||
        !ame_save_put_b(w, "unlocked", g->unlocked) || !ame_save_put_str(w, "level", g->level) ||
        !ame_save_put_vec(w, "position", g->position, (size_t)g->count) ||
        !ame_save_put_f(w, "health", 1.0))
        return -1;
    return 0;
}
static int read_game(const ame_save_reader *r, int version, void *user) {
    game *g = user, candidate = {0};
    ame_save_section sec;
    g->reads++;
    if (!ame_save_get_section(r, "player", &sec))
        return -1;
    candidate.score = ame_save_sec_get_i(&sec, "score", 7);
    candidate.unlocked = ame_save_sec_get_b(&sec, "unlocked", false);
    const char *level = ame_save_sec_get_str(&sec, "level", "fallback");
    snprintf(candidate.level, sizeof candidate.level, "%s", level);
    candidate.count = ame_save_sec_get_vec(&sec, "position", candidate.position, 3);
    if (candidate.count < 0)
        candidate.count = 0;
    if (version == 1)
        candidate.score += 1000; /* app-owned migration */
    candidate.rebuilds = 1;
    candidate.reads = g->reads;
    *g = candidate;
    return 0;
}
static int diag_count;
static void diagnostic(const char *section, const char *key, const char *reason, void *user) {
    (void)user;
    CHECK(section && reason);
    (void)key;
    ++diag_count;
}
static bool write_text(const char *path, const char *text) {
    FILE *f = ame_fs_fopen(path, "wb");
    if (!f)
        return false;
    bool ok = fputs(text, f) >= 0;
    if (fclose(f) != 0)
        ok = false;
    return ok;
}
static bool content_is(const char *path, const char *text) {
    FILE *f = fopen(path, "rb");
    if (!f)
        return false;
    char buf[256];
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    return !strcmp(buf, text);
}
static int bad_writer(ame_save_writer *w, void *u) {
    (void)u;
    (void)ame_save_begin_section(w, "player");
    (void)ame_save_put_i(w, "same", 1);
    (void)ame_save_put_i(w, "same", 2);
    return 0;
}
static int poison_writer(ame_save_writer *w, void *u) {
    (void)u;
    (void)ame_save_begin_section(w, "save");
    return 0;
}
static int vectors_read(const ame_save_reader *r, int version, void *user) {
    (void)version;
    (void)user;
    ame_save_section s;
    float a[2] = {99, 88};
    CHECK(ame_save_get_section(r, "player", &s));
    CHECK(ame_save_sec_get_vec(&s, "bad", a, 2) == -1 && a[0] == 99 && a[1] == 88);
    CHECK(ame_save_sec_get_vec(&s, "good", a, 1) == 3 && a[0] == 1 && a[1] == 88);
    CHECK(ame_save_sec_get_vec(&s, "good", NULL, 0) == 3);
    CHECK(ame_save_sec_get_vec(&s, "good", NULL, 1) == -1);
    CHECK(!strcmp(ame_save_sec_get_str(&s, "nul", "fallback"), "fallback"));
    CHECK(ame_save_sec_get_f(&s, "nan", 4.0) == 4.0);
    return 0;
}
static int enumerate_read(const ame_save_reader *r, int version, void *user) {
    (void)version;
    (void)user;
    CHECK(ame_save_root_key_count(NULL) == -1 && ame_save_root_key_at(NULL, 0) == NULL);
    CHECK(ame_save_sec_key_count(NULL) == -1 && ame_save_sec_key_at(NULL, 0) == NULL);
    int roots = ame_save_root_key_count(r);
    CHECK(roots == 3 && ame_save_root_key_at(r, -1) == NULL &&
          ame_save_root_key_at(r, roots) == NULL);
    int header = 0, player = 0, extra = 0;
    for (int i = 0; i < roots; ++i) {
        const char *k = ame_save_root_key_at(r, i);
        CHECK(k != NULL);
        if (k) {
            header += !strcmp(k, "save");
            player += !strcmp(k, "player");
            extra += !strcmp(k, "extra");
        }
    }
    CHECK(header == 1 && player == 1 && extra == 1);
    ame_save_section h, sec;
    CHECK(ame_save_get_section(r, "save", &h));
    CHECK(ame_save_sec_key_count(&h) == 1 && !strcmp(ame_save_sec_key_at(&h, 0), "version"));
    CHECK(ame_save_get_section(r, "player", &sec));
    int n = ame_save_sec_key_count(&sec), empty = 0, nul = 0, dot = 0;
    CHECK(n == 4 && ame_save_sec_key_at(&sec, -1) == NULL && ame_save_sec_key_at(&sec, n) == NULL);
    for (int i = 0; i < n; ++i) {
        const char *k = ame_save_sec_key_at(&sec, i);
        if (!k) {
            ++nul;
            continue;
        }
        empty += !strcmp(k, "");
        dot += !strcmp(k, "dotted.key");
    }
    CHECK(empty == 1 && nul == 1 && dot == 1);
    return 0;
}
static int failed_writer(ame_save_writer *w, void *u) {
    (void)u;
    (void)ame_save_begin_section(w, "player");
    return 17;
}
int main(void) {
    CHECK(setlocale(LC_ALL, "") != NULL);
    ame_fs_ops ops = {.pref_path = pref, .asset_to_file = NULL};
    ame_fs_set_ops(&ops);
    remove(PREF DECOY);
    remove(PREF DECOY ".tmp");
    ame_save_desc desc = {
        .version = 2, .write = write_game, .read = read_game, .max_file_bytes = 0};
    game g = {.score = 42,
              .unlocked = true,
              .level = "level \"one\" ☃",
              .position = {1.25f, -2.5f, 3.0f},
              .count = 3};
    FILE *decoy = fopen(DECOY, "wb");
    CHECK(decoy != NULL);
    if (decoy) {
        fputs("cwd sentinel", decoy);
        fclose(decoy);
    }
    CHECK(ame_save_read_file(DECOY, &desc, &g, diagnostic, NULL) == AME_SAVE_NOT_FOUND);
    CHECK(ame_save_write_file(DECOY, &desc, &g) == 0);
    CHECK(content_is(DECOY, "cwd sentinel"));
    game restored = {0};
    CHECK(ame_save_read_file(DECOY, &desc, &restored, diagnostic, NULL) == 0);
    CHECK(restored.reads == 1 && restored.rebuilds == 1 && restored.score == 42 &&
          restored.unlocked && restored.count == 3);
    CHECK(!strcmp(restored.level, g.level) && restored.position[0] == 1.25f &&
          restored.position[1] == -2.5f && restored.position[2] == 3.0f);
    CHECK(write_text(DECOY, "[save]\nversion=1\n[player]\nscore=10\nunlocked="
                            "false\nlevel='old'\nposition=[2.0,3.0]\n"));
    CHECK(ame_save_read_file(DECOY, &desc, &restored, diagnostic, NULL) == 0 &&
          restored.score == 1010 && restored.count == 2);
    int before = restored.reads;
    CHECK(write_text(DECOY, "[save]\nversion=3\n"));
    CHECK(ame_save_read_file(DECOY, &desc, &restored, diagnostic, NULL) == AME_SAVE_NEWER_VERSION);
    CHECK(restored.reads == before);
    CHECK(write_text(DECOY, "[save]\nversion=2147483648\n"));
    CHECK(ame_save_read_file(DECOY, &desc, &restored, diagnostic, NULL) == AME_SAVE_NEWER_VERSION);
    CHECK(restored.reads == before);
    CHECK(write_text(DECOY, "[save]\nversion=2\n[player]\nscore='oops'\nunlocked="
                            "true\nposition=[1.0]\n"));
    diag_count = 0;
    CHECK(ame_save_read_file(DECOY, &desc, &restored, diagnostic, NULL) == 0);
    CHECK(restored.score == 7 && !strcmp(restored.level, "fallback") && diag_count == 2);
    CHECK(write_text(DECOY, "[save]\nversion=2\n[player]\nbad=[1.0, inf]\ngood=[1, "
                            "2.0, 3]\nnul=\"x\\u0000y\"\nnan=nan\n"));
    desc.read = vectors_read;
    diag_count = 0;
    CHECK(ame_save_read_file(DECOY, &desc, &restored, diagnostic, NULL) == 0);
    CHECK(diag_count == 3);
    desc.read = enumerate_read;
    CHECK(write_text(DECOY, "[save]\nversion=2\n[player]\n''=1\n'dotted.key'=true\n"
                            "\"a\\u0000b\"=1\nnested={x=1}\n[extra]\n"));
    CHECK(ame_save_read_file(DECOY, &desc, &restored, diagnostic, NULL) == 0);
    desc.read = read_game;
    CHECK(write_text(DECOY, "[save]\nversion=0\n"));
    before = restored.reads;
    CHECK(ame_save_read_file(DECOY, &desc, &restored, diagnostic, NULL) == AME_SAVE_ERROR &&
          restored.reads == before);
    CHECK(write_text(DECOY, "[save]\nversion=2\n[player]\nscore = [\n"));
    CHECK(ame_save_read_file(DECOY, &desc, &restored, diagnostic, NULL) == AME_SAVE_ERROR &&
          restored.reads == before);
    CHECK(write_text(DECOY, "previous file"));
    desc.write = bad_writer;
    CHECK(ame_save_write_file(DECOY, &desc, &g) == AME_SAVE_ERROR);
    CHECK(content_is(PREF DECOY, "previous file"));
    desc.write = poison_writer;
    CHECK(ame_save_write_file(DECOY, &desc, &g) == AME_SAVE_ERROR);
    CHECK(content_is(PREF DECOY, "previous file"));
    CHECK(write_text(DECOY ".tmp", "stale temp"));
    desc.write = write_game;
    CHECK(ame_save_write_file(DECOY, &desc, &g) == 0);
    CHECK(content_is(PREF DECOY ".tmp", "stale temp") && !content_is(PREF DECOY, "previous file"));
    remove(PREF DECOY ".tmp");
    CHECK(write_text(DECOY, "previous file"));
    desc.write = failed_writer;
    CHECK(ame_save_write_file(DECOY, &desc, &g) == AME_SAVE_ERROR);
    CHECK(content_is(PREF DECOY, "previous file"));
    desc.write = write_game;
    CHECK(write_text("blocked/marker", "preserved"));
    CHECK(ame_save_write_file("blocked", &desc, &g) == AME_SAVE_ERROR);
    CHECK(content_is(PREF "blocked/marker", "preserved"));
    remove(PREF "blocked/marker");
    desc.max_file_bytes = 5;
    CHECK(ame_save_write_file(DECOY, &desc, &g) == AME_SAVE_ERROR);
    CHECK(content_is(PREF DECOY, "previous file"));
    CHECK(ame_save_read_file(DECOY, &desc, &restored, diagnostic, NULL) == AME_SAVE_ERROR);
    remove(DECOY);
    remove(PREF DECOY);
    ame_fs_set_ops(NULL);
    printf("game saves: %s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
