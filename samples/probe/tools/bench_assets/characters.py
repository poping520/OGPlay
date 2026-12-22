"""Skinned citizens: a jacket, a long coat and a robe body on one skeleton.

Parts are modelled from primitives, fused by voxel remeshing, decimated, and coloured by the
nearest source part. Skin weights come from distance to the bone segments; clips are posed
procedurally and sampled at 30 fps.
"""

from __future__ import annotations

import math

import bmesh
import bpy
from mathutils import Quaternion, Vector
from mathutils.bvhtree import BVHTree

from common import Builder, evaluated_mesh, swatch_uv, to_gl

# name, parent, head (Blender space; the character faces -Y, its left side is +X)
BONES = [
    ("hips", -1, (0, 0, 0.98)), ("spine", 0, (0, 0, 1.12)), ("chest", 1, (0, 0, 1.32)),
    ("neck", 2, (0, 0, 1.52)), ("head", 3, (0, 0, 1.6)),
    ("shoulder_l", 2, (0.06, 0, 1.46)), ("upperarm_l", 5, (0.19, 0, 1.45)), ("forearm_l", 6, (0.3, 0, 1.19)),
    ("hand_l", 7, (0.37, 0, 0.95)),
    ("shoulder_r", 2, (-0.06, 0, 1.46)), ("upperarm_r", 9, (-0.19, 0, 1.45)), ("forearm_r", 10, (-0.3, 0, 1.19)),
    ("hand_r", 11, (-0.37, 0, 0.95)),
    ("thigh_l", 0, (0.1, 0, 0.95)), ("shin_l", 13, (0.105, 0, 0.52)), ("foot_l", 14, (0.11, 0, 0.09)),
    ("toe_l", 15, (0.11, -0.12, 0.03)),
    ("thigh_r", 0, (-0.1, 0, 0.95)), ("shin_r", 17, (-0.105, 0, 0.52)), ("foot_r", 18, (-0.11, 0, 0.09)),
    ("toe_r", 19, (-0.11, -0.12, 0.03)),
]
INDEX = {name: i for i, (name, _, _) in enumerate(BONES)}
TAILS = {"head": (0, 0, 1.8), "hand_l": (0.4, 0, 0.85), "hand_r": (-0.4, 0, 0.85),
         "toe_l": (0.11, -0.2, 0.02), "toe_r": (-0.11, -0.2, 0.02), "shoulder_l": (0.19, 0, 1.45),
         "shoulder_r": (-0.19, 0, 1.45), "hips": (0, 0, 1.12)}


def _segments():
    children = {}
    for i, (name, parent, head) in enumerate(BONES):
        if parent >= 0:
            children.setdefault(parent, []).append(i)
    segments = []
    for i, (name, parent, head) in enumerate(BONES):
        if name in TAILS:
            tail = TAILS[name]
        else:
            tail = BONES[children[i][0]][2]
        segments.append((Vector(head), Vector(tail)))
    return segments


SEGMENTS = _segments()


COAT_BONES = {"hips": 1.0, "spine": 1.0, "chest": 1.0, "thigh_l": 0.35, "thigh_r": 0.35}


def weights(co: Vector, uv=None):
    coat = uv is not None and co.z < 1.05 and any(abs(uv[0] - swatch_uv(n)[0]) + abs(uv[1] - swatch_uv(n)[1]) < 1e-4
                                                  for n in ("cloth", "jacket")) and abs(co.x) < 0.33
    scored = []
    for i, (a, b) in enumerate(SEGMENTS):
        name = BONES[i][0]
        if coat and name not in COAT_BONES:
            continue
        if name in ("shoulder_l", "shoulder_r", "toe_l", "toe_r"):
            continue
        if name.endswith("_l") and co.x < -0.015:
            continue
        if name.endswith("_r") and co.x > 0.015:
            continue
        ab = b - a
        t = max(0.0, min(1.0, (co - a).dot(ab) / max(ab.length_squared, 1e-9)))
        d = (a + ab * t - co).length
        scored.append((COAT_BONES.get(name, 1.0) / (d + 0.02) ** (4 if coat else 8), i))
    scored.sort(reverse=True)
    top = scored[:3]
    total = sum(w for w, _ in top)
    result = [(i, w / total) for w, i in top if w / total > 0.04]
    return result


