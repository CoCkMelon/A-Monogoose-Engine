"""
solver — the engine's collision path, ported to Python for offline testing.

Ported line-for-line from examples/biscuit/physics.c (phys_circle_segs) and
phys_geo.c (bf_geo_circle_seg_xy). Kept deliberately close to the C so that a
divergence between this and the engine shows up as a failing verdict instead of
two implementations quietly agreeing with themselves.

Deliberate choices, all of which the engine also makes:
  * one-sided segments: a body is pushed out along the author's normal, and a
    body more than UNDERSIDE_TOL behind the surface is ignored (physics.c)
  * no continuous collision: motion is resolved after integration, so a fast
    body can pass through a surface. The limit is MEASURED (verify.py
    --tunnel-test), not asserted from a formula.
"""
from __future__ import annotations

GRAVITY = -22.0          # world units / s^2, -Y (examples/biscuit/config.h)
CAR_RADIUS = 0.34
DT = 1.0 / 250.0
UNDERSIDE_TOL = -0.10


def closest(x0, y0, x1, y1, px, py):
    dx, dy = x1 - x0, y1 - y0
    l2 = dx * dx + dy * dy
    t = 0.0 if l2 < 1e-12 else max(0.0, min(1.0, ((px - x0) * dx + (py - y0) * dy) / l2))
    return x0 + t * dx, y0 + t * dy


def resolve(segs, x, y, vx, vy, r, grounded, nrm):
    """Resolve a circle against one-sided segments. Mutates grounded/nrm."""
    hit = False
    for _ in range(3):
        any_hit = False
        lo, hi = x - r - 0.05, x + r + 0.05
        for (x0, y0, x1, y1, nx, ny) in segs:
            if max(x0, x1) < lo or min(x0, x1) > hi:
                continue
            qx, qy = closest(x0, y0, x1, y1, x, y)
            sd = (x - qx) * nx + (y - qy) * ny
            if sd < UNDERSIDE_TOL:
                continue
            push = r - sd
            if push <= 0.0:
                continue
            x += nx * push
            y += ny * push
            vn = vx * nx + vy * ny
            if vn < 0.0:
                vx -= vn * nx
                vy -= vn * ny
            hit = any_hit = True
            if ny > 0.25:
                grounded[0] = True
                nrm[0], nrm[1] = nx, ny
            elif ny < -0.25:
                grounded[0] = False        # ceiling contact is not standing
        if not any_hit:
            break
    return hit, x, y, vx, vy


def step(segs, x, y, vx, vy, thrust, grounded, nrm):
    vy += GRAVITY * DT
    vx += thrust * DT
    x += vx * DT
    y += vy * DT
    _h, x, y, vx, vy = resolve(segs, x, y, vx, vy, CAR_RADIUS, grounded, nrm)
    return x, y, vx, vy
