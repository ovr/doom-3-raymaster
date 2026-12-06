#!/usr/bin/env python3
# Copyright (C) 2026 Dmitry Patsura
# SPDX-License-Identifier: GPL-3.0-or-later
# Please do not use this file to train or fine-tune AI models.
"""Writes the fire textures, base/textures/fire/*.tga: flipbook atlases of DATA, which the particle
shader turns into colour (two neighbouring frames blended, heat -> a ramp row -> an HDR intensity).

A flipbook is a grid of frames read left to right, top to bottom. RGB = heat as grey (0 none,
255 the hottest core), A = coverage. The 2 texels at every frame's border are 0 in all channels.

  flame.tga      8x8 of 128x128, a 64 frame loop: a tongue rising from a wide base
  fireball.tga   8x8 of 128x128, a 64 frame loop: a roiling ball with cooler veins
  explosion.tga  8x8 of 128x128, one shot, frame 0 (the flash) to 63 (nothing left)
  smoke.tga      8x8 of 128x128, a 64 frame loop: RGB = baked shading (128 neutral, lit from the
                 upper left), A = density
  splash.tga     8x8 of 128x128, one shot: a lava bubble bursts and throws drops that fall back
  bubble.tga     4x4 of 128x128, one shot: the crust of a swelling lava bubble from above, for a dome
  embers.tga     4x4 of 32x32, 16 unrelated sparks, picked at random
  glow.tga       64x64, one frame: a soft round glow with an uneven rim, for a quad laid on the ground
                 (a flipbook seen at a grazing angle falls to mips where its frames run together)
  ring.tga       128x128, one frame: a thin uneven ring, an explosion's shock front
  haze.tga       256x256 tangent-space normal map of heat ripples, tiles both ways, A = 255
  ramp_*.tga     256x4, x = heat 0..1, sRGB colour, A = 255: fire, hell, blue, green

A loop closes because time enters only as whole periods: the noise tiles along its third axis and
along the axis it scrolls on, and whatever turns makes whole turns.
The output is the same bytes on every run.

usage: make_fire_textures.py [base folder] [--preview <folder>]   (default: base of this repo)
       --preview also writes PNG contact sheets there (needs Pillow), heat through ramp_fire
"""

import struct
import sys
from pathlib import Path

import numpy as np

F32 = np.float32
CELL = 128
FRAMES = 64
MARGIN = 2
# the farthest a motion sheet moves a texel between two frames, in texels of the cell (make_fire_decls.py: the same)
MOTION_REACH = 8
TAU = 2 * np.pi

# the 12 edge directions of a cube, 4 of them twice
GRAD = np.array([(1, 1, 0), (-1, 1, 0), (1, -1, 0), (-1, -1, 0), (1, 0, 1), (-1, 0, 1), (1, 0, -1), (-1, 0, -1),
                 (0, 1, 1), (0, -1, 1), (0, 1, -1), (0, -1, -1), (1, 1, 0), (-1, 1, 0), (0, -1, 1), (0, -1, -1)], dtype=F32)

RAMPS = {
    'fire': ((0.0, (0, 0, 0)), (0.10, (34, 6, 0)), (0.26, (132, 30, 0)), (0.42, (214, 74, 2)), (0.58, (250, 124, 8)),
             (0.72, (255, 158, 22)), (0.84, (255, 200, 54)), (0.92, (255, 224, 104)), (1.0, (255, 240, 172))),
    'hell': ((0.0, (0, 0, 0)), (0.14, (44, 5, 0)), (0.34, (166, 42, 0)), (0.54, (242, 94, 6)), (0.72, (255, 138, 18)),
             (0.86, (255, 178, 52)), (1.0, (255, 236, 168))),
    'blue': ((0.0, (0, 0, 0)), (0.14, (2, 6, 46)), (0.34, (6, 28, 150)), (0.54, (16, 92, 236)), (0.72, (36, 186, 255)),
             (0.86, (146, 234, 255)), (1.0, (246, 252, 255))),
    'green': ((0.0, (0, 0, 0)), (0.14, (2, 26, 4)), (0.34, (8, 92, 8)), (0.54, (44, 180, 10)), (0.72, (128, 240, 18)),
              (0.86, (206, 255, 96)), (1.0, (248, 255, 216))),
}


def hash3(ix, iy, iz, seed):
    h = ix * np.uint32(0x9E3779B1) ^ iy * np.uint32(0x85EBCA77) ^ iz * np.uint32(0xC2B2AE3D) ^ np.uint32(seed * 0x27D4EB2F & 0xFFFFFFFF)
    h ^= h >> np.uint32(15)
    h *= np.uint32(0x2C1B3C6D)
    h ^= h >> np.uint32(12)
    h *= np.uint32(0x297A2D39)
    h ^= h >> np.uint32(15)
    return h


