"""Where everything stands. The three sets are never on screen together, like streamed levels:

CITY      the skyline around the elevator (shots 1, 2, 3, 5, 6 and 8)
DESCENT   the terrace and the skyline under the mothership (shot 4)
BRIDGE    the skyway the main cannon cuts (shot 7)

world.cpp reads the placements from the pack; director.lua uses the same coordinates times ten.
"""

from __future__ import annotations

import math
import random

from shape import TAU
import towers

CITY, DESCENT, BRIDGE = 1, 2, 4
LANDMARK, FILLER, PROP = 0, 1, 2

ELEVATOR = (18, 70)
PLATFORM = (-4, -118)
PLATFORM_HEIGHT = 34
BRIDGE_SPAN = ((-64, 42, 66), math.atan2(18, 136), 136)  # start, heading, length; world.cpp builds the bodies
FILLERS = [f"capsule{i}" for i in range(8)] + ["sail0", "sail1", "coil", "slabs"]


def placements() -> list[dict]:
    out = []

    def put(mesh, x, y, z=0.0, yaw=0.0, scale=1.0, sets=CITY, kind=LANDMARK):
        scale = (scale,) * 3 if isinstance(scale, (int, float)) else scale
        out.append({"mesh": mesh, "at": (x, y, z), "yaw": yaw, "scale": scale, "sets": sets, "kind": kind})

    def scatter(rng, count, names, sample, occupied, blocked=lambda x, y: False, z=0.0):
        done = 0
        while done < count:
            x, y, stretch = sample()
            if any((x - p) ** 2 + (y - q) ** 2 < (r + 7.5) ** 2 for p, q, r in occupied) or blocked(x, y):
                continue
            occupied.append((x, y, 8))
            done += 1
            yield names[rng.randrange(len(names))], x, y, z, rng.uniform(0, TAU), stretch

    # --- City ---
    put("elevator", *ELEVATOR, 0, 0.35, 1.55)
    put("platform", *PLATFORM)
    put("plaza", *PLATFORM, PLATFORM_HEIGHT)
    city = [("blade2", -62, 20, 0.5), ("blade0", 86, 30, 2.7), ("twist0", -112, 70, 0), ("petal0", -30, -70, 0),
            ("blade1", 52, -62, 0.2), ("needle", 128, 95, 0), ("twist1", 150, -10, 0), ("petal1", 98, -88, 1),
            ("blade0", -168, 10, 0.9), ("blade1", -150, 130, 2.2), ("petal0", 70, 150, 2), ("twist0", 185, 170, 1),
            ("blade2", 250, 120, 2.4), ("needle", -230, 150, 0), ("petal1", -205, -60, 2), ("twist1", -70, 190, 2),
            ("blade2", -20, 250, 0.3), ("blade0", 120, 280, 1.2), ("twist0", -330, 260, 2), ("blade1", 340, 60, 0.8),
            ("petal0", -300, 60, 1), ("needle", 30, 360, 0)]
    occupied = [(x, y, 20) for _, x, y, _ in city] + [(*ELEVATOR, 40), (*PLATFORM, 50)]
    for mesh, x, y, yaw in city:
        put(mesh, x, y, 0, yaw)
    put("petal1", -150, -248, -14, 1, 1.15)
    put("blade0", 112, -215, -35, 2.5)
    for i, (x, y) in enumerate(towers.PLAZA_TOWERS):
        put(f"annex{i % 3}", PLATFORM[0] + x, PLATFORM[1] + y, PLATFORM_HEIGHT, i * 1.7)
    rng = random.Random(4)

    def ring():
        a, t = rng.uniform(0, TAU), rng.random()
        r = 55 + 520 * t ** 0.8
        k = rng.uniform(0.8, 1.2)
        return (ELEVATOR[0] + math.cos(a) * r, ELEVATOR[1] + math.sin(a) * r,
                (k, k, rng.uniform(0.55, 1.35) * (1.2 - 0.5 * r / 570)))

    # The flight corridors of shots 2 and 6 stay clear: an ellipse around the elevator and the approach.
    def corridor(x, y):
        u, v = x - ELEVATOR[0], (y - ELEVATOR[1]) / 0.9
        return y < -95 or abs(math.hypot(u, v) - 108) < 9

    for mesh, x, y, z, yaw, scale in scatter(rng, 230, FILLERS, ring, occupied, corridor):
        put(mesh, x, y, z, yaw, scale, CITY, FILLER)
    links = [((-62, 20), (18, 70), 74), ((86, 30), (18, 70), 92), ((-30, -70), (-62, 20), 52), ((52, -62), (86, 30), 58),
             ((-4, -118), (-30, -70), 38), ((-112, 70), (-62, 20), 66), ((-4, -118), (52, -62), 40), ((86, 30), (128, 95), 80)]
    for a, b, z in links:
        length = math.dist(a, b)
        put("skyway", *a, z, math.atan2(b[1] - a[1], b[0] - a[0]), (length / 100, 1, 1))
    for i in range(24):
        a, r = TAU * (i + 0.5) / 24, 30.0
        put("lamp", PLATFORM[0] + math.cos(a) * r, PLATFORM[1] + math.sin(a) * r, PLATFORM_HEIGHT, a, 1, CITY, PROP)
    for i in range(18):
        a, r = TAU * (i + 0.25) / 18, 16.6
        put("bench", PLATFORM[0] + math.cos(a) * r, PLATFORM[1] + math.sin(a) * r, PLATFORM_HEIGHT, a + math.pi / 2, 1, CITY,
            PROP)

    for i in range(4):  # Banner masts along the avenue at 240 degrees, see physics.cpp.
        r, side = 20.5 + 4.2 * (i // 2), 3.1 if i % 2 else -3.1
        put("mast", PLATFORM[0] - 0.5 * r + 0.866 * side, PLATFORM[1] - 0.866 * r - 0.5 * side, PLATFORM_HEIGHT,
            math.radians(150), 1, CITY, PROP)

    # --- Descent ---
    for mesh, x, y, yaw, scale in (
            ("blade0", -150, 330, 0.5, 1), ("blade1", 120, 300, 2.6, 1), ("twist0", -250, 420, 0, 1), ("petal0", -70, 250, 0, 0.95),
            ("needle", 225, 380, 0, 1), ("petal0", 190, 240, 1, 0.8), ("blade0", 60, 520, 2, 1.1), ("twist0", 330, 520, 1, 1),
            ("blade1", -340, 560, 0.4, 1.2), ("needle", -60, 600, 0, 1.1)):
        put(mesh, x, y, -30, yaw, scale, DESCENT)
    put("elevator", 20, 560, -20, 0.35, 1.2, DESCENT)
    put("terrace", 0, -14, 60, 0, 1, DESCENT)
    rng = random.Random(8)
    field = scatter(rng, 210, FILLERS[:11], lambda: (rng.uniform(-620, 620), rng.uniform(190, 900),
                                                    (1, 1, rng.uniform(0.8, 1.75))),
                    [(-150, 330, 20), (120, 300, 20), (-70, 250, 24), (190, 240, 22)],
                    lambda x, y: abs(x - 6) < 30 and y < 420, -30)
    for mesh, x, y, z, yaw, scale in field:
        put(mesh, x, y, z, yaw, scale, DESCENT, FILLER)

    # --- Bridge ---
    for mesh, x, y, z, yaw, scale in (
            ("blade0", -68, 40, -20, 1.2, 1.1), ("petal0", 74, 62, -25, 0.4, 1.1), ("twist0", -140, 170, -10, 0, 1),
            ("blade2", 40, 230, -10, 2.2, 1), ("needle", 150, 190, 0, 0, 1), ("blade0", -40, 330, 0, 0.3, 1.2),
            ("twist0", 190, 330, 0, 1, 1)):
        put(mesh, x, y, z, yaw, scale, BRIDGE)
    put("elevator", -10, 520, -20, 0.35, 1.4, BRIDGE)
    rng = random.Random(21)
    field = scatter(rng, 130, FILLERS[:11], lambda: (rng.uniform(-420, 420), rng.uniform(120, 900),
                                                    (1, 1, rng.uniform(0.5, 1.2))), [(-68, 40, 22), (74, 62, 28)], z=-20)
    for mesh, x, y, z, yaw, scale in field:
        put(mesh, x, y, z, yaw, scale, BRIDGE, FILLER)
    return out
