"""Guardian mech, about 34 m tall: rigid armour plates on a skeleton, skinned on the CPU at run time.

Metres, Blender space, facing -Y like the characters.
"""

from __future__ import annotations

import math

from mathutils import Euler, Matrix, Quaternion, Vector

from common import collect, join, to_gl
from shape import Shape

BONES = [
    ("hips", -1, (0, 0, 17.0)), ("waist", 0, (0, 0, 18.6)), ("chest", 1, (0, 0.2, 21.0)), ("head", 2, (0, -0.6, 28.2)),
    ("shoulder_l", 2, (4.6, 0, 26.4)), ("upperarm_l", 4, (6.6, 0, 26.0)), ("forearm_l", 5, (7.6, 0, 20.6)),
    ("shoulder_r", 2, (-4.6, 0, 26.4)), ("upperarm_r", 7, (-6.6, 0, 26.0)), ("forearm_r", 8, (-7.6, 0, 20.6)),
    ("thigh_l", 0, (2.6, 0, 16.6)), ("shin_l", 10, (3.1, -0.4, 9.6)), ("foot_l", 11, (3.3, 0.4, 2.0)),
    ("thigh_r", 0, (-2.6, 0, 16.6)), ("shin_r", 13, (-3.1, -0.4, 9.6)), ("foot_r", 14, (-3.3, 0.4, 2.0)),
    ("wing_l", 2, (2.4, 2.6, 26.0)), ("wing_r", 2, (-2.4, 2.6, 26.0)),
    ("cannon", 2, (-3.0, 2.0, 28.4)),
]
INDEX = {name: i for i, (name, _, _) in enumerate(BONES)}
HEAD = {name: Vector(head) for name, _, head in BONES}


class Rig:
    """Collects one Shape per bone; `plate` places tapered armour blocks with free rotation."""

    def __init__(self):
        self.shapes: dict[str, Shape] = {}

    def shape(self, bone: str) -> Shape:
        return self.shapes.setdefault(bone, Shape(1.0, 0.0))

    def transformed(self, bone, build, at, turn=(0, 0, 0)):
        s = self.shape(bone)
        first = len(s.vertices)
        build(s)
        matrix = Matrix.Translation(HEAD[bone] + Vector(at)) @ Euler(turn).to_matrix().to_4x4()
        s.vertices[first:] = [tuple(matrix @ Vector(v)) for v in s.vertices[first:]]

    def plate(self, bone, at, size, material="armor", taper=(1.0, 1.0), turn=(0, 0, 0), bevel=0.16):
        """Chamfered block; taper scales the top face in x and y."""
        a, b, h = size[0] / 2, size[1] / 2, size[2] / 2
        c = min(a, b, h) * 2 * bevel

        def ring(z, kx, ky, inset):
            x, y = a * kx - inset, b * ky - inset
            return [(-x + c, -y, z), (x - c, -y, z), (x, -y + c, z), (x, y - c, z), (x - c, y, z), (-x + c, y, z),
                    (-x, y - c, z), (-x, -y + c, z)]

        def build(s):
            tx, ty = taper
            s.loft([ring(-h, 1, 1, c), ring(-h + c, 1, 1, 0), ring(h - c, tx, ty, 0), ring(h, tx, ty, c)], material)

        self.transformed(bone, build, at, turn)

    def rod(self, bone, a, b, radius, material="dark", n=10, taper=None):
        points = [HEAD[bone] + Vector(a), HEAD[bone] + Vector(b)]
        self.shape(bone).tube(points, radius, material, n, taper)

    def light(self, bone, at, size, material="cyan", turn=(0, 0, 0)):
        self.transformed(bone, lambda s: s.box((0, 0, 0), size, material), at, turn)