def _body(b: Builder, style: int):
    top = "jacket"
    b.sphere((0, 0, 1.22), 0.25, scale=(0.70, 0.48, 1.0), swatch=top)
    b.sphere((0, 0, 1.37), 0.2, scale=(1.0, 0.6, 0.55), swatch=top)
    b.sphere((0, 0, 0.98), 0.17, scale=(0.98, 0.72, 0.62), swatch="pants" if style != 2 else top)
    b.capsule((0, 0, 1.44), (0, 0, 1.58), 0.052, swatch="skin")
    b.sphere((0, -0.012, 1.68), 0.108, scale=(0.80, 0.93, 1.08), swatch="skin")
    b.sphere((0, 0.03, 1.735), 0.108, scale=(0.88, 0.95, 0.85), swatch="hair")
    if style == 1:
        b.sphere((0, 0.05, 1.62), 0.1, scale=(0.95, 0.7, 1.3), swatch="hair")
        b.sphere((0, 0.0, 1.47), 0.12, scale=(1.05, 0.95, 0.4), swatch="accent")
    if style == 2:
        b.sphere((0, 0.1, 1.77), 0.055, swatch="hair")
        b.sphere((0, 0.0, 1.03), 0.172, scale=(1.0, 0.76, 0.22), swatch="gold")
    if style == 0:
        b.box((0, 0.17, 1.28), (0.26, 0.13, 0.36), swatch="accent")
        b.box((0, 0.24, 1.22), (0.18, 0.05, 0.2), swatch="dark")
    for side in (-1, 1):
        b.capsule((side * 0.17, 0, 1.43), (side * 0.3, 0, 1.19), 0.056, 0.048, swatch=top)
        b.capsule((side * 0.3, 0, 1.19), (side * 0.37, 0, 0.97), 0.046, 0.036, swatch=top)
        b.sphere((side * 0.385, -0.005, 0.91), 0.048, scale=(0.55, 0.9, 1.25), swatch="skin")
        b.capsule((side * 0.1, 0, 0.95), (side * 0.105, 0, 0.52), 0.086, 0.058, swatch="pants")
        b.capsule((side * 0.105, 0, 0.52), (side * 0.11, 0, 0.11), 0.056, 0.042, swatch="pants")
        b.capsule((side * 0.11, 0.02, 0.065), (side * 0.11, -0.16, 0.045), 0.052, 0.045, swatch="boots")


def _lookup_table(builder: Builder):
    bm = builder.bm
    bm.faces.ensure_lookup_table()
    table = [(f[builder.swatch], f[builder.tint]) for f in bm.faces]
    return BVHTree.FromBMesh(bm), table


def _fused(name: str, style: int, voxel: float, target_tris: int) -> bpy.types.Mesh:
    b = Builder(name + "_parts")
    _body(b, style)
    tree, table = _lookup_table(b)
    obj = b.to_object([("REMESH", {"mode": "VOXEL", "voxel_size": voxel})])
    probe = evaluated_mesh(obj)
    tris = sum(len(p.vertices) - 2 for p in probe.polygons)
    bpy.data.meshes.remove(probe)
    decimate = obj.modifiers.new("decimate", "DECIMATE")
    decimate.ratio = min(1.0, target_tris / max(tris, 1))
    smooth = obj.modifiers.new("smooth", "SMOOTH")
    smooth.factor, smooth.iterations = 0.3, 2
    mesh = evaluated_mesh(obj)
    bpy.data.objects.remove(obj, do_unlink=True)
    _paint(mesh, tree, table)
    return mesh


def _paint(mesh: bpy.types.Mesh, tree: BVHTree, table) -> None:
    uv = mesh.uv_layers.get("uv") or mesh.uv_layers.new(name="uv")
    tint = mesh.attributes.get("tint") or mesh.attributes.new("tint", "INT", "FACE")
    from common import SWATCH
    names = {v: k for k, v in SWATCH.items()}
    for polygon in mesh.polygons:
        polygon.use_smooth = True
        _, _, index, _ = tree.find_nearest(polygon.center)
        swatch, tinted = table[index] if index is not None else (SWATCH["dark"], 0)
        u, v = swatch_uv(names[swatch])
        for loop_index in polygon.loop_indices:
            uv.data[loop_index].uv = (u, v)
        tint.data[polygon.index].value = tinted
    if not mesh.materials:
        mesh.materials.append(bpy.data.materials.get("palette") or bpy.data.materials.new("palette"))


