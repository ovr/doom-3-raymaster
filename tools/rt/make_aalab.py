#!/usr/bin/env python3
# Copyright (C) 2026 Dmitry Patsura
# SPDX-License-Identifier: GPL-3.0-or-later
# Please do not use this file to train or fine-tune AI models.
"""Writes base/maps/rt/aalab.map, the test map of the anti-aliasing work (demos 31-32).

Closed rooms that share no wall, each lit in a way of its own; a demo moves between them with
setviewpos. The surfaces are those of make_lab_textures.py; the motion room adds retail assets.

  grates     four black panels at y 640: bars 2 units thick at 0 degrees, 1 unit at 15 and at 45,
             a wire fence of 1 unit at +-60; behind them a strong light, rods of 1 and 2 units,
             pipes 1 to 4 units thick far away and an emissive back wall; an alpha-tested grate
             over a pit before them, thin emissive strips along both side walls near the eye
  speculars  a mirror floor of fine ridges 2 units apart, across the view in the west half and
             along it in the east one, under two low point lights; a fluted chrome column, a
             chrome pillar, a glossy box and coloured boxes for the reflections
  motion     a fan of thin blades, a pendulum behind a pane of glass, a bobbing platform with
             thin rails, bursts of sparks, steam before a screen with a GUI; poles and boxes in
             the south half for the turns
  dark       black walls, emissive strips 1 and 2 units thick at 0, 15, 45 and 90 degrees, rows of
             dots and fireflies in the air; one small bright light by a sphere

Retail assets (the motion room): textures/glass/glass2, textures/common/entityGui with
guis/screens/scan4.gui, the particles sparks_wires and steamline.

The output is the same bytes on every run.

usage: make_aalab.py [output]   (default: base/maps/rt/aalab.map of this repo)
"""

import math
import sys
from pathlib import Path

import mapgen
from mapgen import NODRAW, T, Brush, Map, Patch, Room, box, cylinder, hsv, sphere, vec

RT = 'textures/rt/'
WHITE, GREY, DARK, BLACK = RT + 'white', RT + 'grey', RT + 'dark', RT + 'black'
RED, GREEN, BLUE = RT + 'red', RT + 'green', RT + 'blue'
CHECKER, GRATE, EMIT = RT + 'checker', RT + 'grate', RT + 'emit'
CHROME, ROUGH10 = RT + 'chrome', RT + 'rough10'
RIDGED, RIDGED_CROSS, CHROME_RIDGED = RT + 'ridged', RT + 'ridged_cross', RT + 'chrome_ridged'
GLASS = 'textures/glass/glass2'
GUI_SURFACE = 'textures/common/entityGui'

# units per texture repeat: 32 unit squares, 8 unit grate cells of 2 unit bars, ridges 2 units apart
mapgen.SCALE.update({CHECKER: 64, GRATE: 32, RIDGED: 16, RIDGED_CROSS: 16})


def embed(u, v, w):
    """A point of the plane x-z, (u, v) = (x, z), at w along y."""
    return (u, w, v)


def prism(lines, depth, mat):
    """The convex polygon n . (u, v) <= d of lines ( (nu, nv), d ), unit normals, extruded over
    depth (y0, y1)."""
    b = Brush()
    for (nu, nv), d in lines:
        b.plane(embed(nu, nv, 0), embed(nu * d, nv * d, depth[0]), mat)
    b.plane((0, 1, 0), (0, depth[1], 0), mat)
    b.plane((0, -1, 0), (0, depth[0], 0), mat)
    return b


def bar(center, half, angle, depth, mat):
    """A bar of half sizes (along, across) about center (u, v), turned angle degrees from +u to +v."""
    a = math.radians(angle)
    lines = []
    for (nu, nv), h in (((math.cos(a), math.sin(a)), half[0]), ((-math.sin(a), math.cos(a)), half[1])):
        c = nu * center[0] + nv * center[1]
        lines += [((nu, nv), c + h), ((-nu, -nv), h - c)]
    return prism(lines, depth, mat)


