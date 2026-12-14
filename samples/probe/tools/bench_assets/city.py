"""Megacity kit: tower variants, the central spire, skyway pieces and street props."""

from __future__ import annotations

import math
import random

import bmesh
from mathutils import Matrix, Vector

from common import Builder, swatch_uv
from textures import sign_uv

# Keep six choices so the seeded tier setbacks and roof silhouettes stay unchanged.
NEON = ["ice", "rose", "ember", "indigo", "ice", "rose"]


def facade_box(b: Builder, center, size, style: int, roof="dark_gray"):
    """Box whose sides use a facade material and whose caps use a palette swatch."""
    faces = b.box(center, size, swatch=None, material=f"facade{style}")
    palette = b.material("palette")
    u, v = swatch_uv(roof)
    for face in faces:
        if abs(face.normal.z) > 0.5:
            face.material_index = palette
            face[b.swatch] = 0
            for loop in face.loops:
                loop[b.uv].uv = (u, v)
    return faces


def marquee(b, index, center, right, height):
    """One flush-mounted, outward-facing quad in the existing palette submesh."""
    up = Vector((0, 0, height / 2))
    corners = [center - right - up, center + right - up, center + right + up, center - right + up]
    face = b.bm.faces.new([b.bm.verts.new(p) for p in corners])
    face.material_index = b.material("palette")
    for loop, (u, v) in zip(face.loops, ((0, 1), (1, 1), (1, 0), (0, 0))):
        loop[b.uv].uv = sign_uv(index, u, v)


def tower(index: int, height: float, width: float, depth: float, styles: list[int], seed: int):
    rng = random.Random(seed)
    b = Builder(f"tower{index}")
    neon = NEON[rng.randrange(len(NEON))]
    tiers = len(styles)
    z = 0.0
    w, d = width, depth
    plinth = 8.0
    facade_box(b, (0, 0, plinth / 2), (w + 2, d + 2, plinth), 1, "concrete")
    b.box((0, -(d + 2) / 2 - 0.3, plinth - 1.2), (w * 0.7, 0.6, 0.5), swatch=neon)  # entrance light strip
    z = plinth
    remaining = height - plinth
    fractions = [1.0] if tiers == 1 else [0.45] + [0.55 / (tiers - 1)] * (tiers - 1)
    for tier in range(tiers):
        h = remaining * fractions[tier] - 1.0
        style = styles[tier]
        facade_box(b, (0, 0, z + h / 2), (w, d, h), style)
        # Split the four signs between street and skyline, inset from the corner lights.
        if tier == 0 or tier == tiers - 1:
            length = min(h * 0.86, 42.0)
            half = min(length / 7, w * 0.19, d * 0.19)
            for side in (-1, 1):
                high = z + h * 0.5 + side * (h - length) * 0.27
                if tier == 0:
                    marquee(b, index + side, Vector((w * 0.24, side * (d / 2 + 0.35), high)),
                            Vector((-side * half, 0, 0)), length)
                if tier == tiers - 1:
                    marquee(b, index + 3 + side, Vector((side * (w / 2 + 0.35), -d * 0.24, high)),
                            Vector((0, side * half, 0)), length)
        # Corner neon strips on some tiers.
        if rng.random() < 0.6:
            for sx in (-1, 1):
                for sy in (-1, 1):
                    b.box((sx * w / 2, sy * d / 2, z + h / 2), (0.7, 0.7, h), swatch=neon)
        # Ledge between tiers.
        b.box((0, 0, z + h + 0.5), (w + 1.6, d + 1.6, 1.0), swatch="black_metal")
        z += h + 1.0
        if tier < tiers - 1:
            w *= rng.uniform(0.72, 0.86)
            d *= rng.uniform(0.72, 0.86)
    # Crown band and roof equipment.
    b.box((0, 0, z + 1.2), (w * 0.92, d * 0.92, 2.4), swatch="dark_gray")
    for sx, sy, ex, ey in ((0, 1, 1, 0), (0, -1, 1, 0), (1, 0, 0, 1), (-1, 0, 0, 1)):
        b.box((sx * w * 0.47, sy * d * 0.47, z + 2.65), (ex * w * 0.94 + 1.1, ey * d * 0.94 + 1.1, 1.25),
              swatch=neon)
    for _ in range(rng.randrange(3, 7)):
        sx, sy = rng.uniform(-0.35, 0.35) * w, rng.uniform(-0.35, 0.35) * d
        size = (rng.uniform(2, 6), rng.uniform(2, 6), rng.uniform(1.5, 4))
        b.box((sx, sy, z + 2.4 + size[2] / 2), size, swatch=rng.choice(["mid_gray", "steel", "rust"]))
    if rng.random() < 0.5:
        b.cylinder((w * 0.2, -d * 0.2, z + 5), 2.2, 5, 12, swatch="rust")
    mast = rng.uniform(12, 30)
    b.cylinder((0, 0, z + 2.4 + mast / 2), 0.35, mast, 6, swatch="steel", radius2=0.12)
    b.sphere((0, 0, z + 2.4 + mast), 0.6, segments=8, rings=5, swatch="tail")
    if rng.random() < 0.4:  # Stepped pyramid crown.
        b.cylinder((0, 0, z + 9), w * 0.45, 12, 4, swatch="black_metal", radius2=w * 0.12, smooth=False,
                   rotation=Matrix.Rotation(math.pi / 4, 3, "Z"))
    return b.to_object([("BEVEL", {"width": 0.18, "segments": 1, "limit_method": "ANGLE"})])


