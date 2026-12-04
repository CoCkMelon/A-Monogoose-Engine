/* Native Biscuit app-adapter persistence wall times. Run via the Python
 * wrapper, which supplies a private temporary working directory. */
#include "save_game.h"
#include "sim.h"
#include "watch_settings.h"
#include "../src/internal/toml_private.h"
#include <SDL3/SDL.h>
#include <ame/error.h>
#include <ame/fs.h>
#include <ame/obj.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define WARMUP 20
#define SAMPLES 200
#define PROGRESS "bench-progress.toml"
#define WATCH "bench-watch.toml"
static const char *pref(void) { return "./"; }
static int compare_double(const void *a, const void *b) {
  double x = *(const double *)a, y = *(const double *)b;
  return (x > y) - (x < y);
}
static double micros(Uint64 start, Uint64 end, Uint64 freq) {
  return (double)(end - start) * 1000000.0 / (double)freq;
}
static void report(const char *name, double *samples) {
  qsort(samples, SAMPLES, sizeof *samples, compare_double);
  /* Nearest rank percentiles, including the median. */
  printf("%-24s p50 %9.2f  p95 %9.2f  max %9.2f us\n", name,
         samples[SAMPLES / 2 - 1], samples[SAMPLES * 95 / 100 - 1],
         samples[SAMPLES - 1]);
}
static long file_size(const char *name) {
  FILE *f = fopen(name, "rb");
  if (!f)
    return -1;
  if (fseek(f, 0, SEEK_END)) {
    fclose(f);
    return -1;
  }
  long n = ftell(f);
  fclose(f);
  return n;
}
static int fail(const char *what) {
  fprintf(stderr, "benchmark failed: %s: %s\n", what, ame_last_error_detail());
  return 1;
}
int main(int argc, char **argv) {
  if (argc != 2 || strcmp(argv[1], "--private-workspace") != 0) {
    fprintf(stderr, "Run using run_biscuit_persistence.py; requires an empty "
                    "private working directory.\n");
    return 1;
  }
  /* The wrapper's fresh temporary cwd is a precondition. Refuse existing
   * destinations rather than intentionally overwriting any other files. */
  FILE *f = fopen(PROGRESS, "rb");
  if (f) {
    fclose(f);
    return fail("progress destination exists");
  }
  f = fopen(WATCH, "rb");
  if (f) {
    fclose(f);
    return fail("watch destination exists");
  }
  ame_fs_ops ops = {.pref_path = pref};
  ame_fs_set_ops(&ops);
  Uint64 freq = SDL_GetPerformanceFrequency();
  if (!freq)
    return fail("clock frequency");
  BfWatchSettings watch;
  if (bf_watch_settings_init(&watch, WATCH, NULL, NULL) != -2 ||
      !bf_watch_visible(&watch) || !bf_watch_toggle(&watch) ||
      bf_watch_visible(&watch) || !bf_watch_save(&watch, WATCH))
    return fail("initial watch save");
  ame_mesh mesh;
  if (ame_obj_load_file(BF_LEVEL_OBJ, &mesh) != 0)
    return fail("fixture OBJ load");
  ame_mesh_free(&mesh);
  bf_reset(1);
  int cookie = -1;
  for (int i = 0; i < BF_MAX_FUEL; ++i)
    if (G.fuel_present[i] && !strcmp(G.fuel_id[i], "C_cookie_00"))
      cookie = i;
  if (cookie < 0)
    return fail("fixture cookie");
  bf_skip_dialogue();
  bf_teleport(G.fuel_x[cookie], G.fuel_y[cookie]);
  bf_tick(0.001f, 0.001);
  if (G.fuel_pool.alive[cookie])
    return fail("fixture cookie not collected");
  bf_lock(&G.mu);
  G.car.fuel = 37.5f;
  bf_unlock(&G.mu);
  if (bf_save_progress(PROGRESS) != 0)
    return fail("initial progress save");
  int pickups = 0;
  for (int i = 0; i < BF_MAX_FUEL; ++i)
    pickups += !!G.fuel_present[i];
  long progress_bytes = file_size(PROGRESS), watch_bytes = file_size(WATCH);
  if (progress_bytes <= 0 || watch_bytes <= 0 || pickups == 0 || G.n_spawn == 0)
    return fail("fixture size or marker count");
  /* Reuse the exact emitted save as an in-memory parser-only reference. */
  char fixture[8192], final_fixture[8192];
  if ((size_t)progress_bytes >= sizeof fixture)
    return fail("fixture too large for parser reference");
  f = fopen(PROGRESS, "rb");
  if (!f)
    return fail("open parser fixture");
  size_t fixture_len = fread(fixture, 1, sizeof fixture, f);
  int file_ok = !ferror(f) && feof(f);
  if (fclose(f) != 0)
    file_ok = 0;
  if (!file_ok || fixture_len != (size_t)progress_bytes)
    return fail("read parser fixture");
  printf("Biscuit native adapter; warmup=%d samples=%d; save=%ld B (%d "
         "pickups, %d spawns), watch=%ld B (one bool)\n",
         WARMUP, SAMPLES, progress_bytes, pickups, G.n_spawn, watch_bytes);
  double save[SAMPLES], reset[SAMPLES], restore[SAMPLES], together[SAMPLES];
  double progress_cycle[SAMPLES], progress_io[SAMPLES];
  double watch_save[SAMPLES], watch_init[SAMPLES], watch_cycle[SAMPLES];
  double parse_only[SAMPLES];
  for (int i = -WARMUP; i < SAMPLES; ++i) {
    Uint64 t0 = SDL_GetPerformanceCounter();
    if (bf_save_progress(PROGRESS) != 0)
      return fail("progress save");
    Uint64 t1 = SDL_GetPerformanceCounter();
    bf_reset(1);
    Uint64 t2 = SDL_GetPerformanceCounter();
    if (bf_restore_progress(PROGRESS) != 0 || G.car.fuel != 37.5f ||
        strcmp(G.fuel_id[cookie], "C_cookie_00") || G.fuel_pool.alive[cookie])
      return fail("progress restore verification");
    Uint64 t3 = SDL_GetPerformanceCounter();
    if (!bf_watch_save(&watch, WATCH))
      return fail("watch save");
    Uint64 t4 = SDL_GetPerformanceCounter();
    BfWatchSettings loaded;
    if (bf_watch_settings_init(&loaded, WATCH, NULL, NULL) != 0 ||
        bf_watch_visible(&loaded))
      return fail("watch load verification");
    bf_watch_settings_shutdown(&loaded);
    Uint64 t5 = SDL_GetPerformanceCounter();
    toml_result_t parsed = toml_parse(fixture, (int)fixture_len);
    bool parsed_ok = parsed.ok && toml_get(parsed.toptab, "save").type == TOML_TABLE &&
                     toml_get(parsed.toptab, "game").type == TOML_TABLE &&
                     toml_get(parsed.toptab, "pickups").type == TOML_TABLE;
    toml_free(parsed);
    if (!parsed_ok)
      return fail("parser fixture verification");
    Uint64 t6 = SDL_GetPerformanceCounter();
    if (i >= 0) {
      save[i] = micros(t0, t1, freq);
      reset[i] = micros(t1, t2, freq);
      restore[i] = micros(t2, t3, freq);
      together[i] = micros(t1, t3, freq);
      progress_cycle[i] = micros(t0, t3, freq);
      /* Sum the two persistence spans from this iteration, excluding reset.
       * The timer checks and restore postcondition are still included. */
      progress_io[i] = save[i] + restore[i];
      watch_save[i] = micros(t3, t4, freq);
      watch_init[i] = micros(t4, t5, freq);
      watch_cycle[i] = micros(t3, t5, freq);
      parse_only[i] = micros(t5, t6, freq);
    }
  }
  /* A parser comparison is only meaningful if the final emitted fixture is
   * the same byte sequence we loaded for the in-memory parser measurement. */
  f = fopen(PROGRESS, "rb");
  if (!f)
    return fail("open final parser fixture");
  size_t final_len = fread(final_fixture, 1, sizeof final_fixture, f);
  file_ok = !ferror(f) && feof(f);
  if (fclose(f) != 0)
    file_ok = 0;
  if (!file_ok || final_len != fixture_len || memcmp(final_fixture, fixture, fixture_len))
    return fail("parser fixture changed during benchmark");
  bf_watch_settings_shutdown(&watch);
  report("progress save", save);
  report("course reset", reset);
  report("progress restore", restore);
  report("reset + restore", together);
  report("save + reset + restore", progress_cycle);
  report("save + restore no reset", progress_io);
  report("watch save", watch_save);
  report("watch init + load", watch_init);
  report("watch save + init/load", watch_cycle);
  report("same save parse + free", parse_only);
  puts("Wall time; warm filesystem cache; no fsync, browser sync, render, UI "
       "or simulation scheduling.");
  return 0;
}
