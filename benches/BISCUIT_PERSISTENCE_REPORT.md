# Biscuit persistence adapter benchmark

This is a reproducible **native app-adapter** baseline, not a complete running
Biscuit frame, startup, or cross-platform durability benchmark. No optimization
or policy change is implied by these measurements. The prior `bench_toml`
measures a different synthetic parser-only workload; the results are not a
before/after comparison.

## Run

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DAME_BUILD_BENCHES=ON -DAME_FONT_FROM_COMMITTED=OFF
cmake --build build --target bench_biscuit_persistence
python3 benches/run_biscuit_persistence.py build/benches/bench_biscuit_persistence
# Or: ctest --test-dir build -R '^bench_biscuit_persistence$' -V
```

Python creates and removes an isolated temporary cwd; the binary must not be
run against a user data directory. The binary refuses existing readable fixture
names, but this is not a race-proof guard: **the private directory is required**.
The script strips the developer's `BF_LEVEL_OBJ` override and uses the OBJ path
compiled into the benchmark. Set `TMPDIR` (on platforms where Python honors it)
to put the isolated files on a different filesystem. Settings, save, audio, mesh, obj and prefab
components must be enabled; the benchmark is skipped for Emscripten. The CTest
registration also requires Python. Build the whole project in Release so
linked engine and application code are optimized, not just the driver.

## Workload and timer boundaries

The fixture uses Biscuit's real sim, current author OBJ marker list, v2 adapter
and `debug.watch` adapter. A real cookie trigger is collected and fuel set to
37.5; the settings boolean is toggled to false. The program saves them and
verifies the restored fuel, cookie, and setting on **every** iteration. It
reports fixture bytes and marker counts; in these runs they were 463 bytes,
5 pickups and 4 spawns, and a 33-byte one-bool settings file. It does not
represent a large save/catalog or measure compatibility failures.

After 20 warmup cycles, it measures 200 paired iterations using SDL's
performance counter (wall time), with the nearest-rank p50, p95 and max per
operation. `progress save` includes snapshot, manifest, serialization, temp
creation, validation, close and replace. `course reset` rebuilds the sim and
re-reads/parses the OBJ from the source tree. `progress restore` includes the
read, parse, validation, application and a small postcondition check, but
**not** reset; `reset + restore` measures the paired sum directly. `watch save`
includes replacement; `watch init + load` includes settings definition parse,
bind, file load, apply, visibility check and destruction. Times are sequential,
warm-cache, and include OS scheduling. No sync, fsync, browser IDBFS,
rendering, window/input dispatch, full game startup, cold-cache behavior,
contended app threads, network/remote storage, Android, Windows, or web is
included. Successful writes do not demonstrate power-loss durability.

## One sandbox observation

Debian 13 x86-64 sandbox, 2 exposed Intel Xeon 2.60 GHz vCPUs, clang 19.1.7,
CMake Release, SDL3 3.4.16. Each filesystem has five separate sequential
processes, each with 20 warmups + 200 samples. Fixture file directory was `/tmp`
(tmpfs) or the workspace (ext4); the source OBJ was on workspace ext4 in both
cases. Warm caches; shared virtualized host, no CPU isolation or OS load control.
All raw summaries are under `results/biscuit-persistence/`.

Values in microseconds: **median of five per-process p50s**; the adjacent p95
range is the min–max of the five per-process p95s, not a pooled percentile.
The sample maxima and variability are in the raw logs.

| Path | tmpfs p50 | tmpfs p95 range | ext4 p50 | ext4 p95 range |
|---|---:|---:|---:|---:|
| progress save | 27.43 | 45.49–57.99 | 118.22 | 148.43–306.00 |
| course reset (OBJ) | 2617.25 | 3091.49–5167.17 | 2665.00 | 3955.04–4880.41 |
| progress restore | 27.10 | 37.96–62.00 | 29.27 | 50.53–76.34 |
| reset + restore | 2642.62 | 3132.10–5217.17 | 2692.82 | 3997.61–4970.20 |
| watch save | 22.95 | 28.65–58.83 | 102.87 | 141.92–202.38 |
| watch init + load | 9.74 | 13.57–20.25 | 15.41 | 25.03–106.21 |

In this particular warm-cache fixture, reset/OBJ loading dominates the paired
restore median, and save timings vary substantially by filesystem. This is
not evidence that parsing is universally negligible or that target storage will
behave similarly. Neither a regression threshold nor platform conclusion can
be inferred from these five runs.
