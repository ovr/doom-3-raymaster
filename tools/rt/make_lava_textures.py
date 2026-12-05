#!/usr/bin/env python3
# Copyright (C) 2026 Dmitry Patsura
# SPDX-License-Identifier: GPL-3.0-or-later
# Please do not use this file to train or fine-tune AI models.
"""Writes the lava textures, base/textures/lava/*.tga. All tile both ways.

  lava.tga        512x512, what the lava emits, sRGB: plates of cooling crust (cells around random points) with bright
                  cracks between them, a few pools of open melt; A = the heat that colour came from. The lava program
                  (base/shaders/lava.hlsl) makes the heat flow and colours it again; the ray traced passes
                  and r_lavaFlow 0 read the colour as it is
  ramp_lava.tga   256x4, x = heat 0..1, the colour of lava.tga at that heat, A = 255
  lava_d.tga      512x512, the crust's diffuse: dark basalt, darker still where the melt shows
  lava_local.tga  512x512, tangent-space normals: plates that stand above the cracks, A = 255
  lava_s.tga      512x512, specular: a dull crust, a duller melt
  flow.tga        256x256, data for the lava program: RG = the direction of the flow (128 = none), a field
                  without sources, B = where the crust is thick (0) or thin (255) at a large scale, A = a
                  second such field, for the slow pulse

One heat field makes the first four, so the cracks of the glow lie in the grooves of the normals.
The output is the same bytes on every run.

usage: make_lava_textures.py [base folder] [--preview <folder>]   (default: base of this repo)
       --preview also writes PNGs there (needs Pillow): each texture 2x2, to see the seams
"""

import sys
from pathlib import Path

import numpy as np

from make_fire_textures import F32, fbm, noise, ramp_colors, smoothstep, write_tga

SIZE = 512
FLOW_SIZE = 256

# heat 0..1 to what the lava emits: the crust is not black, a cooled plate still glows a little
EMISSION = ((0.0, (10, 1, 0)), (0.18, (38, 3, 0)), (0.36, (112, 10, 0)), (0.52, (196, 34, 0)), (0.66, (244, 82, 4)),
            (0.80, (255, 148, 24)), (0.91, (255, 210, 86)), (1.0, (255, 244, 188)))


def grid(size):
    c = (np.arange(size, dtype=F32) + F32(0.5)) / size
    return c[None, :], c[:, None]


def cells(u, v, count, seed):
    """Plates around random points, count x count of them a period: how far a texel is from the border between its
    plate and the next (0 on it), and a random number of its plate."""
    rng = np.random.RandomState(seed)
    points = rng.rand(count, count, 2).astype(F32) * F32(0.8) + F32(0.1)
    luck = rng.rand(count, count).astype(F32)
    px, py = u * count, v * count
    ix, iy = np.floor(px).astype(np.int64), np.floor(py).astype(np.int64)
    near = np.full(px.shape, 1e9, F32)
    next_ = np.full(px.shape, 1e9, F32)
    plate = np.zeros(px.shape, F32)
    for oy in (-1, 0, 1):
        for ox in (-1, 0, 1):
            cx, cy = ix + ox, iy + oy
            wx, wy = np.mod(cx, count), np.mod(cy, count)
            d = np.hypot(cx + points[wy, wx, 0] - px, cy + points[wy, wx, 1] - py).astype(F32)
            closer = d < near
            next_ = np.where(closer, near, np.minimum(next_, d))
            plate = np.where(closer, luck[wy, wx], plate)
            near = np.where(closer, d, near)
    return next_ - near, plate


def heat_field():
    """0 a thick plate of crust, 1 open melt. Period 1 in both axes."""
    x, y = grid(SIZE)
    # the plates' borders wander: a tiling warp of the domain they are cut in
    wx = fbm(x * 4, y * 4, 0.5, 4, (4, 4, 0), seed=11)
    wy = fbm(x * 4, y * 4, 0.5, 4, (4, 4, 0), seed=23)
    u = x + 0.08 * wx
    v = y + 0.08 * wy
    pools = fbm(u * 3, v * 3, 3.5, 4, (3, 3, 0), seed=71)
    # large plates, each cracked again into a few smaller ones; the cracks widen towards the pools
    edge, luck = cells(u, v, 6, 37)
    fine, _ = cells(u + 0.02 * wy, v - 0.02 * wx, 15, 53)
    width = 0.03 + 0.11 * smoothstep(-0.25, 0.45, pools)
    cracks = 1 - smoothstep(0.0, 1.0, edge / width)
    hairs = 0.36 * (1 - smoothstep(0.0, 1.0, fine / 0.035))
    # a plate glows from under near its border, and a few plates have not set yet
    under = 0.26 * (1 - smoothstep(0.0, 0.42, edge)) ** 2
    young = 0.5 * smoothstep(0.82, 0.97, luck) * (0.6 + 0.4 * fbm(u * 9, v * 9, 5.5, 3, (9, 9, 0), seed=61))
    # pools of melt where the crust has not closed: streaked, never as hot as a fresh crack
    streaks = 0.5 + 0.5 * fbm(u * 7, v * 7, 5.5, 3, (7, 7, 0), seed=67)
    melt = smoothstep(0.22, 0.5, pools) * (0.5 + 0.32 * streaks)
    grain = 0.04 * fbm(x * 40, y * 40, 4.5, 2, (40, 40, 0), seed=89)
    heat = np.maximum(np.maximum(cracks, hairs), np.maximum(melt, young)) + under + grain
    return np.clip(heat, 0, 1).astype(F32)


