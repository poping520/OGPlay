"""Shared helpers for the Probe 3D asset build, run inside Blender.

Coordinates: models are built in Blender space (Z up, front facing -Y for characters and +Y for
ships) and exported in GL space (Y up): (x, y, z) -> (x, z, -y), in metres.

Flat materials sample one 256x256 palette of 16x16-pixel swatches. Every material pairs an albedo
texture (square-root encoded) with a mask: R = gloss, G = emission, B = metalness.
Vertex colour: R = baked ambient occlusion, G = instance-tint mask, B = 0, A = 255.
"""

from __future__ import annotations

import math
import struct
import zlib

import bmesh
import bpy
import numpy as np
from mathutils import Matrix, Quaternion, Vector
from mathutils.bvhtree import BVHTree


def linear(code: str) -> tuple[float, float, float]:
    out = []
    for i in (0, 2, 4):
        c = int(code[i:i + 2], 16) / 255
        out.append(c / 12.92 if c <= 0.04045 else ((c + 0.055) / 1.055) ** 2.4)
    return tuple(out)


# --- Palette ------------------------------------------------------------------------------

# name: linear colour, gloss, emission, metalness
PALETTE = {
    "ceramic": (linear("f0ece4"), 0.62, 0, 0), "gold": (linear("d9a656"), 0.75, 0, 0.9),
    "dark": (linear("2b2d33"), 0.45, 0, 0.3), "paint": (linear("d8d8d8"), 0.7, 0, 0),
    "bark": (linear("5a4634"), 0.1, 0, 0), "water": (linear("16424c"), 1.0, 0, 0),
    "skin": (linear("c08d70"), 0.2, 0, 0), "hair": (linear("2c211c"), 0.35, 0, 0),
    "jacket": (linear("c8c8c8"), 0.15, 0, 0), "pants": (linear("3a4254"), 0.1, 0, 0),
    "boots": (linear("2a2624"), 0.4, 0, 0), "cloth": (linear("e6dfd2"), 0.1, 0, 0),
    "visor": (linear("1c3a4a"), 1.0, 0, 0.4), "armor": (linear("e4e2dc"), 0.7, 0, 0.1),
    "armor_dark": (linear("454b57"), 0.55, 0, 0.35), "accent": (linear("1f7f8c"), 0.6, 0, 0.1),
    "cyan": ((0.15, 0.8, 1.0), 0, 0.55, 0), "warm": ((1.0, 0.62, 0.25), 0, 0.5, 0),
    "red": ((1.0, 0.045, 0.012), 0, 0.42, 0), "hot": ((1.0, 0.22, 0.05), 0, 1.0, 0),
    "whitelight": ((1.0, 0.9, 0.75), 0, 0.6, 0), "blue": ((0.2, 0.5, 1.0), 0, 0.85, 0),
}
TINTED = {"paint", "jacket"}
SWATCH = {name: i for i, name in enumerate(PALETTE)}


