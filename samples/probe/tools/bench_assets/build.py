"""Blender entry point: blender --background --factory-startup --python build.py -- <out-dir> [part/parts]

Without a part it writes scene.ogpak and PNG mip levels (png/<name>_m<level>.png) into <out-dir>.
bench_assets.py runs several parts in parallel first; each part leaves its meshes and sprites in
<out-dir>/cache and the final run picks them up.
"""

from __future__ import annotations

import os
import pickle
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import numpy as np  # noqa: E402

import characters  # noqa: E402
import clouds  # noqa: E402
import layout  # noqa: E402
import mech  # noqa: E402
import ships  # noqa: E402
import textures  # noqa: E402
import towers  # noqa: E402
from common import clear_scene, collect, palette_pixels, write_pack, write_png  # noqa: E402
from shape import Shape  # noqa: E402

LOW = 0.4


def static(build, *args, ao=6.0, rays=12, floor=None, detail=1.0, base=-26.0, **keywords):
    def make(name):
        shape = Shape(detail, base)
        build(shape, *args, **keywords)
        return collect(shape.to_mesh(name), name, ao, scale=10.0, ao_floor=floor, ao_rays=rays)
    return make


def catalogue() -> dict:
    """Mesh name -> builder. `_0` is the near level of detail and `_1` the far one."""
    out = {}

    def levels(name, build, *args, ao=6.0, **keywords):
        out[name + "_0"] = static(build, *args, ao=ao, **keywords)
        out[name + "_1"] = static(build, *args, ao=ao, detail=LOW, rays=8, **keywords)

    for i, (height, w, d, seed, lean) in enumerate(((165, 11, 7, 1, 0.03), (130, 9, 6.5, 2, -0.04), (205, 13, 8, 3, 0.02))):
        levels(f"blade{i}", towers.blade, height, w, d, seed, lean=lean)
    levels("twist0", towers.twist, 150, 11, 1)
    levels("twist1", towers.twist, 105, 10, 4, -1.2)
    levels("petal0", towers.petal, 120, 19, 1)
    levels("petal1", towers.petal, 86, 17, 6)
    levels("needle", towers.needle, 175, 8, 1)
    for i, (height, w) in enumerate(((62, 8), (48, 7), (84, 8.5), (40, 8), (58, 7), (34, 9), (92, 7.5), (70, 10))):
        levels(f"capsule{i}", towers.capsule, height, w, i)
    levels("sail0", towers.blade, 88, 7, 5, 11, lean=0.04)
    levels("sail1", towers.blade, 66, 6, 4.5, 12, lean=-0.05)
    levels("coil", towers.twist, 74, 7, 2, 1.1)
    levels("slabs", towers.block, 52, 9, 4)
    for i, height in enumerate((16, 24, 33)):
        levels(f"annex{i}", towers.capsule, height, 3.6, 20 + i, base=0.0, ao=3.0)
    levels("elevator", towers.elevator, ao=12.0)
    levels("platform", towers.platform, 52, layout.PLATFORM_HEIGHT, ao=10.0)
    levels("plaza", towers.plaza, 2, ao=2.0, floor=0.0)
    levels("skyway", towers.bridge, 100, 2.2, ao=2.0)
    out["terrace_0"] = static(towers.terrace, ao=1.5)
    out["lamp_0"] = static(towers.lamp, ao=0.2, floor=0.0)
    out["mast_0"] = static(towers.mast, ao=0.2, floor=0.0)
    out["bench_0"] = static(towers.bench, ao=0.1, floor=0.0)
    length = layout.BRIDGE_SPAN[2]
    for i in range(17):  # rigid deck sections of the doomed bridge, 80 m each
        out[f"section{i}"] = static(towers.bridge, length, 5.6, span=(i * 8.0, (i + 1) * 8.0), ao=4.0)
    for i in range(6):
        out[f"slab{i}"] = static(towers.torn_slab, i, ao=3.0)
        out[f"shard{i}"] = static(towers.shard, i, ao=2.0)
    levels("ship", ships.mothership, ao=24.0)
    levels("interceptor", ships.interceptor, ao=0.5)
    levels("raider", ships.raider, ao=0.5)
    levels("liner", ships.liner, ao=4.0)
    for i in range(3):
        levels(f"car{i}", ships.car, i, ao=0.3)
    out["drone_0"] = static(ships.drone, ao=0.2, detail=0.8)
    out["missile_0"] = static(ships.missile, ao=0)
    out["crate_0"] = static(ships.crate, ao=0.3, floor=-0.36)
    for style in range(characters.STYLES):
        for level in (0, 1):
            out[f"citizen{style}_{level}"] = lambda name, s=style, fine=level == 0: collect(
                characters.citizen(s, fine), name, 0.25, weights=characters.weights, ao_floor=0.0)
    out["mech"] = lambda name: mech.export()
    return out


