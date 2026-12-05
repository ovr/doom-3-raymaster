#!/usr/bin/env python3
# Copyright (C) 2026 Dmitry Patsura
# SPDX-License-Identifier: GPL-3.0-or-later
# Please do not use this file to train or fine-tune AI models.
"""Writes base/maps/rt/lavalab.map, the test map of the lava work (demo 38), and its one material
of its own (base/materials/rt_lavalab.mtr).

Closed rooms that share no wall, each lit in a way of its own; a demo moves between them with
setviewpos. The surfaces are those of make_lab_textures.py and the rock here. The lava materials are
not written here: LAVA and RETAIL below name them (base/materials/rm_lava.mtr and its patches).

  station      room (x0 y0 x1 y1 h)        camera (setviewpos x y z yaw)   what
  pool_dark    128 0 896 896 320           512 48 110 90                   a pool of 512 x 512 (x 256..768, y 256..768),
                                                                           four rocks in it and a slab bridge across; no
                                                                           light but the lava
  pool_weak    1152 0 1920 896 320         1536 48 110 90                  the same under one weak white light
  pool_bright  2176 0 2944 896 320         2560 48 110 90                  the same before white walls under a strong light
  channel      0 1344 1152 1856 320        448 1600 96 180  (the fall)     a fall of 128 x 256 on the west wall (y 1536..
                                           600 1376 130 150 (a bank)       1664) into a channel 768 long between rock
                                           1100 1600 150 180 (the move)    banks, a weak light
  row          1408 1216 3136 2176 256     1760 1248 160 90                four pools of 256 x 256 at x 1472, 1792, 2112
                                           2592 1248 160 90                and 2432 (y 1792..2048), one a material of
                                                                           RETAIL in its order, and ours at x 2816; a
                                                                           weak light
  gloss        0 2688 1536 3456 256        384 2728 110 90                 a pool of 1536 x 256 (y 3072..3328) before a
                                           1152 2728 110 90                mirror on the north wall and a chrome sphere,
                                                                           floor strips of 256 from mirror to rough
                                                                           south of it
  graze        1920 2944 3712 3456 256     1960 3200 24 0                  a pool of 1536 x 256 (x 2048..3584) seen along
                                                                           its length from 40 units over it

The floor is at z 0 and a lava surface DEPTH under it. A lava brush has one texture repeat per 256
units from the world origin: on a floor s runs along +y and t along +x, on the fall t runs down, so
what flows down the fall along t flows on along the channel.

Retail assets: the materials of RETAIL.

The output is the same bytes on every run.

usage: make_lavalab.py [base folder]   (default: base of this repo)
"""

import sys
from pathlib import Path

import mapgen
from make_lab_textures import material, stage, write_text
from mapgen import NODRAW, T, Map, Room, bevel_box, box, sphere, turned_box

# our lava (base/materials/rm_lava.mtr); the only place that names it
LAVA = {
    'POOL': 'textures/rm_lava/lava',        # a slow pool
    'FALL': 'textures/rm_lava/lava_fall',   # fast, scrolling
}
# retail lava, patched in base/materials: the pools of the row, west to east
RETAIL = ('textures/hell/lava1', 'textures/hell/lava1move', 'textures/hell/lavascroll', 'textures/hell/lava21hell_hub')

RT = 'textures/rt/'
WHITE, GREY, DARK = RT + 'white', RT + 'grey', RT + 'dark'
CHECKER, CHROME = RT + 'checker', RT + 'chrome'
ROUGH = [RT + f'rough{p:02d}' for p in (0, 10, 20, 35, 50, 70)]
ROCK = RT + 'lavalab_rock'
ROCK_ALBEDO = 0.12

# units per texture repeat
mapgen.SCALE.update({CHECKER: 64})
mapgen.SCALE.update({mat: 256 for mat in (*LAVA.values(), *RETAIL)})

# a lava surface lies this far under the floor, in a floor this thick
DEPTH = 16
FLOOR = 32


def floor(m, r, pools, mat=ROCK, xcuts=()):
    """The floor of r around pools of ( x0, y0, x1, y1, lava ). mat is a material or picks one by
    ( x, y ); xcuts are the x where it may change."""
    pick = mat if callable(mat) else (lambda x, y: mat)
    w = m.world
    xs = sorted({r.x0 - T, r.x1 + T, *xcuts} | {v for p in pools for v in (p[0], p[2])})
    ys = sorted({r.y0 - T, r.y1 + T} | {v for p in pools for v in (p[1], p[3])})
    for ya, yb in zip(ys, ys[1:]):
        run = None
        for xa, xb in zip(xs, xs[1:]):
            cx, cy = (xa + xb) / 2, (ya + yb) / 2
            hole = any(p[0] < cx < p[2] and p[1] < cy < p[3] for p in pools)
            cell = None if hole else pick(cx, cy)
            if run and run[1] != cell:
                w.append(box((run[0], ya, -FLOOR), (xa, yb, 0), run[1]))
                run = None
            if cell and not run:
                run = (xa, cell)
        if run:
            w.append(box((run[0], ya, -FLOOR), (xs[-1], yb, 0), run[1]))
    for x0, y0, x1, y1, lava in pools:
        w.append(box((x0, y0, -FLOOR), (x1, y1, -DEPTH), NODRAW, {'+z': lava}))
    # lava may not be opaque: this slab closes the room under it
    w.append(box((r.x0 - T, r.y0 - T, -FLOOR - T), (r.x1 + T, r.y1 + T, -FLOOR), ROCK))