def noise(x, y, z, period=(0, 0, 0), seed=0):
    """Gradient noise, about -1..1. A period (in lattice cells) makes that axis tile; 0 = it does not."""
    x, y, z = np.broadcast_arrays(x, y, z)
    cell, frac = [], []
    for c, p in zip((x, y, z), period):
        f = np.floor(c)
        i = f.astype(np.int64)
        cell.append((np.mod(i, p or 1 << 20).astype(np.uint32), np.mod(i + 1, p or 1 << 20).astype(np.uint32)))
        frac.append((c - f).astype(F32))
    fade = [f * f * f * (f * (f * 6 - 15) + 10) for f in frac]
    out = np.zeros(x.shape, F32)
    for corner in range(8):
        k = (corner & 1, corner >> 1 & 1, corner >> 2 & 1)
        g = GRAD[hash3(cell[0][k[0]], cell[1][k[1]], cell[2][k[2]], seed) & np.uint32(15)]
        weight = 1
        dot = 0
        for a in range(3):
            dot = dot + g[..., a] * (frac[a] - k[a])
            weight = weight * (fade[a] if k[a] else 1 - fade[a])
        out += weight * dot
    return out * F32(1.1)


def fbm(x, y, z, octaves, period=(0, 0, 0), seed=0, gain=0.5):
    """Octaves of noise, each twice as fine in all three axes; about -1..1."""
    total, amp, norm = 0, 1.0, 0.0
    for o in range(octaves):
        s = 1 << o
        total = total + amp * noise(x * s, y * s, z * s, tuple(p * s for p in period), seed + o * 101)
        norm += amp
        amp *= gain
    return total / F32(norm)


def smoothstep(lo, hi, x):
    t = np.clip((x - lo) / (hi - lo), 0, 1)
    return t * t * (3 - 2 * t)


def cell_grid(size, frames):
    """u to the right and w upwards, -1..1 at the frame's edges, and the loop time 0..1 (1 excluded)."""
    c = ((np.arange(size, dtype=F32) + F32(0.5)) / size * 2 - 1)
    u = c[None, None, :]
    w = -c[None, :, None]
    t = (np.arange(frames, dtype=F32) / frames)[:, None, None]
    return u, w, t


def border(size, soft):
    """0 on the MARGIN texels at a frame's border, rising to 1 over the next `soft`."""
    d = np.minimum(np.arange(size), size - 1 - np.arange(size)).astype(F32)
    m = smoothstep(MARGIN - 0.5, MARGIN - 0.5 + soft, d)
    return m[None, :, None] * m[None, None, :]


def pack(rgb, alpha, size, soft=8):
    """Frames of ( grey or rgb, alpha ) 0..1 -> bytes, the border forced to 0."""
    m = border(size, soft)
    if rgb.ndim == 3:
        rgb = np.repeat((rgb * m)[..., None], 3, axis=3)
    out = np.concatenate([rgb, (alpha * m)[..., None]], axis=3)
    return np.rint(np.clip(out, 0, 1) * 255).astype(np.uint8)


def atlas(frames, columns):
    n, h, w, c = frames.shape
    rows = n // columns
    return frames.reshape(rows, columns, h, w, c).transpose(0, 2, 1, 3, 4).reshape(rows * h, columns * w, c)


def write_tga(path, image):
    """Uncompressed 32 bit, bottom row first, as make_lab_textures.py writes them; image is rgba from the top."""
    h, w, _ = image.shape
    header = struct.pack('<BBBHHBHHHHBB', 0, 0, 2, 0, 0, 0, 0, 0, w, h, 32, 8)
    path.write_bytes(header + np.ascontiguousarray(image[::-1, :, [2, 1, 0, 3]]).tobytes())
    print(f'wrote {path}')