def swatch_uv(name: str) -> tuple[float, float]:
    index = SWATCH[name]
    return ((index % 16) + 0.5) / 16.0, ((index // 16) + 0.5) / 16.0


def palette_pixels() -> tuple[np.ndarray, np.ndarray]:
    albedo, mask = np.zeros((256, 256, 3), np.float32), np.zeros((256, 256, 3), np.float32)
    for name, (color, gloss, emission, metal) in PALETTE.items():
        x, y = (SWATCH[name] % 16) * 16, (SWATCH[name] // 16) * 16
        albedo[y:y + 16, x:x + 16] = color
        mask[y:y + 16, x:x + 16] = (gloss, emission, metal)
    return albedo, mask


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

    def add(self, op, swatch: str | None = "dark", material: str = "palette", tint: bool = False,
            smooth: bool = False, **kwargs):
        result = op(self.bm, **kwargs)
        verts = result["verts"]
        faces = list({f for v in verts for f in v.link_faces})
        self._tag(faces, swatch, material, tint)
        for face in faces:
            face.smooth = smooth
        return faces

    def box(self, center, size, swatch="dark", material="palette", tint=False, rotation=None):
        matrix = Matrix.Translation(Vector(center))
        if rotation is not None:
            matrix = matrix @ _rot4(rotation)
        matrix = matrix @ Matrix.Diagonal((size[0], size[1], size[2], 1.0))
        return self.add(bmesh.ops.create_cube, swatch, material, tint, size=1.0, matrix=matrix)

    def cylinder(self, center, radius, depth, segments=12, swatch="dark", material="palette", tint=False,
                 radius2=None, rotation=None, smooth=True):
        matrix = Matrix.Translation(Vector(center))
        if rotation is not None:
            matrix = matrix @ _rot4(rotation)
        return self.add(bmesh.ops.create_cone, swatch, material, tint, smooth, cap_ends=True, cap_tris=False,
                        segments=segments, radius1=radius, radius2=radius if radius2 is None else radius2,
                        depth=depth, matrix=matrix)

    def sphere(self, center, radius, scale=(1, 1, 1), segments=12, rings=8, swatch="dark",
               material="palette", tint=False, smooth=True):
        matrix = Matrix.Translation(Vector(center)) @ Matrix.Diagonal((*scale, 1.0))
        return self.add(bmesh.ops.create_uvsphere, swatch, material, tint, smooth, u_segments=segments,
                        v_segments=rings, radius=radius, matrix=matrix)

    def capsule(self, a, b, radius, radius_b=None, segments=10, swatch="dark", material="palette", tint=False):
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
    """Vertices plus submeshes, each addressing at most 65536 vertices from its own base."""

    def __init__(self, name: str, skinned: bool = False):
        self.name = name
        self.skinned = skinned
        self.vertices: list[bytes] = []
        self.indices: list[int] = []
        self.submeshes: list[tuple[str, int, int, int]] = []  # material, base vertex, first index, count
        self.lo = [1e30] * 3
        self.hi = [-1e30] * 3


def collect(mesh: bpy.types.Mesh, name: str, ao_distance: float, weights=None, scale=1.0, ao_floor=None,
            ao_rays=16) -> ExportMesh:
    """Turns an evaluated mesh into indexed GL vertices grouped by material.

    weights: optional callable(position, uv) -> [(bone, weight)] for skinned meshes.
    """
    mesh.calc_loop_triangles()
    ao = bake_ao(mesh, ao_distance, ao_rays, ao_floor) if ao_distance > 0 else [1.0] * len(mesh.vertices)
    uv_layer = mesh.uv_layers.get("uv")
    normals = mesh.corner_normals
    tinted = {SWATCH[n] for n in TINTED}
    out = ExportMesh(name, weights is not None)
    names = [m.name.split(".")[0] for m in mesh.materials] or ["palette"]
    by_material: dict[str, list] = {}
    for tri in mesh.loop_triangles:
        by_material.setdefault(names[tri.material_index], []).append(tuple(tri.loops))
    for material in sorted(by_material):
        lookup: dict[bytes, int] = {}
        base, first = len(out.vertices), len(out.indices)
        for loops in by_material[material]:
            if len(lookup) > 65530:
                out.submeshes.append((material, base, first, len(out.indices) - first))
                lookup, base, first = {}, len(out.vertices), len(out.indices)
            for loop_index in loops:
                vertex = mesh.loops[loop_index].vertex_index
                co = mesh.vertices[vertex].co
                u, v = uv_layer.data[loop_index].uv
                tint = material == "palette" and (int(v * 16) * 16 + int(u * 16)) in tinted
                p, n = to_gl(co * scale), to_gl(normals[loop_index].vector)
                packed = struct.pack("<3f4b2f4B", *p, *(int(round(max(-1, min(1, c)) * 127)) for c in n), 0, u, v,
                                     int(ao[vertex] * 255 + 0.5), 255 if tint else 0, 0, 255)
                if weights is not None:
                    influences = weights(co, (u, v))[:4]
                    bones = [b for b, _ in influences] + [0] * (4 - len(influences))
                    total = sum(w for _, w in influences)
                    quantized = [int(round(w / total * 255)) for _, w in influences] + [0] * (4 - len(influences))
                    quantized[0] += 255 - sum(quantized)
                    packed += struct.pack("<4B4B", *bones, *quantized)
                index = lookup.get(packed)
                if index is None:
                    index = lookup[packed] = len(out.vertices) - base
                    out.vertices.append(packed)
                    for k in range(3):
                        out.lo[k] = min(out.lo[k], p[k])
                        out.hi[k] = max(out.hi[k], p[k])
                out.indices.append(index)
        out.submeshes.append((material, base, first, len(out.indices) - first))
    return out


def join(name: str, parts: list[ExportMesh]) -> ExportMesh:
    """Merges single-material parts into one submesh, as used by the rigidly weighted mech."""
    out = ExportMesh(name, parts[0].skinned)
    for part in parts:
        base = len(out.vertices)
        out.vertices += part.vertices
        out.indices += [base + i for i in part.indices]
        out.lo = [min(a, b) for a, b in zip(out.lo, part.lo)]
        out.hi = [max(a, b) for a, b in zip(out.hi, part.hi)]
    if len(out.vertices) > 65535:
        raise RuntimeError(f"{name}: too many vertices")
    out.submeshes.append((parts[0].submeshes[0][0], 0, 0, len(out.indices)))
    return out


def write_pack(path: str, meshes: list[ExportMesh], skeletons: list, clips: list, placements: list) -> None:
    def name_bytes(value: str, size: int) -> bytes:
        data = value.encode("ascii")
        if len(data) >= size:
            raise RuntimeError(f"name too long: {value}")
        return data + b"\x00" * (size - len(data))

    def pad(blob: bytearray) -> None:
        while len(blob) % 4:
            blob.append(0)

    index_of = {mesh.name: i for i, mesh in enumerate(meshes)}
    blob = bytearray(b"OGPK")
    blob += struct.pack("<7I", 2, len(meshes), len(skeletons), len(clips), len(placements), 0, 0)
    for mesh in meshes:
        blob += name_bytes(mesh.name, 32)
        blob += struct.pack("<4I", 1 if mesh.skinned else 0, len(mesh.vertices), len(mesh.indices),
                            len(mesh.submeshes))
        blob += struct.pack("<6f", *mesh.lo, *mesh.hi)
        for material, base, first, count in mesh.submeshes:
            blob += name_bytes(material, 24) + struct.pack("<3I", base, first, count)
        blob += b"".join(mesh.vertices)
        pad(blob)
        blob += struct.pack(f"<{len(mesh.indices)}H", *mesh.indices)
        pad(blob)
    for skeleton in skeletons:
        blob += name_bytes(skeleton["name"], 32) + struct.pack("<I", len(skeleton["bones"]))
        for bone in skeleton["bones"]:
            blob += name_bytes(bone["name"], 24) + struct.pack("<i3f", bone["parent"], *bone["head"])
    for clip in clips:
        blob += name_bytes(clip["name"], 32)
        blob += struct.pack("<2IfI", clip["skeleton"], len(clip["frames"]), clip["fps"], 1 if clip["loop"] else 0)
        for frame in clip["frames"]:
            for quat, translation in frame:
                blob += struct.pack("<7f", *quat, *translation)
    # Placements: mesh, set mask, kind, then position, quaternion and scale in GL space.
    for p in placements:
        q = Quaternion((0, 0, 1), p["yaw"])
        blob += struct.pack("<3I", index_of[p["mesh"]], p["sets"], p["kind"])
        blob += struct.pack("<10f", *(c * 10 for c in to_gl(p["at"])), *to_gl((q.x, q.y, q.z)), q.w,
                            p["scale"][0], p["scale"][2], p["scale"][1])
    with open(path, "wb") as out:
        out.write(bytes(blob))


def clear_scene() -> None:
    for obj in list(bpy.data.objects):
        bpy.data.objects.remove(obj, do_unlink=True)
    for mesh in list(bpy.data.meshes):
        bpy.data.meshes.remove(mesh)
