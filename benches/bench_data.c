/* benches/bench_data — authored-data load: runtime parse vs bake (#8, S21).
 *
 * Measures the three authored-data pipelines named in #8, per fixture
 * size (small / medium / large, shipped shape - see fixtures/):
 *
 *   dialogue  libfyaml ame_dlg_load_yaml* (runtime)  vs  tools/dlg2c bake
 *   levels    ame_obj_parse/load_file   (runtime)    vs  tools/level_to_c.py bake
 *   settings  ame_settings_create()+validation+lookup+applier binding
 *             vs a static generated ame_setting_info table (the bake side
 *             a tools/settings_schema_gen would emit)
 *
 * Metrics per fixture: cold parse ms, hot lookup cost, resident memory,
 * artifact size. Bake amortisation over N loads is computed in
 * BENCH_REPORT.md from the build-host tool times (dlg2c / level_to_c.py
 * / gen_fixtures.py table emit), stated explicitly per type.
 *
 * B1 budget (docs/agent-sequence.txt, fixed 2026-11-19 BEFORE measuring):
 * 1000 ms cold authored-data load per target. Every cold-load number is
 * labelled pass/miss against it; other rows are marked "(not a cold
 * load)".
 *
 * Method: CLOCK_MONOTONIC, warmup + adaptive timed batches, median of 5
 * batches, volatile sink against dead-code elimination (the bench_core
 * honesty rules). Cold parse measures the full load call including
 * internal allocation; hot rows are per-op over ~200 ms of work.
 *
 * Build: ninja -C build bench_data      (desktop; loader needs libfyaml)
 *        cross targets: see BENCH_REPORT.md Method (emcc+node for wasm32,
 *        gcc-arm-linux-gnueabihf+qemu-arm-static for the armv7 TCG proxy).
 * Run:   ./build/benches/bench_data [fixdir] [obj_large] [catalog]
 *        [level_gen]
 */
#define _POSIX_C_SOURCE 200809L
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <ame/dialogue.h>
#include <ame/error.h>
#include <ame/mesh.h>
#include <ame/obj.h>
#include <ame/settings.h>

#if defined(__linux__) && !defined(__EMSCRIPTEN__)
#include <malloc.h>
#define HAVE_MALLINFO2 1
#endif

#include "fixtures/settings_large_table.h"

/* baked companions (tools/dlg2c output, committed) */
extern const ame_dialogue_scene bench_dialogue_small;
extern const ame_dialogue_scene bench_dialogue_medium;
extern const ame_dialogue_scene bench_dialogue_large;

/* ------------------------------------------------------------------ */
/* timing                                                              */
/* ------------------------------------------------------------------ */

static double now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e9 + (double)ts.tv_nsec;
}

static volatile double g_sink;

typedef void (*op_fn)(void *arg);

static int cmp_d(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static double median5(double *v) {
    qsort(v, 5, sizeof(double), cmp_d);
    return v[2];
}

/* One op call = one full parse/destroy, or one full walk. Each op folds
 * its result into g_sink so nothing can be hoisted or elided. Timing:
 * 1 probe call, then 5 batches sized to ~200 ms each; report the median
 * batch mean. Returns ms/op (cold) - hot rows print us/op from the same
 * measurement. */
static double time_ms(op_fn fn, void *arg) {
    double t0 = now_ns();
    fn(arg);
    double probe = now_ns() - t0;
    double want = 2.0e8 / (probe > 1.0 ? probe : 1.0);
    int iters = want > 1.0e8 ? 100000000 : (int)want;
    if (iters < 1) iters = 1;
    double b[5];
    for (int bi = 0; bi < 5; bi++) {
        t0 = now_ns();
        for (int i = 0; i < iters; i++) fn(arg);
        b[bi] = (now_ns() - t0) / (double)iters / 1e6;
    }
    return median5(b);
}

/* ---- row printing: every cold row carries its B1 verdict ---------- */

static void row_cold(const char *name, double ms, const char *note) {
    const double B1 = 1000.0;
    char verdict[64];
    if (ms <= B1)
        snprintf(verdict, sizeof verdict, "pass (%.0fx under B1)",
                 ms > 0 ? B1 / ms : 9999.0);
    else
        snprintf(verdict, sizeof verdict, "MISS (%.1fx OVER B1)", ms / B1);
    printf("  %-48s %10.3f ms   %s%s%s\n", name, ms, verdict,
           note ? "  " : "", note ? note : "");
}

static void row_other(const char *name, double value, const char *unit,
                      const char *note) {
    printf("  %-48s %10.3f %-6s (not a cold load)%s%s\n", name, value, unit,
           note ? "  " : "", note ? note : "");
}

static void row_size(const char *name, double value, const char *unit,
                     const char *note) {
    printf("  %-48s %10.1f %-6s %s\n", name, value, unit, note ? note : "");
}

#ifndef HAVE_MALLINFO2
static void row_na(const char *name, const char *note) {
    printf("  %-48s %10s %-6s %s\n", name, "n/a", "",
           note ? note : "(no heap meter on this target)");
}
#endif

static char *read_file(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "bench_data: cannot open %s\n", path);
        exit(2);
    }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = (char *)malloc((size_t)n + 1);
    if (!buf || fread(buf, 1, (size_t)n, f) != (size_t)n) {
        fprintf(stderr, "bench_data: short read %s\n", path);
        exit(2);
    }
    fclose(f);
    buf[n] = 0;
    *len = (size_t)n;
    return buf;
}