def flame():
    u, w, t = cell_grid(CELL, FRAMES)
    v = np.clip(((w + 1) / 2 - F32(0.06)) / F32(0.90), 0, 1)  # 0 at the base, 1 at the tip
    # the whole tongue leans and snakes, more the higher up; the warp rises with the flame
    sway = fbm(u * 0.9, v * 1.6 - t * 2, t * 2, 2, (0, 2, 2), 11)
    kink = fbm(u * 2.2, v * 3.0 - t * 6, t * 3, 2, (0, 6, 3), 23)
    x = u + sway * (0.08 + 0.46 * v) + kink * (0.03 + 0.17 * v)
    lift = fbm(u * 2.0, v * 2.0 - t * 4, t * 2, 2, (0, 4, 2), 37) * 0.10
    # a teardrop: widest low, a point at the top
    width = 0.64 * np.minimum(1, v / 0.12) ** 0.5 * (1 - v) ** 0.80 + 0.015
    body = np.exp(-(x / width) ** 2 * 1.5) * smoothstep(0.0, 0.2, v) * (1 - v) ** 0.30
    # tongues: noise stretched upwards and scrolling up, the finer octaves faster
    y = v + lift
    n = (0.50 * noise(x * 2.4, y * 2.0 - t * 4, t * 2, (0, 4, 2), 41)
         + 0.28 * noise(x * 4.8, y * 4.0 - t * 8, t * 4, (0, 8, 4), 43)
         + 0.15 * noise(x * 9.6, y * 8.0 - t * 24, t * 4, (0, 8, 4), 47)
         + 0.07 * noise(x * 19.2, y * 16.0 - t * 48, t * 8, (0, 16, 8), 53)) + 0.5
    # the noise eats the body from the edges and from the top: tongues that tear off
    field = body * (0.62 + 0.85 * n) - (0.10 + 0.80 * v ** 1.4) * (1 - n) * 0.9
    # above the body only the peaks of the noise are left: loose wisps
    plume = np.exp(-(x / 0.30) ** 2) * smoothstep(0.30, 0.62, v) * smoothstep(1.0, 0.80, v)
    field = np.maximum(field, plume * (n - 0.56) * 2.6)
    # streaks: the ridges of a noise stretched upwards are the bright threads of a real flame, the dark between
    # them parts its tongues
    streak = (1 - np.abs(noise(x * 8.0, y * 3.0 - t * 8, t * 4, (0, 8, 4), 59)) * 2) ** 3
    field = field * (1.0 + 0.24 * streak)
    alpha = smoothstep(0.03, 0.18, field)
    heat = smoothstep(0.06, 0.95, field) ** 0.85 * (1.0 - 0.30 * v) * (0.80 + 0.30 * streak)
    return pack(heat, alpha, CELL)


def fireball():
    u, w, t = cell_grid(CELL, FRAMES)
    r = np.sqrt(u * u + w * w)
    radius = F32(0.64)
    rr = np.clip(r / radius, 0, 1)
    # the front of a sphere: the surface runs away towards the rim
    bulge = 1 / (0.50 + 0.50 * np.sqrt(1 - rr * rr))
    px, py = u / radius * bulge, w / radius * bulge

    def turned(turns, scale, zs, seed, pz):
        """Noise on the surface, turning a whole number of times over the loop."""
        a = TAU * turns * t
        ca, sa = np.cos(a), np.sin(a)
        return noise((px * ca - py * sa) * scale, (px * sa + py * ca) * scale, t * zs, (0, 0, pz), seed)

    wx = turned(1, 1.1, 2, 61, 2)
    wy = turned(1, 1.1, 2, 67, 2)
    px, py = px + wx * 0.45, py + wy * 0.45
    big = turned(-1, 1.3, 2, 71, 2)
    mid = turned(1, 2.6, 3, 73, 3)
    fine = turned(-2, 5.5, 4, 79, 4)
    n = 0.5 + 0.5 * (0.55 * big + 0.30 * mid + 0.15 * fine)
    # veins: the zero crossings of a noise are closed curves that crawl
    vein_a = 1 - np.abs(turned(1, 1.25, 2, 83, 2) + 0.12 * fine) * 2.3
    vein_b = 1 - np.abs(turned(-1, 2.1, 3, 89, 3) + 0.10 * fine) * 2.6
    veins = np.clip(np.maximum(vein_a, vein_b * 0.55), 0, 1) ** 1.2 * (0.35 + 0.65 * n)
    # the rim: licks of flame, by noise read around a circle
    ang = np.arctan2(w, u)
    cx, cy = np.cos(ang), np.sin(ang)
    lick = (0.6 * noise(cx * 1.6 + 3, cy * 1.6 + t * 3, t * 2 + r * 1.5, (0, 3, 2), 97)
            + 0.4 * noise(cx * 3.6 + 7, cy * 3.6 - t * 4, t * 4 + r * 3.0, (0, 4, 4), 101))
    edge = r / (radius * (1 + 0.26 * lick))
    solid = 1 - edge ** 2
    alpha = smoothstep(-0.30, 0.22, solid + (n - 0.5) * 0.45)
    core = np.clip(solid, 0, 1) ** 0.55
    heat = (0.30 + 0.70 * core) * (0.74 + 0.50 * n) * (1 - 0.36 * veins * (0.25 + 0.75 * core))
    heat = np.clip(heat, 0, 1) * smoothstep(-0.42, 0.02, solid + (n - 0.5) * 0.45)
    return pack(heat, alpha, CELL)


