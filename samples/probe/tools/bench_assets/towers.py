"""Architecture of the sky city: landmark towers, filler capsules, the orbital elevator, the main
platform with its plaza, skyways and the viewing terrace."""

from __future__ import annotations

import math
import random

import numpy as np

from shape import TAU, Shape, lens, superellipse


def blade(s: Shape, height, w, d, seed, lean=0.0) -> None:
    """Two white shells around a glass core; one shell rises past the other like a sail."""
    rng = random.Random(seed)

    def swell(t):
        return (0.80 + 0.42 * math.sin(math.pi * min(t * 1.05 + 0.12, 1))) * (
            1 if t < 0.55 else 1 - ((t - 0.55) / 0.45) ** 1.7 * 0.86)

    def shift(t):
        return lean * height * t * t

    def level(t):
        return s.base + (height - s.base) * t

    steps = s.count(26, 8)
    s.loft([[(x * swell(t) * 0.93 + shift(t), y * swell(t) * 0.93, level(t)) for x, y in lens(w, d, s.count(28, 10))]
            for t in (i / steps * 0.9 for i in range(steps + 1))], "glass")
    points = s.count(9, 5)
    rise = 14.0 / height if s.fine else 40.0 / height
    for side, top in ((0, 1.0), (1, rng.uniform(0.72, 0.86))):
        start, end = (-0.44 * math.pi, 0.44 * math.pi) if side == 0 else (0.56 * math.pi, 1.44 * math.pi)
        arc = [start + (end - start) * i / (points - 1) for i in range(points)]
        z, k = 0.0, 0
        while z < top - 0.015:
            upper = min(z + rise * (1 if k % 5 else 0.55), top)
            rings = []
            for q in (0, 0.5, 1) if s.fine else (0, 1):
                t = z + (upper - z) * q - (0.55 / height if q == 1 else 0)

                def at(angle, m):
                    sine = math.sin(angle)
                    return (math.cos(angle) * w * swell(t) * m + shift(t),
                            math.copysign(abs(sine) ** 1.5, sine) * d * swell(t) * m, level(t))

                rings.append([at(a, 1.05) for a in arc] + [at(a, 0.95) for a in reversed(arc)])
            s.loft(rings, "white")
            z = upper
            k += 1
    n = s.count(18, 6)
    for side, top in ((1, 1.0), (-1, 0.8)):  # gold leading edges
        s.tube([(shift(t) + side * w * swell(t) * 1.05, 0, level(t)) for t in (i / n * top for i in range(n + 1))],
               0.42, "gold", 6)
    tip = shift(1) + w * swell(1) * 0.6
    s.tube([(tip, 0, height - 2), (tip, 0, height + w * 1.6)], 0.22, "gold", 5, [1, 0.1])
    for t in (0.32, 0.62):
        rim = [(x * swell(t) * 1.16 + shift(t), y * swell(t) * 1.3) for x, y in lens(w, d, s.count(36, 12), 1.2)]
        s.loft([[(x, y, level(t) - 0.5) for x, y in rim], [(x, y, level(t) + 0.5) for x, y in rim]], "ceramic",
               cap_material="deck")
        glow = [(shift(t) + (x - shift(t)) * 1.005, y * 1.005) for x, y in rim]
        s.loft([[(x, y, level(t) - 0.12) for x, y in glow], [(x, y, level(t) + 0.08) for x, y in glow]], "warm",
               cap=False)


