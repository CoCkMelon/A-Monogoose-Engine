"""mk_fixture.py — S5 (MEASURE, issue #4) WP1a Assimp glTF fidelity spike.

Run headless:
    blender -b --python tools/mk_fixture.py -- <out_dir>

Builds a fixture that exercises exactly the things the S6 baker has to read
back, then exports it to .glb AND dumps Blender's own view of the same data as
JSON, in the same run, so the compare is apples to apples:

  armature      "Armature"  3 bones in a 2-deep chain: Root -> Spine -> Head
                            (a chain, not a fan, so parent INDICES are
                            distinguishable from "all parent 0")
  mesh          "Body"      skinned to the armature, 4 influences max, with a
                            deliberate mix: one vertex weighted 1.0 to a single
                            bone, and one weighted across three bones, so the
                            reader's per-vertex joint/weight COUNTS are not
                            trivially uniform
  clip          "Wave"      10 frames, rotation keys on Spine and Head, with
                            the interpolation mode recorded (BEZIER by default
                            in Blender, which is the interesting case: it is
                            NOT linear and must be reported as such rather
                            than assumed)
  marker        "marker_spawn"     empty, the levels.txt name convention
  collider      "collider_box"     a box, the same convention

The JSON is the GROUND TRUTH. Nothing in this script reads the .glb back: the
whole point of S5 is to find out whether Assimp reproduces what Blender thinks
it wrote, so the two sides must be produced by different code paths or the
comparison is circular.
"""

import json
import os
import sys

import bpy
from mathutils import Vector


def interp_override():
    """Optional control run: force the clip's fcurves to LINEAR so the only
    difference from the default run is the curve shape. If the sub-frame error
    in motion_check.py drops to ~0 under this, the error measured in the
    default run is attributable to BEZIER, not to the comparison."""
    argv = sys.argv
    if "--linear" in argv:
        return True
    return False


def out_dir():
    argv = sys.argv
    if "--" in argv:
        rest = argv[argv.index("--") + 1:]
        if rest:
            return rest[0]
    return "/tmp/fixture"


def wipe():
    """Start from an empty file. -b opens the default startup scene, which has
    a Cube, a Camera and a Light; leaving them in makes every count wrong by a
    constant and the fixture unreproducible if Blender's startup ever moves."""
    bpy.ops.wm.read_factory_settings(use_empty=True)


def make_armature():
    arm_data = bpy.data.armatures.new("Armature")
    arm_obj = bpy.data.objects.new("Armature", arm_data)
    bpy.context.collection.objects.link(arm_obj)
    bpy.context.view_layer.objects.active = arm_obj
    bpy.ops.object.mode_set(mode="EDIT")

    root = arm_data.edit_bones.new("Root")
    root.head = Vector((0.0, 0.0, 0.0))
    root.tail = Vector((0.0, 0.0, 1.0))

    spine = arm_data.edit_bones.new("Spine")
    spine.head = Vector((0.0, 0.0, 1.0))
    spine.tail = Vector((0.0, 0.0, 2.0))
    spine.parent = root
    # not connected: the fixture wants a parent INDEX that differs from the
    # geometric head/tail coincidence, so a reader that infers the hierarchy
    # from positions instead of reading the parent field gets it wrong
    spine.use_connect = False

    head = arm_data.edit_bones.new("Head")
    head.head = Vector((0.0, 0.0, 2.0))
    head.tail = Vector((0.0, 0.0, 3.0))
    head.parent = spine
    head.use_connect = False

    bpy.ops.object.mode_set(mode="OBJECT")
    return arm_obj


