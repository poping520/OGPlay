"""Procedural textures. Arrays are HxWx3 floats; row 0 maps to texture coordinate t = 0."""

from __future__ import annotations

import numpy as np


def value_noise(height: int, width: int, cells_y: int, cells_x: int, rng: np.random.Generator) -> np.ndarray:
    """Tileable smooth value noise."""
    lattice = rng.random((cells_y, cells_x))
    y = np.arange(height) * cells_y / height
    x = np.arange(width) * cells_x / width
    yi, xi = np.floor(y).astype(int), np.floor(x).astype(int)
    fy, fx = y - yi, x - xi
    fy, fx = fy * fy * (3 - 2 * fy), fx * fx * (3 - 2 * fx)
    y0, y1 = yi % cells_y, (yi + 1) % cells_y
    x0, x1 = xi % cells_x, (xi + 1) % cells_x
    a = lattice[np.ix_(y0, x0)]
    b = lattice[np.ix_(y0, x1)]
    c = lattice[np.ix_(y1, x0)]
    d = lattice[np.ix_(y1, x1)]
    fx, fy = fx[None, :], fy[:, None]
    return (a + (b - a) * fx) * (1 - fy) + (c + (d - c) * fx) * fy


def fbm(height: int, width: int, cells: int, octaves: int, rng: np.random.Generator, aspect: int = 1) -> np.ndarray:
    total = np.zeros((height, width))
    amplitude, norm = 0.5, 0.0
    for octave in range(octaves):
        c = cells * (2 ** octave)
        total += value_noise(height, width, c, c * aspect, rng) * amplitude
        norm += amplitude
        amplitude *= 0.5
    return total / norm


def _cells(height: int, width: int, cell_h: int, cell_w: int):
    rows = np.arange(height) // cell_h
    cols = np.arange(width) // cell_w
    local_y = (np.arange(height) % cell_h)[:, None].repeat(width, 1)
    local_x = (np.arange(width) % cell_w)[None, :].repeat(height, 0)
    return rows[:, None].repeat(width, 1), cols[None, :].repeat(height, 0), local_y, local_x


# Eight vertical marquees in the unused emissive rows of the existing palette. Leave row 8
# for the individual swatches. Keep the glyphs bold enough to survive ETC1 blocks.
SIGNS = [
    ("NOVA", (1.0, 0.012, 0.19)), ("LUX", (0.008, 0.86, 1.0)),
    ("24H", (1.0, 0.34, 0.012)), ("ECHO", (0.32, 0.035, 1.0)),
    ("BAR", (1.0, 0.035, 0.006)), ("SKY", (0.008, 0.48, 1.0)),
    ("AXIS", (1.0, 0.018, 0.62)), ("INN", (0.006, 1.0, 0.44)),
]
# Five bits per row, top to bottom.
GLYPHS = {
    "2": (30, 1, 1, 14, 16, 16, 31), "4": (18, 18, 18, 31, 2, 2, 2),
    "A": (14, 17, 17, 31, 17, 17, 17), "B": (30, 17, 17, 30, 17, 17, 30),
    "C": (15, 16, 16, 16, 16, 16, 15), "E": (31, 16, 16, 30, 16, 16, 31),
    "H": (17, 17, 17, 31, 17, 17, 17), "I": (31, 4, 4, 4, 4, 4, 31),
    "K": (17, 18, 20, 24, 20, 18, 17), "L": (16, 16, 16, 16, 16, 16, 31),
    "N": (17, 25, 25, 21, 19, 19, 17), "O": (14, 17, 17, 17, 17, 17, 14),
    "R": (30, 17, 17, 30, 20, 18, 17), "S": (15, 16, 16, 14, 1, 1, 30),
    "U": (17, 17, 17, 17, 17, 17, 14), "V": (17, 17, 17, 17, 17, 10, 4),
    "X": (17, 17, 10, 4, 10, 17, 17), "Y": (17, 17, 10, 4, 4, 4, 4),
}


def sign_uv(index, u, v):
    return ((index % len(SIGNS)) * 32 + 0.5 + u * 31) / 256, (144.5 + v * 111) / 256


def sign_atlas(palette):
    for index, (word, color) in enumerate(SIGNS):
        tile = palette[144:, index * 32:(index + 1) * 32]
        neon = np.array(color)
        tile[:] = neon * 0.018
        tile[:, :4] = neon * 0.52
        tile[:, -3:] = neon * 0.34
        tile[2:6] = tile[-6:-2] = neon
        for i, letter in enumerate(word):
            y = (112 - len(word) * 24) // 2 + i * 24 + 1
            mask = (np.array(GLYPHS[letter])[:, None] >> np.arange(4, -1, -1)) & 1
            tile[y:y + 21, 6:26][mask.repeat(3, 0).repeat(4, 1).astype(bool)] = neon
        if len(word) == 3:
            tile[10:14, 10:22] = tile[-14:-10, 10:22] = (0.70, 0.86, 1.0)
    return palette