static double file_kb(const char *path) {
    size_t n;
    char *b = read_file(path, &n);
    free(b);
    return (double)n / 1024.0;
}

static unsigned heap_bytes(void) {
#ifdef HAVE_MALLINFO2
    return (unsigned)mallinfo2().uordblks;
#else
    return 0;
#endif
}

/* ------------------------------------------------------------------ */
/* D. dialogue: libfyaml runtime vs dlg2c bake                         */
/* ------------------------------------------------------------------ */

static void dlg_walk_sink(const ame_dialogue_scene *s) {
    ame_dialogue_rt rt;
    const ame_dlg_line *l = ame_dlg_start(&rt, s);
    char evs[4][AME_DLG_NAME];
    int steps = 0;
    while (l && steps++ < 10000) {
        g_sink += (double)l->text[0] + (double)rt.cur;
        g_sink += ame_dlg_take_events(&rt, evs, 4);
        l = l->choice_count > 0 ? ame_dlg_select(&rt, 0) : ame_dlg_advance(&rt);
    }
}

struct dlg_ctx {
    const char *text;
    int len;
    const ame_dialogue_scene *baked;
};

#ifdef AME_BENCH_HAVE_FYAML
static ame_dialogue_scene g_dlg; /* ~200 KiB: keep it static */

static void op_dlg_parse(void *v) {
    struct dlg_ctx *c = (struct dlg_ctx *)v;
    char err[256];
    if (!ame_dlg_load_yaml_string(c->text, c->len, &g_dlg, err, (int)sizeof err)) {
        fprintf(stderr, "bench_data: dialogue parse failed: %.200s\n", err);
        exit(2);
    }
    g_sink += (double)g_dlg.count;
}
#endif

#ifdef AME_BENCH_HAVE_FYAML
static void op_dlg_walk_rt(void *v) {
    struct dlg_ctx *c = (struct dlg_ctx *)v;
    dlg_walk_sink(&g_dlg);
    (void)c;
}
#endif

static void op_dlg_walk_baked(void *v) {
    struct dlg_ctx *c = (struct dlg_ctx *)v;
    dlg_walk_sink(c->baked);
}