def make_mesh(arm_obj):
    """A 3-face strip: 8 verts is more than the two faces need, deliberately.

    The weighting plan, by vertex index:
      0  -> Root  1.0                       (single influence)
      1  -> Root 0.5, Spine 0.3, Head 0.2   (three influences)
      2  -> Spine 1.0
      3  -> Head  1.0
      4..7 float at 1.0 on Spine            (fills out the surface)
    A reader that pads to 4 influences, or that renormalizes, will show up in
    the counts and the weight sums below - which is the measurement.
    """
    verts = [
        (-0.5, -0.5, 0.0), (0.5, -0.5, 1.0), (0.5, 0.5, 2.0), (-0.5, 0.5, 3.0),
        (-0.5, -0.5, 3.0), (0.5, -0.5, 3.0), (0.5, 0.5, 0.0), (-0.5, 0.5, 0.0),
    ]
    faces = [(0, 1, 2, 3), (4, 5, 6, 7), (0, 3, 4)]
    mesh = bpy.data.meshes.new("Body")
    mesh.from_pydata(verts, [], faces)
    mesh.update()
    body = bpy.data.objects.new("Body", mesh)
    bpy.context.collection.objects.link(body)

    plan = {
        0: {"Root": 1.0},
        1: {"Root": 0.5, "Spine": 0.3, "Head": 0.2},
        2: {"Spine": 1.0},
        3: {"Head": 1.0},
    }
    for i in range(4, len(verts)):
        plan[i] = {"Spine": 1.0}

    for bone_name in ("Root", "Spine", "Head"):
        body.vertex_groups.new(name=bone_name)
    for vi, weights in plan.items():
        for bone_name, w in weights.items():
            body.vertex_groups[bone_name].add([vi], w, "REPLACE")

    mod = body.modifiers.new(name="Armature", type="ARMATURE")
    mod.object = arm_obj
    body.parent = arm_obj
    return body


def make_clip(arm_obj):
    """10 frames of rotation, Spine and Head only, so the channel count is 2
    and the key count per channel is the frame count. Root is deliberately
    unkeyed: a reader that emits a channel for every bone will report 3 and be
    visibly wrong."""
    bpy.context.view_layer.objects.active = arm_obj
    bpy.ops.object.mode_set(mode="POSE")

    scene = bpy.context.scene
    scene.frame_start = 1
    scene.frame_end = 10

    for name in ("Spine", "Head"):
        pb = arm_obj.pose.bones[name]
        pb.rotation_mode = "QUATERNION"
        for f in range(1, 11):
            scene.frame_set(f)
            angle = (f - 1) * 0.15
            pb.rotation_quaternion = (1.0, 0.0, 0.0, 0.0)
            from mathutils import Quaternion
            pb.rotation_quaternion = Quaternion((0.0, 1.0, 0.0), angle)
            pb.keyframe_insert(data_path="rotation_quaternion", frame=f)

    bpy.ops.object.mode_set(mode="OBJECT")
    act = arm_obj.animation_data.action
    act.name = "Wave"
    return act


def make_named_objects():
    """The levels.txt name conventions the S6 baker resolves into ids. An empty
    and a solid: the two kinds a baker has to treat differently."""
    mk = bpy.data.objects.new("marker_spawn", None)
    mk.empty_display_type = "PLAIN_AXES"
    mk.location = Vector((1.0, 2.0, 0.0))
    bpy.context.collection.objects.link(mk)

    box_mesh = bpy.data.meshes.new("collider_box")
    h = 0.5
    box_mesh.from_pydata(
        [(-h, -h, -h), (h, -h, -h), (h, h, -h), (-h, h, -h),
         (-h, -h, h), (h, -h, h), (h, h, h), (-h, h, h)],
        [],
        [(0, 1, 2, 3), (4, 5, 6, 7), (0, 1, 5, 4),
         (1, 2, 6, 5), (2, 3, 7, 6), (3, 0, 4, 7)],
    )
    box_mesh.update()
    box = bpy.data.objects.new("collider_box", box_mesh)
    box.location = Vector((3.0, 0.0, 0.0))
    bpy.context.collection.objects.link(box)
    return mk, box


def bone_ground_truth(arm_obj):
    bones = arm_obj.data.bones
    index = {b.name: i for i, b in enumerate(bones)}
    out = []
    for b in bones:
        m = b.matrix_local  # armature-space rest matrix; inverse bind is its inverse
        out.append({
            "name": b.name,
            "parent": b.parent.name if b.parent else None,
            "parent_index": index[b.parent.name] if b.parent else -1,
            "matrix_local": [round(v, 6) for row in m for v in row],
            "inverse_bind": [round(v, 6) for row in m.inverted() for v in row],
        })
    return out, index


def weight_ground_truth(body, bone_index):
    out = []
    for v in body.data.vertices:
        gs = sorted(
            ({"bone": body.vertex_groups[g.group].name,
              "bone_index": bone_index.get(body.vertex_groups[g.group].name, -1),
              "w": round(g.weight, 6)} for g in v.groups),
            key=lambda d: d["bone_index"])
        out.append({"v": v.index, "influences": len(gs), "weights": gs,
                    "sum": round(sum(d["w"] for d in gs), 6)})
    return out