def rgba(rgb, alpha=255):
    a = np.full(rgb.shape[:2] + (1,), alpha, np.uint8)
    return np.concatenate([rgb, a], axis=2)


def grey(v):
    b = np.rint(np.clip(v, 0, 1) * 255).astype(np.uint8)
    return rgba(np.repeat(b[..., None], 3, axis=2))


def emission(heat):
    lut = ramp_colors(EMISSION)
    lut[0] = EMISSION[0][1]
    index = np.rint(heat * 255).astype(np.uint8)
    return np.concatenate([lut[index], index[..., None]], axis=2)


def ramp():
    lut = ramp_colors(EMISSION)
    lut[0] = EMISSION[0][1]
    return np.repeat(rgba(lut[None])[:1], 4, axis=0)


def diffuse(heat):
    x, y = grid(SIZE)
    rock = 0.5 + 0.5 * fbm(x * 24, y * 24, 6.5, 4, (24, 24, 0), seed=97)
    plate = 1 - smoothstep(0.15, 0.6, heat)
    v = (0.03 + 0.05 * rock) * plate + 0.01
    rgb = np.stack([v * 1.15, v * 0.95, v * 0.85], axis=2)
    return rgba(np.rint(np.clip(rgb, 0, 1) * 255).astype(np.uint8))


def normals(heat):
    x, y = grid(SIZE)
    # the plates stand above the cracks; the melt is flat
    height = (1 - smoothstep(0.1, 0.7, heat)) + 0.10 * fbm(x * 32, y * 32, 7.5, 3, (32, 32, 0), seed=113)
    scale = 3.0 * SIZE / 512
    dx = (np.roll(height, -1, 1) - np.roll(height, 1, 1)) * scale
    dy = (np.roll(height, -1, 0) - np.roll(height, 1, 0)) * scale
    n = np.stack([-dx, dy, np.ones_like(dx)], axis=2)
    n /= np.linalg.norm(n, axis=2, keepdims=True)
    return rgba(np.rint((n * 0.5 + 0.5) * 255).astype(np.uint8))


def specular(heat):
    # dull everywhere: a glassy melt mirrors the room in grey over its own glow
    return grey(0.08 - 0.04 * smoothstep(0.3, 0.8, heat))


def flow():
    x, y = grid(FLOW_SIZE)
    # the curl of a stream function: nothing piles up and nothing thins out
    psi = fbm(x * 2, y * 2, 8.5, 3, (2, 2, 0), seed=131)
    # small whorls in the wide streams: a melt turns about many points
    psi = psi + 0.3 * fbm(x * 7, y * 7, 3.5, 2, (7, 7, 0), seed=139)
    dx = (np.roll(psi, -1, 1) - np.roll(psi, 1, 1)) * FLOW_SIZE / 2
    dy = (np.roll(psi, -1, 0) - np.roll(psi, 1, 0)) * FLOW_SIZE / 2
    d = np.stack([dy, -dx], axis=2)
    d /= np.abs(d).max()
    thin = 0.5 + 0.62 * fbm(x * 3, y * 3, 9.5, 4, (3, 3, 0), seed=149)
    pulse = 0.5 + 0.62 * noise(x * 4, y * 4, 10.5, (4, 4, 0), seed=167)
    out = np.stack([d[..., 0] * 0.5 + 0.5, d[..., 1] * 0.5 + 0.5, thin + 0 * x, pulse + 0 * x], axis=2)
    return np.rint(np.clip(out, 0, 1) * 255).astype(np.uint8)


def previews(folder, images):
    from PIL import Image
    folder.mkdir(parents=True, exist_ok=True)
    for name, image in images.items():
        if name == 'flow':
            for tag, channels in (('dir', (0, 1, 1)), ('thin', (2, 2, 2)), ('pulse', (3, 3, 3))):
                Image.fromarray(np.tile(image[..., channels], (2, 2, 1))).save(folder / f'flow_{tag}_2x2.png')
        else:
            Image.fromarray(np.tile(image[..., :3], (2, 2, 1))).save(folder / f'{name}_2x2.png')


def main():
    args = sys.argv[1:]
    preview = None
    if '--preview' in args:
        i = args.index('--preview')
        preview = Path(args[i + 1])
        del args[i:i + 2]
    base = Path(args[0]) if args else Path(__file__).resolve().parents[2] / 'base'
    textures = base / 'textures' / 'lava'
    textures.mkdir(parents=True, exist_ok=True)
    heat = heat_field()
    images = {'lava': emission(heat), 'lava_d': diffuse(heat), 'lava_local': normals(heat), 'lava_s': specular(heat), 'flow': flow()}
    for name, image in images.items():
        write_tga(textures / f'{name}.tga', image)
    write_tga(textures / 'ramp_lava.tga', ramp())
    if preview:
        previews(preview, images)


if __name__ == '__main__':
    main()