def _skirt(style: int, fine: bool) -> bpy.types.Mesh:
    """Coat tails open at the front, or a closed robe."""
    b = Builder("skirt")
    rings, sides = (8, 20) if fine else (3, 10)
    rows = []
    for r in range(rings + 1):
        t = r / rings
        z = 1.12 - t * (0.62 if style == 1 else 0.98)
        half_w, half_d = 0.165 + 0.10 * t, 0.115 + 0.10 * t
        gap = 0.10 + 0.45 * t if style == 1 else 0.0
        row = []
        for s in range(sides + 1):
            angle = -math.pi / 2 + gap + (2 * math.pi - 2 * gap) * s / sides
            fold = 1 + 0.05 * t * math.sin(angle * 7)
            row.append(b.bm.verts.new((math.cos(angle) * half_w * fold, math.sin(angle) * half_d * fold, z)))
        rows.append(row)
    for r in range(rings):
        for s in range(sides):
            b.bm.faces.new((rows[r][s], rows[r + 1][s], rows[r + 1][s + 1], rows[r][s + 1])).smooth = True
    b._tag(list(b.bm.faces), "jacket" if style == 1 else "cloth", "palette", False)
    obj = b.to_object([("SOLIDIFY", {"thickness": 0.014, "offset": 1.0})])
    mesh = evaluated_mesh(obj)
    bpy.data.objects.remove(obj, do_unlink=True)
    return mesh


def _merge(name: str, meshes) -> bpy.types.Mesh:
    bm = bmesh.new()
    for mesh in meshes:
        bm.from_mesh(mesh)
    out = bpy.data.meshes.new(name)
    bm.to_mesh(out)
    bm.free()
    out.materials.append(bpy.data.materials.get("palette"))
    for polygon in out.polygons:
        polygon.material_index = 0
    return out


STYLES = 3


def citizen(style: int, fine: bool) -> bpy.types.Mesh:
    name = f"citizen{style}_{0 if fine else 1}"
    body = _fused(name, style, 0.018 if fine else 0.026, 1900 if fine else 420)
    return _merge(name, [body] if style == 0 else [body, _skirt(style, fine)])


def skeleton():
    return {"name": "human", "bones": [{"name": n, "parent": p, "head": to_gl(h)} for n, p, h in BONES]}


# --- Clips ---------------------------------------------------------------------------------

def _q(axis: str, angle: float) -> Quaternion:
    return Quaternion({"x": (1, 0, 0), "y": (0, 1, 0), "z": (0, 0, 1)}[axis], angle)


def _pose(rotations: dict, hips_offset=(0, 0, 0)):
    """Returns per-bone (GL quaternion xyzw, GL local translation)."""
    frame = []
    for i, (name, parent, head) in enumerate(BONES):
        local = Vector(head) - (Vector(BONES[parent][2]) if parent >= 0 else Vector())
        if name == "hips":
            local = local + Vector(hips_offset)
        q = Quaternion()
        for axis, angle in rotations.get(name, ()):
            q = q @ _q(axis, angle)
        axis_b, angle = q.to_axis_angle()
        gl_axis = Vector(to_gl(axis_b))
        qg = Quaternion(gl_axis, angle) if abs(angle) > 1e-7 else Quaternion()
        frame.append(((qg.x, qg.y, qg.z, qg.w), to_gl(local)))
    return frame


def _arms_rest(rot, sway_l=0.0, sway_r=0.0, flex=0.25):
    rot["upperarm_l"] = [("y", 0.22), ("x", sway_l)]
    rot["upperarm_r"] = [("y", -0.22), ("x", sway_r)]
    rot["forearm_l"] = [("x", -flex)]
    rot["forearm_r"] = [("x", -flex)]