def _build() -> Rig:
    r = Rig()
    # Pelvis and waist.
    r.plate("hips", (0, 0, 0), (5.2, 3.6, 2.4), "armor_dark", (0.8, 0.9))
    r.plate("hips", (0, -1.9, -0.7), (1.9, 0.9, 3.2), "armor", (1.4, 1))
    r.plate("hips", (0, 1.8, -0.4), (2.6, 0.9, 2.6), "armor", (1.3, 1))
    r.light("hips", (0, -2.38, 0.5), (0.7, 0.12, 0.35))
    for side in (-1, 1):
        r.plate("hips", (side * 3.4, 0, -1.2), (1.1, 3.4, 3.8), "armor", (0.7, 0.8), (0, side * -0.22, 0))
        r.light("hips", (side * 4.05, -0.4, -1.2), (0.08, 1.4, 0.18), "cyan", (0, side * -0.22, 0))
    r.rod("waist", (0, 0, -1), (0, 0, 2.6), 1.5, "dark", 14)
    for z in (0.0, 0.9, 1.8):
        r.plate("waist", (0, -0.1, z), (4.0 - z * 0.2, 3.2, 0.7), "armor_dark")
    # Torso.
    r.plate("chest", (0, 0.1, 2.4), (6.6, 4.4, 5.4), "armor_dark", (1.15, 0.9))
    for side in (-1, 1):
        r.plate("chest", (side * 1.95, -2.3, 3.4), (3.6, 1.7, 4.0), "armor", (0.95, 0.65), (-0.22, side * 0.14, side * 0.16))
        r.plate("chest", (side * 2.6, -2.0, 0.6), (2.0, 1.4, 2.0), "accent", (1.2, 1), (0.2, 0, side * 0.12))
        r.light("chest", (side * 2.4, -3.42, 2.1), (1.5, 0.12, 0.16), "warm", (0, side * 0.14, side * 0.16))
        r.plate("chest", (side * 2.4, 2.3, 3.0), (2.4, 2.4, 5.0), "armor", (0.7, 0.7), (-0.12, 0, 0))
        r.rod("chest", (side * 2.4, 3.2, 0.8), (side * 2.4, 3.9, -1.2), 0.95, "dark", 12, [0.8, 1.15])
        r.rod("chest", (side * 2.4, 3.86, -1.1), (side * 2.4, 3.94, -1.32), 0.85, "blue", 12)
        r.plate("chest", (side * 1.6, -0.6, 6.2), (1.6, 3.2, 1.5), "armor", (0.6, 0.8), (0, side * 0.3, 0))
        r.light("chest", (side * 1.62, -2.25, 6.15), (0.8, 0.1, 0.18), "whitelight")
    r.plate("chest", (0, -2.7, 1.2), (1.5, 1.4, 3.4), "gold", (1.3, 0.8))
    r.transformed("chest", lambda s: s.disc((0, 0, 0), [(0.78, 0), (0.78, 0.5), (0.6, 0.62)], "dark", 16), (0, -3.0, 3.5),
                  (math.pi / 2, 0, 0))
    r.transformed("chest", lambda s: s.disc((0, 0, 0), [(0.58, 0), (0.5, 0.74), (0.1, 0.84)], "cyan", 16), (0, -3.0, 3.5),
                  (math.pi / 2, 0, 0))
    # Head.
    r.rod("head", (0, 0.3, -1.4), (0, 0.1, 0.4), 0.62, "dark", 10)
    r.plate("head", (0, 0, 1.2), (1.9, 2.3, 2.1), "armor", (0.75, 0.8))
    r.plate("head", (0, -1.0, 0.55), (1.3, 0.7, 1.1), "armor_dark", (1.2, 1))
    r.light("head", (0, -1.2, 1.35), (1.35, 0.16, 0.26))
    r.plate("head", (0, -0.7, 2.6), (0.4, 1.4, 1.1), "gold", (0.6, 0.4), (-0.4, 0, 0))
    for side in (-1, 1):
        r.plate("head", (side * 1.05, 0.2, 1.2), (0.45, 1.3, 1.3), "accent")
        r.rod("head", (side * 0.9, 0.4, 1.8), (side * 1.6, 1.3, 4.2), 0.16, "gold", 5, [1, 0.2])
    # Arms: heavy pauldrons, a gatling on the left and a blade shield on the right.
    for name, side in (("l", 1), ("r", -1)):
        r.rod("shoulder_" + name, (-side * 0.6, 0, -0.2), (side * 2.0, 0, -0.4), 0.85)
        r.plate("shoulder_" + name, (side * 2.0, 0, 1.0), (3.8, 4.4, 2.6), "armor", (0.75, 0.8), (0, side * 0.18, 0))
        r.plate("shoulder_" + name, (side * 3.2, 0, -0.5), (1.3, 4.0, 2.8), "armor", (1.1, 1), (0, side * -0.18, 0))
        r.plate("shoulder_" + name, (side * 2.0, 0, 2.45), (2.0, 3.2, 0.5), "gold", (0.8, 0.8), (0, side * 0.18, 0))
        r.light("shoulder_" + name, (side * 3.95, -0.6, -0.4), (0.1, 2.0, 0.2), "cyan", (0, side * -0.18, 0))
        r.rod("upperarm_" + name, (0, 0, 0.5), (side * 0.9, 0, -5.0), 0.75)
        r.plate("upperarm_" + name, (side * 0.45, 0, -2.6), (1.9, 2.2, 3.4), "armor", (1.1, 1.1))
        r.transformed("forearm_" + name, lambda s: s.disc((0, 0, -1.0), [(0.9, 0), (1.0, 0.3), (1.0, 1.7), (0.9, 2.0)],
                                                          "dark", 12), (0, 0, 0), (0, math.pi / 2, 0))
        r.plate("forearm_" + name, (0, -0.2, -3.4), (2.6, 2.8, 5.0), "armor", (0.8, 0.85))
        r.plate("forearm_" + name, (side * 1.4, -0.1, -3.0), (0.7, 2.2, 4.4), "accent", (0.9, 0.8))
        r.light("forearm_" + name, (side * 1.8, -0.1, -3.0), (0.1, 0.3, 2.6), "cyan")
    for k in range(6):
        a = math.tau * k / 6
        r.rod("forearm_l", (math.cos(a) * 0.55, math.sin(a) * 0.55 - 0.2, -5.6), (math.cos(a) * 0.55, math.sin(a) * 0.55 - 0.2,
                                                                                -10.0), 0.2, "dark", 7)
    for z in (-6.6, -8.4, -9.8):
        r.transformed("forearm_l", lambda s: s.disc((0, 0, 0), [(0.95, 0), (0.95, 0.35)], "gold", 14), (0, -0.2, z))
    r.plate("forearm_r", (0, -0.2, -6.4), (1.7, 1.9, 1.6), "dark", (1.1, 1.1))
    r.plate("forearm_r", (-1.5, -0.4, -4.6), (0.5, 3.6, 10.5), "armor", (1.0, 0.55), (0, 0.05, 0))
    r.plate("forearm_r", (-1.85, -0.4, -4.6), (0.3, 1.0, 9.0), "gold", (1.0, 0.5), (0, 0.05, 0))
    r.light("forearm_r", (-1.6, -2.25, -5.2), (0.12, 0.12, 7.4), "cyan", (0.09, 0.05, 0))
    # Legs.
    for name, side in (("l", 1), ("r", -1)):
        r.rod("thigh_" + name, (0, 0, 0.6), (side * 0.5, -0.4, -6.8), 0.95)
        r.plate("thigh_" + name, (side * 0.3, -0.5, -3.2), (3.0, 3.2, 5.4), "armor", (1.05, 1.1), (0.05, 0, 0))
        r.plate("thigh_" + name, (side * 1.8, 0, -3.0), (0.6, 2.2, 4.2), "accent", (0.9, 0.9))
        r.plate("shin_" + name, (0, -1.2, 0.3), (2.2, 1.8, 2.6), "gold", (0.75, 0.8), (-0.12, 0, 0))
        r.rod("shin_" + name, (0, 0, 0.4), (side * 0.2, 0.6, -7.4), 0.85)
        r.plate("shin_" + name, (0, -0.3, -4.2), (3.1, 3.4, 6.0), "armor", (0.75, 0.75), (-0.06, 0, 0))
        r.plate("shin_" + name, (0, 1.9, -3.4), (2.2, 1.5, 4.2), "armor_dark", (0.7, 0.8), (0.12, 0, 0))
        r.light("shin_" + name, (0, -2.0, -4.6), (0.3, 0.1, 3.0), "cyan", (-0.06, 0, 0))
        r.rod("shin_" + name, (0, 2.5, -4.6), (0, 2.9, -6.4), 0.6, "dark", 10, [0.8, 1.1])
        r.rod("shin_" + name, (0, 2.86, -6.3), (0, 2.92, -6.5), 0.52, "blue", 10)
        r.plate("foot_" + name, (0, -1.0, -1.0), (3.0, 6.0, 1.9), "armor", (0.75, 0.6), bevel=0.2)
        r.plate("foot_" + name, (0, -3.4, -1.35), (2.4, 1.8, 1.1), "dark", (0.8, 0.6))
        r.plate("foot_" + name, (0, 2.2, -1.2), (1.6, 1.8, 1.4), "dark", (0.8, 0.8))
    # Back: binders and a shoulder cannon.
    for name, side in (("l", 1), ("r", -1)):
        r.rod("wing_" + name, (0, -0.6, 0), (side * 1.4, 0.8, 0.3), 0.6)
        for k in range(4):
            turn = (0.1, side * (0.62 + 0.36 * k), side * -0.1)
            length = 11.0 - 1.5 * k
            reach = Euler(turn).to_matrix() @ Vector((0, 0, length * 0.5))
            at = Vector((side * (1.4 + 0.25 * k), 0.8 + 0.32 * k, 0.4 - 0.5 * k)) + reach
            r.plate("wing_" + name, at, (0.42, 1.9 - 0.2 * k, length), "armor" if k % 2 == 0 else "accent", (1, 0.35), turn)
            r.light("wing_" + name, at + Vector((side * 0.24, -0.1, 0)), (0.08, 0.2, length * 0.6), "cyan", turn)
    r.plate("cannon", (0, 0, 0), (1.9, 2.6, 1.9), "armor_dark")
    r.rod("cannon", (0, 2.0, 0), (0, -8.5, 0), 0.6, "armor_dark", 12, [1.1, 0.8])
    r.rod("cannon", (0, -8.4, 0), (0, -10.4, 0), 0.75, "gold", 12)
    r.rod("cannon", (0, -10.3, 0), (0, -10.5, 0), 0.5, "hot", 10)
    return r


