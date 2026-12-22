"""Mesh accumulator for the sky city kit.

Kit coordinates: 1 unit = 10 m, Z up, the cloud deck at z = 0. Lofts carry planar UVs in tiles of
64 m; flat materials are resolved to palette swatches. `detail` scales segment counts so every
generator can also produce its lower LODs.
"""

from __future__ import annotations

import math

import bpy
import numpy as np
from mathutils import Vector

from common import SWATCH, swatch_uv

TAU = math.tau
TILE = 6.4


def superellipse(w: float, d: float, n: int = 24, e: float = 0.55) -> list[tuple[float, float]]:
    out = []
    for i in range(n):
        c, s = math.cos(TAU * i / n), math.sin(TAU * i / n)
        out.append((math.copysign(abs(c) ** e, c) * w, math.copysign(abs(s) ** e, s) * d))
    return out


def lens(w: float, d: float, n: int = 28, p: float = 1.5) -> list[tuple[float, float]]:
    """Pointed oval with its points on the X axis."""
    out = []
    for i in range(n):
        s = math.sin(TAU * i / n)
        out.append((math.cos(TAU * i / n) * w, math.copysign(abs(s) ** p, s) * d))
    return out


def signed_volume(rings) -> float:
    """Six times the volume enclosed by a loft with both ends capped; positive when it winds outwards."""
    origin, n = Vector(rings[0][0]), len(rings[0])
    points = [[Vector(p) - origin for p in ring] for ring in rings]

    def fan(polygon) -> float:
        return sum(polygon[0].dot(polygon[i].cross(polygon[i + 1])) for i in range(1, len(polygon) - 1))

    total = fan(points[-1]) + fan(points[0][::-1])
    for lower, upper in zip(points, points[1:]):
        for i in range(n):
            total += fan((lower[i], lower[(i + 1) % n], upper[(i + 1) % n], upper[i]))
    return total


class Shape:
    def __init__(self, detail: float = 1.0, base: float = -26.0):
        self.detail = detail
        self.base = base  # Tower footings reach this far below the cloud deck.
        self.vertices: list[tuple[float, float, float]] = []
        self.uvs: list[tuple[float, float]] = []
        self.faces: list[tuple[int, ...]] = []
        self.face_material: list[int] = []
        self.materials: list[str] = []

    def count(self, n: int, least: int = 3) -> int:
        return max(least, int(round(n * self.detail)))

    @property
    def fine(self) -> bool:
        return self.detail > 0.75

    def material(self, name: str) -> int:
        if name not in self.materials:
            self.materials.append(name)
        return self.materials.index(name)

    def polygon(self, points, material: str, tile: float = TILE) -> None:
        base = len(self.vertices)
        self.vertices += [tuple(p) for p in points]
        self.uvs += [(p[0] / tile, p[1] / tile) for p in points]
        self.faces.append(tuple(range(base, base + len(points))))
        self.face_material.append(self.material(material))

    def loft(self, rings, material: str, cap: bool = True, cap_material: str | None = None, tile: float = TILE) -> None:
        """Skins closed rings of equal length; the seam is duplicated so the texture wraps.

        Seams and caps do not share vertices, so the winding is settled here rather than by Blender.
        """
        if signed_volume(rings) < 0:
            rings = [ring[::-1] for ring in rings]
        n = len(rings[0])
        base, stride = len(self.vertices), n + 1
        index = self.material(material)
        widest = max(rings, key=lambda r: abs(r[0][0] - r[n // 2][0]) + abs(r[0][1] - r[n // 2][1]))
        across = [0.0]
        for i in range(n):
            across.append(across[-1] + math.dist(widest[i], widest[(i + 1) % n]))
        along = 0.0
        for k, ring in enumerate(rings):
            if k:
                along += math.dist(rings[k - 1][0], ring[0])
            for i in range(stride):
                self.vertices.append(tuple(ring[i % n]))
                self.uvs.append((across[i] / tile, along / tile))
        for k in range(len(rings) - 1):
            for i in range(n):
                a = base + k * stride + i
                self.faces.append((a, a + 1, a + 1 + stride, a + stride))
                self.face_material.append(index)
        if cap:
            self.polygon(rings[-1], cap_material or material, tile)
            self.polygon(rings[0][::-1], cap_material or material, tile)

    def box(self, center, size, material: str, taper: float = 1.0, turn: float = 0.0, down: bool = False) -> None:
        x, y, z = center
        a, b, h = size[0] / 2, size[1] / 2, size[2] / 2
        ca, sa = math.cos(turn), math.sin(turn)

        def ring(k, level):
            return [(x + (px * ca - py * sa) * k, y + (px * sa + py * ca) * k, level)
                    for px, py in ((-a, -b), (a, -b), (a, b), (-a, b))]

        self.loft([ring(taper if down else 1.0, z - h), ring(1.0 if down else taper, z + h)], material)

    def tube(self, points, radius: float, material: str, n: int = 8, taper=None) -> None:
        points = [Vector(p) for p in points]
        n = self.count(n)
        rings = []
        for i, p in enumerate(points):
            tangent = (points[min(i + 1, len(points) - 1)] - points[max(i - 1, 0)]).normalized()
            q = tangent.to_track_quat("Z", "Y")
            r = radius * (taper[i] if taper else 1.0)
            rings.append([tuple(p + q @ Vector((math.cos(TAU * k / n) * r, math.sin(TAU * k / n) * r, 0)))
                          for k in range(n)])
        self.loft(rings, material)

    def disc(self, center, profile, material: str, n: int = 48, cap_material: str | None = None) -> None:
        """Solid of revolution from (radius, z) pairs."""
        n = self.count(n, 5)
        self.loft([[(center[0] + math.cos(TAU * i / n) * r, center[1] + math.sin(TAU * i / n) * r, center[2] + z)
                    for i in range(n)] for r, z in profile], material, cap_material=cap_material)

    def ring(self, center, radius: float, half_w: float, half_h: float, material: str, n: int = 64) -> None:
        n = self.count(n, 10)
        section = ((-half_w, -half_h * 0.5), (half_w * 0.6, -half_h), (half_w, 0), (half_w * 0.6, half_h),
                   (-half_w, half_h * 0.5))
        self.loft([[(center[0] + math.cos(TAU * i / n) * (radius + x), center[1] + math.sin(TAU * i / n) * (radius + x),
                     center[2] + z) for x, z in section] for i in range(n + 1)], material, cap=False)

    def to_mesh(self, name: str, sharp: float = 0.6) -> bpy.types.Mesh:
        mesh = bpy.data.meshes.new(name)
        mesh.from_pydata(self.vertices, [], self.faces)
        names, remap = [], []
        for material in self.materials:
            target = "palette" if material in SWATCH else material
            if target not in names:
                names.append(target)
            remap.append(names.index(target))
        for target in names:
            mesh.materials.append(bpy.data.materials.get(target) or bpy.data.materials.new(target))
        swatches = [swatch_uv(m) if m in SWATCH else None for m in self.materials]
        uv = mesh.uv_layers.new(name="uv")
        coordinates = np.empty((len(mesh.loops), 2), np.float32)
        at = 0
        for face, index in zip(self.faces, self.face_material):
            for vertex in face:
                coordinates[at] = swatches[index] or self.uvs[vertex]
                at += 1
        uv.data.foreach_set("uv", coordinates.ravel())
        mesh.polygons.foreach_set("material_index", [remap[i] for i in self.face_material])
        mesh.polygons.foreach_set("use_smooth", [True] * len(self.faces))
        mesh.set_sharp_from_angle(angle=sharp)
        mesh.update()
        return mesh
