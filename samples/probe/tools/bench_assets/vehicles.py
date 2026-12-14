"""Hover vehicles, police dropship and drone. Fronts face -Y (GL +Z)."""

from __future__ import annotations

import math

from mathutils import Matrix, Vector

from common import Builder

BEVEL = [("BEVEL", {"width": 0.05, "segments": 2, "limit_method": "ANGLE"})]


def _wedge(b: Builder, center, size, swatch, taper_front=0.0, drop_front=0.0, taper_back=0.0, tint=False,
           material="palette"):
    """Box whose top-front edge is pulled back and down, for noses and canopies."""
    faces = b.box(center, size, swatch=swatch, tint=tint, material=material)
    verts = {v for f in faces for v in f.verts}
    cx, cy, cz = center
    for v in verts:
        if v.co.z > cz:
            if v.co.y < cy:
                v.co.y += taper_front
                v.co.z -= drop_front
            else:
                v.co.y -= taper_back
    return faces


def _thrusters(b: Builder, points, radius, swatch_glow="thruster"):
    for x, y, z in points:
        b.cylinder((x, y, z), radius, 0.38, 14, swatch="black_metal")
        b.cylinder((x, y, z - 0.2), radius * 0.78, 0.04, 14, swatch=swatch_glow)


def sedan():
    b = Builder("car_sedan")
    _wedge(b, (0, 0, 0.95), (2.0, 4.6, 0.62), "white", taper_front=0.5, drop_front=0.18, tint=True)
    _wedge(b, (0, 0.35, 1.48), (1.7, 2.3, 0.5), "glass", taper_front=0.55, taper_back=0.35)
    b.box((0, 2.32, 0.98), (1.9, 0.06, 0.12), swatch="tail")
    for side in (-1, 1):
        b.box((side * 0.72, -2.27, 0.92), (0.38, 0.06, 0.1), swatch="lamp")
        b.box((side * 1.01, 0.0, 0.82), (0.04, 3.8, 0.07), swatch="lamp", tint=True)
    _thrusters(b, [(sx * 0.82, sy * 1.55, 0.55) for sx in (-1, 1) for sy in (-1, 1)], 0.32)
    return b.to_object(BEVEL)


def van():
    b = Builder("car_van")
    _wedge(b, (0, 0, 1.45), (2.2, 5.4, 1.75), "white", taper_front=0.7, drop_front=0.25, tint=True)
    b.box((0, -0.2, 1.75), (2.24, 3.6, 0.42), swatch="glass")
    b.box((0, 2.72, 1.2), (2.0, 0.06, 0.2), swatch="tail")
    b.box((0, -2.73, 1.0), (1.6, 0.06, 0.14), swatch="lamp")
    for side in (-1, 1):
        b.box((side * 1.12, 0.6, 0.86), (0.05, 4.0, 0.12), swatch="lamp", tint=True)
        b.box((side * 0.6, 0.6, 2.38), (0.15, 3.0, 0.12), swatch="mid_gray")
    _thrusters(b, [(sx * 0.9, sy * 1.85, 0.5) for sx in (-1, 1) for sy in (-1, 1)], 0.38)
    return b.to_object(BEVEL)


def sport():
    b = Builder("car_sport")
    _wedge(b, (0, 0, 0.78), (2.1, 4.4, 0.5), "white", taper_front=0.8, drop_front=0.2, tint=True)
    _wedge(b, (0, 0.5, 1.18), (1.4, 1.8, 0.36), "glass", taper_front=0.6, taper_back=0.5)
    b.box((0, 2.0, 1.18), (2.0, 0.5, 0.06), swatch="black_metal")
    for side in (-1, 1):
        b.box((side * 0.8, 2.0, 0.98), (0.08, 0.3, 0.4), swatch="black_metal")
        b.box((side * 1.06, 0.2, 0.66), (0.04, 3.6, 0.06), swatch="lamp", tint=True)
        b.box((side * 0.75, -2.17, 0.76), (0.45, 0.06, 0.06), swatch="lamp")
    b.box((0, 2.21, 0.82), (2.0, 0.05, 0.06), swatch="tail")
    _thrusters(b, [(sx * 0.85, sy * 1.45, 0.42) for sx in (-1, 1) for sy in (-1, 1)], 0.3)
    return b.to_object(BEVEL)


def dropship():
    b = Builder("dropship")
    _wedge(b, (0, 0, 0), (4.2, 15.0, 3.4), "police", taper_front=3.5, drop_front=1.2, taper_back=1.5)
    _wedge(b, (0, -4.5, 1.4), (2.8, 3.6, 1.2), "glass", taper_front=1.6, taper_back=0.6)
    b.box((0, 7.0, 1.6), (0.4, 3.0, 3.6), swatch="police")
    b.box((0, 8.0, 3.3), (5.0, 1.6, 0.25), swatch="police")
    for side in (-1, 1):
        b.box((side * 4.2, 1.0, 0.2), (6.0, 3.6, 0.4), swatch="police")
        for y in (-1.0, 3.0):
            b.cylinder((side * 6.8, y, 0.4), 1.6, 1.4, 16, swatch="black_metal")
            b.cylinder((side * 6.8, y, -0.35), 1.25, 0.06, 16, swatch="thruster")
        b.box((side * 2.12, 0.0, 0.6), (0.05, 9.0, 0.2), swatch="police_blue" if side < 0 else "neon_red")
        b.box((side * 7.2, 1.0, 0.42), (0.6, 0.2, 0.1), swatch="neon_red" if side < 0 else "police_blue")
    b.cylinder((0, -5.2, -1.9), 0.55, 0.8, 12, swatch="black_metal")
    b.cylinder((0, -5.2, -2.32), 0.42, 0.05, 12, swatch="lamp")
    b.box((0, 0, 1.75), (1.2, 2.0, 0.2), swatch="police_blue")
    return b.to_object([("BEVEL", {"width": 0.08, "segments": 2, "limit_method": "ANGLE"})])


def drone():
    b = Builder("drone")
    b.sphere((0, 0, 0), 0.28, scale=(1.0, 1.2, 0.55), segments=6, rings=3, swatch="dark_gray", smooth=False)
    b.box((0, -0.32, 0.0), (0.12, 0.06, 0.08), swatch="neon_red", tint=True)
    for k in range(4):
        angle = math.pi / 4 + k * math.pi / 2
        tip = Vector((math.cos(angle) * 0.62, math.sin(angle) * 0.62, 0.05))
        b.box(tip / 2, (0.62, 0.06, 0.05), swatch="black_metal", rotation=Matrix.Rotation(angle, 3, "Z"))
        b.cylinder(tip, 0.22, 0.04, 6, swatch="steel", smooth=False)
        b.cylinder(tip - Vector((0, 0, 0.04)), 0.05, 0.03, 4, swatch="neon_cyan", tint=True, smooth=False)
    return b.to_object()
