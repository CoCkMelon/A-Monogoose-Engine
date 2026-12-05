"""
verify — check a carved level without playing it.

Answers three questions the current pipeline cannot:
  1. Does the authored intent hold?  (joins, monotonic x, declared budgets)
  2. Is it actually drivable?        (fixed-step controller, engine solver)
  3. Does it respect the solver's limits?  (speed ceiling, clearances, headroom)

Exit code is the verdict, so it drops into CI unchanged.

  python3 verify.py                # the bundled level
  python3 verify.py --tunnel-test  # measure the solver's tunneling limit
"""
from __future__ import annotations
import math, sys

import carve
import solver
from carve import LEVEL, CAR_RADIUS, MIN_HEADROOM, TOLERANCE


# ------------------------------------------------------------------ checks
def check_geometry(level=LEVEL):
    fails, notes = [], []
    for sec in level.sections:
        xs = [p[0] for p in sec.pts]
        if any(b <= a for a, b in zip(xs, xs[1:])):
            fails.append(f"{sec.name}: x is not strictly increasing (authored left-to-right)")
    solid = [s for s in level.sections if s.collide]
    for a, b in zip(solid, solid[1:]):
        gap = math.hypot(b.pts[0][0] - a.pts[-1][0], b.pts[0][1] - a.pts[-1][1])
        if gap > 1e-6:
            notes.append(f"discontinuity {a.name} -> {b.name}: {gap:.2f}u "
                         f"(intentional when the gap is the feature)")
    return fails, notes


def check_clearances(level=LEVEL):
    fails = []
    segs = carve.all_segments(level)
    for m in level.markers:
        if m.clear <= 0:
            continue
        best = min(math.hypot(m.x - qx, m.y - qy)
                   for (x0, y0, x1, y1, _nx, _ny) in segs
                   for qx, qy in [solver.closest(x0, y0, x1, y1, m.x, m.y)])
        if best < m.clear - TOLERANCE:
            fails.append(f"{m.id}: needs {m.clear:.2f}u clearance, has {best:.2f}u")
    return fails


def check_headroom(level=LEVEL):
    """Under a ceiling section the corridor must exceed MIN_HEADROOM."""
    fails = []
    floor_pts = []
    for sec in level.sections:
        if sec.collide and sec.solid_side == "up":
            floor_pts.extend(carve.resample(sec.pts))
    for ceil in (s for s in level.sections if s.solid_side == "down"):
        for cx, cy in carve.resample(ceil.pts):
            near = [fy for (fx, fy) in floor_pts if abs(fx - cx) <= 0.26]
            if not near:
                fails.append(f"{ceil.name} at x={cx:.2f}: no floor beneath the ceiling")
                continue
            clearance = cy - max(near)
            if clearance < MIN_HEADROOM - TOLERANCE:
                fails.append(f"{ceil.name} at x={cx:.2f}: headroom {clearance:.2f}u "
                             f"< minimum {MIN_HEADROOM:.2f}u")
    return fails


def check_speed_ceiling(level=LEVEL):
    """The solver resolves collisions after integration, so very fast bodies
    skip surfaces. The level declares a budget it must stay under."""
    limit = 2.0 * CAR_RADIUS / solver.DT
    if level.max_speed >= limit:
        return [f"declared max_speed {level.max_speed} >= solver limit {limit:.0f} u/s (2r/dt)"]
    return []


# ------------------------------------------------------------------ drivability
def drive(level=LEVEL, thrust=16.0, max_time=40.0):
    segs = carve.all_segments(level)
    sp = [m for m in level.markers if m.kind == "spawn"][0]
    x, y = sp.x, sp.y
    vx = vy = 0.0
    grounded, nrm = [False], [0.0, 1.0]
    t = peak = 0.0
    while t < max_time:
        x, y, vx, vy = solver.step(segs, x, y, vx, vy, thrust, grounded, nrm)
        t += solver.DT
        peak = max(peak, math.hypot(vx, vy))
        if peak > level.max_speed:
            return ("OVERSPEED", t, x, y, peak)
        if x >= level.goal_x - 0.3:
            return ("REACHED", t, x, y, peak)
        if y < -20.0:
            return ("FELL", t, x, y, peak)
    return ("TIMEOUT", t, x, y, peak)


def drivable_window(level=LEVEL):
    return [(th,) + drive(level, thrust=float(th))
            for th in (2, 4, 6, 8, 10, 12, 14, 16, 18, 20, 24)]


def tunnel_test(level=LEVEL):
    """Measure the speed at which a body passes through a flat surface.

    The solver resolves after integration, so a body travelling more than its
    own diameter in one step can skip a surface entirely. The boundary is NOT a
    clean 2r/dt: gravity adds up to r of extra travel inside the step, and
    landing depends on sampling phase, so failure is non-monotonic in speed.
    That is why this is measured and printed rather than written down as a
    formula people will then trust.
    """
    segs = carve.all_segments(level)
    flat = next(s for s in segs if abs(s[1]) < 1e-6 and abs(s[3]) < 1e-6)
    mx = (flat[0] + flat[2]) / 2
    rows = []
    for vy in (20, 60, 100, 130, 160, 175, 200, 250, 400):
        g, n = [False], [0.0, 1.0]
        x, y, vx, v = mx, flat[1] + 3.0, 0.0, -float(vy)
        for _ in range(600):
            v += solver.GRAVITY * solver.DT
            y += v * solver.DT
            _h, x, y, vx, v = solver.resolve(segs, x, y, vx, v, CAR_RADIUS, g, n)
            if g[0] and abs(v) < 1.0:
                break
        rows.append((vy, round(vy * solver.DT, 3), g[0] and y > flat[1] - 1.0))
    return rows


def main(argv):
    if "--tunnel-test" in argv:
        print(f"{'|vy|':>7s} {'v*dt':>7s}  result")
        for vy, travel, landed in tunnel_test():
            print(f"{vy:7d} {travel:7.3f}  {'LANDED' if landed else 'TUNNELED'}")
        return 0

    fails, notes = check_geometry()
    print(f"level '{LEVEL.name}'")
    for n in notes:
        print("  note:", n)
    for name, f in (("clearances", check_clearances()),
                    ("headroom", check_headroom()),
                    ("speed ceiling", check_speed_ceiling())):
        print(f"  {name:14s} {'PASS' if not f else 'FAIL'}")
        fails.extend(f)

    print("\n  drivability sweep (constant thrust, no steering):")
    print(f"    {'thrust':>6s} {'verdict':>9s} {'t':>6s} {'x':>7s} {'peak |v|':>9s}")
    window = drivable_window()
    for th, v, t, x, _y, peak in window:
        print(f"    {th:6d} {v:>9s} {t:6.2f} {x:7.2f} {peak:9.1f}")
    reached = [r for r in window if r[1] == "REACHED"]
    if not reached:
        fails.append("level is not completable at any swept thrust")
    else:
        lo = min(r[0] for r in reached)
        hi = max(r[0] for r in reached)
        print(f"\n    completable window: thrust {lo}..{hi}")
        print(f"    requires precision: {'yes' if lo == hi else 'no'}")

    print()
    if fails:
        for f in fails:
            print("  FAIL:", f)
        return 1
    print("  VERDICT: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
