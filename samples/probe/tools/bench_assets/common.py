"""Shared helpers for the Probe 3D asset build, run inside Blender.

Coordinates: models are built in Blender space (Z up, front facing -Y) and exported in GL
space (Y up, front facing +Z): (x, y, z) -> (x, z, -y).

Every non-facade material samples one 256x256 palette of 16x16-pixel swatches. Rows 0-7
hold albedo colours, row 8 emissive colours and rows 9-15 vertical signs; the shaders treat v >= 0.5 as emissive.
Vertex colour: R = baked ambient occlusion, G = instance-tint mask, B = 0, A = 255.
"""

from __future__ import annotations

import math
import struct
import zlib

import bmesh
import bpy
import numpy as np
from mathutils import Matrix, Vector
from mathutils.bvhtree import BVHTree

# --- Palette ------------------------------------------------------------------------------

ALBEDO = {
    "black_metal": (0.045, 0.047, 0.055), "dark_gray": (0.12, 0.12, 0.13), "mid_gray": (0.3, 0.3, 0.32),
    "light_gray": (0.58, 0.58, 0.6), "white": (0.82, 0.82, 0.8), "car_red": (0.5, 0.05, 0.06),
    "car_blue": (0.05, 0.13, 0.42), "car_yellow": (0.72, 0.5, 0.06), "car_white": (0.72, 0.73, 0.74),
    "police": (0.07, 0.08, 0.11), "skin": (0.58, 0.4, 0.31), "coat": (0.075, 0.07, 0.075),
    "jacket": (0.75, 0.75, 0.75), "pants": (0.1, 0.12, 0.2), "boots": (0.055, 0.05, 0.05),
    "concrete": (0.36, 0.35, 0.34), "glass": (0.03, 0.045, 0.07), "rust": (0.33, 0.17, 0.09),
    "olive": (0.18, 0.2, 0.11), "hair": (0.045, 0.035, 0.03), "steel": (0.42, 0.44, 0.47),
    "deck": (0.16, 0.16, 0.17), "awning": (0.45, 0.08, 0.12), "gold": (0.6, 0.45, 0.15),
    "coat_outer": (0.085, 0.08, 0.09),
}
EMISSIVE = {
    "neon_cyan": (0.1, 0.95, 1.0), "neon_magenta": (1.0, 0.12, 0.75), "neon_amber": (1.0, 0.6, 0.12),
    "neon_red": (1.0, 0.08, 0.1), "lamp": (1.0, 0.95, 0.85), "neon_green": (0.25, 1.0, 0.45),
    "neon_violet": (0.62, 0.25, 1.0), "police_blue": (0.12, 0.32, 1.0), "tail": (1.0, 0.04, 0.05),
    "visor": (0.25, 0.92, 1.0), "thruster": (0.35, 0.75, 1.0), "warm_window": (1.0, 0.78, 0.45),
    "ice": (0.005, 0.65, 1.0), "ember": (1.0, 0.14, 0.005),
    "rose": (1.0, 0.005, 0.28), "indigo": (0.07, 0.025, 0.58),
}
SWATCH = {}
for i, name in enumerate(ALBEDO):
    SWATCH[name] = i
for i, name in enumerate(EMISSIVE):
    SWATCH[name] = 128 + i


def swatch_uv(name: str) -> tuple[float, float]:
    index = SWATCH[name]
    return ((index % 16) + 0.5) / 16.0, ((index // 16) + 0.5) / 16.0


def palette_pixels() -> np.ndarray:
    image = np.zeros((256, 256, 3), np.float32)
    for name, color in list(ALBEDO.items()) + list(EMISSIVE.items()):
        index = SWATCH[name]
        x, y = (index % 16) * 16, (index // 16) * 16
        image[y:y + 16, x:x + 16] = color
    return image


# --- PNG ----------------------------------------------------------------------------------

def write_png(path: str, pixels: np.ndarray) -> None:
    """pixels: float HxWx3 in [0, 1], row 0 = top (GL texture row 0 after upload)."""
    data = (np.clip(pixels, 0.0, 1.0) * 255.0 + 0.5).astype(np.uint8)
    height, width = data.shape[:2]
    raw = b"".join(b"\x00" + data[y].tobytes() for y in range(height))

    def chunk(kind: bytes, body: bytes) -> bytes:
        return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body) & 0xffffffff)

    with open(path, "wb") as out:
        out.write(b"\x89PNG\r\n\x1a\n")
        out.write(chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)))
        out.write(chunk(b"IDAT", zlib.compress(raw, 9)))
        out.write(chunk(b"IEND", b""))


