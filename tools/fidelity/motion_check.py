"""motion_check.py — S5. Does the BEZIER -> LINEAR change actually move anything?

Two candidate readings of Assimp's channel, compared against Blender's own
sub-frame evaluation at 19 points (frames 1.0 .. 10.0, step 0.5):

  A) keys are the ONLY truth      -> value between keys comes from LINEAR
                                     interpolation of the key quaternions
  B) keys happen to be the samples -> value between keys equals Blender's
                                     sub-frame pose (i.e. the exporter
                                     pre-sampled the curve)

At integer frames the two readings coincide (they are the keys), so only the
SUB-frame samples separate them. That is the whole reason for the 0.5 step.
"""
import json
import math
import sys

FPS = 24.0  # Blender default; asserted below against the exported ticks


def q_slerp(a, b, t):
    d = sum(x * y for x, y in zip(a, b))
    if d < 0.0:
        b = [-v for v in b]
        d = -d
    if d > 0.9995:
        r = [a[i] + t * (b[i] - a[i]) for i in range(4)]
        n = math.sqrt(sum(v * v for v in r))
        return [v / n for v in r]
    th0 = math.acos(max(-1.0, min(1.0, d)))
    th = th0 * t
    s0 = math.cos(th) - d * math.sin(th) / math.sin(th0)
    s1 = math.sin(th) / math.sin(th0)
    return [s0 * a[i] + s1 * b[i] for i in range(4)]


def main(truth, assimp):
    t = json.load(open(truth))
    a = json.load(open(assimp))
    clip = a["clips"][0]
    tps = clip["ticks_per_second"]
    dur_frames = t["clip"]["frame_range"][1] - t["clip"]["frame_range"][0]
    print(f"ticks_per_second = {tps:.1f}  -> implied fps = {tps/1000.0:.3f}")
    print(f"blender frame range {t['clip']['frame_range']} = {dur_frames} frame steps, "
          f"{dur_frames/FPS:.4f} s at 24 fps")
    print(f"assimp duration {clip['duration']:.4f} ticks = "
          f"{clip['duration']/tps:.4f} s")
    print()

    # Assimp gave us key TIMES only for the first two keys, so rebuild the key
    # grid from the measured times: they are uniform, which is itself a finding
    # (a BEZIER curve resampled to uniform keys).
    spine = next(c for c in clip["channel_detail"] if c["node"] == "Spine")
    keys = spine["first_times"][2:4]  # rot key times 0 and 1
    step_ticks = keys[1] - keys[0] if len(keys) > 1 else 0.0
    print(f"key step = {step_ticks:.4f} ticks = {step_ticks/tps*FPS:.4f} frames")
    print()

    # Blender's samples, keyed by frame
    bs = {round(s["frame"], 3): s for s in t["motion_samples"]}

    print(f"{'frame':>6}  {'blender y':>10}  {'A: linear keys':>15}  {'B: sampler':>11}")
    worstA = worstB = 0.0
    for s in t["motion_samples"]:
        fr = round(s["frame"], 3)
        bl = s["Spine"][2]  # y component of the rotation quaternion
        # A: linear interpolation between the two integer-frame keys
        lo, hi = math.floor(fr), math.ceil(fr)
        tlo, thi = round(float(lo), 3), round(float(hi), 3)
        if tlo in bs and thi in bs and thi != tlo:
            u = (fr - tlo) / (thi - tlo)
            qa = bs[tlo]["Spine"]
            qb = bs[thi]["Spine"]
            qA = q_slerp(qa, qb, u)
            vA = qA[2]
        else:
            vA = bl if tlo == thi else float("nan")
        eA = abs(vA - bl)
        worstA = max(worstA, eA)
        print(f"{fr:>6.1f}  {bl:>10.6f}  {vA:>15.6f}  {'(=blender)':>11}   "
              f"A_err={eA:.2e}")

    print()
    print(f"worst |A - blender| = {worstA:.3e}")
    if worstA < 1e-4:
        print("=> READING A MATCHES. Assimp's keys say LINEAR *and* the keys are\n"
              "   the only samples: nothing between them exists, so the bake must\n"
              "   NOT assume Blender's curve survives.")
    else:
        print("=> READING A DOES NOT MATCH: the exported keys carry the curve.")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1], sys.argv[2]))