def action_fcurves(act):
    """Blender 4.4+ replaced Action.fcurves with slotted actions:
    action.layers[*].strips[*].channelbags[*].fcurves. 5.3 has no .fcurves at
    all, which is why this is a helper and not an attribute access - the S6
    baker has to read this data and would hit exactly the same wall."""
    if hasattr(act, "fcurves"):
        return list(act.fcurves)
    out = []
    for layer in act.layers:
        for strip in layer.strips:
            for bag in strip.channelbags:
                out.extend(bag.fcurves)
    return out


def clip_ground_truth(act, arm_obj):
    """Interpolation is read from the F-Curve keyframe points themselves, not
    from a guess about Blender's default: whatever this reports is what the
    exporter was told to write."""
    fcurves = action_fcurves(act)
    channels = []
    for fc in fcurves:
        # data_path is 'pose.bones["Spine"].rotation_quaternion'
        bone = fc.data_path.split('"')[1] if '"' in fc.data_path else "?"
        kps = fc.keyframe_points
        channels.append({
            "bone": bone,
            "property": fc.data_path.rsplit(".", 1)[-1],
            "array_index": fc.array_index,
            "keys": len(kps),
            "times": [round(k.co[0], 6) for k in kps],
            "interpolation": sorted({k.interpolation for k in kps}),
        })
    return {
        "name": act.name,
        "frame_range": [act.frame_range[0], act.frame_range[1]],
        "fcurve_count": len(fcurves),
        "channels": channels,
    }


def main():
    d = out_dir()
    os.makedirs(d, exist_ok=True)
    wipe()

    arm = make_armature()
    body = make_mesh(arm)
    act = make_clip(arm)
    force_linear = interp_override()
    if force_linear:
        for fc in action_fcurves(act):
            for kp in fc.keyframe_points:
                kp.interpolation = "LINEAR"
        print("CONTROL: forced all keyframe interpolation to LINEAR")
    marker, collider = make_named_objects()

    bpy.context.scene.frame_set(1)

    glb = os.path.join(d, "fixture.glb")
    bpy.ops.export_scene.gltf(
        filepath=glb,
        export_format="GLB",
        export_apply=False,          # the fixture HAS a modifier; applying it
                                     # would bake the skin and lose the skeleton
        export_skins=True,
        export_animations=True,
        export_yup=True,
        use_selection=False,
    )

    bones, bone_index = bone_ground_truth(arm)
    truth = {
        "glb": glb,
        "blender_version": bpy.app.version_string,
        "counts": {
            "objects": len(bpy.data.objects),
            "meshes": len(bpy.data.meshes),
            "bones": len(arm.data.bones),
        },
        "objects": sorted(o.name for o in bpy.data.objects),
        "bones": bones,
        "weights": weight_ground_truth(body, bone_index),
        "clip": clip_ground_truth(act, arm),
        "mesh": {
            "name": body.name,
            "verts": len(body.data.vertices),
            "polys": len(body.data.polygons),
            "tris_after_triangulate": sum(len(p.vertices) - 2
                                         for p in body.data.polygons),
        },
        "markers": [marker.name],
        "colliders": [collider.name],
    }

    # --- evaluated motion, sub-frame included -------------------------------
    # The clip's fcurves are BEZIER. Sampling at .5 frames separates "the
    # exporter re-interpolated the curve" from "the exporter kept the curve":
    # at integer frames both agree (they are keys); BETWEEN keys they do not.
    samples = []
    for k in range(0, 19):                 # frames 1.0 .. 10.0 step 0.5
        fr = 1.0 + k * 0.5
        whole = int(fr)
        sub = fr - whole
        bpy.context.scene.frame_set(whole, subframe=sub)
        row = {"frame": fr}
        for name in ("Spine", "Head", "Root"):
            q = arm.pose.bones[name].rotation_quaternion
            row[name] = [round(q[0], 6), round(q[1], 6),
                         round(q[2], 6), round(q[3], 6)]
        samples.append(row)
    truth["motion_samples"] = samples

    json_path = os.path.join(d, "blender_truth.json")
    with open(json_path, "w") as f:
        json.dump(truth, f, indent=2, sort_keys=True)

    print("WROTE", glb, os.path.getsize(glb), "bytes")
    print("WROTE", json_path)


main()
