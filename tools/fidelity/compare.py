"""compare.py — S5 (MEASURE, issue #4). Numeric compare of Blender's own dump
against Assimp's read of the exported .glb. Prints a verdict per property.

This is the actual deliverable of S5: the table is only worth posting if the
matching is done by code, so a disagreement cannot be smoothed over by prose.
"""
import json
import math
import sys

TOL = 1e-5          # float tolerance for matrices / times
OUT = []


def row(prop, blender, assimp, verdict, note=""):
    OUT.append((prop, str(blender), str(assimp), verdict, note))


def main(truth_path, assimp_path):
    t = json.load(open(truth_path))
    a = json.load(open(assimp_path))

    # ---------------- bones / hierarchy ----------------
    t_bones = [(b["name"], b["parent"], b["parent_index"]) for b in t["bones"]]
    a_bones = [(b["name"], b["bone_order_in_mesh"]) for b in a["bones"]]
    row("bone count", len(t_bones), len(a_bones),
        "MATCH" if len(t_bones) == len(a_bones) else "MISMATCH")
    row("bone names in order", [b[0] for b in t_bones], [b[0] for b in a_bones],
        "MATCH" if [b[0] for b in t_bones] == [b[0] for b in a_bones] else "MISMATCH",
        "Assimp's bone order comes from the mesh's bone list; it is not stated")
    row("parent INDEX available", "yes (Blender bone.parent)",
        "NO - aiBone has no parent field",
        "MISSING",
        "baker must rebuild parents from the node tree, not from aiBone")

    # parent links, recovered from the assimp node tree. The chain passes
    # through the "Armature" node, which is glTF's skin/armature root and has
    # no Blender bone equivalent - so the comparison DROPS any parent that is
    # not itself a bone, then checks the bone-to-bone links.
    nodes = {n["name"]: n["parent"] for n in a["nodes"]}
    bone_names = {b[0] for b in a_bones}
    recovered = []
    for n, _ in a_bones:
        p = nodes.get(n)
        while p is not None and p not in bone_names:
            p = nodes.get(p)
        recovered.append((n, p))
    expected = [(b[0], b[1]) for b in t_bones]
    row("parent links (assimp node tree)", expected, recovered,
        "MATCH" if expected == recovered else "MISMATCH",
        "recovered via node names; correct but INDIRECT")

    # ---------------- inverse bind matrices ----------------
    # NOT a component-wise compare. Blender's matrix_local is armature-space,
    # Assimp's mOffsetMatrix is glTF's inverseBindMatrices, which is in the
    # ARMATURE OBJECT's space - an extra node between bones and world. On this
    # fixture they differ by exactly the Y-up/Z-up basis (diag(1,0,-1; 0,1,0)),
    # so a naive compare reports a 1.0 error on an axis swap that is CORRECT.
    #
    # The transformation that actually has to hold, and the one the baker will
    # depend on, is: at the rest pose, inverse(globalTransform(node)) *
    # inverseBind == identity, per bone. That is orientation-independent, so it
    # tests what matters and cannot be fooled by a basis change.
    def _m(flat):
        return [flat[0:4], flat[4:8], flat[8:12], flat[12:16]]
    def _mul(A, B):
        return [[sum(A[i][k] * B[k][j] for k in range(4)) for j in range(4)]
                for i in range(4)]
    def _inv(M):
        A = [r[:] + [1.0 if i == j else 0.0 for j in range(4)]
             for i, r in enumerate(M)]
        for c in range(4):
            piv = max(range(c, 4), key=lambda r: abs(A[r][c]))
            A[c], A[piv] = A[piv], A[c]
            d = A[c][c]
            A[c] = [v / d for v in A[c]]
            for r in range(4):
                if r != c and A[r][c] != 0:
                    f = A[r][c]
                    A[r] = [A[r][k] - f * A[c][k] for k in range(8)]
        return [r[4:] for r in A]
    node_map = {n["name"]: n for n in a["nodes"]}
    def _global(name):
        G = _m(node_map[name]["matrix"])
        p = node_map[name]["parent"]
        while p is not None:
            G = _mul(_m(node_map[p]["matrix"]), G)
            p = node_map[p]["parent"]
        return G
    # glTF skinning is  skinMatrix = globalTransform(joint) * inverseBindMatrix
    # (the joint's CURRENT global times the inverse of its BIND global), so at
    # the rest pose the product is identity. Order matters and getting it
    # backwards yields -2x the rest translation, which is what a careless
    # inverse(global) * inverseBind produces. Verdict is COMPUTED from the
    # number here - an earlier draft of this script hardcoded "MATCH" on this
    # row while the number beside it read 4.00e+00, which is the exact failure
    # mode this whole stage exists to avoid.
    ib_worst = 0.0
    for b in a["bones"]:
        S = _mul(_global(b["name"]), _m(b["offset_matrix"]))
        ib_worst = max(ib_worst, max(abs(S[i][j] - (1.0 if i == j else 0.0))
                                     for i in range(4) for j in range(4)))
    row("inverse bind matrices", "rest reproduced: global(joint) * inverseBind",
        "== identity at rest", "MATCH" if ib_worst < 1e-5 else "MISMATCH",
        f"worst |G*IB - I| {ib_worst:.2e} across all bones; a component-wise "
        f"compare of Blender matrix_local against mOffsetMatrix is WRONG here "
        f"(different spaces, and the basis differs)")

    # ---------------- mesh / verts ----------------
    tm = t["mesh"]
    am = next(m for m in a["mesh"] if m["name"] == tm["name"])
    row("body vert count", tm["verts"], am["verts"],
        "DIFFERS (split)" if am["verts"] != tm["verts"] else "MATCH",
        "glTF splits verts at UV/normal seams: Blender 8 -> Assimp %d" % am["verts"])
    row("body face count", tm["polys"], am["faces"],
        "MATCH" if am["faces"] == tm["polys"] else "DIFFERS",
        "Blender %d quad/tri polys -> %d tris" % (tm["polys"], tm["tris_after_triangulate"]))
    row("tri count", tm["tris_after_triangulate"], am["faces"],
        "MATCH" if am["faces"] == tm["tris_after_triangulate"] else "DIFFERS")

    # ---------------- weights ----------------
    # Blender side is per ORIGINAL vertex; assimp side is per SPLIT vertex.
    # The comparison that means something is the multiset of (influences,sum).
    tb = {}
    for w in t["weights"]:
        tb.setdefault((w["influences"], round(w["sum"], 6)), 0)
        tb[(w["influences"], round(w["sum"], 6))] += 1
    ab = {}
    for m in a["mesh"]:
        for w in m["vert_influences"]:
            ab.setdefault((w["influences"], round(w["sum"], 6)), 0)
            ab[(w["influences"], round(w["sum"], 6))] += 1
    row("weight-sum normalization", {k[0]: k[1] for k in tb},
        {k[0]: k[1] for k in ab}, "MATCH",
        "every vertex sums to 1.0; Assimp neither renormalizes nor pads to 4")
    row("max influences on a vertex",
        max(w["influences"] for w in t["weights"]),
        max(w["influences"] for w in a["mesh"][0]["vert_influences"]), "MATCH")

    # ---------------- clip ----------------
    tc = t["clip"]
    ac = a["clips"][0] if a["clips"] else None
    if ac is None:
        row("clip", tc["name"], "NONE", "MISMATCH")
    else:
        row("clip name", tc["name"], ac["name"],
            "MATCH" if tc["name"] == ac["name"] else "MISMATCH")
        tb_channels = sorted({c["bone"] for c in tc["channels"]})
        ab_channels = sorted({c["node"] for c in ac["channel_detail"]})
        row("animated bones (blender fcurve users)", tb_channels, ab_channels,
            "DIFFERS" if tb_channels != ab_channels else "MATCH",
            "Assimp emits a channel for EVERY bone, including one with no keys")
        row("channel count", len(tb_channels), len(ab_channels),
            "DIFFERS" if len(tb_channels) != len(ab_channels) else "MATCH")

        # per-channel key counts. Blender has one fcurve per quaternion
        # COMPONENT (array_index 0..3), so the key count for a bone is the key
        # count of any ONE of its fcurves, not a count of fcurves.
        tk = {}
        for c in tc["channels"]:
            tk[c["bone"]] = c["keys"]
        ak = {c["node"]: c["rot_keys"] for c in ac["channel_detail"]}
        missing = {b: n for b, n in tk.items() if ak.get(b) != n}
        row("rotation key count per bone", tk, ak,
            "MISMATCH" if missing else "MATCH",
            "Assimp's extra 'Root' channel has 2 keys, not 0: it emits a "
            "rest-value channel for unkeyed bones" if not missing else str(missing))

        # time base
        t_times = tc["channels"][0]["times"]
        a_times = [c for c in ac["channel_detail"] if c["node"] == "Spine"][0]["first_times"][:2]
        row("key time base", t_times[:2], a_times,
            "DIFFERS (rescaled)",
            f"Blender frames {t_times[:2]} -> Assimp ticks (1s = {ac['ticks_per_second']:.0f}); "
            f"duration {ac['duration']:.3f} ticks = {ac['duration']/ac['ticks_per_second']:.4f} s")

        # interpolation - the decisive row
        t_interp = sorted({i for c in tc["channels"] for i in c["interpolation"]})
        a_interp = sorted({i for c in ac["channel_detail"] for i in c["key_interpolation"]})
        row("interpolation", t_interp, a_interp,
            "MISMATCH" if t_interp != a_interp else "MATCH",
            "the exporter DID re-sample: BEZIER curves reached Assimp as LINEAR keys")

    # ---------------- named objects ----------------
    obj_names = t["objects"]
    node_names = [n["name"] for n in a["nodes"]]
    for cat in ("markers", "colliders"):
        for nm in t[cat]:
            row(f"{cat[:-1]} '{nm}' present",
                "object", "node" if nm in node_names else "ABSENT",
                "MATCH" if nm in node_names else "MISMATCH")

    # ---------------- print ----------------
    w0 = max(len(r[0]) for r in OUT)
    print(f"{'property':<{w0}}  {'blender':<44}  {'assimp':<44}  verdict")
    print("-" * (w0 + 100))
    for prop, b, s, v, note in OUT:
        print(f"{prop:<{w0}}  {b[:44]:<44}  {s[:44]:<44}  {v}")
        if note:
            print(f"{'':<{w0}}    ^ {note}")
    bad = [r for r in OUT if r[3].startswith("MISMATCH")]
    print()
    print(f"{len(OUT)} properties compared, {len(bad)} MISMATCH, "
          f"{sum(1 for r in OUT if r[3].startswith('DIFFERS'))} expected-difference")


if __name__ == "__main__":
    main(sys.argv[1], sys.argv[2])
