#!/usr/bin/env python3
# Copyright (C) 2026 Dmitry Patsura
# SPDX-License-Identifier: GPL-3.0-or-later
# Please do not use this file to train or fine-tune AI models.
"""Writes base/maps/rt/lightgrid.map, a hall under many small lights (demo 35).

One room of 2048 by 1024 units, so every light and pillar is in one area and in view at once:

  lamps    15 by 8 point lights that cast shadows, 96 units up, 128 apart, radius 160: a point of
           the floor is lit by about five of them
  glows    16 by 8 point lights without shadows, 24 units up, radius 96, between the lamps
  pillars  16 by 4 pillars, an entity each, so each is a surface of its own for every light

The materials are those of make_lab_textures.py. The output is the same bytes on every run.

usage: make_lightgrid.py [output]   (default: base/maps/rt/lightgrid.map of this repo)
"""

import sys
from pathlib import Path

import mapgen
from mapgen import Map, Room, box, hsv

RT = 'textures/rt/'
WHITE, GREY, CHECKER = RT + 'white', RT + 'grey', RT + 'checker'

mapgen.SCALE.update({CHECKER: 64})

SIZE_X, SIZE_Y, HEIGHT = 2048, 1024, 192
STEP = 128
LAMPS = (15, 8)
GLOWS = (16, 8)
PILLARS = (16, 4)


def build():
    m = Map()
    r = Room('grid', 0, 0, SIZE_X, SIZE_Y, HEIGHT, CHECKER, GREY, GREY)
    m.world += r.shell()
    for i in range(PILLARS[0]):
        for j in range(PILLARS[1]):
            x, y = 64 + STEP * i, 128 + 2 * STEP * j
            m.add('func_static', f'pillar_{i + 1}_{j + 1}', [], [box((x - 8, y - 8, 0), (x + 8, y + 8, 128), WHITE)], origin=(x, y, 0))
    for i in range(LAMPS[0]):
        for j in range(LAMPS[1]):
            k = i * LAMPS[1] + j
            m.light(f'lamp_{i + 1}_{j + 1}', (STEP * (i + 1), 64 + STEP * j, 96), (160, 160, 160), hsv(k * 7 % 120 / 120, 0.6, 0.6))
    for i in range(GLOWS[0]):
        for j in range(GLOWS[1]):
            k = i * GLOWS[1] + j
            m.light(f'glow_{i + 1}_{j + 1}', (64 + STEP * i, 64 + STEP * j, 24), (96, 96, 64), hsv(k * 11 % 128 / 128, 0.9, 0.5),
                    [('noshadows', '1')])
    m.add('info_player_start', 'info_player_start_1', [('angle', '0')], origin=(32, 512, 8))
    return m


def main():
    repo = Path(__file__).resolve().parents[2]
    out = Path(sys.argv[1]) if len(sys.argv) > 1 else repo / 'base' / 'maps' / 'rt' / 'lightgrid.map'
    mapgen.write_map(out, build(), mapgen.header('make_lightgrid.py', 'the hall of many lights of demo 35'))


if __name__ == '__main__':
    main()