static void bench_dialogue(const char *fixdir) {
    printf("DIALOGUE - libfyaml runtime parse vs dlg2c bake\n");
    struct {
        const char *yaml;
        const ame_dialogue_scene *baked;
        int want_lines;
    } FX[] = {
        {"dialogue_small.yaml", &bench_dialogue_small, 8},
        {"dialogue_medium.yaml", &bench_dialogue_medium, 64},
        {"dialogue_large.yaml", &bench_dialogue_large, 256},
    };
    char path[512];
    for (size_t i = 0; i < sizeof FX / sizeof FX[0]; i++) {
        snprintf(path, sizeof path, "%s/%s", fixdir, FX[i].yaml);
        size_t len;
        char *text = read_file(path, &len);
        struct dlg_ctx ctx = {text, (int)len, FX[i].baked};
        char name[96];
#ifdef AME_BENCH_HAVE_FYAML
        /* correctness first: the timed parse must be the tested one */
        op_dlg_parse(&ctx);
        if (g_dlg.count != FX[i].want_lines) {
            fprintf(stderr, "bench_data: %s parsed %d lines, want %d\n",
                    FX[i].yaml, g_dlg.count, FX[i].want_lines);
            exit(2);
        }
        double ms = time_ms(op_dlg_parse, &ctx);
        snprintf(name, sizeof name, "cold parse, runtime libfyaml (%s)",
                 FX[i].yaml);
        row_cold(name, ms, NULL);
        snprintf(name, sizeof name, "steady heap after load (%s)", FX[i].yaml);
#ifdef HAVE_MALLINFO2
        {
            char err[256];
            unsigned h0 = heap_bytes();
            if (!ame_dlg_load_yaml_string(ctx.text, ctx.len, &g_dlg, err,
                                          (int)sizeof err))
                exit(2);
            unsigned h1 = heap_bytes();
            row_size(name, (double)(h1 - h0) / 1024.0, "KiB",
                     "(libfyaml document heap is freed inside the call)");
        }
#else
        row_na(name, "(no heap meter; scene is fixed-size stack/static data)");
#endif
        snprintf(name, sizeof name, "hot walk, runtime scene (%s)", FX[i].yaml);
        row_other(name, time_ms(op_dlg_walk_rt, &ctx) * 1e3, "us", NULL);
#else
        (void)heap_bytes;
        snprintf(name, sizeof name, "cold parse, runtime libfyaml (%s)",
                 FX[i].yaml);
        printf("  %-48s %10s   %s\n", name, "n/a",
               "loader absent (dialogue_yaml.c not built on this target)");
#endif
        snprintf(name, sizeof name, "hot walk, baked scene (%s)", FX[i].yaml);
        row_other(name, time_ms(op_dlg_walk_baked, &ctx) * 1e3, "us",
                  "(identical walker, data pre-linked)");
        free(text);
    }
    /* the bake has NO load step: the scene is const data in the image */
    row_cold("cold load, dlg2c baked scene (all sizes)", 0.0,
             "(no load step: const data in the image)");
    row_size("resident size, ame_dialogue_scene (per scene)",
             (double)sizeof(ame_dialogue_scene) / 1024.0, "KiB",
             "(fixed cap: AME_DLG_LINES=256)");
    {
        char apath[512];
        snprintf(apath, sizeof apath, "%s/dialogue_large.yaml", fixdir);
        row_size("artifact, dialogue_large.yaml source", file_kb(apath), "KiB",
                 NULL);
        snprintf(apath, sizeof apath, "%s/dialogue_large_baked.c", fixdir);
        row_size("artifact, dialogue_large_baked.c emitted", file_kb(apath),
                 "KiB", "(compiled into .rodata; .o size in BENCH_REPORT.md)");
    }
}

/* ------------------------------------------------------------------ */
/* L. levels: ame_obj_parse/load_file runtime vs level_to_c.py bake    */
/* ------------------------------------------------------------------ */

static void mesh_walk_sink(const ame_mesh *m) {
    double acc = 0;
    for (int g = 0; g < m->group_count; g++) {
        acc += (double)m->groups[g].name[0] + m->groups[g].idx_count;
        for (int i = m->groups[g].first_idx;
             i < m->groups[g].first_idx + m->groups[g].idx_count; i++)
            acc += m->idx[i];
    }
    g_sink += acc;
}

struct obj_ctx {
    char *text;
    size_t len;
    const char *path;
};
static ame_mesh g_mesh;

static void op_obj_parse(void *v) {
    struct obj_ctx *c = (struct obj_ctx *)v;
    if (ame_obj_parse(c->text, &g_mesh) != 0) {
        fprintf(stderr, "bench_data: obj parse failed: %s\n", c->path);
        exit(2);
    }
    g_sink += (double)g_mesh.vert_count;
    ame_mesh_free(&g_mesh);
}

static void op_obj_load_file(void *v) {
    struct obj_ctx *c = (struct obj_ctx *)v;
    if (ame_obj_load_file(c->path, &g_mesh) != 0) {
        fprintf(stderr, "bench_data: obj load failed: %s\n", c->path);
        exit(2);
    }
    g_sink += (double)g_mesh.vert_count;
    ame_mesh_free(&g_mesh);
}

static void op_obj_walk(void *v) {
    (void)v;
    mesh_walk_sink(&g_mesh);
}

