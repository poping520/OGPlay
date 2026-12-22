"""Procedural textures. Arrays are HxWx3 floats; row 0 maps to texture coordinate t = 0.

Tile textures return (linear albedo, mask) with mask = gloss, emission, metalness."""

from __future__ import annotations

import math

import numpy as np

from common import linear


def value_noise(size: int, cells: int, rng: np.random.Generator) -> np.ndarray:
    """Tileable smooth value noise."""
    lattice = rng.random((cells, cells))
    t = np.arange(size) * cells / size
    i = np.floor(t).astype(int)
    f = t - i
    f = f * f * (3 - 2 * f)
    j = (i + 1) % cells
    a = lattice[np.ix_(i, i)] * (1 - f) + lattice[np.ix_(i, j)] * f
    b = lattice[np.ix_(j, i)] * (1 - f) + lattice[np.ix_(j, j)] * f
    return a * (1 - f[:, None]) + b * f[:, None]


def fbm(size: int, cells: int, octaves: int, rng: np.random.Generator) -> np.ndarray:
    total, norm = np.zeros((size, size)), 0.0
    for octave in range(octaves):
        total += value_noise(size, cells << octave, rng) * 0.5 ** octave
        norm += 0.5 ** octave
    return total / norm


def _pick(condition, a, b):
    return np.where(condition[..., None], a, b)


def _mask(gloss, emission=0.0, metal=0.0):
    shape = np.broadcast(gloss, emission, metal).shape
    return np.dstack([np.broadcast_to(v, shape) for v in (gloss, emission, metal)]).astype(np.float32)