# --- Mesh construction --------------------------------------------------------------------

def _rot4(rotation) -> Matrix:
    return rotation.to_matrix().to_4x4() if hasattr(rotation, "to_matrix") else rotation.to_4x4()


class Builder:
    """Accumulates bmesh geometry with per-face material, swatch and tint mask."""

    def __init__(self, name: str):
        self.name = name
        self.bm = bmesh.new()
        self.materials: list[str] = []
        self.uv = self.bm.loops.layers.uv.new("uv")
        self.tint = self.bm.faces.layers.int.new("tint")
        self.swatch = self.bm.faces.layers.int.new("swatch")

    def material(self, name: str) -> int:
        if name not in self.materials:
            self.materials.append(name)
        return self.materials.index(name)

    def _tag(self, faces, swatch: str | None, material: str, tint: bool) -> None:
        index = self.material(material)
        for face in faces:
            face.material_index = index
            face[self.tint] = 1 if tint else 0
            face[self.swatch] = SWATCH[swatch] if swatch else -1
            if swatch:
                u, v = swatch_uv(swatch)
                for loop in face.loops:
                    loop[self.uv].uv = (u, v)

    def add(self, op, swatch: str | None = "mid_gray", material: str = "palette", tint: bool = False,
            smooth: bool = False, **kwargs):
        result = op(self.bm, **kwargs)
        verts = result["verts"]
        faces = list({f for v in verts for f in v.link_faces})
        self._tag(faces, swatch, material, tint)
        for face in faces:
            face.smooth = smooth
        return faces

    def box(self, center, size, swatch="mid_gray", material="palette", tint=False, rotation=None):
        matrix = Matrix.Translation(Vector(center))
        if rotation is not None:
            matrix = matrix @ _rot4(rotation)
        matrix = matrix @ Matrix.Diagonal((size[0], size[1], size[2], 1.0))
        return self.add(bmesh.ops.create_cube, swatch, material, tint, size=1.0, matrix=matrix)

    def cylinder(self, center, radius, depth, segments=12, swatch="mid_gray", material="palette", tint=False,
                 radius2=None, rotation=None, smooth=True):
        matrix = Matrix.Translation(Vector(center))
        if rotation is not None:
            matrix = matrix @ _rot4(rotation)
        return self.add(bmesh.ops.create_cone, swatch, material, tint, smooth, cap_ends=True, cap_tris=False,
                        segments=segments, radius1=radius, radius2=radius if radius2 is None else radius2,
                        depth=depth, matrix=matrix)

    def sphere(self, center, radius, scale=(1, 1, 1), segments=12, rings=8, swatch="mid_gray",
               material="palette", tint=False, smooth=True):
        matrix = Matrix.Translation(Vector(center)) @ Matrix.Diagonal((*scale, 1.0))
        return self.add(bmesh.ops.create_uvsphere, swatch, material, tint, smooth, u_segments=segments,
                        v_segments=rings, radius=radius, matrix=matrix)

    def capsule(self, a, b, radius, radius_b=None, segments=10, swatch="mid_gray", material="palette", tint=False):
        a, b = Vector(a), Vector(b)
        radius_b = radius if radius_b is None else radius_b
        axis = b - a
        rotation = Vector((0, 0, 1)).rotation_difference(axis.normalized())
        faces = self.cylinder((a + b) / 2, radius, axis.length, segments, swatch, material, tint, radius_b,
                              rotation)
        faces += self.sphere(a, radius, segments=segments, rings=6, swatch=swatch, material=material, tint=tint)
        faces += self.sphere(b, radius_b, segments=segments, rings=6, swatch=swatch, material=material, tint=tint)
        return faces

    def to_object(self, modifiers=()) -> bpy.types.Object:
        mesh = bpy.data.meshes.new(self.name)
        self.bm.to_mesh(mesh)
        self.bm.free()
        for name in self.materials:
            mesh.materials.append(bpy.data.materials.get(name) or bpy.data.materials.new(name))
        obj = bpy.data.objects.new(self.name, mesh)
        bpy.context.scene.collection.objects.link(obj)
        for kind, settings in modifiers:
            modifier = obj.modifiers.new(kind.lower(), kind)
            for key, value in settings.items():
                setattr(modifier, key, value)
        return obj


