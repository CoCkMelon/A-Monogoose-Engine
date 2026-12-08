# authoring_pipeline - the marker authoring chain, as one runnable example

This example has no gameplay. The **load path is the example**: it is the
shape→name→prefab→sidecar chain in one place, using only the shipped,
tested machinery (the #218 diagnostics and the #221 validator), with the
jam's real failure shapes running live and their failure output on screen
and on stderr.

## The chain, in order

| # | step | tool / API | artifact in | artifact out |
|---|------|-----------|-------------|--------------|
| 1 | author the level | Blender (headless `bpy.ops.wm.obj_export`, `tools/blender_to_obj.py`) | — | `level.blend` |
| 2 | export | same, object names = stable ids | `level.blend` | `level.obj` |
| 3 | load the tier | `ame_obj_load_file` (or `ame_obj_parse_str`) | `level.obj` | `ame_mesh` groups |
| 4 | gate 1: names | `ame_prefab_validate_name` + `ame_prefab_validate_names` (batch) | marker groups | grammar verdicts |
| 5 | gate 2: pre-flight | `ame_prefab_preflight` (resolve + game validator, **zero builder calls**) | names | every refusal diagnostic |
| 6 | gate 3: spawn | `ame_prefab_spawn` (builder) | accepted markers | live objects |
| 7 | tunables | `gen_sidecar.py` (codegen, **not** runtime parsing) | `pipeline_vars.toml` | `scene_ids.h` / `scene_vars.h` |

The OBJ contract (v1; the full spec lives in `docs/levels.txt`, **§2 NAME
GRAMMAR v1**):

* collider proxies = geometry groups (`g K_col_floor`, faces);
* markers = the `markers` group of ONE-VERTEX POINT groups, `o K_id`
  (the exact shape `tools/level_to_c.py` exports);
* kind letters come from the game's prefab registry (`P` `S` `C` `E` …
  reserved in `docs/levels.txt` §3); the id is stable - it never reuses
  or reorders between versions;
* data-shaped names (`Fuel120`, `Mine3`) are **banned** on purpose.

## Why gate by gate (and not one mega-validate)

Each gate has exactly one job and one diagnostic (one line, first failure,
all-or-nothing):

1. **names** (`#221`): shape per marker; the BATCH call is the only place
   duplicate stable ids can be seen (across names) - `E_slime_01` twice
   is an authoring bug, not last-one-wins;
2. **pre-flight** (`#219`): resolves the name against the registry and
   runs the game's validator (here: "one player per level") **before any
   builder runs**, so a 40-marker level never leaves 36 half-built;
3. **spawn** (`#218`): the builder itself, with `ame_last_error_detail()`
   on every refusal (`AME_PREFAB_DEBUG=0` ships none of this by design).

## Run it and capture it

```sh
cmake -S . -B build && cmake --build build -j --target authoring_pipeline
cd build
# terminal report (also rendered on screen):
SDL_VIDEODRIVER=offscreen SDL_AUDIO_DRIVER=dummy AME_FIXED_FRAME_DT=0.0166667 \
  ./examples/authoring_pipeline/authoring_pipeline
# screenshot under the shot policy (docs/golden-gate.txt):
SDL_VIDEODRIVER=offscreen SDL_AUDIO_DRIVER=dummy AME_FIXED_FRAME_DT=0.0166667 \
  AME_SHOT_PPM=pipeline_fail.ppm AME_SHOT_FRAMES=8 AME_SHOT_NOFLIP=1 \
  ./examples/authoring_pipeline/authoring_pipeline
```

The verdict report is printed at init (before the loop) and rendered on
screen; the PPM captures exactly that screen.

## The failure output (verbatim)

```
  authoring_pipeline - the marker chain, in order

  --- pipeline_ok.obj (the happy export) ---
    2 collider proxy group(s), 4 marker(s)
    P_player_01    ok
    S_spawn_01     ok
    C_cookie_01    ok
    C_cookie_02    ok
    => spawned 4/4 (player 1, sidecar tunables 5.0)

  --- pipeline_broken.obj (the jam's failure shapes) ---
    1 collider proxy group(s), 9 marker(s)
    E_slime_01     ok
    E_slime_01     ok
    Turet_01       FAIL  marker name 'Turet_01': must be <kind letter>_<id> (one uppercase kind letter, then stable id - e.g. 'E_slime_01'); data-shaped names like 'Fuel120' are banned
    Fuel120        FAIL  marker name 'Fuel120': must be <kind letter>_<id> (one uppercase kind letter, then stable id - e.g. 'E_slime_01'); data-shaped names like 'Fuel120' are banned
    Mine3          FAIL  marker name 'Mine3': must be <kind letter>_<id> (one uppercase kind letter, then stable id - e.g. 'E_slime_01'); data-shaped names like 'Fuel120' are banned
    Z_ghost_01     FAIL  prefab: no kind matches object name 'Z_ghost_01'
    P_player_02    ok
    P_player_03    FAIL  P_ validator: a player was already accepted in this tier (one player per level)
    C_cookie_01    ok
    tier batch   FAIL  marker name 'E_slime_01': duplicate (positions 0 and 1; the full name is the marker identity - a repeated stable id is an authoring bug, not last-one-wins)
    => tier REFUSED at GATE 1 (names): all-or-nothing, 0 spawned
```

Every line above is a shipped diagnostic (#218/#219/#221), not a local
re-derivation: the typo `Turet_01` is a **shape** failure under v1 (`Turret_01`
would be the kind letter), `Z_ghost_01` is the #218 resolve refusal, and
`P_player_03` is this example's validator speaking through #219's
`validate_fn`. The screen cuts lines at 78 columns; stderr carries them
full width.

## THE AUTHORITATIVE-ARTIFACT TABLE (who owns what)

If you change a column, regenerate everything to its RIGHT. Nothing right
of the export is ever edited by hand.

| artifact | produced by | edit it? | regenerate when it changes |
|----------|-------------|----------|-----------------------------|
| `level.blend` | the artist / DCC | **yes - this is the source** | (it IS the source) |
| `level.obj` | headless Blender export (`tools/blender_to_obj.py`) | **NEVER by hand** | whenever the `.blend` changes |
| generated C level (`tools/level_to_c.py` / `assimp2c`) | the exporters | **NEVER by hand** | whenever the `.obj` changes |
| `pipeline_vars.toml` (sidecar) | the designer / script | **yes - tunables live here** | — |
| `scene_ids.h` / `scene_vars.h` | `gen_sidecar.py` (codegen) | **NEVER by hand** | whenever the `.toml` changes (`--check` in CI) |
| prefab registry (game C) | the game | yes (it is code) | — |

The `.obj` is NEVER edited by hand; the generated headers are NEVER
edited by hand; names live ONLY in the export and the sidecar - the
runtime sees ids and structs (`docs/levels.txt`, "WHY A SIDE-CAR, NOT
PARSING").

## Where the rest of the pattern lives

* `docs/levels.txt` - the whole shape→name→prefab→sidecar pattern and
  the authoring-tool change contract (this table, full size);
* `examples/biscuit` - the same chain in a real game (6 registries,
  `bf_level_obj_path()` resolution, `bf_level_*_id` symbols);
* `tests/test_prefab.c` - #219 semantics (gates, reservation capacity
  pattern, refusal diagnostics);
* `tests/assets/marker_names*.obj` - #221's fixture tests (grammar and
  batch semantics live there, not here);
* `tools/gen_*.py` - the `--check` codegen idiom this example's
  `gen_sidecar.py` copies.