def export():
    parts = []
    for bone, shape in _build().shapes.items():
        index = INDEX[bone]
        parts.append(collect(shape.to_mesh("mech_" + bone, 0.5), bone, 3.0, weights=lambda co, uv, i=index: [(i, 1.0)],
                             ao_rays=14))
    return join("mech", parts)


def skeleton():
    return {"name": "mech", "bones": [{"name": n, "parent": p, "head": to_gl(h)} for n, p, h in BONES]}


def _pose(angles: dict, offset=(0, 0, 0)):
    frame = []
    for name, parent, head in BONES:
        local = Vector(head) - (Vector(BONES[parent][2]) if parent >= 0 else Vector())
        if name == "hips":
            local += Vector(offset)
        q = Euler(angles.get(name, (0, 0, 0))).to_quaternion()
        axis, angle = q.to_axis_angle()
        g = Quaternion(Vector(to_gl(axis)), angle) if abs(angle) > 1e-7 else Quaternion()
        frame.append(((g.x, g.y, g.z, g.w), to_gl(local)))
    return frame


def _leg(angles, side, thigh, knee, spread=0.06):
    s = 1 if side == "l" else -1
    angles["thigh_" + side] = (thigh, s * -spread, 0)
    angles["shin_" + side] = (knee, 0, 0)
    angles["foot_" + side] = (-(thigh + knee), s * spread, 0)


