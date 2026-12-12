#!/usr/bin/env python3
# Copyright (C) 2026 Dmitry Patsura
# SPDX-License-Identifier: GPL-3.0-or-later
# Please do not use this file to train or fine-tune AI models.
"""Writes base/maps/rt/entlab_4k.map, a hall of many entities (demo 46_entlab), and its larger variants.

One room, so every entity is in one area. An aisle runs along its -y wall from the player start; the
kinds stand beside it in bands along +x, each a regular grid:

  static     func_static with a retail model, 8 models in turn: one collision model per model
  brush      func_static of one brush, a pillar: a render model and a collision model each
  mover      of one brush each, in turn func_rotating, func_bobbing, func_pendulum and func_mover (which
             only moves by script): they push what touches them
  moveable   retail crates, barrels and a computer that drop to the floor and come to rest
  monster    a pen behind a low wall at the far end, retail monsters in turn; the map has no AAS file,
             so they stand where they are
  light      point lights without shadows on a grid of their own over the whole hall

--total entities are split among the kinds by --mix (static, brush, light, mover, moveable, monster);
the monsters are at most --max-monsters, what they give up goes to the static models. A kind can also
be set outright (--static 6000 --brush 0 ...); then --total and --mix do not count for it. The player
start comes on top. --seed turns the models and sizes, never the places.

The floor and walls are the materials of make_lab_textures.py. The output is the same bytes on every run.

usage: make_entlab.py                                      base/maps/rt/entlab_4k.map, 3800 entities
       make_entlab.py --name entlab_20k --total 20000      the large one, not kept in the repo
       make_entlab.py --name x --out <dir> --total 0 --light 5000
"""

import argparse
import math
import random
from pathlib import Path

import mapgen
from mapgen import Map, Room, box, hsv

RT = 'textures/rt/'
WHITE, GREY, CHECKER = RT + 'white', RT + 'grey', RT + 'checker'

mapgen.SCALE.update({CHECKER: 64})

KINDS = ('static', 'brush', 'light', 'mover', 'moveable', 'monster')
MIX = (1400, 800, 600, 300, 400, 300)
# the bands along +x and the distance between two entities of each
BANDS = (('static', 96), ('brush', 64), ('mover', 96), ('moveable', 64), ('monster', 96))
HEIGHT = 256
AISLE = 128     # free along the -y wall
MARGIN = 32
GAP = 64        # between two bands
PEN_WALL = 96

STATIC_MODELS = ('models/mapobjects/cpu/comrack.lwo', 'models/mapobjects/cpu/boxmonitor1.lwo',
                 'models/mapobjects/lab/compcart/compcart.lwo', 'models/mapobjects/shelf/shelf.lwo',
                 'models/mapobjects/filler/cola1.lwo', 'models/mapobjects/kiosk/infokiosk2.lwo',
                 'models/mapobjects/cpu/cpudesk1.lwo', 'models/mapobjects/cpu/heater.lwo')
MOVERS = ('func_rotating', 'func_bobbing', 'func_pendulum', 'func_mover')
MOVEABLES = ('moveable_metalbox1', 'moveable_diamondbox', 'moveable_cartonbox2', 'moveable_cartonbox6',
             'moveable_cartonbox8', 'moveable_explodingbarrel', 'moveable_pc1')
MONSTERS = ('monster_demon_imp', 'monster_zombie_fat', 'monster_demon_pinky', 'monster_demon_maggot',
            'monster_zombie_commando', 'monster_demon_trite', 'monster_demon_hellknight')


def counts_of(args):
    """The entities of each kind: --total by --mix, the monsters capped, then what was set outright."""
    weights = [float(w) for w in args.mix.split(',')]
    assert len(weights) == len(KINDS), '--mix takes six numbers'
    counts = {k: int(args.total * w / sum(weights)) for k, w in zip(KINDS, weights)}
    counts['monster'] = min(counts['monster'], args.max_monsters)
    # the cap and the rounding leave a rest: to the kinds in turn, by the same weights
    rest = args.total - sum(counts.values())
    spread = [w for k, w in zip(KINDS, weights) if k != 'monster']
    names = [k for k in KINDS if k != 'monster']
    if rest > 0 and sum(spread) > 0:
        for k, w in zip(names, spread):
            counts[k] += int(rest * w / sum(spread))
        counts['static' if weights[0] > 0 else max(names, key=lambda k: counts[k])] += args.total - sum(counts.values())
    for k in KINDS:
        if getattr(args, k) is not None:
            counts[k] = getattr(args, k)
    return counts


