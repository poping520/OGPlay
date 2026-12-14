"""Blender entry point: blender --background --factory-startup --python build.py -- <out-dir> [--preview]

Writes scene.ogpak and PNG mip levels (png/<name>_m<level>.png) into <out-dir>.
"""

from __future__ import annotations

import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import bpy  # noqa: E402

import characters  # noqa: E402
import city  # noqa: E402
import textures  # noqa: E402
import vehicles  # noqa: E402
from common import clear_scene, collect, evaluated_mesh, palette_pixels, write_pack, write_png  # noqa: E402

FACADE_SCALE = (16.0, 32.0)


def export_object(obj, name, ao, rays=16, floor=None, facade=False):
    mesh = evaluated_mesh(obj)
    result = collect(mesh, name, ao, facade_scale=FACADE_SCALE if facade else None, ao_floor=floor, ao_rays=rays)
    bpy.data.meshes.remove(mesh)
    print(f"  {name}: {len(result.vertices)} vertices, {len(result.indices) // 3} triangles", flush=True)
    return result


def main(out: str) -> None:
    start = time.time()
    clear_scene()
    png = os.path.join(out, "png")
    os.makedirs(png, exist_ok=True)
    meshes = []
    print("city", flush=True)
    for obj in city.towers():
        meshes.append(export_object(obj, obj.name, 6.0, 10, 0.0, facade=True))
    meshes.append(export_object(city.spire(), "spire", 10.0, 10, 0.0, facade=True))
    for build, ao, floor in ((city.skyway, 3.0, None), (city.pylon, 0.0, None), (city.lamp, 1.5, 0.0),
                             (city.kiosk, 1.5, 0.0), (city.vent, 1.5, 0.0), (city.holo_frame, 1.5, 0.0),
                             (city.barrier, 1.0, 0.0)):
        obj = build()
        meshes.append(export_object(obj, obj.name, ao, 16, floor))
    print("vehicles", flush=True)
    for build in (vehicles.sedan, vehicles.van, vehicles.sport, vehicles.dropship, vehicles.drone):
        obj = build()
        meshes.append(export_object(obj, obj.name, 1.2, 16))
    print("characters", flush=True)
    for name, mesh in (("crowd", characters.crowd_mesh()), ("hero", characters.hero_mesh())):
        result = collect(mesh, name, 0.25, weights=characters.weights, ao_floor=0.0, ao_rays=20)
        print(f"  {name}: {len(result.vertices)} vertices, {len(result.indices) // 3} triangles", flush=True)
        meshes.append(result)
    write_pack(os.path.join(out, "scene.ogpak"), meshes, [characters.skeleton()], characters.clips())

    print("textures", flush=True)
    images = {"palette": [textures.sign_atlas(palette_pixels())]}
    for style in range(4):
        albedo, emissive = textures.facade(style, 200 + style)
        images[f"facade{style}"] = textures.mips(albedo)
        images[f"facade{style}_glow"] = textures.mips(emissive)
    images["sky"] = textures.mips(textures.sky())
    images["asphalt"] = textures.mips(textures.asphalt())
    images["pavement"] = textures.mips(textures.pavement())
    images["wet"] = textures.mips(textures.wet_mask())
    for name, levels in images.items():
        for level, pixels in enumerate(levels):
            write_png(os.path.join(png, f"{name}_m{level}.png"), pixels)
    print(f"done in {time.time() - start:.1f} s", flush=True)


if __name__ == "__main__":
    args = sys.argv[sys.argv.index("--") + 1:] if "--" in sys.argv else []
    if not args:
        raise SystemExit("usage: blender --background --python build.py -- <out-dir>")
    main(args[0])