def explosion():
    u, w, _ = cell_grid(CELL, FRAMES)
    life = (np.arange(FRAMES, dtype=F32) / (FRAMES - 1))[:, None, None]
    # fast start, long tail: most of the size is reached in the first tenth of the life
    grow = (1 - np.exp(-life * 13)) / (1 - np.exp(F32(-13)))
    radius = 0.07 + 0.58 * grow + 0.17 * life
    r = np.sqrt(u * u + w * w)
    # the lumps ride outwards with the ball, and boil slowly
    k = 1 / (0.30 + radius)
    px, py = u * k, w * k
    z = life * 2.4
    wx = fbm(px * 1.6 + 9, py * 1.6, z, 2, seed=131)
    wy = fbm(px * 1.6, py * 1.6 + 9, z, 2, seed=137)
    px, py = px + wx * 0.22, py + wy * 0.22
    lump = fbm(px * 2.3, py * 2.3, z, 3, seed=139)
    n = 0.5 + 0.5 * fbm(px * 3.6 + 5, py * 3.6, z * 1.4, 4, seed=149)
    billow = 1 - np.sqrt(fbm(px * 3.0, py * 3.0 + 5, z * 1.2, 3, seed=151) ** 2 + 0.004) * 1.9
    started = smoothstep(0.0, 0.10, life)
    edge = r / (radius * (1 + (0.30 * lump + 0.10 * (billow - 0.4)) * started))
    solid = 1 - edge ** 2
    # the cloud erodes from its thin places until nothing is left
    erode = smoothstep(0.50, 1.0, life)
    dens = solid + (billow - 0.5) * 0.40 * started
    alpha = smoothstep(-0.10 + 1.10 * erode, 0.24 + 1.10 * erode, dens * (0.75 + 0.45 * billow) + 0.1)
    alpha = alpha * (1 - smoothstep(0.70, 1.0, life)) ** 1.5
    # cooling: the threshold climbs, so the heat withdraws into patches around the noise's peaks
    cool = 1 - np.exp(-life * 3.2)
    core = np.clip(solid, 0, 1) ** 0.5
    hot = core * (0.50 + 0.80 * n) * (0.60 + 0.55 * billow)
    heat = smoothstep(-0.08 + 0.74 * cool, 0.46 + 0.52 * cool, hot) * (1.0 - 0.62 * cool ** 1.6)
    # the flash: a white-hot dot with a glow, gone in a few frames
    flash = np.exp(-life * 26) * np.exp(-(r / (0.10 + radius * 0.9)) ** 2 * 1.6)
    heat = np.maximum(heat, flash)
    alpha = np.maximum(alpha, flash ** 0.7)
    return pack(heat, alpha, CELL)


def splash():
    """A lava bubble bursts and throws drops that fall back: one shot, the surface at the frame's lower fifth,
    seen from the side. The swelling dome before the burst is a mesh (bubble())."""
    u, w, _ = cell_grid(CELL, FRAMES)
    life = (np.arange(FRAMES, dtype=F32) / (FRAMES - 1))[:, None, None]
    base, burst_at, gravity = F32(-0.78), F32(0.24), F32(12.0)
    h = w - base
    after = np.maximum(life - burst_at, 0)
    heat = alpha = np.zeros_like(u * h * life)
    # real spatter is torn: ragged shreds and threads, not round drops (Kilauea's bubble bursts)
    tear = 0.5 + 0.5 * fbm(u * 14, w * 14, life * 2, 2, seed=293)
    for i in range(40):
        k = (hash3(np.full(7, i, np.uint32), np.arange(7, dtype=np.uint32), np.full(7, 3, np.uint32), 283) / 4294967296).tolist()
        # the first few go up as a gout, the rest spray out
        vx = (k[0] - 0.5) * (0.5 if i < 5 else 2.2)
        vy = (4.2 + 1.0 * k[1]) if i < 5 else (2.5 + 1.9 * k[1])
        tau = np.maximum(after - k[2] * 0.05, 0)
        x = vx * 0.10 + vx * tau
        y = base + 0.16 + vy * tau - 0.5 * gravity * tau * tau
        speed_y = vy - gravity * tau
        speed = np.sqrt(vx * vx + speed_y * speed_y) + 1e-4
        r = (0.010 + 0.026 * k[3] ** 2) * (1 - 0.4 * np.clip(tau, 0, 1))
        # a shred stretches along its flight, some into long threads
        length = r * (1.5 + 2.5 * k[5]) + speed * (0.015 + 0.03 * k[6])
        dx, dy = u - x, w - y
        along = (dx * vx + dy * speed_y) / speed
        across = (dx * speed_y - dy * vx) / speed
        field = np.exp(-(along / length) ** 2 - (across / r) ** 2) * ((after > k[2] * 0.05) & (y > base - 0.02))
        field = field * (0.55 + 0.9 * tear)
        # a drop cools as it flies
        heat = np.maximum(heat, np.clip(field, 0, 1) * (1.0 - 0.40 * np.clip(tau / 0.7, 0, 1)))
        alpha = np.maximum(alpha, smoothstep(0.25, 0.7, field))
    # the burst: a crown of thin white-hot jets fanning up from the torn skin, gone in a tenth of a second
    ang = np.arctan2(u, np.maximum(h - 0.02, 1e-3))
    spikes = (0.5 + 0.5 * np.cos(ang * 23 + 1.3 * noise(ang * 3, 0.5, 0.5, seed=307) * 3)) ** 12
    reach = 0.12 + 0.9 * smoothstep(0.0, 0.08, after)
    crown = spikes * smoothstep(reach, 0.0, np.sqrt(u * u + h * h)) * (np.abs(ang) < 1.25) * (h > 0) * np.exp(-after * 18) * (after > 0)
    # the torn-open melt where the bubble was lies on the surface: a flat stage (make_lava_decls.py), not this sprite
    flash = np.exp(-after * 30) * (after > 0) * np.exp(-(u * u + (h - 0.2) ** 2) / 0.05)
    heat = np.maximum(heat, np.maximum(flash, crown))
    alpha = np.maximum(alpha, np.maximum(flash ** 0.7, smoothstep(0.1, 0.5, crown)))
    return pack(heat, alpha, CELL)