def build(counts, seed):
    rng = random.Random(seed)
    area = sum(counts[k] * pitch * pitch for k, pitch in BANDS)
    # the lights alone need room too: 128 units between two of them
    area = max(area, counts['light'] * 128 * 128)
    size_y = min(max(1024, 64 * math.ceil(math.sqrt(area) / 64)), 8192)

    # the bands: (kind, pitch, x of the first row, rows, columns)
    bands = []
    x = MARGIN + GAP
    for kind, pitch in BANDS:
        n = counts[kind]
        if n == 0:
            continue
        columns = (size_y - AISLE - 2 * MARGIN) // pitch
        rows = math.ceil(n / columns)
        if kind == 'monster':
            x += GAP
        bands.append((kind, pitch, x, rows, columns))
        x += rows * pitch + GAP
    size_x = max(1024, 64 * math.ceil(x / 64))

    m = Map()
    r = Room('entlab', 0, 0, size_x, size_y, HEIGHT, CHECKER, GREY, GREY)
    m.world += r.shell()

    def cells(kind):
        for band_kind, pitch, x0, rows, columns in bands:
            if band_kind == kind:
                for k in range(counts[kind]):
                    yield k, x0 + pitch // 2 + pitch * (k // columns), AISLE + MARGIN + pitch // 2 + pitch * (k % columns)

    for k, x, y in cells('static'):
        m.add('func_static', f'static_{k + 1}', [('model', STATIC_MODELS[k % len(STATIC_MODELS)]), ('angle', str(90 * rng.randrange(4)))],
              origin=(x, y, 0))
    for k, x, y in cells('brush'):
        half, top = 8 + 4 * rng.randrange(4), 48 + 16 * rng.randrange(5)
        m.add('func_static', f'brush_{k + 1}', [], [box((x - half, y - half, 0), (x + half, y + half, top), WHITE)], origin=(x, y, 0))
    for k, x, y in cells('mover'):
        kind = MOVERS[k % len(MOVERS)]
        keys = {'func_rotating': [('speed', str(20 + 10 * rng.randrange(8)))],
                'func_bobbing': [('speed', str(2 + rng.randrange(3))), ('height', str(16 + 8 * rng.randrange(3)))],
                'func_pendulum': [('speed', str(10 + 5 * rng.randrange(4))), ('freq', '0.5'), ('angle', '90')],
                'func_mover': []}[kind]
        if kind == 'func_pendulum':
            prims, origin = [box((x - 4, y - 4, 40), (x + 4, y + 4, 136), WHITE)], (x, y, 136)
        else:
            prims, origin = [box((x - 28, y - 12, 56), (x + 28, y + 12, 64), WHITE)], (x, y, 60)
        m.add(kind, f'mover_{k + 1}', keys, prims, origin=origin)
    for k, x, y in cells('moveable'):
        m.add(MOVEABLES[k % len(MOVEABLES)], f'moveable_{k + 1}', [('angle', str(45 * rng.randrange(8)))], origin=(x, y, 40))
    for k, x, y in cells('monster'):
        m.add(MONSTERS[k % len(MONSTERS)], f'monster_{k + 1}', [('angle', '180')], origin=(x, y, 8))

    # the pen: the hall's walls on two sides, a low wall toward the hall and toward the aisle
    for kind, pitch, x0, rows, columns in bands:
        if kind == 'monster':
            m.world.append(box((x0 - 48, AISLE, 0), (x0 - 32, size_y, PEN_WALL), GREY))
            m.world.append(box((x0 - 48, AISLE - 16, 0), (size_x, AISLE, PEN_WALL), GREY))

    n = counts['light']
    if n:
        columns = max(1, round(math.sqrt(n * size_y / size_x)))
        rows = math.ceil(n / columns)
        step_x, step_y = size_x / rows, size_y / columns
        radius = round(max(96, 1.5 * max(step_x, step_y)))
        for k in range(n):
            origin = (round((k // columns + 0.5) * step_x, 1), round((k % columns + 0.5) * step_y, 1), 176)
            m.light(f'light_{k + 1}', origin, (radius, radius, 256), hsv(k * 7 % 96 / 96, 0.25, 0.5), [('noshadows', '1')])

    m.add('info_player_start', 'info_player_start_1', [('angle', '0')], origin=(48, AISLE // 2, 8))
    return m, (size_x, size_y)


def main():
    repo = Path(__file__).resolve().parents[2]
    p = argparse.ArgumentParser(description='the hall of many entities and its variants')
    p.add_argument('--name', default='entlab_4k', help='the map is <out>/<name>.map')
    p.add_argument('--out', type=Path, default=repo / 'base' / 'maps' / 'rt', help='the folder to write into')
    p.add_argument('--total', type=int, default=3800, help='entities, without the player start')
    p.add_argument('--mix', default=','.join(str(w) for w in MIX), help='weights of ' + ', '.join(KINDS))
    p.add_argument('--max-monsters', type=int, default=300)
    p.add_argument('--seed', type=int, default=1)
    for k in KINDS:
        p.add_argument('--' + k, type=int, default=None, help=f'exactly so many of the kind {k}')
    args = p.parse_args()
    counts = counts_of(args)
    m, size = build(counts, args.seed)
    what = ', '.join(f'{counts[k]} {k}' for k in KINDS)
    mapgen.write_map(args.out / (args.name + '.map'), m, mapgen.header('make_entlab.py', f'the hall of many entities: {what}'))
    print(f'{sum(counts.values())} entities and the player start: {what}; the hall is {size[0]} by {size[1]}')


if __name__ == '__main__':
    main()
