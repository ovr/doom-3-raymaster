#!/usr/bin/env python3
# Copyright (C) 2026 Dmitry Patsura
# SPDX-License-Identifier: GPL-3.0-or-later
# Please do not use this file to train or fine-tune AI models.
"""Writes base/maps/rt/bouncelab.map, the test map of the irradiance cache (demo 45): the places
where one bounce of indirect light is not enough.

Closed rooms far apart on one row, sharing no wall and no doorway unless said so; a demo moves
between them with setviewpos. The surfaces are the lab materials of make_lab_textures.py and a few
retail translucent ones.

  corridor     a lit room (one light of size 8 whose volume stays inside it) and a white corridor
               of 128 x 176 leaving it in an S: three legs of 384 with two 90 degree turns, then a
               dead-end room. One bounce lights the first leg, the second leg and the dead end
               need two and three
  cornell      a white room with a red (-x) and a green (+x) wall, one spot onto the floor; a box,
               a tall turned box, a sphere and a cylinder in white, a chrome and a gold sphere
  mirror       its light hides behind a low baffle and washes the -x wall: the room is lit by
               bounce. A floor of white, a chrome strip, rough10 and rough20, a wall mirror, white
               and red objects
  leak         a bright and a dark room parted by one wall 8 units thick, the same box and sphere
               in both; nothing may light the dark room
  translucent  a bright and a dim room joined by a doorway, each with retail smoke behind a glass
               pane and a scorch decal on the wall behind it

Retail assets: the particle comm_ceiling_smoke (alpha blended dust of comm1, cpu, delta2a),
textures/glass/glass2 and textures/decals/scorch.

The output is the same bytes on every run.

usage: make_bouncelab.py [output]   (default: base/maps/rt/bouncelab.map of this repo)
"""

import sys
from pathlib import Path

import mapgen
from mapgen import NODRAW, T, Map, Room, box, connect, turned_box

RT = 'textures/rt/'
WHITE, RED, GREEN, DARK = RT + 'white', RT + 'red', RT + 'green', RT + 'dark'
CHROME, GOLD = RT + 'chrome', RT + 'gold'
ROUGH10, ROUGH20 = RT + 'rough10', RT + 'rough20'
GLASS = 'textures/glass/glass2'
SCORCH = 'textures/decals/scorch'
SMOKE = 'comm_ceiling_smoke.prt'

# one scorch per decal: the decals lie on multiples of 96
mapgen.SCALE.update({SCORCH: 96})

CORRIDOR_H = 176


def sphere(mat, center, r):
    """32 steps around: a reflection shows every facet."""
    return mapgen.sphere(mat, center, r, (8, 8))


def corridor(m):
    lit = Room('c_lit', 0, 0, 384, 384, 256, WHITE, WHITE, WHITE)
    leg1 = Room('c_leg1', 416, 128, 800, 256, CORRIDOR_H, WHITE, WHITE, WHITE)
    leg2 = Room('c_leg2', 672, 288, 800, 672, CORRIDOR_H, WHITE, WHITE, WHITE)
    leg3 = Room('c_leg3', 832, 544, 1216, 672, CORRIDOR_H, WHITE, WHITE, WHITE)
    dead = Room('c_dead', 1248, 480, 1504, 736, CORRIDOR_H, WHITE, WHITE, WHITE)
    portals = [connect(lit, leg1, 0, 128, 256), connect(leg1, leg2, 1, 672, 800),
               connect(leg2, leg3, 0, 544, 672), connect(leg3, dead, 0, 544, 672)]
    w = m.world
    for r in (lit, leg1, leg2, leg3, dead):
        w += r.shell()
    w += portals
    # the volume ends 72 units before the doorway
    m.light('c_lit_light', (160, 192, 200), (152, 184, 240), (1, 1, 1), [('light_size', '8')])
    w.append(box((48, 48, 0), (112, 112, 64), WHITE))
    w.append(box((1408, 640, 0), (1472, 704, 64), WHITE))
    w += sphere(WHITE, (1440, 544, 32), 32)
    m.add('info_player_start', 'info_player_start_1', [('angle', '0')], origin=(96, 192, 8))