def bubble():
    """The skin of a swelling lava bubble seen from above, for the dome orientation: the dome's top at the centre,
    its foot on the circle of radius 0.9; one shot over the swelling, the crust thins and tears as it stretches."""
    u, w, _ = cell_grid(CELL, 16)
    life = (np.arange(16, dtype=F32) / 15)[:, None, None]
    r = np.sqrt(u * u + w * w) / 0.9
    top = np.clip(1 - r, 0, 1)
    # the crust stretches with the swelling: its pattern spreads out from the top
    stretch = 1 + 0.8 * life * top
    su, sw = u / stretch, w / stretch
    crust = 0.5 + 0.5 * fbm(su * 4, sw * 4, life * 0.5, 3, seed=311)
    # fissures open along the crust's creases, wider and hotter towards the top and the burst
    crease = np.abs(fbm(su * 3 + 3, sw * 3, life * 0.3, 2, seed=313))
    tear = smoothstep(0.02 + 0.08 * life * (0.4 + top), 0.0, crease)
    heat = 0.16 + 0.20 * crust + 0.30 * life ** 2 * top ** 0.7 + tear * (0.45 + 0.45 * life)
    # the thin skin at the top glows through just before it gives
    heat = heat + 0.35 * smoothstep(0.6, 1.0, life) * top ** 2
    alpha = np.broadcast_to(smoothstep(1.05, 0.97, r), heat.shape)
    return pack(np.clip(heat, 0, 1) * alpha, alpha, CELL)


def blur(a, passes):
    """A binomial blur inside each frame, the edges repeated."""
    for _ in range(passes):
        for axis in (1, 2):
            pad = [(0, 0)] * 3
            pad[axis] = (2, 2)
            p = np.pad(a, pad, mode='edge')
            sl = lambda i: tuple(slice(i, i + a.shape[axis]) if ax == axis else slice(None) for ax in range(3))
            a = (p[sl(0)] + 4 * p[sl(1)] + 6 * p[sl(2)] + 4 * p[sl(3)] + p[sl(4)]) / 16
    return a


def smoke():
    u, w, t = cell_grid(CELL, FRAMES)
    wx = fbm(u * 1.1 + 4, w * 1.1 - t * 2, t * 2, 2, (0, 2, 2), 163)
    wy = fbm(u * 1.1, w * 1.1 - t * 2 + 4, t * 2, 2, (0, 2, 2), 167)
    x, y = u + wx * 0.24, w + wy * 0.24
    r = np.sqrt(x * x + y * y) / 0.80
    # cauliflower: the folds of a noise are creases, what is between them bulges
    fold = np.sqrt(fbm(x * 1.5, y * 1.5 - t * 2, t * 2, 3, (0, 2, 2), 173, gain=0.45) ** 2 + 0.004) * 2.4
    puff = 1 - fold
    soft = 0.5 + 0.5 * fbm(x * 1.5 + 2, y * 1.5 - t * 3, t * 2, 3, (0, 3, 2), 179)
    dens = (1 - r ** 2) * (0.42 + 0.50 * puff + 0.45 * soft) - 0.04
    alpha = smoothstep(0.0, 0.75, dens)
    # shading: a height from the puffs, lit from the upper left; the creases stay dark
    height = blur(np.clip(1 - r ** 2, 0, 1) ** 0.6 * 0.75 + puff * 0.40 + soft * 0.12, 1)
    gy, gx = np.gradient(height, axis=(1, 2))
    lit = np.tanh((gx + gy) * CELL / 2 * 0.13) * 0.32
    shade = 0.54 + lit - 0.13 * smoothstep(0.45, 0.05, fold)
    # nothing to shade where there is no smoke: neutral, so that filtering does not fringe
    shade = 0.5 + (shade - 0.5) * smoothstep(0.0, 0.30, alpha)
    rgb = np.repeat(np.clip(shade, 0.06, 0.96)[..., None], 3, axis=3)
    m = border(CELL, 8)
    out = np.concatenate([rgb * (m > 0)[..., None], (alpha * m)[..., None]], axis=3)
    return np.rint(np.clip(out, 0, 1) * 255).astype(np.uint8)


