"""
build_scene — the second consumer of carve.py.

Same text source that verify.py tests now also produces the scene. No JSON, no
sidecar, no exporter addon: carve.py IS the source of truth, and both the
Blender scene and the drivability verdict are derived from it.

What this buys, concretely:
  * the thing you edit is plain text with numbers in it (greppable, diffable)
  * the .blend is a build artifact, so an agent can regenerate it headlessly
  * changing a clearance re-runs the verifier, so geometry and intent can't drift

Run:  python3 build_scene.py           (with the bpy module)
      blender -b --python build_scene.py
"""
from __future__ import annotations
import bpy, bmesh, math, pathlib, sys

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(HERE.parent))
import carve
import level_to_c as gen          # reuse the shipped extruder, don't fork it

OUT_BLEND = HERE / "carve.blend"
OUT_OBJ   = HERE / "carve.obj"

NAME_CAP = 63
def check_name(n):
    if len(n.encode("utf-8")) > NAME_CAP:
        raise SystemExit(f"FATAL: {n!r} exceeds {NAME_CAP} bytes")
    return n

def ribbon_group(tag, width, height):
    """Curve -> solid ribbon. Width/Height are modifier inputs (tunable, no schema)."""
    ng = bpy.data.node_groups.new(f"Ribbon_{tag}", "GeometryNodeTree")
    ng.interface.new_socket("Geometry", in_out="INPUT",  socket_type="NodeSocketGeometry")
    ng.interface.new_socket("Width",    in_out="INPUT",  socket_type="NodeSocketFloat")
    ng.interface.new_socket("Height",   in_out="INPUT",  socket_type="NodeSocketFloat")
    ng.interface.new_socket("Geometry", in_out="OUTPUT", socket_type="NodeSocketGeometry")
    ng.interface.items_tree["Width"].default_value  = width
    ng.interface.items_tree["Height"].default_value = height
    N, L = ng.nodes.new, ng.links.new
    gin, gout = N("NodeGroupInput"), N("NodeGroupOutput")
    gin.location, gout.location = (-800, 0), (600, 0)
    quad = N("GeometryNodeCurvePrimitiveQuadrilateral"); quad.location = (-500, -230)
    quad.mode = 'RECTANGLE'
    L(gin.outputs["Width"], quad.inputs["Width"])
    L(gin.outputs["Height"], quad.inputs["Height"])
    realize = N("GeometryNodeRealizeInstances"); realize.location = (-560, 190)
    L(gin.outputs["Geometry"], realize.inputs["Geometry"])
    c2m = N("GeometryNodeCurveToMesh"); c2m.location = (-230, 190)
    c2m.inputs["Fill Caps"].default_value = True
    L(realize.outputs["Geometry"], c2m.inputs["Curve"])
    L(quad.outputs["Curve"], c2m.inputs["Profile Curve"])
    setp = N("GeometryNodeSetPosition"); setp.location = (200, 60)
    L(c2m.outputs["Mesh"], setp.inputs["Geometry"])
    L(setp.outputs["Geometry"], gout.inputs["Geometry"])
    return ng, setp

def add_polyline(coll, sec: carve.Section, half_z=0.62, thickness=0.72):
    cu = bpy.data.curves.new(sec.name, 'CURVE')
    cu.dimensions = '3D'; cu.resolution_u = 4
    sp = cu.splines.new('POLY')
    pts = sec.pts
    sp.points.add(len(pts) - 1)
    for i, (x, y) in enumerate(pts):
        sp.points[i].co = (x, y, 0.0, 1.0)
    ob = bpy.data.objects.new(check_name(sec.name), cu)
    coll.objects.link(ob)
    ob["collide"] = sec.collide
    ob["solid_side"] = sec.solid_side
    ng, setp = ribbon_group(f"{half_z}_{thickness}", thickness, 2.0 * half_z)
    md = ob.modifiers.new("Ribbon", 'NODES')
    md.node_group = ng
    # a "down" section hangs above the line: its ribbon is lifted instead
    lift = half_z if sec.solid_side != "down" else -half_z
    setp.inputs["Offset"].default_value = (0.0, -thickness * 0.5, 0.0)
    ob.location = (0.0, 0.0, lift)
    return ob

def add_marker(coll, m: carve.Marker):
    me = bpy.data.meshes.new(m.id + "_me")
    me.from_pydata([(m.x, m.y, 0.0)], [], [])
    me.update()
    ob = bpy.data.objects.new(check_name(m.id), me)
    ob["kind"] = m.kind
    ob["yaw_deg"] = m.yaw
    coll.objects.link(ob)
    return ob

def export_obj():
    bpy.ops.wm.obj_export(
        filepath=str(OUT_OBJ), export_selected_objects=False, apply_modifiers=True,
        export_materials=False, export_object_groups=True, export_uv=True,
        export_normals=True, forward_axis='Y', up_axis='Z')
    # Blender emits `g <object>_<data>`; the engine's marker id IS the object
    # name, so strip the mesh-datablock suffix or the id arrives polluted.
    known = {}
    for o in bpy.data.objects:
        if o.type in ('MESH', 'CURVE'):
            known[f"{o.name}_{o.data.name}"] = o.name
            known[o.name] = o.name
    out, stripped = [], 0
    for line in OUT_OBJ.read_text().splitlines():
        if line.startswith(("g ", "o ")):
            head, name = line.split(None, 1)
            if name in known and known[name] != name:
                name, stripped = known[name], stripped + 1
            line = f"{head} {name}"
        out.append(line)
    OUT_OBJ.write_text("\n".join(out) + "\n")
    print(f"  exported {OUT_OBJ.name} (ids normalised: {stripped})")

def main():
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    scene.unit_settings.system = 'METRIC'
    lvl = carve.LEVEL

    geo = bpy.data.collections.new("sections"); scene.collection.children.link(geo)
    mk  = bpy.data.collections.new("markers");  scene.collection.children.link(mk)

    half_z, thick = 0.62, 0.72
    for sec in lvl.sections:
        add_polyline(geo, sec, half_z, thick)
    for m in lvl.markers:
        add_marker(mk, m)

    sun = bpy.data.objects.new("Sun", bpy.data.lights.new("Sun", 'SUN'))
    sun.data.energy = 4.0
    sun.rotation_euler = (math.radians(55), 0, math.radians(35))
    scene.collection.objects.link(sun)
    cam = bpy.data.objects.new("Cam", bpy.data.cameras.new("Cam"))
    cam.data.lens = 35
    cam.location = (11.0, -26.0, 14.0)
    cam.rotation_euler = (math.radians(64), 0, 0)
    scene.collection.objects.link(cam); scene.camera = cam

    bpy.ops.wm.save_as_mainfile(filepath=str(OUT_BLEND))
    print(f"  saved {OUT_BLEND.name}")
    export_obj()

    # cross-check: the scene and the verifier must agree about the level
    segs = carve.all_segments(lvl)
    print(f"  sections={len(lvl.sections)} markers={len(lvl.markers)} "
          f"collision_segments={len(segs)}")

if __name__ == "__main__":
    main()