def cornell(m):
    r = Room('cornell', 2048, 0, 2560, 512, 320, WHITE, WHITE, WHITE, {'-x': RED, '+x': GREEN})
    cx, cy = (r.x0 + r.x1) // 2, (r.y0 + r.y1) // 2
    w = m.world
    w += r.shell()
    w.append(box((cx - 122, cy - 102, 0), (cx - 58, cy - 38, 64), WHITE))
    w.append(turned_box((cx - 90, cy + 80), (24, 24), (0, 176), 20, WHITE))
    w += sphere(WHITE, (cx + 20, cy + 100, 32), 32)
    w += mapgen.cylinder(WHITE, (cx + 100, cy + 60, 0), 24, 96)
    w += sphere(CHROME, (cx + 90, cy - 60, 28), 28)
    w += sphere(GOLD, (cx + 10, cy - 100, 28), 28)
    # a disc of 300 units on the floor, as in lightlab's bounce room: no wall is lit directly
    m.spot('cornell_spot', (cx, cy, 304), (0, 0, -400), (0, 197, 0), (197, 0, 0), (1, 1, 1))


def mirror(m):
    r = Room('mirror', 3072, 0, 3840, 512, 256, None, WHITE, WHITE)
    x0, y0, x1, y1 = r.x0, r.y0, r.x1, r.y1
    w = m.world
    w += r.shell(floor=False)
    # floor strips across the room, running under the walls
    edges = [x0 - T, x0 + 320, x0 + 448, x0 + 608, x1 + T]
    for (lo, hi), mat in zip(zip(edges, edges[1:]), (WHITE, CHROME, ROUGH10, ROUGH20)):
        w.append(box((lo, y0 - T, -T), (hi, y1 + T, 0), mat))
    # the baffle spans the room; the light's volume ends at its face, so only bounce passes it
    w.append(box((x0 + 96, y0, 0), (x0 + 112, y1, 136), WHITE))
    m.light('mirror_light', (x0 + 40, 256, 100), (72, 256, 240), (1, 0.95, 0.85))
    w.append(box((x1 - 4, y0 + 128, 32), (x1, y1 - 128, 208), DARK, {'-x': CHROME}))
    w.append(box((x0 + 228, 96, 0), (x0 + 292, 160, 64), WHITE))
    w.append(box((x0 + 348, 380, 0), (x0 + 396, 428, 144), RED))
    w += sphere(WHITE, (x0 + 528, 120, 32), 32)
    w += sphere(RED, (x0 + 668, 380, 28), 28)


def leak(m):
    # one shell for both rooms; the divider is the only wall between them
    r = Room('leak', 4352, 0, 5128, 384, 256, WHITE, WHITE, WHITE)
    w = m.world
    w += r.shell()
    w.append(box((4736, 0, 0), (4744, 384, 256), WHITE))
    for x0 in (4352, 4744):
        w.append(box((x0 + 224, 96, 0), (x0 + 288, 160, 64), WHITE))
        w += sphere(WHITE, (x0 + 256, 272, 32), 32)
    m.light('leak_bright_light', (4544, 192, 200), (176, 176, 240), (1, 1, 1))
    # the map compiler keeps only the rooms an entity stands in
    m.add('target_null', 'leak_dark_anchor', origin=(4936, 192, 128))


def translucent_room(m, name, x0, x1, light_color):
    cx = (x0 + x1) // 2
    w = m.world
    w.append(box((cx - 96, 300, 0), (cx + 96, 304, 176), GLASS))
    w.append(box((cx - 64, 510, 96), (cx + 32, 512, 192), NODRAW, {'-y': SCORCH}))
    w += sphere(WHITE, (x0 + 64, 420, 24), 24)
    m.add('func_emitter', f'{name}_smoke', [('model', SMOKE)], origin=(cx, 400, 64))
    m.light(f'{name}_light', (cx, 256, 208), ((x1 - x0) // 2 - 16, 240, 240), light_color)


def translucent(m):
    bright = Room('tr_bright', 5632, 0, 6016, 512, 256, WHITE, WHITE, WHITE)
    dim = Room('tr_dim', 6048, 0, 6560, 512, 256, WHITE, WHITE, WHITE)
    portal = connect(bright, dim, 0, 64, 192)
    m.world.extend(bright.shell() + dim.shell() + [portal])
    translucent_room(m, 'tr_bright', bright.x0, bright.x1, (1, 1, 1))
    translucent_room(m, 'tr_dim', dim.x0, dim.x1, (0.15, 0.15, 0.18))


def build():
    m = Map()
    for room in (corridor, cornell, mirror, leak, translucent):
        room(m)
    return m


def main():
    repo = Path(__file__).resolve().parents[2]
    out = Path(sys.argv[1]) if len(sys.argv) > 1 else repo / 'base' / 'maps' / 'rt' / 'bouncelab.map'
    mapgen.write_map(out, build(), mapgen.header('make_bouncelab.py', 'the bounce rooms of demo 45'))


if __name__ == '__main__':
    main()
