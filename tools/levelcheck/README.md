# levelcheck — a level that can fail CI

A level is authored geometry **plus** a solver **plus** a controller. Today the
only thing that answers "is this drivable?" is a person playing it. This tool
answers it headlessly, from the level source, with the engine's own collision
path.

```
carve.py ──> build_scene.py ──> carve.blend + carve.obj   (scene, what ships)
         └─> verify.py       ──> PASS / FAIL + sweep      (does it hold together?)
```

One source, two consumers. No JSON sidecar, no DCC addon, nothing to desync —
the file you edit is the file that builds and the file that tests.

## Usage

```sh
python3 verify.py                # geometry, clearances, headroom, budget, drivability
python3 verify.py --tunnel-test  # measure where the solver loses fast bodies
python3 build_scene.py           # needs the bpy module; writes .blend + .obj
```

`verify.py` exits non-zero on failure, so it drops into a CI job unchanged.

## What it found

Run against the bundled level, first the author's own mistakes, then a property
of the engine:

1. **A marker 0.05u too close to the surface it had to clear.** Author error,
   invisible in a viewport.
2. **A ceiling 0.18u too low** where a later section climbed into it. Author
   error, only visible as an intermittent bump while playing.
3. **A declared speed budget below what the level's own jumps produce.** The
   number contradicted the geometry it was supposed to constrain.
4. **The solver loses fast bodies, non-monotonically.** See below.

## The speed ceiling (measured, not assumed)

`--tunnel-test` fires a body at a flat segment and reports whether it lands:

| |vy| (u/s) | v·dt | result |
|---|---|---|---|
| 100 | 0.400 | landed |
| 130 | 0.520 | **tunneled** |
| 160 | 0.640 | **tunneled** |
| 175 | 0.700 | landed |
| 200 | 0.800 | **tunneled** |
| 250 | 1.000 | landed |
| 400 | 1.600 | **tunneled** |

The failure is not a clean threshold. `2r/dt` predicts 170 u/s, but the body
also falls up to `r` inside one step, so the real condition is
`|v|·dt + ½g·dt² > 2r`, and where the sample lands decides whether you skip the
surface — hence 175 landing while 160 tunnels. This is the worst failure shape:
intermittent, speed-dependent, and it does not reproduce on the author's
machine. A level format should declare a speed budget and refuse content that
exceeds it, which is what `carve.Level.max_speed` does.

## Scope

The solver is ported from `examples/biscuit/physics.c` (`phys_circle_segs`) and
`phys_geo.c` (`bf_geo_circle_seg_xy`), kept deliberately close to the C so a
divergence shows up as a failing verdict instead of two implementations quietly
agreeing with themselves. It covers:

* one-sided segments with the `-0.10` underside tolerance
* ceilings (`ny < -0.25` clears `grounded`, so a ceiling is not a floor)
* AABB platforms and the fixed 250 Hz step

Not covered, and deliberately out of scope: multi-body contact, any rigid-body
solver, and whether the level is any *good*. `verify.py` proves completability
by a constant-thrust idiot; it says nothing about fun.