def evaluated_mesh(obj: bpy.types.Object) -> bpy.types.Mesh:
    graph = bpy.context.evaluated_depsgraph_get()
    return bpy.data.meshes.new_from_object(obj.evaluated_get(graph), preserve_all_data_layers=True,
                                           depsgraph=graph)


# --- Ambient occlusion -------------------------------------------------------------------

def _hemisphere(count: int) -> list[Vector]:
    directions = []
    golden = math.pi * (3.0 - math.sqrt(5.0))
    for i in range(count):
        z = 1.0 - (i + 0.5) / count  # cosine-ish spread toward the normal
        r = math.sqrt(max(0.0, 1.0 - z * z))
        directions.append(Vector((math.cos(golden * i) * r, math.sin(golden * i) * r, z)))
    return directions


def bake_ao(mesh: bpy.types.Mesh, distance: float, rays: int = 24, floor: float | None = None) -> list[float]:
    """Per-vertex occlusion by ray casting against the mesh itself and an optional ground plane."""
    bm = bmesh.new()
    bm.from_mesh(mesh)
    tree = BVHTree.FromBMesh(bm)
    hemisphere = _hemisphere(rays)
    result = []
    for vertex in bm.verts:
        normal = vertex.normal if vertex.normal.length > 0.5 else Vector((0, 0, 1))
        basis = Vector((0, 0, 1)).rotation_difference(normal).to_matrix()
        origin = vertex.co + normal * (distance * 0.01)
        open_rays = 0.0
        for direction in hemisphere:
            d = basis @ direction
            hit = tree.ray_cast(origin, d, distance)[0]
            if hit is None and floor is not None and d.z < -1e-4:
                t = (floor - origin.z) / d.z
                if 0 < t < distance:
                    hit = True
            if hit is None:
                open_rays += 1.0
        result.append(0.25 + 0.75 * open_rays / rays)
    bm.free()
    return result


# --- Export ---------------------------------------------------------------------------

def to_gl(v) -> tuple[float, float, float]:
    return (v[0], v[2], -v[1])


class ExportMesh:
    def __init__(self, name: str, skinned: bool):
        self.name = name
        self.skinned = skinned
        self.vertices: list[bytes] = []
        self.indices: list[int] = []
        self.submeshes: list[tuple[str, int, int]] = []
        self.lo = [1e30] * 3
        self.hi = [-1e30] * 3


