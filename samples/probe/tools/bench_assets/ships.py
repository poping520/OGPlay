"""Spacecraft: the mothership, interceptors, enemy fighters, liners, traffic, drones and missiles."""

from __future__ import annotations

import math
import random

import numpy as np

from shape import TAU, Shape, superellipse


def mothership(s: Shape, length=620, width=210, seed=5, boxes=3000, iris=122, scale=1.35) -> None:
    """Bow at +Y. The belly faces -Z and carries the detail."""
    rng = random.Random(seed)

    def half_width(t):  # t runs from the stern to the bow
        w = width * (0.52 + 0.48 * math.sin(math.pi * min(1, t * 1.15 + 0.12)))
        if t >= 0.62:
            w = width * (0.52 + 0.48 * math.sin(math.pi * 0.833)) * (1 - ((t - 0.62) / 0.38) ** 1.25)
        for a, b, k in ((0.08, 0.13, 0.72), (0.30, 0.345, 0.80), (0.52, 0.55, 0.86)):
            if a < t < b:
                w *= k
        return max(w, 3)

    n = s.count(64, 24)
    ys = [-length / 2 + length * i / n for i in range(n + 1)]

    def plan(k, stretch):
        return [(half_width(i / n) * k, ys[i] * stretch) for i in range(n + 1)] + \
            [(-half_width(i / n) * k, ys[i] * stretch) for i in reversed(range(n + 1))]

    layers = [(1.0, 0, 14), (0.93, -9, 0), (0.74, -18, -9), (0.5, -28, -18), (0.27, -37, -28)]
    for k, low, high in layers:
        a, b = plan(k, 0.6 + 0.4 * k), plan(k * 1.03, (0.6 + 0.4 * k) * 1.01)
        s.loft([[(x, y, low) for x, y in a], [(x, y, low + 1.5) for x, y in b], [(x, y, high) for x, y in b]], "hull",
               tile=26)
        s.loft([[(x * 1.002, y * 1.002, low + dz) for x, y in b] for dz in (2.4, 3.1)], "red", cap=False)

    def layer(x, y):
        level = None
        for k, low, _ in layers:
            t = (y / (0.6 + 0.4 * k) + length / 2) / length
            if 0 < t < 1 and abs(x) < half_width(t) * k * 0.96:
                level = low
            elif k == 1.0:
                return None
        return level

    for _ in range(boxes):
        x, y = rng.uniform(-width, width), rng.uniform(-length / 2, length / 2)
        z = layer(x, y)
        if z is None:
            continue
        size = math.exp(rng.gauss(1.5, 0.7))
        a, b = size * rng.uniform(0.4, 1.3), size * rng.uniform(1.2, 5.5)
        h = min(size, 8) * rng.uniform(0.2, 0.8)
        taper, dark, lit, warm = rng.uniform(0.6, 0.95), rng.random() > 0.8, rng.random() < 0.12, rng.random() > 0.7
        if any(layer(x + u * a * 0.55, y + v * b * 0.55) != z for u in (-1, 1) for v in (-1, 1)):
            continue
        if abs(x) < 7 or x * x + (y - iris) ** 2 < (38 * scale) ** 2 or (not s.fine and a * b < 90):
            continue
        for side in (1, -1):
            s.box((x * side, y, z - h / 2 + 0.1), (a, b, h), "dark" if dark else "hull", taper, 0, True)
            if lit:
                s.box((x * side, y, z - h - 0.02), (a * 0.12, b * 0.6, 0.12), "warm" if warm else "red")
    s.box((0, -70, -37.4), (5, 300, 0.7), "red")
    for q in np.arange(-215, 190, 9 if s.fine else 27):
        s.box((0, q, -38.5 if abs(q - iris) > 40 * scale else -24), (16, 2.6, 3.4), "hull", 0.7, 0, True)
    k = scale
    s.disc((0, iris, 0), [(39 * k, -20), (37 * k, -42), (33 * k, -47), (30 * k, -41)], "hull", 64)
    for r, z, material in ((27, -40, "dark"), (20, -37, "hull"), (12, -40, "hull")):
        s.ring((0, iris, z), r * k, 3.2 * k, 3, material, 56)
    for r, z in ((35.2, -47.2), (29.4, -41.5), (23.4, -39.5), (16, -39.5)):
        s.ring((0, iris, z), r * k, 0.55 * k, 0.5, "red", 56)
    s.disc((0, iris, -39), [(9 * k, -3), (7 * k, -2), (0.5, -1)], "hot", 32)
    for i in range(12):
        a = TAU * i / 12
        x, y = math.cos(a) * 30 * k, iris + math.sin(a) * 30 * k
        s.box((x, y, -46), (3.2 * k, 11 * k, 7), "dark", 0.5, a + math.pi / 2, True)
        s.box((x, y, -49.6), (0.5 * k, 6 * k, 0.3), "red", 1, a + math.pi / 2)
    for side in (-1, 1):
        s.tube([(side * width * 0.62, length * 0.10, -14), (side * width * 0.5, length * 0.34, -18),
                (side * width * 0.26, length * 0.56, -14)], 9, "hull", 8, [1, 0.8, 0.12])
        for i in range(4):
            x = side * width * (0.2 + 0.17 * i)
            s.disc((x, -length * 0.40, -6), [(6, -10), (7, -6), (5, 0)], "dark", 16)
            s.disc((x, -length * 0.40, -15.8), [(5, 0), (4.6, 0.2)], "hot", 16)