def walk_clip(frames=30, run=False):
    out = []
    for f in range(frames):
        p = 2 * math.pi * f / frames
        swing, knee_amp, arm = (0.78, 1.15, 0.65) if run else (0.45, 0.62, 0.34)
        rot = {}
        for side, phase in (("l", 0.0), ("r", math.pi)):
            ph = p + phase
            thigh = -swing * math.sin(ph)
            knee = 0.1 + knee_amp * max(0.0, math.cos(ph)) ** 1.4
            rot[f"thigh_{side}"] = [("x", thigh)]
            rot[f"shin_{side}"] = [("x", knee)]
            rot[f"foot_{side}"] = [("x", -(thigh + knee) * 0.55 + 0.05)]
        _arms_rest(rot, arm * math.sin(p), arm * math.sin(p + math.pi), 1.1 if run else 0.28)
        lean = 0.16 if run else 0.03
        rot["hips"] = [("z", 0.08 * math.sin(p))]
        rot["spine"] = [("x", lean)]
        rot["chest"] = [("z", -0.11 * math.sin(p))]
        rot["head"] = [("z", 0.03 * math.sin(p)), ("x", -lean * 0.6)]
        bob = (0.045 if run else 0.022) * math.cos(2 * p) - (0.04 if run else 0.0)
        out.append(_pose(rot, (0.015 * math.sin(p), 0, bob)))
    return out


def idle_clip(frames=90):
    out = []
    for f in range(frames):
        p = 2 * math.pi * f / frames
        rot = {}
        _arms_rest(rot, 0.03 * math.sin(p), 0.03 * math.sin(p + 0.5), 0.18)
        rot["chest"] = [("x", 0.025 * math.sin(2 * p))]
        rot["head"] = [("z", 0.22 * math.sin(p)), ("x", 0.04 * math.sin(2 * p))]
        rot["thigh_l"] = [("x", 0.02 * math.sin(p))]
        rot["thigh_r"] = [("x", -0.02 * math.sin(p)), ("y", 0.05)]
        out.append(_pose(rot, (0.018 * math.sin(p), 0, -0.004 * (1 - math.cos(2 * p)))))
    return out


def look_up_clip(frames=120):
    """Head back, staring at the sky, one arm shielding the eyes and lowered again."""
    out = []
    for f in range(frames):
        t = f / frames
        shield = math.sin(math.pi * min(1.0, max(0.0, (t - 0.15) / 0.6))) ** 2
        sway = math.sin(2 * math.pi * t)
        rot = {}
        _arms_rest(rot, 0.05, -0.03 * sway, 0.22)
        rot["upperarm_r"] = [("y", -0.22 + 0.5 * shield), ("x", -1.25 * shield)]
        rot["forearm_r"] = [("x", -0.22 - 1.85 * shield), ("z", -0.4 * shield)]
        rot["spine"] = [("x", -0.05)]
        rot["chest"] = [("x", -0.08), ("z", 0.05 * sway)]
        rot["neck"] = [("x", -0.16)]
        rot["head"] = [("x", -0.36), ("z", 0.10 * sway)]
        rot["thigh_r"] = [("y", 0.05), ("x", 0.06)]
        out.append(_pose(rot, (0.01 * sway, 0, -0.004)))
    return out


def point_clip(frames=90):
    """Arm outstretched at the ship, turning to a neighbour."""
    out = []
    for f in range(frames):
        t = f / frames
        sway = math.sin(2 * math.pi * t)
        rot = {}
        _arms_rest(rot, 0.08, 0.0, 0.3)
        rot["upperarm_l"] = [("y", 0.10), ("x", -2.15 + 0.06 * sway)]
        rot["forearm_l"] = [("x", -0.16)]
        rot["chest"] = [("x", -0.06), ("z", 0.10)]
        rot["head"] = [("x", -0.20), ("z", -0.35 * max(0.0, sway))]
        rot["thigh_l"] = [("x", -0.08)]
        out.append(_pose(rot, (0.012 * sway, 0, -0.004)))
    return out


def clips():
    return [
        {"name": "walk", "skeleton": 0, "fps": 30.0, "loop": True, "frames": walk_clip(30)},
        {"name": "run", "skeleton": 0, "fps": 30.0, "loop": True, "frames": walk_clip(21, run=True)},
        {"name": "idle", "skeleton": 0, "fps": 30.0, "loop": True, "frames": idle_clip(90)},
        {"name": "look_up", "skeleton": 0, "fps": 30.0, "loop": True, "frames": look_up_clip(120)},
        {"name": "point", "skeleton": 0, "fps": 30.0, "loop": True, "frames": point_clip(90)},
    ]