def collect(obj_mesh: bpy.types.Mesh, name: str, ao_distance: float, weights=None, facade_scale=None,
            ao_floor=None, ao_rays=24) -> ExportMesh:
    """Turns an evaluated mesh into indexed GL vertices grouped by material.

    weights: optional callable(position) -> [(bone, weight)] for skinned meshes.
    facade_scale: (metres per texture width, metres per texture height) for facade materials,
    which get world-planar UVs along each face's horizontal direction.
    """
    mesh = obj_mesh
    mesh.calc_loop_triangles()
    ao = bake_ao(mesh, ao_distance, ao_rays, ao_floor) if ao_distance > 0 else [1.0] * len(mesh.vertices)
    uv_layer = mesh.uv_layers.get("uv")
    tint_layer = mesh.attributes.get("tint")
    normals = mesh.corner_normals
    out = ExportMesh(name, weights is not None)
    lookup: dict[bytes, int] = {}
    by_material: dict[int, list[int]] = {}
    material_names = [m.name.split(".")[0] for m in mesh.materials]
    for tri in mesh.loop_triangles:
        polygon = mesh.polygons[tri.polygon_index]
        material = material_names[polygon.material_index] if material_names else "palette"
        tint = tint_layer.data[tri.polygon_index].value if tint_layer else 0
        facade = material.startswith("facade") and facade_scale is not None
        if facade:
            n = polygon.normal
            horizontal = Vector((-n.y, n.x, 0.0))
            if horizontal.length < 1e-3:
                horizontal = Vector((1.0, 0.0, 0.0))
            horizontal.normalize()
        for loop_index in tri.loops:
            loop = mesh.loops[loop_index]
            co = mesh.vertices[loop.vertex_index].co
            normal = normals[loop_index].vector
            if facade:
                u = horizontal.dot(co) / facade_scale[0]
                v = co.z / facade_scale[1]
            elif uv_layer:
                u, v = uv_layer.data[loop_index].uv
            else:
                u, v = 0.0, 0.0
            p = to_gl(co)
            nn = to_gl(normal)
            packed = struct.pack("<3f4b2f4B", *p, *(int(round(max(-1, min(1, c)) * 127)) for c in nn), 0,
                                 u, v, int(ao[loop.vertex_index] * 255 + 0.5), 255 if tint else 0, 0, 255)
            if weights is not None:
                influences = weights(co, (u, v))
                bones = [b for b, _ in influences] + [0] * (4 - len(influences))
                total = sum(w for _, w in influences)
                quantized = [int(round(w / total * 255)) for _, w in influences] + [0] * (4 - len(influences))
                quantized[0] += 255 - sum(quantized)
                packed += struct.pack("<4B4B", *bones, *quantized)
            index = lookup.get(packed)
            if index is None:
                index = lookup[packed] = len(out.vertices)
                out.vertices.append(packed)
                for k in range(3):
                    out.lo[k] = min(out.lo[k], p[k])
                    out.hi[k] = max(out.hi[k], p[k])
            by_material.setdefault(material, []).append(index)
    for material in sorted(by_material):
        indices = by_material[material]
        out.submeshes.append((material, len(out.indices), len(indices)))
        out.indices.extend(indices)
    if len(out.vertices) > 65535:
        raise RuntimeError(f"{name}: {len(out.vertices)} vertices exceed 16-bit indices")
    return out


def write_pack(path: str, meshes: list[ExportMesh], skeletons: list, clips: list) -> None:
    def name_bytes(value: str, size: int) -> bytes:
        data = value.encode("ascii")
        if len(data) >= size:
            raise RuntimeError(f"name too long: {value}")
        return data + b"\x00" * (size - len(data))

    def pad(blob: bytearray) -> None:
        while len(blob) % 4:
            blob.append(0)

    blob = bytearray(b"OGPK")
    blob += struct.pack("<7I", 1, len(meshes), len(skeletons), len(clips), 0, 0, 0)
    for mesh in meshes:
        blob += name_bytes(mesh.name, 32)
        blob += struct.pack("<4I", 1 if mesh.skinned else 0, len(mesh.vertices), len(mesh.indices),
                            len(mesh.submeshes))
        blob += struct.pack("<6f", *mesh.lo, *mesh.hi)
        for material, first, count in mesh.submeshes:
            blob += name_bytes(material, 24) + struct.pack("<2I", first, count)
        for vertex in mesh.vertices:
            blob += vertex
        pad(blob)
        blob += struct.pack(f"<{len(mesh.indices)}H", *mesh.indices)
        pad(blob)
    for skeleton in skeletons:
        blob += name_bytes(skeleton["name"], 32) + struct.pack("<I", len(skeleton["bones"]))
        for bone in skeleton["bones"]:
            blob += name_bytes(bone["name"], 24) + struct.pack("<i3f", bone["parent"], *bone["head"])
    for clip in clips:
        blob += name_bytes(clip["name"], 32)
        blob += struct.pack("<2If I", clip["skeleton"], len(clip["frames"]), clip["fps"], 1 if clip["loop"] else 0)
        for frame in clip["frames"]:
            for quat, translation in frame:
                blob += struct.pack("<7f", *quat, *translation)
    with open(path, "wb") as out:
        out.write(bytes(blob))


def clear_scene() -> None:
    for obj in list(bpy.data.objects):
        bpy.data.objects.remove(obj, do_unlink=True)
    for mesh in list(bpy.data.meshes):
        bpy.data.meshes.remove(mesh)
