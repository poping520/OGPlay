"""Bakes cumulus, smoke and fire sprites from Cycles volumes and packs them into one atlas.

The engine relights the sprites per shot, so the atlas stores a light amount (square-root encoded)
and coverage as two grey textures instead of a baked colour. The sun stands behind and to the right.
"""

from __future__ import annotations

import math
import os
import random

import bpy
import numpy as np
from mathutils import Vector

SIZE = 512
# x, y, width, height in the 1024x1024 atlas. scene.h mirrors this table.
CELLS = {**{f"c{i}": ((i % 2) * 512, (i // 2) * 256, 512, 256) for i in range(6)},
         "s0": (0, 768, 256, 256), "s1": (256, 768, 256, 256), "f0": (512, 768, 256, 256), "f1": (768, 768, 256, 256)}


def _scene():
    scene = bpy.data.scenes.new("clouds")
    scene.render.engine = "CYCLES"
    preferences = bpy.context.preferences.addons["cycles"].preferences
    for kind in ("METAL", "OPTIX", "CUDA", "HIP", "NONE"):
        try:
            preferences.compute_device_type = kind
            preferences.get_devices()
            break
        except TypeError:
            continue
    for device in preferences.devices:
        device.use = True
    cycles = scene.cycles
    cycles.device = "GPU" if preferences.compute_device_type != "NONE" else "CPU"
    cycles.samples, cycles.use_denoising = 20, True
    cycles.volume_bounces, cycles.max_bounces = 6, 7
    cycles.volume_biased, cycles.volume_step_rate = True, 3
    scene.render.film_transparent = True
    scene.render.resolution_x = scene.render.resolution_y = SIZE
    scene.render.image_settings.file_format = "OPEN_EXR"
    scene.render.image_settings.color_mode = "RGBA"
    scene.world = bpy.data.worlds.new("clouds")
    scene.world.use_nodes = True
    background = scene.world.node_tree.nodes["Background"]
    background.inputs[0].default_value = (0.34, 0.5, 0.85, 1)
    background.inputs[1].default_value = 0.55
    sun = bpy.data.objects.new("sun", bpy.data.lights.new("sun", "SUN"))
    scene.collection.objects.link(sun)
    sun.data.energy, sun.data.color, sun.data.angle = 11, (1, 0.72, 0.42), 0.02
    sun.rotation_euler = Vector((0.75, 0.55, 0.36)).to_track_quat("Z", "Y").to_euler()
    camera = bpy.data.objects.new("camera", bpy.data.cameras.new("camera"))
    scene.collection.objects.link(camera)
    scene.camera = camera
    camera.data.type, camera.data.ortho_scale = "ORTHO", 2.6
    camera.location, camera.rotation_euler = (0, -10, 0.1), (math.pi / 2, 0, 0)
    return scene


def _volume(density, anisotropy, color, fire=False):
    material = bpy.data.materials.new("volume")
    material.use_nodes = True
    nodes, links = material.node_tree.nodes, material.node_tree.links
    nodes.clear()
    output, volume = nodes.new("ShaderNodeOutputMaterial"), nodes.new("ShaderNodeVolumePrincipled")
    links.new(volume.outputs[0], output.inputs["Volume"])
    volume.inputs["Color"].default_value = (*color, 1)
    volume.inputs["Anisotropy"].default_value = anisotropy
    position = nodes.new("ShaderNodeTexCoord").outputs["Object"]

    def noise(scale, detail, roughness=0.5, distortion=0.0):
        node = nodes.new("ShaderNodeTexNoise")
        links.new(position, node.inputs["Vector"])
        for key, value in (("Scale", scale), ("Detail", detail), ("Roughness", roughness), ("Distortion", distortion)):
            node.inputs[key].default_value = value
        return node.outputs[0]

    def remap(value, low, high, to_low, to_high):
        node = nodes.new("ShaderNodeMapRange")
        links.new(value, node.inputs[0])
        for i, v in enumerate((low, high, to_low, to_high)):
            node.inputs[i + 1].default_value = v
        return node.outputs[0]

    def math_node(operation, a, b):
        node = nodes.new("ShaderNodeMath")
        node.operation = operation
        for i, value in enumerate((a, b)):
            if isinstance(value, (int, float)):
                node.inputs[i].default_value = value
            else:
                links.new(value, node.inputs[i])
        return node.outputs[0]

    links.new(remap(noise(5, 6, 0.6), 0.36, 0.62, density * 0.05, density), volume.inputs["Density"])
    if fire:
        length = nodes.new("ShaderNodeVectorMath")
        length.operation = "LENGTH"
        links.new(position, length.inputs[0])
        heat = remap(math_node("SUBTRACT", noise(2.6, 8, 0.5, 0.6), math_node("MULTIPLY", length.outputs["Value"], 0.22)),
                     0.33, 0.62, 0, 1)
        ramp = nodes.new("ShaderNodeValToRGB")
        links.new(heat, ramp.inputs[0])
        stops = ramp.color_ramp.elements
        stops[0].color, stops[1].color = (0, 0, 0, 1), (1, 0.75, 0.3, 1)
        stops.new(0.25).color = (0.6, 0.05, 0.005, 1)
        stops.new(0.6).color = (1, 0.28, 0.03, 1)
        links.new(ramp.outputs[0], volume.inputs["Emission Color"])
        links.new(math_node("MULTIPLY", math_node("POWER", heat, 2), 60), volume.inputs["Emission Strength"])
    return material


def _cluster(scene, seed, wide, high, count, puff, ball=False):
    rng = random.Random(seed)
    metaball = bpy.data.metaballs.new("cluster")
    metaball.resolution = metaball.render_resolution = 0.05
    metaball.threshold = 0.25
    source = bpy.data.objects.new("cluster", metaball)
    scene.collection.objects.link(source)
    for _ in range(count):
        a, r = rng.uniform(0, math.tau), rng.random() ** 0.6
        envelope = 1 - r * r
        if ball:
            z = rng.uniform(-1, 1) * high * math.sqrt(max(envelope, 0))
        else:
            z = rng.uniform(-0.12, 1) * high * envelope * rng.uniform(0.5, 1) - 0.35
        element = metaball.elements.new()
        element.co = (math.cos(a) * r * wide, math.sin(a) * r * wide * 0.6, z)
        element.radius = puff * rng.uniform(0.5, 1.1) * (1 - 0.4 * r)
    layer = scene.view_layers[0]
    layer.update()
    mesh = bpy.data.meshes.new_from_object(source.evaluated_get(layer.depsgraph))
    bpy.data.objects.remove(source)
    if not ball:  # flat base
        for vertex in mesh.vertices:
            vertex.co.z = max(vertex.co.z, -0.5 + 0.05 * math.sin(vertex.co.x * 5 + seed))
    cloud = bpy.data.objects.new("cloud", mesh)
    scene.collection.objects.link(cloud)
    subdivide = cloud.modifiers.new("subdivide", "SUBSURF")
    subdivide.levels = subdivide.render_levels = 2
    subdivide.subdivision_type = "SIMPLE"
    for k, (scale, strength) in enumerate(((0.42, 0.26), (0.17, 0.13), (0.07, 0.05))):
        texture = bpy.data.textures.new(f"billow{k}", "VORONOI")
        texture.noise_scale, texture.distance_metric = scale, "DISTANCE_SQUARED"
        displace = cloud.modifiers.new(f"displace{k}", "DISPLACE")
        displace.texture, displace.texture_coords = texture, "GLOBAL"
        displace.strength, displace.mid_level = -strength, 0.35
    remesh = cloud.modifiers.new("remesh", "REMESH")
    remesh.mode, remesh.voxel_size = "VOXEL", 0.022
    return cloud


SHAPES = [(1.0, 0.75, 34, 0.42), (1.1, 0.45, 34, 0.36), (0.8, 0.95, 34, 0.42), (1.1, 0.3, 30, 0.30), (0.95, 0.6, 26, 0.40),
          (1.1, 0.55, 44, 0.30)]


def bake(work: str) -> tuple[np.ndarray, np.ndarray]:
    """Returns (light, coverage) atlases with row 0 at the top."""
    scene = _scene()
    light, coverage = np.zeros((1024, 1024), np.float32), np.zeros((1024, 1024), np.float32)
    for name, (x, y, width, height) in CELLS.items():
        path = os.path.join(work, f"sprite_{name}.exr")
        if not os.path.exists(path):
            k = int(name[1:])
            if name[0] == "c":
                cloud = _cluster(scene, 11 + k * 7, *SHAPES[k])
                cloud.data.materials.clear()
                cloud.data.materials.append(_volume(26, 0.45, (0.985, 0.985, 0.985)))
                if SHAPES[k][1] > 0.7:
                    cloud.scale = (0.92, 0.92, 0.92)
            elif name[0] == "s":
                cloud = _cluster(scene, 50 + k * 5, 0.6, 0.6, 30, 0.42, True)
                cloud.data.materials.append(_volume(18, 0.2, (0.22, 0.2, 0.19)))
            else:
                cloud = _cluster(scene, 90 + k * 5, 0.6, 0.6, 30, 0.42, True)
                cloud.data.materials.append(_volume(22, 0.1, (0.12, 0.1, 0.09), True))
            scene.render.filepath = path
            bpy.ops.render.render(write_still=True, scene=scene.name)
            bpy.data.objects.remove(cloud)
        image = bpy.data.images.load(path)
        pixels = np.empty(SIZE * SIZE * 4, np.float32)
        image.pixels.foreach_get(pixels)
        bpy.data.images.remove(image)
        rgba = pixels.reshape(SIZE, SIZE, 4)[::-1]
        if name[0] == "c":
            rgba = rgba[136:136 + 256]
        else:
            rgba = rgba.reshape(256, 2, 256, 2, 4).mean((1, 3))
        alpha = np.clip(rgba[..., 3], 0, 1)
        luminance = rgba[..., :3] @ np.array([0.21, 0.72, 0.07], np.float32) / np.maximum(alpha, 0.02)
        level = {"c": 1.25, "s": 0.22, "f": 7.0}[name[0]]
        amount = np.sqrt(np.clip(luminance / level, 0, 1))
        inside = alpha > 0.3
        amount = np.where(inside, amount, amount[inside].mean())
        light[y:y + height, x:x + width] = amount
        coverage[y:y + height, x:x + width] = alpha
        coverage[y:y + height, [x, x + width - 1]] = 0
        coverage[[y, y + height - 1], x:x + width] = 0
    return light, coverage