def kneel(frames=60):
    """Crouched on the launch deck, breathing, wings folded."""
    out = []
    for f in range(frames):
        w = math.sin(math.tau * f / frames)
        a = {"waist": (0.24 + 0.012 * w, 0, 0), "chest": (0.12 + 0.01 * w, 0, 0), "head": (-0.30 + 0.05 * w, 0, 0.05 * w)}
        _leg(a, "l", -1.42, 1.58)
        _leg(a, "r", -0.42, 1.72)
        a["foot_r"] = (-0.55, 0, 0)
        for side, s in (("l", 1), ("r", -1)):
            a["upperarm_" + side] = (-0.35, s * -0.14, 0)
            a["forearm_" + side] = (-0.55, 0, 0)
            a["wing_" + side] = (0.35, s * -0.55, 0)
        out.append(_pose(a, (0, 1.0, -7.4 + 0.08 * w)))
    return out


def launch(frames=45):
    """Kneel to a stretched jump."""
    first = {"waist": 0.24, "chest": 0.12, "head": -0.30}
    out = []
    for f in range(frames):
        t = f / (frames - 1)
        e = t * t * (3 - 2 * t)
        a = {k: (v * (1 - e) - 0.10 * e, 0, 0) for k, v in first.items()}
        _leg(a, "l", -1.42 * (1 - e) + 0.10 * e, 1.58 * (1 - e) + 0.22 * e)
        _leg(a, "r", -0.42 * (1 - e) + 0.34 * e, 1.72 * (1 - e) + 0.62 * e)
        for side, s in (("l", 1), ("r", -1)):
            a["foot_" + side] = (a["foot_" + side][0] * (1 - e) + 0.75 * e, 0, 0)
            a["upperarm_" + side] = (-0.35 * (1 - e) + 0.42 * e, s * (-0.14 - 0.35 * e), 0)
            a["forearm_" + side] = (-0.55 * (1 - e) - 0.25 * e, 0, 0)
            a["wing_" + side] = (0.35 * (1 - e) - 0.12 * e, s * (-0.55 + 0.75 * e), 0)
        out.append(_pose(a, (0, 1.0 * (1 - e), -7.4 * (1 - e))))
    return out


