"""
carve — a level authored as a single text source, consumed by two tools.

  build_scene.py  -> bpy  -> .blend + .obj   (what a human edits / what ships)
  verify.py       -> solver -> verdicts      (does it hold together?)

One source, two consumers. No sidecar, no JSON, no DCC addon, nothing to
desync: the file you read is the file that builds and the file that tests.

WHY A NEW LEVEL RATHER THAN A PORT
  biscuit already exists and works. Re-making it would prove nothing. This one
  targets the three things biscuit cannot do:
    1. prove itself drivable without a human playing it
    2. state its own tolerances (clearances, speed ceiling) and check them
    3. exercise the solver's one-sided normals in both directions (floor AND
       ceiling), which no existing level does
"""
from __future__ import annotations
import math
from dataclasses import dataclass, field

# ------------------------------------------------------------------ contract
# Every number that a validator can check lives here, not in prose.
TOLERANCE = 0.01          # world units
CAR_RADIUS = 0.34         # must match the controller
MAX_SPEED = 34.0          # declared budget; solver breaks at 2r/dt = 170 u/s
MIN_HEADROOM = 2.0 * CAR_RADIUS + 0.30   # a body must fit under a ceiling
SPAWN_CLEARANCE = CAR_RADIUS + 0.05

@dataclass
class Section:
    name: str
    pts: list[tuple[float, float]]      # polyline, resampled by arc length
    collide: bool = True
    solid_side: str = "up"              # "up" | "down" | "none" - which way the normal faces
    note: str = ""

@dataclass
class Marker:
    id: str
    kind: str
    x: float
    y: float
    yaw: float = 0.0
    clear: float = 0.0                  # required free distance to the nearest solid

@dataclass
class Level:
    name: str
    sections: list[Section]
    markers: list[Marker]
    goal_x: float
    max_speed: float = MAX_SPEED
    seed: int = 20261204

# ------------------------------------------------------------------ the level
# Design intent, per section. Coordinates are world units, +Y up, script is -Y.
LEVEL = Level(
    name="carve",
    goal_x=29.0,
    sections=[
        # A calm opening run: the player learns the throttle here, on flat ground.
        Section("start_run", [(-6, 0), (-3.5, 0), (-1, 0), (1.5, 0),
                              (4.0, 0), (6.5, 0), (9.0, 0),
                              (10.2, 0.35), (11.4, 0.74), (12.6, 1.14)],
                note="flat run, then a short climb"),

        # The gap. Deliberately before the ramp, so it reads as a hole, not a
        # jump you can see coming. No floor: no segment at all.
        # (absence is the feature - nothing to collide with)

        # Landing pad, one step LOWER than the launch, so a slow player who
        # clears the gap does not immediately overshoot.
        Section("landing", [(15.0, -0.85), (17.0, -0.85), (19.0, -0.85)],
                note="landing, 1.99 units below the lip"),

        # The tunnel: a solid ceiling, normals facing DOWN. This is the part no
        # existing level exercises - a one-sided surface above the player that
        # pushes down instead of up.
        Section("tunnel_ceiling", [(19.0, 2.55), (21.0, 2.55), (23.0, 2.55)],
                solid_side="down",
                note="ceiling; headroom must exceed MIN_HEADROOM"),

        # Decline out of the tunnel into the goal run.
        Section("descent", [(19.0, -0.85), (20.4, -0.10), (21.8, 0.60),
                            (23.2, 1.05), (24.6, 1.25)],
                note="climb out of the tunnel floor"),

        Section("goal_run", [(24.6, 1.25), (26.6, 1.25), (29.0, 1.25),
                             (31.0, 1.25)],
                note="flat approach to the goal"),
    ],
    markers=[
        Marker("S_spawn_00", "spawn", -5.0, 0.42, clear=SPAWN_CLEARANCE),
        Marker("C_fuel_01", "fuel",   3.0, 0.60, clear=0.20),
        Marker("W_saw_02",  "saw",   8.4, 0.60, clear=0.20),
        Marker("J_lip_03",  "jump",  12.6, 1.54, clear=0.20),
        Marker("C_fuel_04", "fuel",  17.8, -0.45, clear=0.20),
        Marker("M_gate_05", "mine",  22.0, 0.30, clear=0.20),
        Marker("G_goal_06", "goal",  29.0, 1.59, clear=0.20),
    ],
)

# ------------------------------------------------------------------ geometry
SAMPLES_PER_UNIT = 4.0

def resample(pts, step=None):
    """Arc-length resample a polyline. Deterministic, no RNG."""
    step = step or (1.0 / SAMPLES_PER_UNIT)
    out = []
    for (x0, y0), (x1, y1) in zip(pts, pts[1:]):
        d = math.hypot(x1 - x0, y1 - y0)
        n = max(1, int(round(d / step)))
        for i in range(n):
            t = i / n
            out.append((x0 + (x1 - x0) * t, y0 + (y1 - y0) * t))
    out.append(pts[-1])
    return out

def section_segments(sec: Section):
    """(x0,y0,x1,y1,nx,ny) per sub-segment, normal = left of tangent."""
    pts = resample(sec.pts)
    out = []
    for (x0, y0), (x1, y1) in zip(pts, pts[1:]):
        dx, dy = x1 - x0, y1 - y0
        ln = math.hypot(dx, dy)
        if ln < 1e-9:
            continue
        nx, ny = -dy / ln, dx / ln          # left of tangent
        if sec.solid_side == "down":
            nx, ny = -nx, -ny
        elif sec.solid_side == "none":
            continue
        out.append((x0, y0, x1, y1, nx, ny))
    return out

def all_segments(level: Level = LEVEL):
    segs = []
    for sec in level.sections:
        if sec.collide:
            segs.extend(section_segments(sec))
    return segs

def extents(level: Level = LEVEL):
    xs = [p[0] for s in level.sections for p in s.pts]
    ys = [p[1] for s in level.sections for p in s.pts]
    return (min(xs), max(xs)), (min(ys), max(ys))
