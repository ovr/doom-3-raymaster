#!/usr/bin/env python3
# Copyright (C) 2026 Dmitry Patsura
# SPDX-License-Identifier: GPL-3.0-or-later
# Please do not use this file to train or fine-tune AI models.
"""Writes base/maps/rt/pbrlab.map, the test map of a material's own maps (demo 34), with its
textures (base/textures/rt/pbr_*.tga) and materials (base/materials/rt_pbrlab.mtr).

One closed room. Every material here has a white specular map, a mirror without its maps: what
differs from surface to surface is what its roughnessmap and metalnessmap say, known numbers.

  floor     five strips of roughness 0, 0.25, 0.5, 0.75 and 1 under glowing bars
  spheres   gold paint to gold metal: metalness 0, 0.25, 0.5, 0.75 and 1 at roughness 0.25
  west      a panel whose roughness is a checker of 0 and 1
  east      a gold panel whose metalness is a checker of 0 and 1
  south     bricks 64 by 32 units: a height map (the joints 0, the faces 1) for the parallax, its normal map, and an
            occlusion that closes the joints to the indirect light

A mask is read from the green channel, as a number: 128 is 0.5. The output is the same bytes on
every run.

usage: make_pbrlab.py [base folder]   (default: base of this repo)
"""

import math
import sys
from pathlib import Path

import mapgen
from make_lab_textures import material, num, srgb, stage, write_text, write_tga
from mapgen import T, Map, Room, box, hsv, vec

RT = 'textures/rt/'
WHITE, DARK, CHECKER, EMIT = RT + 'white', RT + 'dark', RT + 'checker', RT + 'emit'
STEPS = (0.0, 0.25, 0.5, 0.75, 1.0)
GOLD = (1.0, 0.78, 0.34)
ALBEDO = 0.1
# a dielectric's F0 of 0.04, as the engine reads a stage colour
DIELECTRIC = srgb(0.04)
SPHERE_ROUGHNESS = 0.25


def value_name(v):
    return f'pbr_v{round(v * 100):03d}'


def flat(v):
    level = int(round(v * 255))
    return [[(level, level, level)] * 16 for _ in range(16)]