def white(rng, n=512):
    """Ceramic cladding, 64 m tile with 16 floors."""
    y, x = np.mgrid[0:n, 0:n]
    floor, fy = y // 32, (y % 32) / 32
    color = np.ones((n, n, 3)) * linear("faf6ee") * (rng.random((16, 8))[floor, x // 64] * 0.10 + 0.93)[..., None]
    color *= (fbm(n, 4, 5, rng) * 0.14 + 0.92)[..., None]
    blank = np.isin(floor, [5, 12])
    window = (fy > 0.38) & (fy < 0.80) & ~blank & ((x % 16) >= 2)
    pane = rng.random((16, 32))[floor, x // 16]
    color = _pick(window, np.array(linear("6f909c")) * (0.85 + 0.3 * pane)[..., None], color)
    joint = ((x % 64) < 2) | ((y % 32) < 2)
    color = _pick(joint & ~window, color * 0.55, color)
    color = _pick(blank & (fy > 0.42) & (fy < 0.55), np.array(linear("c9994c")), color)
    return color, _mask(np.where(window, 0.9, 0.35), np.where(window & (pane > 0.95), 0.5, 0), np.where(window, 0.5, 0))


def glass(rng, n=512):
    y, x = np.mgrid[0:n, 0:n]
    pane = rng.random((16, 16))[y // 32, x // 32]
    color = np.array(linear("2a5f70")) * (0.85 + 0.3 * pane)[..., None]
    mullion = ((x % 32) < 2) | ((y % 32) < 3)
    band = (y % 256) < 14
    color = _pick(mullion, np.array(linear("b9b4a8")), color)
    color = _pick(band, np.array(linear("e6e1d6")), color)
    solid = mullion | band
    return color, _mask(np.where(solid, 0.4, 1.0), 0.0, np.where(solid, 0, 0.55))


def deck(rng, n=512):
    y, x = np.mgrid[0:n, 0:n]
    slab = rng.random((8, 8))[y // 64, x // 64]
    color = np.ones((n, n, 3)) * linear("cfcac0") * (0.85 + 0.2 * slab)[..., None]
    color *= (fbm(n, 8, 4, rng) * 0.2 + 0.88)[..., None]
    joint = ((x % 64) < 2) | ((y % 64) < 2)
    color = _pick(joint, color * 0.6, color)
    color = _pick((x % 256) < 5, np.array(linear("c9994c")), color)
    return color, _mask(np.where(joint, 0.1, 0.35 + 0.3 * slab))


def hull(rng, n=1024):
    """Recursive armour plates with vents and running lights."""
    tone, edge, glow = np.zeros((n, n)), np.zeros((n, n), bool), np.zeros((n, n))
    stack = [(0, 0, n, n)]
    while stack:
        x, y, w, h = stack.pop()
        if max(w, h) > 40 and (max(w, h) > 220 or rng.random() < 0.86):
            if w > h * (0.7 + 0.6 * rng.random()):
                k = int(w * (0.3 + 0.4 * rng.random())) // 4 * 4
                stack += [(x, y, k, h), (x + k, y, w - k, h)]
            else:
                k = int(h * (0.3 + 0.4 * rng.random())) // 4 * 4
                stack += [(x, y, w, k), (x, y + k, w, h - k)]
            continue
        tone[y:y + h, x:x + w] = rng.random()
        t = 2 if max(w, h) < 90 else 4
        edge[y:y + t, x:x + w] = edge[y:y + h, x:x + t] = True
        if rng.random() < 0.2 and w > 14 and h > 14:
            tone[y + 6:y + h - 6:4, x + 6:x + w - 6] = -0.6
        if rng.random() < 0.10:
            glow[y + h // 2:y + h // 2 + 2, x + 8:x + w - 8:6] = 1
    color = np.ones((n, n, 3)) * linear("2c2f38") * (0.62 + 0.6 * tone)[..., None] * (fbm(n, 6, 6, rng) * 0.7 + 0.62)[..., None]
    return _pick(edge, color * 0.3, color), _mask(np.where(edge, 0.1, 0.55), glow, 0.35)


def green(rng, n=256):
    f = fbm(n, 8, 5, rng)
    f = ((f - f.min()) / (f.max() - f.min()))[..., None]
    return np.array(linear("27401d")) * (1 - f) + np.array(linear("7f9a45")) * f, _mask(np.full((n, n), 0.05))


def noise(rng, n=512):
    """R: high cirrus, G: cloud-floor billows, B: fine dust. Tileable."""
    layers = [fbm(n, 4, 7, rng), 1 - np.abs(fbm(n, 5, 6, rng) * 2 - 1), fbm(n, 24, 4, rng)]
    return np.dstack([np.clip((v - v.min()) / (v.max() - v.min()), 0, 1) for v in layers])


def planet(rng, n=512):
    """Ringed giant on black, added over the sky. Light comes from the lower right."""
    y, x = np.mgrid[0:n, 0:n]
    x, y = (x + 0.5) / n * 2 - 1, 1 - (y + 0.5) / n * 2
    radius = 0.44
    r2 = (x * x + y * y) / radius ** 2
    normal = np.dstack([x / radius, y / radius, np.sqrt(np.clip(1 - r2, 0, 1))])
    light = np.clip(normal @ np.array([0.72, -0.24, 0.65]), 0, 1) ** 0.8
    cloud = fbm(n, 3, 7, rng)
    bands = 0.5 + 0.5 * np.sin((y + x * 0.35) / radius * 9 + cloud * 7)
    color = np.array([0.78, 0.80, 0.88]) * ((0.62 + 0.38 * bands) * (0.75 + 0.5 * cloud) * light)[..., None]
    color *= np.clip((1 - np.sqrt(r2)) * n * radius / 3, 0, 1)[..., None]
    ca, sa = math.cos(-0.42), math.sin(-0.42)
    u, v = x * ca - y * sa, (x * sa + y * ca) / 0.20
    q = np.hypot(u, v)
    ring = np.clip(1 - np.abs(q - 0.80) / 0.17, 0, 1) ** 0.3
    ring *= 0.45 + 0.55 * np.interp(q, np.linspace(0.6, 1, 90), rng.random(90))
    ring = np.where((v < 0) | (r2 > 1), ring * 0.62, 0)
    return color * (1 - ring)[..., None] + np.array([0.95, 0.90, 0.86]) * 0.8 * ring[..., None]


def mips(image: np.ndarray, smallest: int = 4) -> list[np.ndarray]:
    """Box-filtered chain in linear space."""
    levels = [image]
    while min(levels[-1].shape[:2]) > smallest:
        a = levels[-1]
        levels.append((a[0::2, 0::2] + a[1::2, 0::2] + a[0::2, 1::2] + a[1::2, 1::2]) * 0.25)
    return levels
