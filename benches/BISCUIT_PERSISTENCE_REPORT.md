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

## Follow-up: paired cycles and same-fixture parse reference

The driver now also reports three paired results from each individual iteration:
`save + reset + restore` is the wall-clock span from before saving until the
restore postcondition, including the required reset; `save + restore no reset`
is the sum of that iteration's two **non-contiguous** save and restore spans,
with the reset span removed; `watch save + init/load` is a continuous paired
span. The no-reset sum is a component view, **not a valid standalone reload
procedure**: Biscuit still requires the fresh reset between save and restore.
Percentiles are computed after pairing per iteration, not by adding separate
p50s. Timer reads and postcondition checks are part of these measurements.

The same loop now parses and frees the exact 463-byte emitted save in memory,
checking that the three expected root sections are tables; this reference
includes allocation, parsing, three lookups and freeing, not file access or
Biscuit's schema checks. The benchmark checks the final emitted save is
byte-identical to the parser input. It is a useful *same-fixture* reference,
not a decomposition: `progress restore` also does fresh-state capture, file
read, version and app validation, commit and verification. Do **not** subtract
the parser median from restore and label the remainder disk I/O. Likewise the
save timer combines snapshot, formatting, write/close, TOML reparse and
replacement. No independent write-vs-replace instrumentation is claimed, and
there is no sync in this benchmark: native `ame_fs_sync` is a no-op, not
`fsync`; browser IDBFS sync needs an asynchronous browser benchmark.

Re-run on the same sandbox/environment described above, with the updated
driver, five sequential processes per filesystem, 20 warmups and 200 samples
per process. These are a **new set**, not the earlier table; individual process
summaries live in `results/biscuit-persistence-paired/`. Values are µs,
median of five per-process p50s; p95 range is min–max of the five p95s, not
pooled. Source OBJ remains on ext4 for both cases.

| Path | tmpfs p50 | tmpfs p95 range | ext4 p50 | ext4 p95 range |
|---|---:|---:|---:|---:|
| progress save | 25.51 | 42.39–48.62 | 101.53 | 169.47–252.93 |
| course reset | 2529.29 | 2762.28–4519.72 | 2573.16 | 2802.41–4885.39 |
| progress restore | 23.93 | 37.67–43.87 | 27.63 | 36.94–61.71 |
| reset + restore | 2555.36 | 2821.82–4555.24 | 2599.51 | 2827.67–4949.89 |
| save + reset + restore | 2581.85 | 2865.04–4594.27 | 2703.36 | 2920.13–5168.81 |
| save + restore, no reset span | 50.00 | 73.46–83.83 | 137.16 | 197.84–310.86 |
| watch save | 20.18 | 26.09–32.49 | 96.09 | 120.50–181.13 |
| watch init + load | 9.21 | 14.84–16.81 | 13.88 | 18.72–101.35 |
| watch save + init/load | 29.34 | 45.81–51.10 | 111.33 | 138.88–223.49 |
| same save parse + free | 5.47 | 7.33–10.50 | 7.25 | 11.94–80.00 |

The earlier #133 parser-only result was 154.719–163.105 µs **CPU time per
operation**, using a synthetic 10,300-byte, 100-record settings-like document
and 10,000 iterations. The same-save reference above is **wall time**, with a
463-byte game save, three table lookups and 200 interleaved iterations. They
are different documents, operations, timing and samples: side-by-side numbers
are context, not a ratio or an estimate of file-I/O overhead. Full target
campaign, cold-start, AOT, and genuinely durable sync measurements remain open.