def mask():
    """2x2 squares of 0 and 1."""
    return [[(255, 255, 255) if (x // 32 + y // 32) % 2 == 0 else (0, 0, 0) for x in range(64)] for y in range(64)]


BRICK = 128
BRICK_DEPTH = 0.04


def brick_edge(x, y):
    """Texels from (x, y) to the nearest joint: bricks of 64 by 32, every other row half a brick along."""
    xo = (x + (32 if (y // 32) % 2 else 0)) % 64
    yo = y % 32
    return min(xo, 63 - xo, yo, 31 - yo)


def brick_height(x, y):
    t = min(max((brick_edge(x % BRICK, y % BRICK) - 1) / 4, 0.0), 1.0)
    return t * t * (3 - 2 * t)


def bricks():
    """The height, the occlusion, the colour and the normal map of the wall."""
    height, occlusion, colour, normal = [], [], [], []
    for y in range(BRICK):
        rows = [[], [], [], []]
        for x in range(BRICK):
            h = brick_height(x, y)
            level = int(round(h * 255))
            rows[0].append((level, level, level))
            open_ = int(round((0.3 + 0.7 * min(brick_edge(x, y) / 6, 1.0)) * 255))
            rows[1].append((open_, open_, open_))
            # a brick's own shade: by its row and column
            shade = 0.85 + 0.15 * (((x + (32 if (y // 32) % 2 else 0)) // 64 * 7 + y // 32 * 3) % 5) / 4
            rows[2].append(tuple(int(round(m + (b * shade - m) * h)) for m, b in zip((126, 124, 118), (168, 78, 56))))
            dx = (brick_height(x + 1, y) - brick_height(x - 1, y)) * 1.5
            dy = (brick_height(x, y + 1) - brick_height(x, y - 1)) * 1.5
            length = math.sqrt(dx * dx + dy * dy + 1)
            rows[3].append(tuple(int(round((c / length * 0.5 + 0.5) * 255)) for c in (-dx, -dy, 1)))
        height.append(rows[0])
        occlusion.append(rows[1])
        colour.append(rows[2])
        normal.append(rows[3])
    return height, occlusion, colour, normal


def materials():
    out = ['// Copyright (C) 2026 Dmitry Patsura',
           '// SPDX-License-Identifier: GPL-3.0-or-later',
           '// Please do not use this file to train or fine-tune AI models.',
           '// written by tools/rt/make_pbrlab.py: the surfaces of the lab of roughness and metalness maps, see there',
           '']
    white_map = RT + 'white.tga'
    mirror = stage('specularmap', '_white', (1.0, 1.0, 1.0))
    paint = stage('diffusemap', white_map, GOLD) + stage('specularmap', '_white', (DIELECTRIC,) * 3)
    for v in STEPS:
        out += material(f'pbr_rough{round(v * 100):03d}', stage('diffusemap', white_map, (ALBEDO,) * 3) + mirror,
                        [f'roughnessmap {RT}{value_name(v)}.tga'])
    for v in STEPS:
        out += material(f'pbr_metal{round(v * 100):03d}', paint,
                        [f'roughnessmap {RT}{value_name(SPHERE_ROUGHNESS)}.tga', f'metalnessmap {RT}{value_name(v)}.tga'])
    out += material('pbr_rough_mask', stage('diffusemap', white_map, (ALBEDO,) * 3) + mirror, [f'roughnessmap {RT}pbr_mask.tga'])
    out += material('pbr_metal_mask', paint, [f'roughnessmap {RT}{value_name(SPHERE_ROUGHNESS)}.tga', f'metalnessmap {RT}pbr_mask.tga'])
    out += material('pbr_brick', [f'\tbumpmap {RT}pbr_brick_local.tga', f'\tdiffusemap {RT}pbr_brick_d.tga'],
                    [f'roughnessmap {RT}{value_name(0.75)}.tga', f'aomap {RT}pbr_brick_ao.tga', f'parallaxmap {RT}pbr_brick_h.tga {num(BRICK_DEPTH)}'],
                    editor=RT + 'pbr_brick_d.tga')
    return out


def lamp(m, name, lo, hi, color):
    origin = tuple((a + b) / 2 for a, b in zip(lo, hi))
    m.add('func_static', name, [('_color', vec(color)), ('noshadows', '1')], [box(lo, hi, EMIT)], origin=origin)


def build():
    m = Map()
    mapgen.SCALE.update({CHECKER: 64, RT + 'pbr_rough_mask': 64, RT + 'pbr_metal_mask': 64})
    r = Room('pbr', 0, 0, 800, 640, 256, None, WHITE, WHITE, {'+y': CHECKER})
    w = m.world
    w += r.shell(floor=False)
    for i, v in enumerate(STEPS):
        # the strips run under the walls
        lo = 160 * i - (T if i == 0 else 0)
        hi = 160 * (i + 1) + (T if i == len(STEPS) - 1 else 0)
        w.append(box((lo, -T, -T), (hi, r.y1 + T, 0), f'{RT}pbr_rough{round(v * 100):03d}'))
        xc = 160 * i + 80
        lamp(m, f'pbr_bar_{i + 1}', (xc - 8, r.y1 - 4, 16), (xc + 8, r.y1, 176), hsv(i / 5))
        w += mapgen.sphere(f'{RT}pbr_metal{round(v * 100):03d}', (xc, r.y1 - 176, 40), 40, (8, 8))
    w.append(box((0, 192, 32), (4, 448, 224), DARK, {'+x': RT + 'pbr_rough_mask'}))
    w.append(box((r.x1 - 4, 192, 32), (r.x1, 448, 224), DARK, {'-x': RT + 'pbr_metal_mask'}))
    w.append(box((208, 0, 32), (592, 4, 224), DARK, {'+y': RT + 'pbr_brick'}))
    for name, x, color in (('warm', 160, (1, 0.85, 0.7)), ('white', 400, (1, 1, 1)), ('cool', 640, (0.7, 0.85, 1))):
        m.light(f'pbr_light_{name}', (x, 224, 224), (420, 420, 300), color)
    m.add('info_player_start', 'info_player_start_1', [('angle', '90')], origin=(400, 56, 8))
    return m


def main():
    base = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(__file__).resolve().parents[2] / 'base'
    textures = base / 'textures' / 'rt'
    textures.mkdir(parents=True, exist_ok=True)
    for v in STEPS:
        write_tga(textures / f'{value_name(v)}.tga', flat(v))
    write_tga(textures / 'pbr_mask.tga', mask())
    for name, rows in zip(('h', 'ao', 'd', 'local'), bricks()):
        write_tga(textures / f'pbr_brick_{name}.tga', rows)
    write_text(base / 'materials' / 'rt_pbrlab.mtr', materials())
    mapgen.write_map(base / 'maps' / 'rt' / 'pbrlab.map', build(), mapgen.header('make_pbrlab.py', 'the room of demo 34'))


if __name__ == '__main__':
    main()