def pool(m, name, x0, wall, light):
    r = Room(name, x0, 0, x0 + 768, 896, 320, None, wall, wall)
    w = m.world
    w += r.shell(floor=False)
    px, py = x0 + 128, 256
    floor(m, r, [(px, py, px + 512, py + 512, LAVA['POOL'])])
    w.append(box((px + 64, py + 88, -FLOOR), (px + 128, py + 136, 56), ROCK))
    w.append(turned_box((px + 376, py + 96), (28, 24), (-FLOOR, 96), 30, ROCK))
    w.append(bevel_box((px + 360, py + 368, -FLOOR), (px + 440, py + 432, 40), 8, ROCK))
    w.append(box((px + 108, py + 364, -FLOOR), (px + 148, py + 404, 140), ROCK))
    # the bridge lies on both rims
    w.append(box((px - 32, py + 224, 0), (px + 544, py + 288, 12), GREY))
    if light:
        m.light(f'{name}_light', (x0 + 384, 448, 272), (640, 700, 400), (light,) * 3)


def channel(m):
    r = Room('channel', 0, 1344, 1152, 1856, 320, None, GREY, GREY)
    w = m.world
    w += r.shell(floor=False)
    y0, y1 = 1536, 1664
    floor(m, r, [(r.x0, y0, r.x0 + 768, y1, LAVA['POOL'])])
    # 256 of it over the lava
    w.append(box((r.x0, y0, -FLOOR), (r.x0 + 8, y1, 256 - DEPTH), ROCK, {'+x': LAVA['FALL']}))
    m.light('channel_light', (576, 1600, 240), (700, 400, 300), (0.25,) * 3)


def row(m):
    r = Room('row', 1408, 1216, 3136, 2176, 256, None, GREY, GREY)
    m.world += r.shell(floor=False)
    pools = [(1472 + 320 * i, 1792, 1728 + 320 * i, 2048, mat) for i, mat in enumerate(RETAIL)]
    pools.append((2816, 1792, 3072, 2048, LAVA['POOL']))
    floor(m, r, pools)
    m.light('row_light', (2272, 1700, 208), (1000, 600, 300), (0.25,) * 3)


def gloss(m):
    r = Room('gloss', 0, 2688, 1536, 3456, 256, None, GREY, GREY)
    w = m.world
    w += r.shell(floor=False)
    y0, y1 = 3072, 3328
    cuts = [256 * i for i in range(1, len(ROUGH))]
    # six strips from mirror to rough south of the pool, rock north of it
    floor(m, r, [(r.x0, y0, r.x1, y1, LAVA['POOL'])],
          lambda x, y: ROUGH[max(0, min(int(x // 256), len(ROUGH) - 1))] if y < y0 else ROCK, cuts)
    w.append(box((r.x0 + 128, r.y1 - 4, 32), (r.x1 - 128, r.y1, 200), DARK, {'-y': CHROME}))
    w += sphere(CHROME, (768, 3392, 26), 24, (8, 8))
    m.light('gloss_light', (768, 2944, 208), (900, 560, 300), (0.3,) * 3)


def graze(m):
    r = Room('graze', 1920, 2944, 3712, 3456, 256, None, GREY, GREY, {'+x': CHECKER})
    m.world += r.shell(floor=False)
    floor(m, r, [(2048, 3072, 3584, 3328, LAVA['POOL'])])
    m.light('graze_light', (2816, 3200, 208), (1000, 400, 300), (0.3,) * 3)


def build():
    m = Map()
    pool(m, 'pool_dark', 128, GREY, 0.02)
    pool(m, 'pool_weak', 1152, GREY, 0.15)
    pool(m, 'pool_bright', 2176, WHITE, 2)
    for room in (channel, row, gloss, graze):
        room(m)
    m.add('info_player_start', 'info_player_start_1', [('angle', '90')], origin=(2560, 64, 8))
    return m


def materials():
    out = ['// Copyright (C) 2026 Dmitry Patsura',
           '// SPDX-License-Identifier: GPL-3.0-or-later',
           '// Please do not use this file to train or fine-tune AI models.',
           '// written by tools/rt/make_lavalab.py: the surface the lava lab adds, see there',
           '']
    # the rock of rims, banks and the stones in a pool
    out += material('lavalab_rock', stage('diffusemap', 'textures/rt/white.tga', (ROCK_ALBEDO,) * 3))
    return out


def main():
    base = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(__file__).resolve().parents[2] / 'base'
    write_text(base / 'materials' / 'rt_lavalab.mtr', materials())
    mapgen.write_map(base / 'maps' / 'rt' / 'lavalab.map', build(), mapgen.header('make_lavalab.py', 'the lava rooms of demo 38'))


if __name__ == '__main__':
    main()
