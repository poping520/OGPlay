"""Renders a contact sheet from an exported scene.ogpak, posing skinned meshes on the CPU.

blender --background --factory-startup --python preview.py -- <scene.ogpak> <palette_m0.png> <out.png> \
    [mesh[@clip:frame] ...]
It reads the pack back the way the engine does, so it checks layout, axes, skinning and clips.
"""

from __future__ import annotations

import math
import struct
import sys

import bpy
import numpy as np
from mathutils import Matrix, Quaternion, Vector


def read_pack(path):
    data = open(path, "rb").read()
    assert data[:4] == b"OGPK"
    _, mesh_count, skeleton_count, clip_count = struct.unpack_from("<4I", data, 4)
    offset = 32
    meshes, skeletons, clips = {}, [], {}

    def name(at, size):
        return data[at:at + size].split(b"\x00")[0].decode()

    for _ in range(mesh_count):
        mesh_name = name(offset, 32)
        flags, vcount, icount, scount = struct.unpack_from("<4I", data, offset + 32)
        offset += 48 + 24
        submeshes = []
        for _ in range(scount):
            submeshes.append((name(offset, 24), *struct.unpack_from("<2I", data, offset + 24)))
            offset += 32
        stride = 36 if flags & 1 else 28
        vertices = []
        for v in range(vcount):
            base = offset + v * stride
            pos = struct.unpack_from("<3f", data, base)
            nrm = struct.unpack_from("<4b", data, base + 12)
            uv = struct.unpack_from("<2f", data, base + 16)
            col = struct.unpack_from("<4B", data, base + 24)
            skin = struct.unpack_from("<4B4B", data, base + 28) if flags & 1 else None
            vertices.append((pos, nrm, uv, col, skin))
        offset += vcount * stride
        offset += (-offset) % 4
        indices = struct.unpack_from(f"<{icount}H", data, offset)
        offset += icount * 2
        offset += (-offset) % 4
        meshes[mesh_name] = (vertices, indices, submeshes)
    for _ in range(skeleton_count):
        count = struct.unpack_from("<I", data, offset + 32)[0]
        offset += 36
        bones = []
        for _ in range(count):
            parent, hx, hy, hz = struct.unpack_from("<i3f", data, offset + 24)
            bones.append((name(offset, 24), parent, (hx, hy, hz)))
            offset += 40
        skeletons.append(bones)
    for _ in range(clip_count):
        clip_name = name(offset, 32)
        skel, frames, fps, loop = struct.unpack_from("<2IfI", data, offset + 32)
        offset += 48
        bones = len(skeletons[skel])
        values = struct.unpack_from(f"<{frames * bones * 7}f", data, offset)
        offset += frames * bones * 28
        clips[clip_name] = [[values[(f * bones + b) * 7:(f * bones + b) * 7 + 7] for b in range(bones)]
                            for f in range(frames)]
    assert offset == len(data), (offset, len(data))
    return meshes, skeletons, clips


def skin_matrices(bones, frame):
    model = []
    for i, (_, parent, head) in enumerate(bones):
        qx, qy, qz, qw, tx, ty, tz = frame[i]
        local = Matrix.Translation((tx, ty, tz)) @ Quaternion((qw, qx, qy, qz)).to_matrix().to_4x4()
        model.append(model[parent] @ local if parent >= 0 else local)
    return [m @ Matrix.Translation(-Vector(bones[i][2])) for i, m in enumerate(model)]


def main(pack, palette_path, out, selection):
    meshes, skeletons, clips = read_pack(pack)
    palette = bpy.data.images.load(palette_path)
    pal = np.array(palette.pixels[:]).reshape(palette.size[1], palette.size[0], 4)  # Blender rows: bottom first
    for obj in list(bpy.data.objects):
        bpy.data.objects.remove(obj, do_unlink=True)
    names = selection or list(meshes)
    cursor = 0.0
    for entry in names:
        mesh_name, _, pose = entry.partition("@")
        vertices, indices, submeshes = meshes[mesh_name]
        matrices = None
        if pose:
            clip_name, frame = pose.split(":")
            matrices = skin_matrices(skeletons[0], clips[clip_name][int(frame)])
        coords, colors = [], []
        for pos, nrm, uv, col, skin in vertices:
            p = Vector(pos)
            if matrices is not None:
                acc = Vector()
                for b, w in zip(skin[:4], skin[4:]):
                    acc += (matrices[b] @ p) * (w / 255.0)
                p = acc
            coords.append((p.x, -p.z, p.y))  # GL -> Blender
            ao = col[0] / 255.0
            px = pal[palette.size[1] - 1 - min(int(uv[1] * 256), 255), min(int(uv[0] * 256), 255), :3] \
                if 0 <= uv[0] <= 1 and 0 <= uv[1] <= 1 else np.array((0.3, 0.32, 0.36))
            tint = np.array((0.9, 0.3, 0.2)) if col[1] > 128 else np.ones(3)
            colors.append((*(px * tint * ao), 1.0))
        is_facade = {}
        for sub_name, first, count in submeshes:
            for i in range(first, first + count):
                is_facade[indices[i]] = sub_name.startswith("facade")
        faces = [indices[i:i + 3] for i in range(0, len(indices), 3)]
        mesh = bpy.data.meshes.new(mesh_name)
        mesh.from_pydata(coords, [], faces)
        attribute = mesh.color_attributes.new("col", "FLOAT_COLOR", "POINT")
        for i, c in enumerate(colors):
            if is_facade.get(i):
                ao = vertices[i][3][0] / 255.0
                c = (0.25 * ao, 0.27 * ao, 0.33 * ao, 1.0)
            attribute.data[i].color = c
        obj = bpy.data.objects.new(entry, mesh)
        bpy.context.scene.collection.objects.link(obj)
        width = max(c[0] for c in coords) - min(c[0] for c in coords)
        obj.location.x = cursor + width / 2 - min(c[0] for c in coords) - width / 2
        cursor += width * 1.25 + 0.1
    scene = bpy.context.scene
    scene.render.engine = "BLENDER_WORKBENCH"
    scene.display.shading.color_type = "VERTEX"
    scene.display.shading.light = "STUDIO"
    scene.render.resolution_x, scene.render.resolution_y = 1600, 900
    scene.render.film_transparent = False
    camera = bpy.data.objects.new("cam", bpy.data.cameras.new("cam"))
    scene.collection.objects.link(camera)
    scene.camera = camera
    # Frame all meshes.
    bpy.context.view_layer.update()
    lo = Vector((1e9,) * 3)
    hi = Vector((-1e9,) * 3)
    for obj in scene.objects:
        if obj.type == "MESH":
            for corner in obj.bound_box:
                w = obj.matrix_world @ Vector(corner)
                lo = Vector(map(min, lo, w))
                hi = Vector(map(max, hi, w))
    center = (lo + hi) / 2
    radius = (hi - lo).length / 2
    direction = Vector((0.35, -1.0, 0.35)).normalized()
    camera.location = center + direction * radius * 1.9
    camera.rotation_euler = (-direction).to_track_quat("-Z", "Y").to_euler()
    camera.data.lens = 50
    camera.data.clip_end = radius * 10
    scene.render.filepath = out
    bpy.ops.render.render(write_still=True)


if __name__ == "__main__":
    args = sys.argv[sys.argv.index("--") + 1:]
    main(args[0], args[1], args[2], args[3:])