def _window_light(rng, count):
    # Store neutral room brightness. The shader assigns colour per building and floor.
    return rng.uniform(0.38, 0.94, (count, 1))


def facade(style: int, seed: int, size: int = 512) -> tuple[np.ndarray, np.ndarray]:
    """One tile is 4 bays (4 m each) by 8 floors (4 m each)."""
    rng = np.random.default_rng(seed)
    h = w = size
    grime = fbm(h, w, 4, 5, rng)
    streaks = fbm(h, w, 2, 3, rng, aspect=8)  # vertical rain streaks
    albedo = np.zeros((h, w, 3))
    emissive = np.zeros((h, w, 3))
    floor_h, bay_w = h // 8, w // 4

    if style == 0:  # Glass curtain wall, two panes per bay.
        rows, cols, ly, lx = _cells(h, w, floor_h, bay_w // 2)
        pane = (lx >= 3) & (lx < bay_w // 2 - 3) & (ly >= 10) & (ly < floor_h - 3)
        glass = np.array((0.035, 0.05, 0.075)) + (ly / floor_h)[..., None] * np.array((0.03, 0.04, 0.06))
        albedo[:] = np.array((0.11, 0.115, 0.125))
        albedo[pane] = glass[pane]
        lit = _window_light(rng, 8 * 8)
        on = rng.random(8 * 8) < 0.62
        cell = rows * 8 + cols
        blind = (ly % 6 < 2) & (rng.random((8 * 8))[cell] < 0.3)
        glow = (0.55 + 0.45 * (ly / floor_h)) * np.where(blind, 0.55, 1.0)
        mask = pane & on[cell]
        emissive[mask] = (lit[cell] * glow[..., None])[mask]
        ceiling = pane & (ly > floor_h - 7) & on[cell]
        emissive[ceiling] = np.minimum(emissive[ceiling] * 1.5, 1.0)
    elif style == 1:  # Concrete bands with ribbon windows.
        rows, cols, ly, lx = _cells(h, w, floor_h, w // 16)
        band = (ly >= 22) & (ly < floor_h - 8)
        mullion = lx < 3
        albedo[:] = np.array((0.27, 0.265, 0.255))
        win = band & ~mullion
        albedo[win] = np.array((0.04, 0.05, 0.065))
        on = rng.random(8 * 16) < 0.58
        lit = _window_light(rng, 8 * 16)
        cell = rows * 16 + cols
        mask = win & on[cell]
        emissive[mask] = (lit[cell] * (0.6 + 0.4 * ((ly - 22) / (floor_h - 30)))[..., None])[mask]
        ledge = ly < 4
        albedo[ledge] = np.array((0.16, 0.16, 0.16))
    elif style == 2:  # Panel grid, small windows with AC units.
        rows, cols, ly, lx = _cells(h, w, floor_h, bay_w // 2)
        cw = bay_w // 2
        albedo[:] = np.array((0.2, 0.205, 0.215))
        seam = (lx < 2) | (ly < 2)
        albedo[seam] = np.array((0.08, 0.08, 0.085))
        win = (lx > cw * 0.22) & (lx < cw * 0.78) & (ly > floor_h * 0.35) & (ly < floor_h * 0.85)
        albedo[win] = np.array((0.04, 0.045, 0.06))
        ac = (lx > cw * 0.3) & (lx < cw * 0.6) & (ly > floor_h * 0.1) & (ly < floor_h * 0.28)
        unit = rng.random(8 * 8) < 0.45
        cell = rows * 8 + cols
        albedo[ac & unit[cell]] = np.array((0.42, 0.42, 0.4))
        on = rng.random(8 * 8) < 0.69
        lit = _window_light(rng, 8 * 8)
        mask = win & on[cell]
        emissive[mask] = lit[cell][mask] * 0.9
    else:  # Dark tech panels with LED strips and slit windows.
        rows, cols, ly, lx = _cells(h, w, floor_h, bay_w)
        albedo[:] = np.array((0.05, 0.052, 0.06))
        panel = (lx % 32 < 1) | (ly % 32 < 1)
        albedo[panel] = np.array((0.1, 0.1, 0.11))
        strip = (lx >= 4) & (lx < 12)
        bay_color = np.where((cols % 2 == 0)[..., None], np.array((0.01, 0.65, 1.0)), np.array((1.0, 0.02, 0.46)))
        pulse = 0.5 + 0.5 * np.cos((ly / floor_h) * np.pi * 2)
        emissive[strip] = (bay_color * (0.55 + 0.45 * pulse)[..., None])[strip]
        albedo[strip] = np.array((0.15, 0.15, 0.16))
        slit = (lx > 30) & (lx < bay_w - 14) & (ly > floor_h * 0.45) & (ly < floor_h * 0.6)
        albedo[slit] = np.array((0.03, 0.035, 0.045))
        on = rng.random(8 * 4) < 0.73
        lit = _window_light(rng, 8 * 4)
        cell = rows * 4 + cols
        emissive[slit & on[cell]] = lit[cell][slit & on[cell]] * 0.85

    albedo *= (0.75 + 0.5 * grime)[..., None]
    albedo *= (0.85 + 0.25 * streaks)[..., None]
    return np.clip(albedo, 0, 1), np.clip(emissive, 0, 1)


def sky(width: int = 1024, height: int = 512, seed: int = 7) -> np.ndarray:
    """Dome texture: u = azimuth, v = elevation from horizon (0) to zenith (1)."""
    rng = np.random.default_rng(seed)
    v = (np.arange(height) / (height - 1))[:, None]
    clouds = fbm(height, width, 4, 6, rng, aspect=2)
    detail = fbm(height, width, 8, 4, rng, aspect=2)
    horizon_glow = np.exp(-v * 7.0)
    base = np.array((0.018, 0.02, 0.05)) * (1 - v)[..., None] + np.array((0.006, 0.008, 0.02)) * v[..., None]
    glow_color = np.array((0.55, 0.16, 0.38)) * 0.6 + np.array((0.9, 0.45, 0.15)) * 0.25
    density = np.clip((clouds - 0.38) * 2.6, 0, 1) * (0.7 + 0.3 * detail)
    lit = np.clip(horizon_glow * 1.5 + 0.12, 0, 1)
    image = base[..., :] + horizon_glow[..., None] * glow_color * 0.55
    cloud_color = np.array((0.16, 0.1, 0.2)) * lit[..., None] + np.array((0.5, 0.2, 0.35)) * (horizon_glow ** 2)[..., None]
    image = image * (1 - density[..., None] * 0.8) + cloud_color * density[..., None]
    azimuth = np.arange(width) / width * np.pi * 2
    beacon = np.exp(-((v - 0.0) / 0.05) ** 2) * (0.5 + 0.5 * np.cos(azimuth * 3))[None, :] * 0.15
    image += beacon[..., None] * np.array((0.9, 0.3, 0.7))
    return np.clip(image, 0, 1)


def asphalt(size: int = 512, seed: int = 11) -> np.ndarray:
    rng = np.random.default_rng(seed)
    coarse = fbm(size, size, 4, 5, rng)
    grain = rng.random((size, size))
    cracks = np.abs(fbm(size, size, 6, 3, rng) - 0.5) < 0.012
    image = 0.045 + 0.05 * coarse[..., None] + 0.03 * grain[..., None]
    image = image * np.array((1.0, 1.0, 1.08))
    image[cracks] *= 0.4
    return np.clip(image, 0, 1)


def pavement(size: int = 512, seed: int = 13) -> np.ndarray:
    """Plaza tiles, 8x8 per texture."""
    rng = np.random.default_rng(seed)
    tile = size // 8
    y, x = np.mgrid[0:size, 0:size]
    grout = (x % tile < 3) | (y % tile < 3)
    shade = rng.uniform(0.8, 1.15, (8, 8))[y // tile, x // tile]
    noise = fbm(size, size, 8, 4, rng)
    image = (np.array((0.16, 0.16, 0.17)) * (shade * (0.8 + 0.4 * noise))[..., None])
    image[grout] = np.array((0.05, 0.05, 0.055))
    return np.clip(image, 0, 1)


def wet_mask(size: int = 512, seed: int = 17) -> np.ndarray:
    """R: puddle coverage, G: surface darkening, B: fine ripple height."""
    rng = np.random.default_rng(seed)
    puddles = np.clip((fbm(size, size, 3, 5, rng) - 0.5) * 5.0, 0, 1)
    dark = fbm(size, size, 6, 4, rng)
    fine = fbm(size, size, 16, 3, rng)
    return np.stack([puddles, dark, fine], axis=-1)


def mips(image: np.ndarray) -> list[np.ndarray]:
    levels = [image]
    while levels[-1].shape[0] > 1 or levels[-1].shape[1] > 1:
        top = levels[-1]
        h, w = max(top.shape[0] // 2, 1), max(top.shape[1] // 2, 1)
        if top.shape[0] == 1:
            top = np.concatenate([top, top], 0)
        if top.shape[1] == 1:
            top = np.concatenate([top, top], 1)
        levels.append(top.reshape(h, 2, w, 2, 3).mean(axis=(1, 3)))
    return levels