def cached(cache: str, name: str, make):
    path = os.path.join(cache, name + ".mesh")
    if os.path.exists(path):
        with open(path, "rb") as stream:
            return pickle.load(stream)
    mesh = make(name)
    with open(path, "wb") as stream:
        pickle.dump(mesh, stream)
    clear_scene()
    return mesh


def main(out: str, part: int | None, parts: int) -> None:
    start = time.time()
    clear_scene()
    png, cache = os.path.join(out, "png"), os.path.join(out, "cache")
    os.makedirs(png, exist_ok=True)
    os.makedirs(cache, exist_ok=True)
    builders = catalogue()
    if part is not None:
        if part == 0:
            clouds.bake(cache)
        # The ship and the plaza dominate; the stride spreads the rest evenly.
        for name in list(builders)[part::parts]:
            cached(cache, name, builders[name])
        print(f"part {part} done in {time.time() - start:.1f} s", flush=True)
        return

    meshes = [cached(cache, name, make) for name, make in builders.items()]
    for mesh in meshes:
        print(f"  {mesh.name}: {len(mesh.vertices)} vertices, {len(mesh.indices) // 3} triangles, "
              f"{len(mesh.submeshes)} submeshes")
    placements = layout.placements()
    for p in placements:
        p["mesh"] += "_0"
    write_pack(os.path.join(out, "scene.ogpak"), meshes, [characters.skeleton(), mech.skeleton()],
               characters.clips() + mech.clips(), placements)

    images = {}
    for index, name in enumerate(("white", "glass", "deck", "hull", "green")):
        albedo, mask = getattr(textures, name)(np.random.default_rng(3 + index))
        images[name] = [np.sqrt(np.clip(level, 0, 1)) for level in textures.mips(albedo)]
        images[name + "_mask"] = textures.mips(mask)[1:]
    albedo, mask = palette_pixels()
    images["palette"], images["palette_mask"] = [np.sqrt(albedo)], [mask]
    images["noise"] = textures.mips(textures.noise(np.random.default_rng(9)))
    images["planet"] = [np.sqrt(np.clip(level, 0, 1)) for level in textures.mips(textures.planet(np.random.default_rng(5)))]
    light, coverage = clouds.bake(cache)
    images["cloud_light"] = [np.dstack([level] * 3) for level in textures.mips(light, 8)]
    images["cloud_alpha"] = [np.dstack([level] * 3) for level in textures.mips(coverage, 8)]
    for name, levels in images.items():
        for level, pixels in enumerate(levels):
            write_png(os.path.join(png, f"{name}_m{level}.png"), pixels)
    print(f"{len(placements)} placements, done in {time.time() - start:.1f} s", flush=True)


if __name__ == "__main__":
    arguments = sys.argv[sys.argv.index("--") + 1:] if "--" in sys.argv else []
    if not arguments:
        raise SystemExit("usage: blender --background --python build.py -- <out-dir> [part/parts]")
    share = arguments[1].split("/") if len(arguments) > 1 else None
    main(arguments[0], int(share[0]) if share else None, int(share[1]) if share else 1)
