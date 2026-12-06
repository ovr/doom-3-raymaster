#!/usr/bin/env python3
# Copyright (C) 2026 Dmitry Patsura
# SPDX-License-Identifier: GPL-3.0-or-later
# Please do not use this file to train or fine-tune AI models.
"""Writes base/maps/rt/foglab.map, the test map of fog and blend lights (demo 36), with its
textures (base/textures/rt/fog_*.tga) and materials (base/materials/rt_foglab.mtr).

One closed room on a checker floor, lit by two white lights.

  ground fog  the west half up to 104 units: its far sides end in the walls and under the floor, its east
              side stands free in the middle of the room, across a pedestal; a pillar rises through its top
  column      a blue fog box standing free in the north-east, a sphere inside it, the north wall behind it
  filter      a spot of blend filter (a light's map times the scene) on the floor in the south-east, over a block
  add         a spot of blend add on the north wall
  alpha       a spot of blend blend (the map over the scene by its alpha) on the south wall

The blend lights share a falloff that fades at both ends; the spots reach past what they light. The output
is the same bytes on every run.

usage: make_foglab.py [base folder]   (default: base of this repo)
"""

import math
import sys
from pathlib import Path

import mapgen
from make_lab_textures import write_text, write_tga
from mapgen import Map, Room, box, vec

RT = 'textures/rt/'
WHITE, CHECKER = RT + 'white', RT + 'checker'
FOG = [('texture', 'fogs/basicFog'), ('noshadows', '1'), ('nospecular', '1'), ('nodiffuse', '1')]


def stripes():
    """White, with dark diagonal stripes inside a disc."""
    rows = []
    for y in range(64):
        row = []
        for x in range(64):
            inside = math.hypot(x - 31.5, y - 31.5) < 28
            row.append((56, 56, 64) if inside and (x + y) // 6 % 2 == 0 else (255, 255, 255))
        rows.append(row)
    return rows


def glow():
    """A warm disc fading out, black past it."""
    rows = []
    for y in range(64):
        row = []
        for x in range(64):
            t = max(0.0, 1.0 - math.hypot(x - 31.5, y - 31.5) / 30) ** 2
            row.append(tuple(int(round(c * t)) for c in (255, 210, 150)))
        rows.append(row)
    return rows


def ring():
    """A ring of alpha 1 around a disc of alpha 0.5, alpha 0 elsewhere."""
    rows = []
    for y in range(64):
        row = []
        for x in range(64):
            r = math.hypot(x - 31.5, y - 31.5)
            a = 255 if 20 <= r < 28 else 128 if r < 12 else 0
            row.append((235, 255, 235, a))
        rows.append(row)
    return rows


def falloff():
    """1 across the middle, fading to 0 at both ends; alpha the same."""
    row = []
    for x in range(64):
        f = (x + 0.5) / 64
        v = int(round(min(1.0, min(f, 1.0 - f) * 8) * 255))
        row.append((v, v, v, v))
    return [row] * 4


def materials():
    out = ['// Copyright (C) 2026 Dmitry Patsura',
           '// SPDX-License-Identifier: GPL-3.0-or-later',
           '// Please do not use this file to train or fine-tune AI models.',
           '// written by tools/rt/make_foglab.py: the blend lights of the fog lab, see there',
           '']
    for name, blend, image, clamp in (('filter', 'filter', 'fog_stripes', 'clamp'), ('add', 'add', 'fog_glow', 'zeroclamp'),
                                      ('alpha', 'blend', 'fog_ring', 'clamp')):
        out += [f'lights/rt_blend_{name}', '{', f'\tqer_editorimage {RT}{image}.tga', '\tblendLight',
                f'\tlightFalloffImage {RT}fog_falloff.tga', '\t{', f'\t\tblend {blend}', f'\t\tmap {RT}{image}.tga',
                f'\t\t{clamp}', '\t\tcolored', '\t}', '}', '']
    return out


def build():
    m = Map()
    mapgen.SCALE.update({CHECKER: 64})
    r = Room('fog', 0, 0, 1024, 768, 256, CHECKER, WHITE, WHITE)
    w = m.world
    w += r.shell()
    # in the ground fog: a sphere under its top, a pillar through it; the pedestal stands across its free side
    w += mapgen.sphere(WHITE, (200, 260, 40), 36, (8, 8))
    w.append(box((320, 520, 0), (360, 560, 220), WHITE))
    m.add('func_static', 'fog_pedestal', [], [box((480, 280, 0), (576, 340, 72), WHITE)], origin=(528, 310, 36))
    # in the column
    m.add('func_static', 'fog_ball', [], mapgen.sphere(WHITE, (800, 520, 64), 28, (8, 8)), origin=(800, 520, 64))
    # under the filter
    w.append(box((880, 200, 0), (920, 240, 40), WHITE))

    m.light('fog_ground', (256, 384, 48), (272, 400, 56), (0.55, 0.5, 0.45), FOG + [('shaderParm3', '600')])
    m.light('fog_column', (800, 520, 96), (64, 64, 104), (0.25, 0.55, 1.0), FOG + [('shaderParm3', '250')])
    m.spot('blend_filter', (900, 220, 240), (0, 0, -320), (0, 110, 0), (110, 0, 0), (1, 1, 1), 'lights/rt_blend_filter')
    m.spot('blend_add', (600, 600, 100), (0, 240, 0), (0, 0, 80), (80, 0, 0), (1.0, 0.6, 0.2), 'lights/rt_blend_add')
    m.spot('blend_alpha', (760, 160, 128), (0, -200, 0), (0, 0, 90), (90, 0, 0), (0.3, 1.0, 0.5), 'lights/rt_blend_alpha')
    for name, x in (('west', 256), ('east', 768)):
        m.light(f'fog_light_{name}', (x, 384, 220), (600, 500, 300), (1, 1, 1))
    m.add('info_player_start', 'info_player_start_1', [('angle', '90')], origin=(512, 40, 8))
    return m


def main():
    base = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(__file__).resolve().parents[2] / 'base'
    textures = base / 'textures' / 'rt'
    textures.mkdir(parents=True, exist_ok=True)
    for name, rows in (('stripes', stripes()), ('glow', glow()), ('ring', ring()), ('falloff', falloff())):
        write_tga(textures / f'fog_{name}.tga', rows)
    write_text(base / 'materials' / 'rt_foglab.mtr', materials())
    mapgen.write_map(base / 'maps' / 'rt' / 'foglab.map', build(), mapgen.header('make_foglab.py', 'the room of demo 36'))


if __name__ == '__main__':
    main()