TOWERS = [
    # height, width, depth, facade styles bottom -> top
    (72, 34, 30, [2]), (96, 30, 30, [1, 0]), (118, 40, 32, [2, 2]), (146, 36, 34, [1, 0, 0]),
    (178, 34, 34, [0, 3]), (212, 42, 38, [2, 0, 3]), (252, 38, 38, [1, 3, 3]), (294, 44, 40, [2, 0, 0, 3]),
    (132, 28, 44, [3, 3]), (84, 44, 26, [1, 2]),
]


def towers():
    return [tower(i, *spec, seed=100 + i) for i, spec in enumerate(TOWERS)]


def spire():
    """Twisted megastructure in the plaza."""
    b = Builder("spire")
    facade_box(b, (0, 0, 15), (92, 92, 30), 1, "concrete")
    b.box((0, 0, 31), (96, 96, 2), swatch="neon_magenta")
    bm = b.bm
    sides, levels, base, top = 16, 44, 32.0, 520.0
    facade = b.material("facade3")
    palette = b.material("palette")
    rings = []
    for level in range(levels + 1):
        t = level / levels
        z = base + (top - base) * t
        radius = 38.0 * (1.0 - 0.58 * t) * (1.0 + 0.06 * math.sin(t * math.pi * 3))
        twist = t * math.pi * 0.5
        ring = [bm.verts.new((math.cos(twist + a * 2 * math.pi / sides) * radius,
                              math.sin(twist + a * 2 * math.pi / sides) * radius, z)) for a in range(sides)]
        rings.append(ring)
    for level in range(levels):
        for a in range(sides):
            f = bm.faces.new((rings[level][a], rings[level][(a + 1) % sides], rings[level + 1][(a + 1) % sides],
                              rings[level + 1][a]))
            f.material_index = facade
            f[b.swatch] = -1
            f.smooth = False
    cap = bm.faces.new(rings[-1])
    cap.material_index = palette
    u, v = swatch_uv("black_metal")
    for loop in cap.loops:
        loop[b.uv].uv = (u, v)
    # Glowing ribs that follow the twist.
    for rib in range(4):
        for level in range(0, levels, 1):
            t0, t1 = level / levels, (level + 1) / levels
            pts = []
            for t in (t0, t1):
                z = base + (top - base) * t
                radius = 38.0 * (1.0 - 0.58 * t) * (1.0 + 0.06 * math.sin(t * math.pi * 3)) + 0.6
                angle = t * math.pi * 0.5 + rib * math.pi / 2
                pts.append(Vector((math.cos(angle) * radius, math.sin(angle) * radius, z)))
            mid = (pts[0] + pts[1]) / 2
            axis = pts[1] - pts[0]
            rotation = Vector((0, 0, 1)).rotation_difference(axis.normalized())
            b.box(mid, (1.6, 1.6, axis.length + 0.4), swatch="neon_cyan", rotation=rotation)
    # Crown ring, needle and beacon.
    for i, (z, r) in enumerate(((top + 2, 24.0), (top + 14, 17.0), (top + 26, 10.0))):
        b.cylinder((0, 0, z), r, 2.0, 24, swatch="neon_magenta" if i % 2 == 0 else "neon_cyan")
        b.cylinder((0, 0, z + 6), r * 0.8, 10, 24, swatch="black_metal", radius2=r * 0.6)
    b.cylinder((0, 0, top + 70), 2.0, 80, 8, swatch="steel", radius2=0.4)
    b.sphere((0, 0, top + 110), 2.2, segments=10, rings=6, swatch="lamp")
    return b.to_object([("BEVEL", {"width": 0.3, "segments": 1, "limit_method": "ANGLE"})])


def skyway():
    """Elevated lane deck, 40 m long along -Y (GL +Z), deck top at z = 0."""
    b = Builder("skyway")
    b.box((0, 0, -0.6), (16, 40, 1.2), swatch="deck")
    beam = b.box((0, 0, -2.0), (6, 40, 1.8), swatch="dark_gray")
    # The underside is visible from the streets. Use the existing beam face and UV channel.
    for face in beam:
        if all(v.co.z < -2.8 for v in face.verts):
            for loop in face.loops:
                loop[b.uv].uv = swatch_uv("indigo")
    for side in (-1, 1):
        b.box((side * 7.7, 0, 0.55), (0.5, 40, 1.1), swatch="steel")
        edge = "ice" if side < 0 else "ember"
        b.box((side * 7.7, 0, 1.12), (0.78, 40, 0.34), swatch=edge)
        b.box((side * 7.96, 0, -0.6), (0.30, 40, 0.78), swatch=edge)
    for y in (-15, 5):
        b.box((0, y, -0.02), (0.5, 6, 0.05), swatch="white")
    return b.to_object([("BEVEL", {"width": 0.06, "segments": 1, "limit_method": "ANGLE"})])