static void bench_levels(const char *fixdir, const char *obj_large,
                          const char *level_gen) {
    printf("LEVELS - ame_obj_parse/load_file runtime vs level_to_c.py bake\n");
    char path[512];
    const char *labels[3] = {"obj_small.obj", "obj_medium.obj",
                             "biscuit.obj [large/shipped]"};
    for (int i = 0; i < 3; i++) {
        const char *p;
        if (i < 2) {
            snprintf(path, sizeof path, "%s/%s", fixdir, labels[i]);
            p = path;
        } else {
            p = obj_large;
        }
        struct obj_ctx ctx;
        ctx.path = p;
        ctx.text = read_file(p, &ctx.len);
        char name[96];
        double ms = time_ms(op_obj_parse, &ctx);
        snprintf(name, sizeof name, "cold parse, runtime ame_obj_parse (%s)",
                 labels[i]);
        row_cold(name, ms, NULL);
        /* one parsed mesh in hand for the walk + heap rows */
        if (ame_obj_parse(ctx.text, &g_mesh) != 0) exit(2);
        snprintf(name, sizeof name, "heap for parsed mesh (%s)", labels[i]);
#ifdef HAVE_MALLINFO2
        {
            unsigned h0 = heap_bytes();
            ame_mesh tmp;
            if (ame_obj_parse(ctx.text, &tmp) != 0) exit(2);
            unsigned h1 = heap_bytes();
            ame_mesh_free(&tmp);
            row_size(name, (double)(h1 - h0) / 1024.0, "KiB",
                     "(verts+idx+groups, resident until free)");
        }
#else
        row_size(name,
                 ((double)g_mesh.vert_count * (double)sizeof(ame_mesh_vert) +
                  (double)g_mesh.idx_count * 4.0 +
                  (double)g_mesh.group_count * (double)sizeof(ame_mesh_group)) /
                     1024.0,
                 "KiB", "(verts+idx+groups counted directly)");
#endif
        snprintf(name, sizeof name, "hot mesh walk (%s)", labels[i]);
        row_other(name, time_ms(op_obj_walk, &ctx) * 1e3, "us",
                  "(group + index consume, gameplay.c shape)");
        ame_mesh_free(&g_mesh);
        free(ctx.text);
    }
    /* end-to-end dev path: file read + parse (gameplay.c calls this) */
    struct obj_ctx ctx;
    ctx.path = obj_large;
    ctx.text = NULL;
    row_cold("cold load, ame_obj_load_file end-to-end (biscuit.obj)",
             time_ms(op_obj_load_file, &ctx), NULL);
    row_size("artifact, biscuit.obj source (runtime path)",
             file_kb(obj_large), "KiB", NULL);
    row_size("artifact, level_gen.c emitted (bake path)",
             file_kb(level_gen), "KiB",
             "(compiled in; segs/boxes/markers/tris arrays)");
}

/* ------------------------------------------------------------------ */
/* S. settings: create+validation+lookup+bind vs static table          */
/* ------------------------------------------------------------------ */

static int sink_applier(const char *id, const ame_setting_value *v, void *u) {
    (void)id;
    (void)v;
    (void)u;
    return 0;
}

struct set_ctx {
    char *text;
    size_t len;
    ame_settings *s; /* the long-lived catalog for hot rows */
};

static void op_set_create(void *v) {
    struct set_ctx *c = (struct set_ctx *)v;
    ame_settings *s = ame_settings_create(c->text, c->len);
    if (!s) {
        fprintf(stderr, "bench_data: settings parse failed\n");
        exit(2);
    }
    g_sink += (double)ame_settings_count(s);
    ame_settings_destroy(s);
}

static void op_set_lookup(void *v) {
    struct set_ctx *c = (struct set_ctx *)v;
    size_t n = ame_settings_count(c->s);
    ame_setting_info info;
    double acc = 0;
    for (size_t k = 0; k < n; k++) {
        ame_settings_info_at(c->s, k, &info);
        acc += (double)info.type + (double)info.id[0];
    }
    g_sink += acc;
}

/* One full recurring pipeline pass over the catalog: bind every bindable
 * row the way settings.h prescribes (LIVE rows take a NULL applier,
 * non-live rows need one to become implemented), stage a changed value
 * on every valued row (alternating phases so each pass re-dirties the
 * previous pass's values), then apply. Measured BEFORE this rewrite the
 * row lied twice over: live rows rejected the non-NULL applier (bind
 * silently failed) and apply() skipped clean rows after the first
 * iteration, so most timed iterations measured near nothing. */