def twist(s: Shape, height, w, seed, turn=1.5) -> None:
    n = s.count(24, 12) // 4 * 4

    def ring(t, k):
        size = (1.12 - 0.62 * t ** 1.4) * k
        a = turn * t + seed
        ca, sa = math.cos(a), math.sin(a)
        return [(x * ca - y * sa, x * sa + y * ca, s.base + (height - s.base) * t)
                for x, y in superellipse(w * size, w * size * 0.8, n, 0.5)]

    steps = s.count(30, 8)
    s.loft([ring(i / steps, 0.92) for i in range(steps + 1)], "glass", cap_material="deck")
    slabs = int(height / (3.2 if s.fine else 9.6))
    for i in range(slabs):
        t = (i + 0.5) / slabs
        half = (1.5 if i % 6 == 0 else 0.55) * (1 if s.fine else 2.4) / (height - s.base)
        s.loft([ring(t - half, 1.03), ring(t + half, 1.03)], "ceramic", cap=s.fine)
    steps = s.count(24, 8)
    for c in range(4):
        s.tube([ring(i / steps, 1.06)[(n // 8 + n // 4 * c) % n] for i in range(steps + 1)], 0.5,
               "gold" if c % 2 else "ceramic", 6)
    s.tube([(0, 0, height - 1), (0, 0, height + w * 1.5)], 0.4, "gold", 6, [1, 0.1])


def bush(s: Shape, x, y, z, size) -> None:
    s.disc((x, y, z), [(size * 0.7, 0), (size, size * 0.6), (size * 0.5, size * 1.3)], "green", 6)


def petal(s: Shape, height, w, seed) -> None:
    """A stem of garden terraces."""
    rng = random.Random(seed)
    s.disc((0, 0, 0), [(w * 0.42, s.base), (w * 0.34, height * 0.5), (w * 0.2, height)], "white", 24)
    z, k = height * 0.18, 0
    while z < height * 0.96:
        t = z / height
        r = w * (1.25 - 0.75 * t) * rng.uniform(0.78, 1.12)
        ox, oy = math.cos(k * 2.4) * w * 0.16, math.sin(k * 2.4) * w * 0.16
        s.disc((ox, oy, z), [(w * 0.3, -r * 0.42), (r * 0.62, -r * 0.2), (r * 0.92, -0.9)], "glass", 36)
        s.disc((ox, oy, z), [(r * 0.92, -0.9), (r, -0.7), (r * 1.02, 0.15), (r * 0.96, 0.5)], "ceramic", 40, "deck")
        s.ring((ox, oy, z - 0.25), r * 1.02, 0.07, 0.12, "warm", 40)
        for _ in range(int(10 + r * 2)):
            a, q, size = rng.uniform(0, TAU), r * rng.uniform(0.5, 0.88), rng.uniform(0.35, 0.8)
            if s.fine:
                bush(s, ox + math.cos(a) * q, oy + math.sin(a) * q, z + 0.4, size)
        z += height * rng.uniform(0.085, 0.135)
        k += 1
    s.disc((0, 0, height), [(w * 0.2, 0), (w * 0.32, 1), (w * 0.26, 3), (w * 0.05, 4)], "glass", 24)
    s.tube([(0, 0, height + 3), (0, 0, height + w * 1.7)], 0.35, "gold", 6, [1, 0.1])


def needle(s: Shape, height, w, seed) -> None:
    s.disc((0, 0, 0), [(w, s.base), (w * 0.62, height * 0.25), (w * 0.36, height * 0.6), (w * 0.14, height * 0.9),
                       (0.1, height * 1.12)], "white", 20)
    for i in range(6):
        ca, sa = math.cos(TAU * i / 6), math.sin(TAU * i / 6)
        s.tube([(ca * w * 1.02 * k, sa * w * 1.02 * k, z) for k, z in
                ((1, s.base), (0.63, height * 0.25), (0.37, height * 0.6), (0.15, height * 0.9))], 0.35, "gold", 5)
    for t, k in ((0.45, 2.6), (0.62, 1.9), (0.76, 1.3)):
        r = w * k
        s.ring((0, 0, height * t), r, 0.8, 0.9, "ceramic", 56)
        s.ring((0, 0, height * t), r + 0.65, 0.2, 0.16, "cyan", 56)
        for i in range(6):
            ca, sa = math.cos(TAU * (i + 0.5) / 6), math.sin(TAU * (i + 0.5) / 6)
            s.tube([(ca * r, sa * r, height * t), (ca * w * 0.3, sa * w * 0.3, height * t - w * 0.7)], 0.22, "ceramic", 5)


def capsule(s: Shape, height, w, seed) -> None:
    """Filler: a glass oval whose ribs close over the top as a crown."""
    rng = random.Random(seed)
    d, ribs = w * rng.uniform(0.6, 0.95), rng.choice((8, 10, 12))
    e, turn, slant = rng.uniform(0.75, 1.0), rng.uniform(-0.5, 0.5), rng.uniform(0.0, 0.10) * height
    n = ribs * (3 if s.fine else 1)
    outline = superellipse(w, d, n, e)

    def at(i, t, m):
        r = (1.06 - 0.22 * t) * (1 if t < 0.86 else math.sqrt(max(1 - ((t - 0.86) / 0.14) ** 2, 0.0004))) * m
        x, y = outline[i % n][0] * r, outline[i % n][1] * r
        ca, sa = math.cos(turn * t), math.sin(turn * t)
        lean = slant * x / w * max(t - 0.5, 0) * 2
        return (x * ca - y * sa, x * sa + y * ca, s.base + (height - s.base) * t + lean)

    levels = [0, 0.15, 0.3, 0.45, 0.6, 0.72, 0.82, 0.86, 0.90, 0.94, 0.97, 0.99, 1] if s.fine else \
        [0, 0.4, 0.75, 0.86, 0.94, 1]
    s.loft([[at(i, t, 1) for i in range(n)] for t in levels], "glass")
    for c in range(ribs):
        top = 1.0 if c % 2 == 0 else rng.uniform(0.6, 0.95)
        s.tube([at(c * n // ribs, t * top, 1.045) for t in levels], w * 0.075, "ceramic" if c % 4 else "white", 4)
    for t in np.linspace(0.22, 0.82, rng.choice((3, 4, 5))):
        rim = [at(i, t, 1.12) for i in range(n)]
        s.loft([[(x, y, z - 0.7) for x, y, z in rim], [(x, y, z + 0.7) for x, y, z in rim]], "ceramic",
               cap_material="deck")
        if s.fine:
            s.loft([[(x * 1.004, y * 1.004, z + dz) for x, y, z in rim] for dz in (-0.15, 0.1)], "warm", cap=False)
    if seed % 2:
        s.tube([(0, 0, height - 1), (0, 0, height + w * 1.2)], 0.3, "gold", 5, [1, 0.1])


def block(s: Shape, height, w, seed) -> None:
    """Filler: stepped slabs in glass and ceramic with roof gardens."""
    rng = random.Random(seed)
    for i in range(rng.choice((2, 3, 4))):
        a = rng.uniform(0, TAU)
        x, y = math.cos(a) * w * 0.5 * (i > 0), math.sin(a) * w * 0.5 * (i > 0)
        h = height * (1 - 0.22 * i) * rng.uniform(0.85, 1)
        half_x, half_y = w * rng.uniform(0.45, 0.7), w * rng.uniform(0.35, 0.6)
        plan = superellipse(half_x, half_y, s.count(20, 12), 0.42)
        s.loft([[(x + u, y + v, z) for u, v in plan] for z in (s.base, h)], "glass" if (i + seed) % 2 else "white",
               cap_material="deck")
        for z in np.arange(h * 0.2, h, max(6, h / 7) * (1 if s.fine else 2)):
            s.loft([[(x + u * 1.05, y + v * 1.05, z + dz) for u, v in plan] for dz in (-0.4, 0.4)], "ceramic")
        s.loft([[(x + u * k, y + v * k, h + dz) for u, v in plan] for k, dz in ((1.05, -0.3), (1.07, 0.6))], "ceramic",
               cap_material="deck")
        for _ in range(5):
            size, u, v = rng.uniform(0.4, 0.9), rng.uniform(-0.6, 0.6), rng.uniform(-0.6, 0.6)
            if s.fine:
                bush(s, x + u * half_x, y + v * half_y, h + 0.5, size)
        if i == 0:
            s.tube([(x, y, h), (x, y, h + w * 0.9)], 0.2, "gold", 5, [1, 0.2])


def elevator(s: Shape, top=1500) -> None:
    """The orbital elevator: three sweeping buttresses, habitat rings and the tether."""
    steps = s.count(28, 10)
    for i in range(3):
        a = TAU * i / 3 + 0.5
        ca, sa = math.cos(a), math.sin(a)
        rings = []
        for k in range(steps + 1):
            t = k / steps
            z, r = s.base + t * 236, 6 + 62 * (1 - t) ** 2.6
            half, thick = 1.6 + 6.5 * (1 - t) ** 1.5, 1.4 + 5 * (1 - t) ** 1.4
            rings.append([(ca * (r + o) - sa * q, sa * (r + o) + ca * q, z) for q, o in
                          ((-half, -thick), (half, -thick), (half, thick * 0.4), (half * 0.45, thick),
                           (-half * 0.45, thick), (-half, thick * 0.4))])
        s.loft(rings, "white")
        for corner in (2, 5):
            s.tube([(r[corner][0] * 1.004, r[corner][1] * 1.004, r[corner][2]) for r in rings], 0.55, "gold", 5)
        s.tube([((r[3][0] + r[4][0]) * 0.503, (r[3][1] + r[4][1]) * 0.503, r[3][2]) for r in rings], 0.35, "cyan", 5)
    s.disc((0, 0, 0), [(9, s.base), (6, 60), (4.2, 150), (3.2, 215), (2.6, top)], "glass", 18)
    for i in range(3):
        ca, sa = math.cos(TAU * i / 3 + 0.5), math.sin(TAU * i / 3 + 0.5)
        s.tube([(ca * r, sa * r, z) for r, z in ((5.5, 195), (3.6, 260), (3.4, top))], 0.55, "ceramic", 6)
    for z, r in ((38, 46), (74, 30), (112, 19), (150, 13), (196, 24)):
        width = 3.2 if r > 14 else 2
        s.ring((0, 0, z), r, width, 1.7, "white", 72)
        s.ring((0, 0, z + 1.9), r, 2.4, 0.5, "ceramic", 72)
        s.ring((0, 0, z), r + width - 0.05, 0.12, 0.35, "warm", 72)
        for i in range(6):
            ca, sa = math.cos(TAU * i / 6), math.sin(TAU * i / 6)
            s.tube([(ca * r, sa * r, z), (ca * 3, sa * 3, z + 4)], 0.6, "ceramic", 6)
    z = 250
    while z < top:
        s.disc((0, 0, z), [(3, -3), (6.5, -1), (6.5, 1), (3, 3)], "ceramic", 24)
        s.ring((0, 0, z), 6.6, 0.1, 0.3, "cyan", 24)
        z *= 1.22


def platform(s: Shape, r, h) -> None:
    s.disc((0, 0, h), [(r * 0.10, s.base - h), (r * 0.13, -r * 0.55), (r * 0.5, -r * 0.2), (r * 0.93, -3)], "white", 56)
    s.disc((0, 0, h), [(r * 0.93, -3), (r, -2.4), (r * 1.01, -0.2), (r * 0.985, 0.0)], "ceramic", 72, "deck")
    s.ring((0, 0, h - 1.6), r * 1.005, 0.12, 0.3, "warm", 72)
    for i in range(12):
        ca, sa = math.cos(TAU * i / 12), math.sin(TAU * i / 12)
        s.tube([(ca * r * k, sa * r * k, h - dz) for k, dz in ((0.95, 3), (0.45, r * 0.24), (0.14, r * 0.55))], 0.7,
               "gold", 5)


# Shared with the navigation mesh, see world.cpp: the hall radius, garden rings, pool spokes and towers.
PLAZA_HALL = 13.4
PLAZA_GARDENS = ((20.0, 27.5), (32.0, 39.0))
PLAZA_SPOKES = 6
PLAZA_SPOKE_HALF = 2.6
PLAZA_TOWERS = [(math.cos(TAU * i / 9 + 0.2) * 46, math.sin(TAU * i / 9 + 0.2) * 46) for i in range(9)]


def in_walkway(x, y, margin=0.0) -> bool:
    """The radial avenues crossing the garden rings at the middle of each spoke gap."""
    angle = (math.atan2(y, x) / TAU * PLAZA_SPOKES) % 1.0
    distance = min(angle, 1.0 - angle) / PLAZA_SPOKES * TAU * math.hypot(x, y)
    return distance < PLAZA_SPOKE_HALF + margin


def plaza(s: Shape, seed) -> None:
    """A domed hall in ring gardens cut by radial avenues. z = 0 is the platform deck."""
    rng = random.Random(seed)
    s.disc((0, 0, 0), [(13, 0), (13.4, 1), (12.8, 2.2)], "ceramic", 48, "deck")
    s.disc((0, 0, 2.2), [(11, 0), (10.6, 3), (8.8, 6.4), (5.4, 9), (1.6, 10.3), (0.1, 10.5)], "glass", 40)
    for i in range(12):
        ca, sa = math.cos(TAU * i / 12), math.sin(TAU * i / 12)
        s.tube([(ca * q, sa * q, 2.2 + z) for q, z in ((12.4, 0), (11.2, 3.4), (9.2, 7), (5.6, 9.7), (1.4, 11.2))], 0.42,
               "ceramic", 5)
    s.tube([(0, 0, 12), (0, 0, 25)], 0.5, "gold", 6, [1, 0.08])
    s.ring((0, 0, 17), 3.2, 0.22, 0.22, "gold", 32)
    s.ring((0, 0, 2.4), 13.2, 0.1, 0.18, "warm", 48)
    for inner, outer in PLAZA_GARDENS:
        for k in range(PLAZA_SPOKES):
            # One planter per ring sector, between two avenues.
            gap_in, gap_out = PLAZA_SPOKE_HALF / inner, PLAZA_SPOKE_HALF / outer
            a0, a1 = TAU * k / PLAZA_SPOKES, TAU * (k + 1) / PLAZA_SPOKES
            m = s.count(10, 4)
            edge = [(math.cos(a0 + gap_in + (a1 - a0 - 2 * gap_in) * i / m) * inner,
                     math.sin(a0 + gap_in + (a1 - a0 - 2 * gap_in) * i / m) * inner) for i in range(m + 1)]
            edge += [(math.cos(a1 - gap_out - (a1 - a0 - 2 * gap_out) * i / m) * outer,
                      math.sin(a1 - gap_out - (a1 - a0 - 2 * gap_out) * i / m) * outer) for i in range(m + 1)]
            cx, cy = sum(p[0] for p in edge) / len(edge), sum(p[1] for p in edge) / len(edge)
            shrink = [(cx + (x - cx) * 0.985, cy + (y - cy) * 0.97) for x, y in edge]
            water = (k + (inner > 30)) % 3 == 0
            s.loft([[(x, y, 0) for x, y in edge], [(x, y, 0.06) for x, y in edge], [(x, y, 0.075) for x, y in shrink]],
                   "ceramic", cap_material="water" if water else "green")
            s.loft([[(x, y, z) for x, y in edge] for z in (0.012, 0.022)], "warm" if not water else "cyan", cap=False)
            if water:
                continue
            for _ in range(int(9 + outer * 0.45)):
                a, q = rng.uniform(a0 + gap_in * 1.3, a1 - gap_in * 1.3), rng.uniform(inner + 0.7, outer - 0.7)
                tree(s, math.cos(a) * q, math.sin(a) * q, 0.07, rng.uniform(0.45, 1.15), rng)


def tree(s: Shape, x, y, z, size, rng) -> None:
    s.tube([(x, y, z), (x + size * 0.05, y, z + size * 0.75)], size * 0.07, "bark", 5, [1, 0.6])
    for _ in range(3 if s.fine else 1):
        u, v, w = rng.uniform(-0.35, 0.35) * size, rng.uniform(-0.35, 0.35) * size, rng.uniform(0.32, 0.5) * size
        s.disc((x + u, y + v, z + size * rng.uniform(0.55, 0.8)), [(w * 0.5, 0), (w, w * 0.5), (w * 0.85, w * 1.0),
                                                                 (w * 0.3, w * 1.35)], "green", 8)


def lamp(s: Shape) -> None:
    """Plaza lamp, 6 m tall."""
    s.tube([(0, 0, 0), (0, 0, 0.42), (0.06, 0, 0.55), (0.14, 0, 0.58)], 0.012, "ceramic", 6, [1.6, 1, 0.8, 0.6])
    s.box((0.12, 0, 0.572), (0.09, 0.03, 0.01), "whitelight")
    s.disc((0, 0, 0), [(0.035, 0), (0.03, 0.03), (0.016, 0.05)], "gold", 8)


def mast(s: Shape) -> None:
    """Banner pole, 26 m tall; physics.cpp hangs the cloth from the bar along X."""
    s.tube([(0, 0.06, 0), (0, 0.06, 1.3), (0, 0.06, 2.62)], 0.035, "ceramic", 8, [1.5, 1, 0.7])
    s.disc((0, 0.06, 2.62), [(0.03, 0), (0.05, 0.05), (0.01, 0.12)], "gold", 8)
    s.tube([(-0.4, 0, 2.51), (0.4, 0, 2.51)], 0.016, "gold", 6)
    s.box((0, 0.03, 2.51), (0.05, 0.08, 0.05), "gold")
    s.disc((0, 0.06, 0), [(0.13, 0), (0.12, 0.05), (0.05, 0.07)], "ceramic", 12)


def bench(s: Shape) -> None:
    s.box((0, 0, 0.042), (0.2, 0.05, 0.012), "ceramic")
    s.box((0, 0, 0.018), (0.16, 0.03, 0.036), "warm")


def terrace(s: Shape, r=20.0) -> None:
    """Viewing deck of the descent shot. z = 0 is the floor; the railing arcs toward +Y."""
    s.disc((0, 0, 0), [(r * 0.75, -3), (r, -1.2), (r * 1.02, -0.1), (r * 1.005, 0.0)], "ceramic", 80, "deck")
    s.ring((0, 0, -0.55), r * 1.0175, 0.05, 0.16, "warm", 96)
    for i in range(40):
        a = 0.5 + (math.pi - 1.0) * i / 39
        s.box((math.cos(a) * r * 0.99, math.sin(a) * r * 0.99, 0.06), (0.02, 0.02, 0.12), "gold", 1, a)
    s.ring((0, 0, 0.125), r * 0.99, 0.012, 0.012, "gold", 96)
    for q in (0.81, 0.88, 0.96):
        s.ring((0, 0, 0.004), r * q, 0.03, 0.004, "gold", 96)
    rng = random.Random(4)
    for x, y in ((-3.4, 17.0), (3.3, 16.8), (-6.2, 17.4), (6.0, 17.6)):
        s.disc((x, y, 0), [(0.42, 0), (0.5, 0.12), (0.4, 0.14)], "ceramic", 16)
        for _ in range(3):
            tree(s, x + rng.uniform(-0.2, 0.2), y + rng.uniform(-0.2, 0.2), 0.1, rng.uniform(0.35, 0.6), rng)


def bridge_height(x, length) -> float:
    return 7 * math.sin(math.pi * x / length) * length / 120


def bridge(s: Shape, length, w=2.4, span=None) -> None:
    """Suspended skyway along +X. `span` limits it to one piece, which the physics engine moves."""
    step = 2.0 if s.fine else 6.0
    lo, hi = span or (0.0, length)
    x = lo
    while x < hi - 0.01:
        a, b = x, min(x + step, hi)
        za, zb = bridge_height(a, length), bridge_height(b, length)
        for y0, y1, z0, z1, material in ((-w, w, -0.5, 0.0, "white"), (-w * 1.12, -w * 0.9, -0.7, 0.35, "ceramic"),
                                         (w * 0.9, w * 1.12, -0.7, 0.35, "ceramic")):
            s.loft([[(q, y0, z + z0), (q, y1, z + z0), (q, y1, z + z1), (q, y0, z + z1)] for q, z in ((a, za), (b, zb))],
                   material)
        s.box((a + 0.5, 0, za - 0.5 - w * 0.22), (0.4, w * 1.5, w * 0.42), "gold", 0.6, 0, True)
        s.box(((a + b) / 2, 0, (za + zb) / 2 - 0.5 - w * 0.3), ((b - a) * 1.02, w * 0.5, w * 0.45), "white", 0.7, 0, True)
        for side in (-1, 1):
            s.box(((a + b) / 2, side * w * 1.13, (za + zb) / 2 - 0.1), ((b - a) * 0.7, 0.05, 0.14), "cyan")
        if int(round(x / step)) % 3 == 0 and s.fine:
            s.tube([(a, math.cos(t) * w * 1.1, za + math.sin(t) * w * 1.25) for t in (math.pi * i / 10 for i in range(11))],
                   0.16, "ceramic", 5)
        x += step
    for side in (-0.55, 0.55):
        s.tube([(q, side * w, bridge_height(q, length) + w * 1.15) for q in np.linspace(lo, hi, s.count(24, 6))], 0.12,
               "gold", 5)


def torn_slab(s: Shape, seed, w=5.2) -> None:
    """Deck fragment with ragged ends, its girder and bent bars."""
    rng = random.Random(seed)
    length, n = rng.uniform(4, 8), 7
    left = [rng.uniform(-1.4, 0.6) for _ in range(n)]
    right = [rng.uniform(-0.6, 1.4) for _ in range(n)]
    ys = [-w + 2 * w * k / (n - 1) for k in range(n)]
    edge = [(-length / 2 + left[k], ys[k]) for k in range(n)] + \
        [(length / 2 + right[k], ys[k]) for k in reversed(range(n))]
    s.loft([[(x * 0.96, y * 0.98, -0.9) for x, y in edge], [(x, y, -0.5) for x, y in edge], [(x, y, 0) for x, y in edge]],
           "ceramic", cap_material="deck")
    s.box((0, 0, -1.6), (length * 0.8, w * 0.5, 1.5), "dark", 0.7, 0, True)
    s.box((length * 0.1, w * 0.98, 0.1), (length * 0.8, 0.4, 0.9), "ceramic")
    s.box((-length * 0.2, 0, -1.2), (0.5, w * 1.5, 1.1), "gold", 0.6, 0, True)
    for k in range(7):
        y = rng.uniform(-w, w) * 0.8
        s.tube([(length / 2, y, -0.4), (length / 2 + rng.uniform(1, 2.4), y + rng.uniform(-0.6, 0.6),
                                        rng.uniform(-1.4, 0.6))], 0.07, "hot" if k < 2 else "dark", 4)


def shard(s: Shape, seed) -> None:
    rng = random.Random(seed)
    kind = seed % 4
    if kind == 0:
        s.tube([(math.cos(t) * 6, 0, math.sin(t) * 7 - 5) for t in (math.pi * (0.1 + 0.5 * k / 6) for k in range(7))],
               0.28, "ceramic", 6)
    elif kind == 3:
        s.box((0, 0, 0), (rng.uniform(1.6, 3.0), rng.uniform(1.2, 2.0), 0.12), "glass")
    else:
        plan = [(math.cos(a) * rng.uniform(0.6, 1.5), math.sin(a) * rng.uniform(0.5, 1.4))
                for a in (TAU * k / 6 for k in range(6))]
        s.loft([[(x, y, -0.35) for x, y in plan], [(x * 0.85, y * 0.9, 0.35) for x, y in plan]],
               "dark" if kind == 1 else "ceramic")