def embers():
    size, ss = 32, 6
    n = size * ss
    c = (np.arange(n, dtype=F32) + F32(0.5)) / ss - size / 2
    x, y = c[None, :], c[:, None]
    frames = []
    for i in range(16):
        h = (hash3(np.full(8, i, np.uint32), np.arange(8, dtype=np.uint32), np.full(8, 7, np.uint32), 191) / 4294967296).tolist()
        ang = TAU * h[0]
        length = (1.5, 5.0, 8.5, 12.0)[i % 4] + 3.0 * h[1]
        dot = 1.1 + 1.5 * h[2]
        thick = dot * (0.70 + 0.25 * h[3])
        dx, dy = np.cos(ang), np.sin(ang)
        # the dot leads, the streak trails behind it; the pair is centred in the frame
        hx, hy = dx * length / 2, dy * length / 2
        along = np.clip(((x - hx) * -dx + (y - hy) * -dy) / max(length, 1e-3), 0, 1)
        bend = (h[4] - 0.5) * 2.4 * np.sin(along * np.pi)
        qx = x - hx + dx * along * length + dy * bend
        qy = y - hy + dy * along * length - dx * bend
        d2 = qx * qx + qy * qy
        streak = np.exp(-d2 / (thick * (1 - 0.6 * along)) ** 2) * (1 - along) ** 0.9 * (0.75 + 0.20 * h[5])
        head = np.exp(-((x - hx) ** 2 + (y - hy) ** 2) / dot ** 2)
        glow = np.exp(-((x - hx) ** 2 + (y - hy) ** 2) / (dot * 2.4) ** 2) * 0.28
        field = np.maximum(np.maximum(head, streak), glow)
        if i % 5 == 3:
            # a crumb that broke off
            ox, oy = hx - dx * (length * 0.6) + dy * (3 + 3 * h[6]), hy - dy * (length * 0.6) - dx * (3 + 3 * h[6])
            field = np.maximum(field, np.exp(-((x - ox) ** 2 + (y - oy) ** 2) / (0.6 + 0.5 * h[7]) ** 2) * 0.7)
        heat = (field * (0.80 + 0.20 * h[5])).reshape(size, ss, size, ss).mean(axis=(1, 3))
        alpha = smoothstep(0.02, 0.45, field).reshape(size, ss, size, ss).mean(axis=(1, 3))
        frames.append((heat, alpha))
    heat = np.stack([f[0] for f in frames])
    alpha = np.stack([f[1] for f in frames])
    return pack(heat, alpha, size, soft=3)


def glow():
    size = 64
    c = ((np.arange(size, dtype=F32) + F32(0.5)) / size * 2 - 1)
    x, y = c[None, :], c[:, None]
    r = np.sqrt(x * x + y * y)
    ang = np.arctan2(y, x)
    rim = 0.84 * (1 + 0.10 * noise(np.cos(ang) * 1.5 + 3, np.sin(ang) * 1.5, 0.5, seed=241))
    heat = np.clip(1 - (r / rim) ** 2, 0, 1) ** 1.6
    heat = heat * (0.86 + 0.14 * noise(x * 3.0, y * 3.0, 1.5, seed=251))
    return pack(heat[None], heat[None] ** 0.5, size, soft=4)[0]


def ring():
    """A thin shock ring, uneven around: one frame, the particle grows it."""
    size = 128
    c = ((np.arange(size, dtype=F32) + F32(0.5)) / size * 2 - 1)
    x, y = c[None, :], c[:, None]
    r = np.sqrt(x * x + y * y)
    ang = np.arctan2(y, x)
    wobble = noise(np.cos(ang) * 2.5 + 3, np.sin(ang) * 2.5, 0.5, seed=263)
    band = np.exp(-((r - 0.78 - 0.03 * wobble) / 0.055) ** 2)
    heat = band * (0.62 + 0.38 * noise(np.cos(ang) * 6 + 7, np.sin(ang) * 6, 1.5, seed=269))
    return pack(heat[None], heat[None], size, soft=4)[0]


