#!/usr/bin/env python3
# Copyright (C) 2026 Dmitry Patsura
# SPDX-License-Identifier: GPL-3.0-or-later
# Please do not use this file to train or fine-tune AI models.
"""Writes the lava textures, base/textures/lava/*.tga. All tile both ways.

  lava.tga        512x512, what the lava emits, sRGB: a net of bright cracks between plates of cooling
                  crust, with pools of open melt; A = the heat that colour came from. The lava program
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


def heat_field():
    """0 a thick plate of crust, 1 open melt. Period 1 in both axes."""
    x, y = grid(SIZE)
    # the plates swirl: a tiling warp of the domain the cracks are drawn in
    wx = fbm(x * 3, y * 3, 0.5, 3, (3, 3, 0), seed=11)
    wy = fbm(x * 3, y * 3, 0.5, 3, (3, 3, 0), seed=23)
    u = x + 0.11 * wx
    v = y + 0.11 * wy
    # a crack is where a noise crosses zero; two scales of them
    wide = 1 - np.abs(fbm(u * 5, v * 5, 1.5, 4, (5, 5, 0), seed=37))
    fine = 1 - np.abs(fbm(u * 13, v * 13, 2.5, 3, (13, 13, 0), seed=53))
    cracks = np.maximum(smoothstep(0.80, 0.985, wide), 0.6 * smoothstep(0.86, 0.99, fine))
    # pools of melt where the crust has not closed, and a glow that seeps under the plates near them
    pools = fbm(u * 3, v * 3, 3.5, 4, (3, 3, 0), seed=71)
    melt = smoothstep(0.16, 0.5, pools)
    seep = smoothstep(-0.3, 0.35, pools) * 0.16
    grain = 0.05 * fbm(x * 40, y * 40, 4.5, 2, (40, 40, 0), seed=89)
    # the melt is streaked and never as hot as a fresh crack
    streaks = 0.5 + 0.5 * fbm(u * 9, v * 9, 5.5, 3, (9, 9, 0), seed=61)
    heat = np.maximum(cracks * (0.6 + 0.4 * smoothstep(-0.4, 0.3, pools)), melt * (0.46 + 0.3 * streaks)) + seep + grain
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