static ame_setting_value mutated_value(const ame_setting_info *info,
                                       const ame_setting_value *base,
                                       const ame_settings *s, const char *id,
                                       char *sbuf, size_t sbuf_sz) {
    ame_setting_value v = *base;
    switch (info->type) {
    case AME_SETTING_BOOL:
        v.as.b = !base->as.b;
        break;
    case AME_SETTING_INT: {
        int64_t x = base->as.i + 1;
        if (info->has_max && x > info->max.as.i) x = base->as.i - 1;
        if (info->has_min && x < info->min.as.i) x = base->as.i;
        v.as.i = x;
        break;
    }
    case AME_SETTING_FLOAT: {
        double x = base->as.f + 1.0;
        if (info->has_max && x > info->max.as.f) x = base->as.f - 1.0;
        if (info->has_min && x < info->min.as.f) x = base->as.f;
        v.as.f = x;
        break;
    }
    case AME_SETTING_ENUM: {
        size_t n = info->option_count, idx = 0;
        for (size_t i = 0; i < n; i++) {
            const char *o = ame_settings_option_at(s, id, i);
            if (base->as.s && o && !strcmp(base->as.s, o)) {
                idx = i + 1;
                break;
            }
        }
        if (n) v.as.s = ame_settings_option_at(s, id, idx % n);
        break;
    }
    case AME_SETTING_STRING:
        snprintf(sbuf, sbuf_sz, "%s~", base->as.s ? base->as.s : "x");
        v.as.s = sbuf;
        break;
    default:
        break;
    }
    return v;
}

static int s_phase;

static void op_set_bind_apply(void *v) {
    struct set_ctx *c = (struct set_ctx *)v;
    size_t n = ame_settings_count(c->s);
    int phase = s_phase++;
    for (size_t k = 0; k < n; k++) {
        ame_setting_info info;
        ame_settings_info_at(c->s, k, &info);
        if (info.type == AME_SETTING_HEADER || info.type == AME_SETTING_SPACER)
            continue;
        ame_settings_bind(c->s, info.id, info.live ? NULL : sink_applier, NULL);
    }
    char sbuf[96];
    for (size_t k = 0; k < n; k++) {
        ame_setting_info info;
        ame_settings_info_at(c->s, k, &info);
        if (info.type == AME_SETTING_HEADER || info.type == AME_SETTING_SPACER ||
            info.type == AME_SETTING_ACTION)
            continue;
        ame_setting_value base;
        if (!ame_settings_default(c->s, info.id, &base))
            continue;
        ame_setting_value val =
            mutated_value(&info, &base, c->s, info.id, sbuf, sizeof sbuf);
        if (phase & 1)
            ame_settings_set(c->s, info.id, &val);
        else
            ame_settings_set(c->s, info.id, &base);
    }
    g_sink += (double)ame_settings_apply(c->s);
}

static void op_static_walk(void *v) {
    (void)v;
    double acc = 0;
    for (size_t k = 0; k < BENCH_SETTINGS_LARGE_ROWS; k++) {
        /* copy the row exactly like ame_settings_info_at does - a field
         * peek would flatter the static table unfairly */
        ame_setting_info dst = k_static_table[k];
        acc += (double)dst.id[0] + dst.type + (double)dst.live;
    }
    g_sink += acc;
}