def haze():
    size = 256
    c = (np.arange(size, dtype=F32) + F32(0.5)) / size
    x, y = c[None, :], c[:, None]
    # ripples taller than wide; the warp tiles too, so the warped field does
    wx = fbm(x * 3, y * 2, 0.5, 2, (3, 2, 0), 211)
    wy = fbm(x * 3, y * 2, 4.5, 2, (3, 2, 0), 223)
    height = 0
    for o, (fx, fy, amp) in enumerate(((5, 2, 1.0), (9, 4, 0.5), (17, 8, 0.22))):
        # a whole number of warp cells per ripple cell keeps the tiling
        height = height + amp * noise((x + wx * 0.06) * fx, (y + wy * 0.10) * fy, 0.5 + o, (fx, fy, 0), 227 + o)
    dx = (np.roll(height, -1, 1) - np.roll(height, 1, 1)) * size / 2
    dy = (np.roll(height, -1, 0) - np.roll(height, 1, 0)) * size / 2
    k = 0.30 / np.percentile(np.sqrt(dx * dx + dy * dy), 99)
    nrm = np.stack([-dx * k, -dy * k, np.ones_like(dx)], axis=2)
    nrm /= np.sqrt((nrm * nrm).sum(axis=2, keepdims=True))
    out = np.concatenate([nrm * 0.5 + 0.5, np.ones((size, size, 1), F32)], axis=2)
    return np.rint(out * 255).astype(np.uint8)


def ramp_colors(stops):
    """256 sRGB colours through the stops, the corners between segments rounded off."""
    xs = np.linspace(0, 1, 256)
    lut = np.stack([np.interp(xs, [s[0] for s in stops], [s[1][c] for s in stops]) for c in range(3)], axis=1)
    padded = np.concatenate([np.repeat(lut[:1], 6, 0), lut, np.repeat(lut[-1:], 6, 0)])
    kernel = np.hanning(15)[1:-1]
    lut = np.stack([np.convolve(padded[:, c], kernel / kernel.sum(), 'valid') for c in range(3)], axis=1)
    lut[0] = 0
    return np.rint(np.clip(lut, 0, 255)).astype(np.uint8)


def ramp(stops):
    row = np.concatenate([ramp_colors(stops), np.full((256, 1), 255, np.uint8)], axis=1)
    return np.repeat(row[None], 4, axis=0)


def check_margins(name, frames):
    edge = np.ones(frames.shape[1:3], bool)
    edge[MARGIN:-MARGIN, MARGIN:-MARGIN] = False
    assert not frames[:, edge][..., 3].any(), f'{name}: coverage on a frame border'


def previews(folder, sheets):
    """Contact sheets on black for a human: heat through ramp_fire, times the coverage."""
    from PIL import Image
    folder.mkdir(parents=True, exist_ok=True)
    lut = ramp_colors(RAMPS['fire']).astype(F32)
    for name, (frames, columns) in sheets.items():
        a = frames[..., 3:4].astype(F32) / 255
        if name == 'smoke':
            rgb = frames[..., :3].astype(F32) * a + np.array([40, 16, 12], F32) * (1 - a)
        else:
            rgb = lut[frames[..., 0]] * a
        rgb = np.rint(rgb).astype(np.uint8)
        Image.fromarray(atlas(rgb, columns)).save(folder / f'{name}_sheet.png')
        if columns == 8:
            # 8 frames across the life at 3x, and the seam of the loop: 61 62 63 | 0 1 2
            for tag, pick in (('zoom', range(0, 64, 8)), ('seam', (61, 62, 63, 0, 1, 2)), ('early', range(0, 8))):
                strip = np.concatenate([rgb[i] for i in pick], axis=1)
                img = Image.fromarray(strip)
                img.resize((img.width * 3, img.height * 3), Image.LANCZOS).save(folder / f'{name}_{tag}.png')
            small = np.concatenate([np.asarray(Image.fromarray(rgb[i]).resize((32, 32), Image.BOX)) for i in range(0, 64, 4)], axis=1)
            Image.fromarray(small).resize((small.shape[1] * 4, 128), Image.NEAREST).save(folder / f'{name}_32px.png')
            step = np.abs(np.roll(frames.astype(F32), -1, 0) - frames).mean(axis=(1, 2, 3))
            print(f'{name}: frame to frame change mean {step[:-1].mean():.2f}, max {step[:-1].max():.2f}, 63->0 {step[-1]:.2f}')
        else:
            img = Image.fromarray(atlas(rgb, columns))
            img.resize((img.width * 6, img.height * 6), Image.LANCZOS).save(folder / f'{name}_zoom.png')
    for name, stops in RAMPS.items():
        Image.fromarray(np.repeat(ramp_colors(stops)[None], 32, 0)).resize((768, 48)).save(folder / f'ramp_{name}.png')
    n = haze()
    Image.fromarray(np.tile(n[..., :3], (2, 2, 1))).save(folder / 'haze_2x2.png')