def pylon():
    """Unit-height support column, top at z = 0 and bottom at z = -1; scaled along Z in the engine."""
    b = Builder("pylon")
    b.box((0, 0, -0.5), (3.2, 3.2, 1.0), swatch="concrete")
    return b.to_object()


def lamp():
    b = Builder("lamp")
    b.cylinder((0, 0, 0.4), 0.35, 0.8, 8, swatch="dark_gray")
    b.cylinder((0, 0, 4.5), 0.14, 9, 8, swatch="black_metal", radius2=0.1)
    b.box((0, -1.1, 8.9), (0.25, 2.4, 0.25), swatch="black_metal")
    b.box((0, -2.1, 8.7), (0.6, 1.1, 0.25), swatch="dark_gray")
    b.box((0, -2.1, 8.56), (0.45, 0.9, 0.05), swatch="lamp")
    b.box((0, 0, 2.6), (0.32, 0.32, 1.4), swatch="neon_cyan", tint=True)
    return b.to_object([("BEVEL", {"width": 0.03, "segments": 1, "limit_method": "ANGLE"})])


def kiosk():
    b = Builder("kiosk")
    b.box((0, 0, 1.4), (4.2, 3.0, 2.8), swatch="dark_gray")
    b.box((0, -1.55, 1.2), (3.6, 0.2, 1.0), swatch="mid_gray")
    b.box((0, -1.9, 2.75), (4.6, 1.6, 0.12), swatch="awning", rotation=Matrix.Rotation(-0.25, 3, "X"))
    b.box((0, -1.56, 3.35), (3.8, 0.1, 0.5), swatch="lamp", tint=True)
    b.box((0, 0, 3.0), (4.4, 3.2, 0.3), swatch="black_metal")
    b.box((1.6, -1.6, 2.0), (0.5, 0.05, 0.4), swatch="neon_amber")
    b.cylinder((-1.4, 0.6, 3.6), 0.4, 0.9, 10, swatch="steel")
    return b.to_object([("BEVEL", {"width": 0.03, "segments": 1, "limit_method": "ANGLE"})])


def vent():
    b = Builder("vent")
    for i, (x, y, h, r) in enumerate(((0, 0, 4.5, 0.55), (1.3, 0.3, 3.2, 0.4), (-0.9, 0.8, 2.6, 0.35))):
        b.cylinder((x, y, h / 2), r, h, 12, swatch="rust" if i % 2 else "steel")
        b.cylinder((x, y, h + 0.1), r * 1.25, 0.25, 12, swatch="black_metal")
    b.box((0.2, 0.2, 0.25), (3.6, 2.4, 0.5), swatch="dark_gray")
    b.box((0.2, -1.21, 0.3), (2.8, 0.03, 0.12), swatch="neon_amber")
    return b.to_object([("BEVEL", {"width": 0.02, "segments": 1, "limit_method": "ANGLE"})])


def holo_frame():
    """Frame for a 10 m x 6 m hologram whose lower edge is 3 m above the ground."""
    b = Builder("holo_frame")
    for side in (-1, 1):
        b.box((side * 5.3, 0, 4.6), (0.5, 0.5, 9.2), swatch="black_metal")
        b.box((side * 5.3, 0, 0.6), (1.0, 1.0, 1.2), swatch="dark_gray")
        b.box((side * 5.3, -0.26, 4.6), (0.12, 0.05, 8.0), swatch="neon_cyan", tint=True)
    b.box((0, 0, 9.3), (11.2, 0.6, 0.4), swatch="black_metal")
    b.box((0, 0, 2.7), (11.2, 0.6, 0.4), swatch="black_metal")
    b.box((0, -0.31, 2.7), (10.4, 0.05, 0.1), swatch="lamp", tint=True)
    return b.to_object([("BEVEL", {"width": 0.04, "segments": 1, "limit_method": "ANGLE"})])


def barrier():
    b = Builder("barrier")
    b.box((0, 0, 0.45), (0.6, 3.0, 0.9), swatch="concrete")
    b.box((0, 0, 0.05), (0.8, 3.0, 0.1), swatch="concrete")
    b.box((0, -0.0, 0.92), (0.2, 2.8, 0.06), swatch="neon_amber")
    return b.to_object([("BEVEL", {"width": 0.05, "segments": 1, "limit_method": "ANGLE"})])