def _wing(s: Shape, side, root, tip, thickness, material) -> None:
    """Tapered slab between a root and a tip chord, each given as (x, y_back, y_front, z)."""
    rings = []
    for (x, back, front, z), t in ((root, thickness), (tip, thickness * 0.35)):
        rings.append([(side * x, back, z), (side * x, (back + front) / 2, z + t), (side * x, front, z),
                      (side * x, (back + front) / 2, z - t)])
    s.loft(rings, material)


def interceptor(s: Shape) -> None:
    """City defence fighter, 24 m long, bow at +Y."""
    hull = [(-1.15, 0.55, 0.7, 0.02), (-0.7, 0.9, 1.0, 0.02), (-0.1, 1.0, 1.0, 0.0), (0.45, 0.62, 0.8, -0.01),
            (0.95, 0.3, 0.42, -0.04), (1.35, 0.05, 0.08, -0.06)]
    n = s.count(14, 8)
    s.loft([[(x * k, y, z * h + dz) for x, z in superellipse(0.27, 0.2, n, 0.8)] for y, k, h, dz in hull], "ceramic")
    s.loft([[(x * k, y, 0.13 + dz + max(z, 0) * k) for x, z in superellipse(0.14, 0.17, s.count(10, 6), 0.9)]
            for y, k, dz in ((-0.35, 0.3, 0.03), (-0.05, 0.9, 0.02), (0.35, 0.85, -0.03), (0.72, 0.15, -0.08))], "glass")
    s.tube([(0, 0.6, -0.12), (0, 1.5, -0.12)], 0.022, "dark", 5)
    for side in (-1, 1):
        _wing(s, side, (0.2, -0.95, 0.25, 0.0), (1.35, -1.25, -0.8, -0.16), 0.05, "ceramic")
        _wing(s, side, (0.62, -0.98, -0.42, -0.045), (0.8, -1.05, -0.56, -0.07), 0.055, "gold")
        _wing(s, side, (0.22, 0.45, 0.8, -0.02), (0.62, 0.32, 0.5, 0.02), 0.025, "ceramic")
        _wing(s, side, (0.28, -1.15, -0.6, 0.1), (0.52, -1.4, -1.1, 0.62), 0.03, "gold")
        s.tube([(side * 0.36, -1.3, 0), (side * 0.36, -0.9, 0.0), (side * 0.34, -0.1, 0.02), (side * 0.32, 0.2, 0.02)], 0.15,
               "dark", 10, [0.8, 1, 1.05, 0.85])
        s.tube([(side * 0.36, -1.32, 0), (side * 0.36, -1.28, 0)], 0.105, "blue", 10)
        s.tube([(side * 1.35, -1.45, -0.16), (side * 1.35, -0.45, -0.16)], 0.03, "dark", 5)
        s.box((side * 1.36, -0.95, -0.1), (0.02, 0.18, 0.02), "cyan")


def raider(s: Shape) -> None:
    """Mothership fighter: a dark crescent with red vents, bow at +Y."""
    n = s.count(12, 8)
    for side in (-1, 1):
        s.loft([[(side * (x + u * w * 0.4), y + u * w, z * h) for u, z in superellipse(1, 1, n, 0.7)] for x, y, w, h in
                ((0.0, 0.1, 0.62, 0.17), (0.45, 0.02, 0.5, 0.13), (0.95, 0.22, 0.34, 0.08), (1.35, 0.75, 0.16, 0.04),
                 (1.5, 1.25, 0.02, 0.01))], "hull", tile=2.4)
        s.box((side * 0.42, -0.42, 0.05), (0.34, 0.05, 0.05), "red")
        s.box((side * 0.62, 0.1, 0.12), (0.05, 0.42, 0.03), "red")
        s.tube([(side * 0.25, 0.2, -0.1), (side * 0.25, 1.0, -0.1)], 0.035, "dark", 6)
    s.disc((0, 0.12, 0.08), [(0.2, 0), (0.16, 0.12), (0.05, 0.17)], "dark", 12)
    s.box((0, 0.5, 0.05), (0.16, 0.22, 0.05), "red", 0.6)