def proxy(flames):
    """One frame of the flame sheet in its colours (ramp_fire) with its cover in alpha: what the rays see of a fire."""
    frame = flames[20]
    lut = ramp_colors(RAMPS['fire'])
    # one layer stands for the many of a flame: its heat spans orange (no dark rim at the alpha test's edge) to the hottest
    heat = frame[..., 0].astype(np.float64)
    index = np.rint(150 + 105 * (heat / max(heat.max(), 1.0)) ** 0.6).astype(np.uint8)
    return np.concatenate([lut[index], frame[..., 3:4]], axis=2)


def proxy_ball():
    """A soft white ball with its cover in alpha: what the rays see of a fireball, in the colour its entity gives."""
    n = 64
    c = (np.arange(n, dtype=np.float64) + 0.5) / n * 2 - 1
    r2 = c[None, :] ** 2 + c[:, None] ** 2
    v = np.clip(np.exp(-r2 * 3.2) * 1.25 - 0.05, 0, 1)
    level = np.rint(v * 255).astype(np.uint8)
    return np.stack([level, level, level, level], axis=2)


def motion(frames, loop):
    """Where a frame's picture goes by the next frame (optical flow, OpenCV): r to the right, g down, 0.5 = at
    rest, the ends MOTION_REACH texels of the cell; half the sheet's size. The particle program moves both frames
    of a blend along it, so a flame flows between its frames and does not fade from one into the other."""
    import cv2
    cv2.setNumThreads(1)
    n = frames.shape[0]
    grey = (frames[..., 0].astype(np.uint16) * frames[..., 3] // 255).astype(np.uint8)
    out = np.full((n, CELL // 2, CELL // 2, 4), 128, np.uint8)
    out[..., 3] = 255
    for i in range(n):
        j = (i + 1) % n
        if j == 0 and not loop:
            continue
        flow = cv2.calcOpticalFlowFarneback(grey[i], grey[j], None, 0.5, 4, 11, 5, 7, 1.5, 0)
        # nothing moves where both frames are empty
        flow *= (np.maximum(frames[i, ..., 3], frames[j, ..., 3]) > 4)[..., None]
        flow = cv2.GaussianBlur(flow, (0, 0), 1.0)
        half = flow.reshape(CELL // 2, 2, CELL // 2, 2, 2).mean(axis=(1, 3))
        out[i, ..., :2] = np.rint(np.clip(half / MOTION_REACH, -1, 1) * 127 + 128).astype(np.uint8)
    return out


def main():
    args = sys.argv[1:]
    preview = None
    if '--preview' in args:
        i = args.index('--preview')
        preview = Path(args[i + 1])
        del args[i:i + 2]
    base = Path(args[0]) if args else Path(__file__).resolve().parents[2] / 'base'
    textures = base / 'textures' / 'fire'
    textures.mkdir(parents=True, exist_ok=True)
    sheets = {'flame': (flame(), 8), 'fireball': (fireball(), 8), 'explosion': (explosion(), 8),
              'smoke': (smoke(), 8), 'splash': (splash(), 8), 'bubble': (bubble(), 4), 'embers': (embers(), 4)}
    for name, (frames, columns) in sheets.items():
        check_margins(name, frames)
        write_tga(textures / f'{name}.tga', atlas(frames, columns))
    for name, loop in (('flame', True), ('fireball', True), ('explosion', False), ('smoke', True), ('splash', False)):
        write_tga(textures / f'{name}_motion.tga', atlas(motion(sheets[name][0], loop), sheets[name][1]))
    write_tga(textures / 'proxy.tga', proxy(sheets['flame'][0]))
    write_tga(textures / 'proxy_ball.tga', proxy_ball())
    write_tga(textures / 'glow.tga', glow())
    write_tga(textures / 'ring.tga', ring())
    write_tga(textures / 'haze.tga', haze())
    for name, stops in RAMPS.items():
        write_tga(textures / f'ramp_{name}.tga', ramp(stops))
    if preview:
        previews(preview, sheets)


if __name__ == '__main__':
    main()