static void bench_settings(const char *fixdir, const char *catalog) {
    printf("SETTINGS - ame_settings_create()+validation+lookup+bind vs"
           " static table\n");
    char path[512];
    struct {
        const char *file;
        const char *label;
    } FX[] = {
        {"settings_small.toml", "settings_small.toml"},
        {"settings_medium.toml", "settings_medium.toml"},
        {"settings_large.toml", "settings_large.toml"},
        {NULL, "settings_catalog.toml [shipped]"},
    };
    for (size_t i = 0; i < sizeof FX / sizeof FX[0]; i++) {
        const char *p;
        if (FX[i].file) {
            snprintf(path, sizeof path, "%s/%s", fixdir, FX[i].file);
            p = path;
        } else {
            p = catalog;
        }
        struct set_ctx ctx;
        ctx.text = read_file(p, &ctx.len);
        ctx.s = ame_settings_create(ctx.text, ctx.len);
        if (!ctx.s) {
            fprintf(stderr, "bench_data: settings parse failed: %s: %s\n",
                    p, ame_last_error_detail());
            exit(2);
        }
        char name[96];
        double ms = time_ms(op_set_create, &ctx);
        snprintf(name, sizeof name, "cold parse, create+validate (%s)",
                 FX[i].label);
        row_cold(name, ms, NULL);
        snprintf(name, sizeof name, "hot lookup, info_at full walk (%s)",
                 FX[i].label);
        row_other(name, time_ms(op_set_lookup, &ctx) * 1e3, "us", NULL);
        snprintf(name, sizeof name, "hot bind+set+apply, full pass (%s)",
                 FX[i].label);
        row_other(name, time_ms(op_set_bind_apply, &ctx) * 1e3, "us", NULL);
        snprintf(name, sizeof name, "heap for created catalog (%s)",
                 FX[i].label);
#ifdef HAVE_MALLINFO2
        {
            unsigned h0 = heap_bytes();
            ame_settings *tmp = ame_settings_create(ctx.text, ctx.len);
            unsigned h1 = heap_bytes();
            ame_settings_destroy(tmp);
            row_size(name, (double)(h1 - h0) / 1024.0, "KiB",
                     "(rows + strings, resident until destroy)");
        }
#else
        row_na(name, "(no heap meter on this target)");
#endif
        ame_settings_destroy(ctx.s);
        free(ctx.text);
    }
    /* the bake side: static generated ame_setting_info table (fixtures/
     * settings_large_table.h - what tools/settings_schema_gen would emit) */
    row_cold("cold load, static generated table (all sizes)", 0.0,
             "(no load step: const data in the image)");
    row_other("hot lookup, static table full walk (settings_large_table.h)",
              time_ms(op_static_walk, NULL) * 1e3, "us",
              "(same info_at shape, no runtime create)");
    row_size("resident size, static table (100 rows)",
             (double)sizeof(k_static_table) / 1024.0, "KiB", NULL);
    {
        char apath[512];
        snprintf(apath, sizeof apath, "%s/settings_large.toml", fixdir);
        row_size("artifact, settings_large.toml source", file_kb(apath), "KiB",
                 NULL);
        snprintf(apath, sizeof apath, "%s/settings_large_table.h", fixdir);
        row_size("artifact, settings_large_table.h emitted", file_kb(apath),
                 "KiB", "(compiled into .rodata)");
    }
}

/* ------------------------------------------------------------------ */

int main(int argc, char **argv) {
    const char *fixdir = argc > 1 ? argv[1] : "benches/fixtures";
    const char *obj_large = argc > 2 ? argv[2] : "assets/level/biscuit.obj";
    const char *catalog =
        argc > 3 ? argv[3] : "examples/biscuit/settings_catalog.toml";
    const char *level_gen = argc > 4 ? argv[4] : "examples/biscuit/level_gen.c";

    printf("bench_data: authored-data load (runtime parse vs bake) - #8 S21\n");
    printf("B1 budget: 1000 ms cold authored-data load per target "
           "(fixed 2026-11-19, pre-measurement)\n");
#if defined(__EMSCRIPTEN__)
    printf("target: wasm32 (emscripten, node host)\n");
#elif defined(__arm__)
    printf("target: armv7 (qemu-arm-static TCG PROXY - NOT a device)\n");
#else
    printf("target: x86-64 (host)\n");
#endif
#ifdef AME_BENCH_HAVE_FYAML
    printf("dialogue loader: PRESENT (libfyaml linked)\n");
#else
    printf("dialogue loader: ABSENT (dialogue_yaml.c not built - bake-only)\n");
#endif
#ifdef HAVE_MALLINFO2
    printf("heap meter: mallinfo2\n");
#else
    printf("heap meter: n/a on this target\n");
#endif
    printf("sizeof ame_dialogue_scene = %u B, ame_mesh = %u B,"
           " ame_setting_info = %u B\n",
           (unsigned)sizeof(ame_dialogue_scene), (unsigned)sizeof(ame_mesh),
           (unsigned)sizeof(ame_setting_info));
    printf("(medians of 5 batches; cold rows carry the B1 verdict)\n\n");

    bench_dialogue(fixdir);
    printf("\n");
    bench_levels(fixdir, obj_large, level_gen);
    printf("\n");
    bench_settings(fixdir, catalog);
    printf("\nsink=%g\n", (double)g_sink);
    return 0;
}