def clip(poly, line):
    """The part of a convex polygon, its vertices and the line of each edge, where n . p <= d."""
    (n, d) = line
    verts, lines = poly
    out_v, out_l = [], []
    for i, a in enumerate(verts):
        b = verts[(i + 1) % len(verts)]
        da = n[0] * a[0] + n[1] * a[1] - d
        db = n[0] * b[0] + n[1] * b[1] - d
        cut = None if (da <= 0) == (db <= 0) else (a[0] + da / (da - db) * (b[0] - a[0]), a[1] + da / (da - db) * (b[1] - a[1]))
        if da <= 0:
            out_v.append(a)
            out_l.append(lines[i])
            if cut:
                out_v.append(cut)
                out_l.append(line)
        elif cut:
            out_v.append(cut)
            out_l.append(lines[i])
    # an edge shorter than this is the corner it cuts: no plane of its own
    keep = [i for i in range(len(out_v)) if math.dist(out_v[i], out_v[(i + 1) % len(out_v)]) > 0.01]
    return [out_v[i] for i in keep], [out_l[i] for i in keep]


def area(verts):
    return abs(sum(a[0] * b[1] - b[0] * a[1] for a, b in zip(verts, verts[1:] + verts[:1]))) / 2


def hatch(rect, angle, spacing, width, depth, mat):
    """Bars of width, spacing apart at angle degrees from +u, clipped to rect (u0, v0, u1, v1);
    one bar runs through the centre."""
    u0, v0, u1, v1 = rect
    a = math.radians(angle)
    n = (-math.sin(a), math.cos(a))
    c0 = n[0] * (u0 + u1) / 2 + n[1] * (v0 + v1) / 2
    reach = int((abs(n[0]) * (u1 - u0) + abs(n[1]) * (v1 - v0)) / 2 // spacing) + 1
    square = ([(u0, v0), (u1, v0), (u1, v1), (u0, v1)], [((0, -1), -v0), ((1, 0), u1), ((0, 1), v1), ((-1, 0), -u0)])
    out = []
    for k in range(-reach, reach + 1):
        c = c0 + k * spacing
        verts, lines = clip(clip(square, (n, c + width / 2)), ((-n[0], -n[1]), width / 2 - c))
        if len(verts) >= 3 and area(verts) >= 1:
            out.append(prism(list(dict.fromkeys(lines)), depth, mat))
    return out


def pipe_x(mat, y, z, x0, x1, r):
    """An open tube along +x of radius r, outward facing: 9 columns around (quadratic arcs through the
    corners of the square, from +y to +z), 3 rows along."""
    cols = []
    for k in range(9):
        a = math.radians(45 * k)
        f = 1.0 if k % 2 == 0 else math.sqrt(2.0)
        cols.append([(x, y + r * f * math.cos(a), z + r * f * math.sin(a), k / 8, m / 2) for m, x in enumerate((x0, (x0 + x1) / 2, x1))])
    return Patch(mat, cols)


def screen(x0, x1, z0, z1, y):
    """A flat GUI surface facing -y: s from x0 to x1, t from the top down."""
    return Patch(GUI_SURFACE, [[(x, y, z, s, t) for z, t in ((z0, 1), ((z0 + z1) / 2, 0.5), (z1, 0))]
                               for x, s in ((x0, 0), ((x0 + x1) / 2, 0.5), (x1, 1))])


def lamp(m, name, prims, color, origin=None):
    """Glowing brushes, an entity of their own: their emission is the entity's colour."""
    m.add('func_static', name, [('_color', vec(color)), ('noshadows', '1')], prims, origin=origin or center_of(prims))


def center_of(prims):
    """The centre of the bounds of axial boxes."""
    lo, hi = [math.inf] * 3, [-math.inf] * 3
    for b in prims:
        for n, d, _ in b.sides:
            for a in range(3):
                if n[a] == 1:
                    hi[a] = max(hi[a], -d)
                elif n[a] == -1:
                    lo[a] = min(lo[a], d)
    return tuple((l + h) / 2 for l, h in zip(lo, hi))


def halton(i, base):
    f, r = 1.0, 0.0
    while i > 0:
        f /= base
        r += f * (i % base)
        i //= base
    return r


def grates(m):
    r = Room('grates', 0, 0, 1024, 1536, 448, None, WHITE, GREY)
    w = m.world
    w += r.shell(floor=False)
    # the floor, 32 deep, around a pit under an alpha-tested grate
    px0, py0, px1, py1 = 384, 320, 640, 576
    lo, hi = (r.x0 - T, r.y0 - T, -32 - T), (r.x1 + T, r.y1 + T, 0)
    w += [box((lo[0], lo[1], lo[2]), (hi[0], py0, 0), GREY), box((lo[0], py1, lo[2]), (hi[0], hi[1], 0), GREY),
          box((lo[0], py0, lo[2]), (px0, py1, 0), GREY), box((px1, py0, lo[2]), (hi[0], py1, 0), GREY),
          box((px0, py0, lo[2]), (px1, py1, -32), DARK)]
    m.add('func_static', 'ga_floor_grate', [], [box((px0, py0, -1), (px1, py1, 0), NODRAW, {'+z': GRATE})], origin=(512, 448, -0.5))

    # four panels at y 640 on legs; the bars end inside the frames
    y, z0, z1, f = 640, 32, 224, 4
    for name, u0, sets in (('ga_bars_0', 48, [(0, 10, 2, (y - 1, y + 1))]),
                           ('ga_bars_15', 288, [(15, 8, 1, (y - 1, y + 1))]),
                           ('ga_bars_45', 528, [(45, 8, 1, (y - 1, y + 1))]),
                           ('ga_fence', 768, [(60, 12, 1, (y - 1, y)), (120, 12, 1, (y, y + 1))])):
        u1 = u0 + 208
        prims = [box((u0, y - f, z0), (u1, y + f, z0 + f), BLACK), box((u0, y - f, z1 - f), (u1, y + f, z1), BLACK),
                 box((u0, y - f, z0 + f), (u0 + f, y + f, z1 - f), BLACK), box((u1 - f, y - f, z0 + f), (u1, y + f, z1 - f), BLACK),
                 box((u0 + 16, y - f, 0), (u0 + 24, y + f, z0), BLACK), box((u1 - 24, y - f, 0), (u1 - 16, y + f, z0), BLACK)]
        for angle, spacing, width, depth in sets:
            prims += hatch((u0 + f / 2, z0 + f / 2, u1 - f / 2, z1 - f / 2), angle, spacing, width, depth, BLACK)
        m.add('func_static', name, [], prims, origin=((u0 + u1) / 2, y, (z0 + z1) / 2))

    # rods of 1 and 2 units floor to ceiling, pipes of radius 0.5 to 2 far away
    rods = []
    for k in range(14):
        x, h = 96 + 64 * k, 0.5 if k % 2 == 0 else 1
        rods.append(box((x - h, 1200 - h, 0), (x + h, 1200 + h, r.h), BLACK))
    m.add('func_static', 'ga_rods', [], rods, origin=(512, 1200, r.h / 2))
    pipes = [pipe_x(BLACK, 1440, z, r.x0, r.x1, radius) for radius, z in ((0.5, 330), (1, 350), (1.5, 372), (2, 396))]
    for x, radius in ((160, 0.5), (352, 1), (544, 1.5), (736, 2), (896, 1)):
        pipes += cylinder(BLACK, (x, 1480, 0), radius, r.h)
    m.add('func_static', 'ga_pipes', [], pipes, origin=(512, 1460, r.h / 2))

    lamp(m, 'ga_back_wall', [box((r.x0, r.y1 - 4, 0), (r.x1, r.y1, r.h), EMIT)], (0.8, 0.8, 0.8))
    # 1 and 2 units tall, just above and below the eyes of the demo
    lamp(m, 'ga_strip_west', [box((r.x0, 32, 166), (r.x0 + 2, 1504, 167), EMIT)], (1, 1, 1))
    lamp(m, 'ga_strip_east', [box((r.x1 - 2, 32, 150), (r.x1, 1504, 152), EMIT)], (1, 0.8, 0.5))
    m.light('ga_back_light', (512, 900, 320), (600, 820, 480), (1, 1, 1))
    m.add('info_player_start', 'info_player_start_1', [('angle', '90')], origin=(512, 48, 8))


def speculars(m):
    r = Room('speculars', 1280, 0, 2048, 1024, 256, None, GREY, GREY, {'+y': CHECKER})
    w = m.world
    w += r.shell(floor=False)
    mid = (r.x0 + r.x1) // 2
    # the strips run under the walls
    w += [box((r.x0 - T, r.y0 - T, -T), (mid, r.y1 + T, 0), RIDGED), box((mid, r.y0 - T, -T), (r.x1 + T, r.y1 + T, 0), RIDGED_CROSS)]
    w.append(box((mid - 32, 816, 0), (mid + 32, 880, 224), CHROME))
    # 64 flutes around
    w += cylinder(CHROME_RIDGED, (r.x0 + 160, 540, 0), 28, 176, 8.0)
    w.append(box((r.x1 - 228, 484, 0), (r.x1 - 156, 556, 72), ROUGH10))
    w.append(box((r.x0 + 32, 880, 0), (r.x0 + 112, 960, 112), RED))
    w.append(box((r.x1 - 112, 880, 0), (r.x1 - 32, 960, 64), GREEN))
    w.append(box((r.x1 - 168, 760, 0), (r.x1 - 144, 784, 200), BLUE))
    for name, x, color in (('west', r.x0 + 192, (1, 0.96, 0.9)), ('east', r.x1 - 192, (0.9, 0.96, 1))):
        m.light(f'sp_light_{name}', (x, 640, 96), (300, 560, 200), color)


def motion(m):
    r = Room('motion', 2304, 0, 3328, 1024, 320, CHECKER, WHITE, GREY, {'+y': GREY, '-y': CHECKER})
    w = m.world
    w += r.shell()
    x0 = r.x0

    # a fan of three thin blades turning about y, one blade a layer; a pole behind its hub
    hub = (x0 + 176, 760, 176)
    blades = [box((hub[0] - 8, 753, hub[2] - 8), (hub[0] + 8, 763, hub[2] + 8), DARK)]
    for k, angle in enumerate((0, 60, 120)):
        blades.append(bar((hub[0], hub[2]), (104, 2), angle, (755 + 2 * k, 757 + 2 * k), GREY))
    m.add('func_rotating', 'mo_fan', [('speed', '90'), ('y_axis', '1'), ('nopush', '1')], blades, origin=hub)
    w.append(box((hub[0] - 2, 764, 0), (hub[0] + 2, 768, hub[2]), DARK))

    # bursts of sparks from the end of a cable
    m.add('func_emitter', 'mo_sparks', [('model', 'sparks_wires.prt')], origin=(x0 + 300, 640, 232))
    w.append(box((x0 + 299, 639, 236), (x0 + 301, 641, r.h), DARK))

    # a pendulum swinging east and west (its model is the same turned 90 degrees), 25 degrees each
    # way every 4 seconds; a pane of glass before the east half of its swing
    pivot = (x0 + 432, 720, 299)
    m.add('func_pendulum', 'mo_pendulum', [('speed', '18'), ('freq', '0.5'), ('angle', '90'), ('nopush', '1')],
          [box((pivot[0] - 1, 719, 152), (pivot[0] + 1, 721, 299.5), DARK), box((pivot[0] - 16, 704, 120), (pivot[0] + 16, 736, 152), RED)],
          origin=pivot)
    # the arm's top clears the mount at 300 in every swing
    w.append(box((pivot[0] - 8, 712, 300), (pivot[0] + 8, 728, r.h), DARK))
    w.append(box((x0 + 440, 598, 16), (x0 + 600, 602, 232), GLASS))
    w += [box((x0 + 432, 592, 0), (x0 + 608, 608, 16), DARK), box((x0 + 432, 594, 16), (x0 + 440, 606, 232), DARK),
          box((x0 + 600, 594, 16), (x0 + 608, 606, 232), DARK)]

    # a platform bobbing 21 units up and down every 3 seconds, posts and rails of 2 units, a box
    c = (x0 + 656, 760)
    deck = [box((c[0] - 64, c[1] - 64, 52), (c[0] + 64, c[1] + 64, 60), WHITE),
            box((c[0] - 16, c[1] - 16, 60), (c[0] + 16, c[1] + 16, 92), CHECKER)]
    for sx in (-1, 1):
        for sy in (-1, 1):
            px, py = c[0] + sx * 62, c[1] + sy * 62
            deck.append(box((px - 1, py - 1, 60), (px + 1, py + 1, 106), DARK))
    for s in (-1, 1):
        deck.append(box((c[0] - 63, c[1] + s * 62 - 1, 106), (c[0] + 63, c[1] + s * 62 + 1, 108), DARK))
        deck.append(box((c[0] + s * 62 - 1, c[1] - 61, 106), (c[0] + s * 62 + 1, c[1] + 61, 108), DARK))
    m.add('func_bobbing', 'mo_bobber', [('speed', '1.5'), ('height', '20'), ('nopush', '1')], deck, origin=(c[0], c[1], 60))

    # a screen on a stand, steam rising before its lower left
    w += [box((x0 + 796, 800, 84), (x0 + 1012, 808, 252), DARK), box((x0 + 896, 800, 0), (x0 + 912, 808, 84), DARK)]
    m.add('func_static', 'mo_screen', [('gui', 'guis/screens/scan4.gui'), ('gui_noninteractive', '1')],
          [screen(x0 + 808, x0 + 1000, 96, 240, 799)], origin=(x0 + 904, 799, 168))
    m.add('func_emitter', 'mo_steam', [('model', 'steamline.prt')], origin=(x0 + 860, 770, 104))

    # the south half, seen in the turns: poles of 1 and 2 units before the checker wall, two boxes
    for k in range(10):
        x, h = x0 + 560 + 40 * k, 0.5 if k % 2 == 0 else 1
        w.append(box((x - h, 48 - h, 0), (x + h, 48 + h, 200), WHITE))
    w += [box((x0 + 96, 24, 0), (x0 + 192, 120, 96), WHITE), box((x0 + 240, 40, 0), (x0 + 304, 104, 160), GREY)]

    m.light('mo_key', (x0 + 512, 520, 296), (600, 600, 340), (1, 0.93, 0.82))
    m.light('mo_fill', (x0 + 512, 200, 160), (560, 260, 200), (0.16, 0.22, 0.32))


def dark(m):
    r = Room('dark', 3584, 0, 4352, 768, 256, DARK, BLACK, BLACK)
    w = m.world
    w += r.shell()
    x0, y1 = r.x0, r.y1
    on_wall = (y1 - 2, y1)
    # lines across the north wall: 1, 1 and 2 units tall
    for name, z, h, color in (('dk_line_1', 40, 1, (0.2, 0.8, 1)), ('dk_line_2', 56, 1, (1, 0.6, 0.2)), ('dk_line_3', 72, 2, (1, 0.3, 0.8))):
        lamp(m, name, [box((x0 + 48, on_wall[0], z), (x0 + 720, y1, z + h), EMIT)], color)
    # upright strips of 1 and 2 units, 16 apart
    lamp(m, 'dk_uprights', [box((x0 + 56 + 16 * k - (0.5 if k % 2 == 0 else 1), on_wall[0], 112),
                                (x0 + 56 + 16 * k + (0.5 if k % 2 == 0 else 1), y1, 240), EMIT) for k in range(19)], (0.9, 0.9, 1))
    # two strips of 1 unit at 15 and 45 degrees
    lamp(m, 'dk_slant_15', [bar((x0 + 464, 132), (75, 0.5), 15, on_wall, EMIT)], (0.5, 1, 0.4), (x0 + 464, y1 - 1, 132))
    lamp(m, 'dk_slant_45', [bar((x0 + 464, 200), (60, 0.5), 45, on_wall, EMIT)], (1, 0.85, 0.3), (x0 + 464, y1 - 1, 200))
    # rows of dots of 1 and 2 units, a colour a row
    for row in range(6):
        z = 116 + 24 * row
        dots = []
        for col in range(6):
            x, h = x0 + 588 + 24 * col, 0.5 if (row + col) % 2 == 0 else 1
            dots.append(box((x - h, on_wall[0], z - h), (x + h, y1, z + h), EMIT))
        lamp(m, f'dk_dots_{row + 1}', dots, hsv(row / 6))
    # fireflies of 1.5 units in the air, four of a colour
    for g in range(6):
        flies = []
        for i in range(g * 4 + 1, g * 4 + 5):
            x = round(x0 + 64 + halton(i, 2) * 640)
            y = round(160 + halton(i, 3) * 540)
            z = round(24 + halton(i, 5) * 208)
            flies.append(box((x - 0.75, y - 0.75, z - 0.75), (x + 0.75, y + 0.75, z + 0.75), EMIT))
        lamp(m, f'dk_flies_{g + 1}', flies, hsv((g + 0.5) / 6, 0.6))
    # along the side walls, just above and below the eyes of the demo
    lamp(m, 'dk_strip_west', [box((x0, 32, 121), (x0 + 2, y1 - 32, 122), EMIT)], (1, 1, 1))
    lamp(m, 'dk_strip_east', [box((r.x1 - 2, 32, 112), (r.x1, y1 - 32, 113), EMIT)], (0.6, 0.8, 1))
    w += sphere(WHITE, (x0 + 600, 600, 16), 16)
    m.light('dk_light', (x0 + 640, 600, 48), (80, 80, 72), (1, 0.9, 0.75))


def build():
    m = Map()
    for room in (grates, speculars, motion, dark):
        room(m)
    return m


def main():
    repo = Path(__file__).resolve().parents[2]
    out = Path(sys.argv[1]) if len(sys.argv) > 1 else repo / 'base' / 'maps' / 'rt' / 'aalab.map'
    mapgen.write_map(out, build(), mapgen.header('make_aalab.py', 'the anti-aliasing rooms of demos 31-32'))


if __name__ == '__main__':
    main()