def fly(frames=60):
    """Forward flight: body pitched, legs trailing, gatling levelled."""
    out = []
    for f in range(frames):
        w, v = math.sin(math.tau * f / frames), math.cos(math.tau * f / frames)
        a = {"hips": (0.55 + 0.02 * w, 0, 0), "waist": (0.05, 0, 0.04 * w), "chest": (0.05, 0, 0), "head": (-0.62, 0, 0.1 * v)}
        _leg(a, "l", 0.25 + 0.05 * w, 0.35)
        _leg(a, "r", 0.05 - 0.05 * w, 0.75)
        for side, s in (("l", 1), ("r", -1)):
            a["foot_" + side] = (0.6, 0, 0)
            a["wing_" + side] = (-0.2 + 0.05 * w, s * (0.28 + 0.06 * v), 0)
        a["upperarm_l"], a["forearm_l"] = (-1.35 + 0.04 * w, -0.1, 0), (-0.55, 0, 0)
        a["upperarm_r"], a["forearm_r"] = (0.15, 0.55, 0), (-0.65, 0, 0)
        out.append(_pose(a))
    return out


def clips():
    return [{"name": name, "skeleton": 1, "fps": 30.0, "loop": loop, "frames": frames} for name, loop, frames in
            (("mech_kneel", True, kneel()), ("mech_launch", False, launch()), ("mech_fly", True, fly()))]