def liner(s: Shape) -> None:
    """260 m passenger transport, bow at +Y."""
    n = s.count(20, 10)
    hull = [(-13, 0.5, 0.45), (-11.5, 0.8, 0.75), (-8, 1.0, 0.95), (-1, 1.0, 1.0), (5, 0.86, 0.9), (9, 0.6, 0.66),
            (12, 0.26, 0.3), (13.4, 0.04, 0.05)]
    s.loft([[(x * k, y, z * h) for x, z in superellipse(2.3, 1.35, n, 0.72)] for y, k, h in hull], "ceramic")
    for z, k in ((0.35, 1.012), (-0.25, 1.012)):  # window bands
        for side in (-1, 1):
            s.loft([[(side * 2.3 * k * w * q, y, z + dz) for q, dz in ((0.97, -0.09), (1.0, -0.09), (1.0, 0.09), (0.97, 0.09))]
                    for y, w in ((-10.6, 0.82), (-8, 0.985), (-1, 0.985), (5, 0.845), (8, 0.67))], "warm")
    s.loft([[(x * k, y, 1.0 * h + max(z, 0) * k) for x, z in superellipse(1.35, 0.9, s.count(14, 8), 0.8)]
            for y, k, h in ((-9, 0.5, 0.9), (-5, 1, 1), (2, 0.9, 1), (6.5, 0.4, 0.8))], "glass")
    s.box((0, -10.5, 2.0), (0.22, 3.4, 2.4), "gold", 0.55)
    for side in (-1, 1):
        _wing(s, side, (1.9, -9.5, -1.5, 0.0), (6.6, -11.5, -8.2, 0.7), 0.3, "ceramic")
        s.tube([(side * 6.8, -13, 0.7), (side * 6.8, -11, 0.7), (side * 6.8, -8, 0.7), (side * 6.8, -6.6, 0.7)], 0.75, "gold",
               12, [0.75, 1.05, 1, 0.55])
        s.tube([(side * 6.8, -13.08, 0.7), (side * 6.8, -13.0, 0.7)], 0.5, "blue", 12)
        s.tube([(side * 1.1, -13.25, 0.0), (side * 1.1, -12.2, 0.0)], 0.42, "dark", 10)
        s.tube([(side * 1.1, -13.3, 0.0), (side * 1.1, -13.22, 0.0)], 0.32, "blue", 10)


def car(s: Shape, seed) -> None:
    """Air traffic: 12-20 m shuttles in three body styles, tinted per instance."""
    length = (1.25, 1.7, 0.95)[seed]
    n = s.count(8, 6)
    s.loft([[(x * k, y * length, z * h + dz) for x, z in superellipse(0.36, 0.2, n, 0.7)] for y, k, h, dz in
            ((-0.6, 0.72, 0.8, 0.02), (-0.4, 1, 1, 0), (0.25, 0.95, 0.9, 0), (0.6, 0.4, 0.45, -0.04))], "paint")
    s.loft([[(x * k, y * length, 0.13 + max(z, 0) * k) for x, z in superellipse(0.27, 0.17, n, 0.8)] for y, k in
            ((-0.35, 0.6), (-0.1, 1), (0.2, 0.85), (0.42, 0.2))], "glass")
    s.box((0, -0.61 * length, 0.03), (0.44, 0.03, 0.07), "warm" if seed % 2 else "cyan")
    s.box((0, 0.57 * length, -0.05), (0.24, 0.03, 0.04), "whitelight")
    for side in (-1, 1):
        s.box((side * 0.38, -0.25 * length, -0.06), (0.1, 0.42, 0.1), "dark", 0.8)


def drone(s: Shape) -> None:
    s.disc((0, 0, 0), [(0.05, -0.08), (0.17, -0.03), (0.17, 0.03), (0.06, 0.09)], "ceramic", 10)
    s.disc((0, 0, 0), [(0.18, -0.008), (0.18, 0.008)], "cyan", 10)
    for i in range(3):
        a = TAU * i / 3 + 0.5
        x, y = math.cos(a), math.sin(a)
        s.tube([(x * 0.15, y * 0.15, 0), (x * 0.42, y * 0.42, 0.04)], 0.025, "dark", 4)
        s.disc((x * 0.46, y * 0.46, 0.04), [(0.06, -0.05), (0.07, 0.0), (0.05, 0.05)], "gold", 6)


def missile(s: Shape) -> None:
    s.tube([(0, -0.3, 0), (0, 0.22, 0), (0, 0.32, 0)], 0.035, "ceramic", 6, [1, 1, 0.1])
    for k in range(3):
        a = TAU * k / 3
        s.box((math.cos(a) * 0.05, -0.25, math.sin(a) * 0.05), (0.05, 0.08, 0.02), "gold")
    s.tube([(0, -0.31, 0), (0, -0.3, 0)], 0.03, "hot", 6)


def crate(s: Shape) -> None:
    """Cargo pod stacked on the launch deck, 8 m."""
    s.box((0, 0, 0), (0.8, 0.8, 0.68), "ceramic")
    for z in (-0.3, 0.3):
        s.box((0, 0, z), (0.84, 0.84, 0.07), "gold")
    for turn in (0, math.pi / 2):
        s.box((0, 0, 0), (0.83, 0.12, 0.3), "dark", 1, turn)
