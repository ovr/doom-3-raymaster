#!/usr/bin/env python3
# Copyright (C) 2026 Dmitry Patsura
# SPDX-License-Identifier: GPL-3.0-or-later
# Please do not use this file to train or fine-tune AI models.
"""Writes base/maps/rt/texlab.map, the lab of texture formats and streaming (demo 45), its materials
(base/materials/rt_texlab.mtr) and the small source images of its usage room (base/textures/rt/texlab_*.tga);
with --images <base folder of a game install>, also the big images of its walls, as .bimage files.

  hall     a corridor 3072 units long, both walls tiled with panels of 128 units, each its own 2048 x 2048
           image; the floor one 4096 image (a repeat per 1024 units) seen at a grazing angle; the west wall
           twelve panels of 4096 images
  usage    a room off the hall: a mirror wall, a glossy floor, panels of the hall's kind on the side walls,
           and a primitive of each usage: a gradient (diffuse), bumps (a normal map), a grate (alpha test),
           noise masks (roughness, metalness, occlusion), a specular map

Every level of a wall image has its own colour (red, orange, yellow, green, cyan, blue, violet, magenta,
greys), under a checker whose cell count tells the panels apart: a frame shows which level the GPU reads.
Those images have no source: the engine takes a .bimage whose source time says "not found" as it is.
They are DXT5 in YCoCg, as the engine stores a diffuse map, and together about 1.4 GB, more than any
texture pool the streaming of plan D is tried with. The output is the same bytes on every run.

usage: make_texlab.py [base folder] [--images <base folder of the install>]
"""

import argparse
import hashlib
import math
import struct
from pathlib import Path

import mapgen
from make_lab_textures import material, num, stage, write_text, write_tga
from mapgen import T, Map, Room, box, hsv

RT = 'textures/rt/'
LAB = RT + 'texlab/'
WHITE, DARK = RT + 'white', RT + 'dark'

PANEL = 128
HALL_X, HALL_Y, HALL_H = 3072, 384, 512
DOOR = (1280, 1536)
ROOM = (1024, HALL_Y + 2 * T, 1792, HALL_Y + 2 * T + 768, 256)
FLOOR_REPEAT = 1024

# sRGB of a level: the colour a frame shows where the GPU reads it
LEVEL_COLORS = (
    (232, 56, 48), (240, 150, 40), (228, 216, 56), (80, 200, 72), (56, 200, 200), (56, 104, 232),
    (152, 80, 224), (224, 80, 184), (208, 208, 208), (136, 136, 136), (80, 80, 80), (40, 40, 40),
)
BIMAGE_MAGIC = int.from_bytes(b'BIM\x0a', 'little')
FILE_NOT_FOUND = -1
TT_2D, FMT_DXT5, CFM_YCOCG_DXT5 = 1, 8, 2
TD_DIFFUSE = 1


def ycocg_block(rgb):
    """A DXT5 block of one colour in the engine's YCoCg layout: Y in alpha, Co in red, Cg in green, scale 1."""
    r, g, b = rgb
    y = round((r + 2 * g + b) / 4)
    co = min(max(round((r - b) / 2 + 128), 0), 255)
    cg = min(max(round((-r + 2 * g - b) / 4 + 128), 0), 255)
    c565 = (round(co * 31 / 255) << 11) | (round(cg * 63 / 255) << 5)
    return bytes((y, y, 0, 0, 0, 0, 0, 0)) + struct.pack('<HHI', c565, c565, 0)


def level_bytes(size, level, cells, shade):
    """One level of a size x size image: the level's colour under a checker of cells x cells; a cell under a
    block (4 texels) is its average."""
    w = max(size >> level, 4)
    blocks = w // 4
    colour = LEVEL_COLORS[min(level, len(LEVEL_COLORS) - 1)]
    light = ycocg_block(colour)
    dark = ycocg_block(tuple(round(c * shade) for c in colour))
    cell = w / cells
    if cell < 4:
        mid = ycocg_block(tuple(round(c * (1 + shade) / 2) for c in colour))
        return mid * (blocks * blocks)
    per = int(cell) // 4
    rows = []
    for parity in (0, 1):
        row = bytearray()
        for bx in range(blocks):
            row += light if ((bx // per) + parity) % 2 == 0 else dark
        rows.append(bytes(row))
    return b''.join(rows[(by // per) % 2] for by in range(blocks))


def bimage(size, cells, shade):
    levels = int(math.log2(size)) - 1
    out = [struct.pack('>qiiiiiii', FILE_NOT_FOUND, BIMAGE_MAGIC, TT_2D, FMT_DXT5, CFM_YCOCG_DXT5, size, size, levels)]
    for level in range(levels):
        data = level_bytes(size, level, cells, shade)
        w = size >> level
        out.append(struct.pack('>iiiii', level, 0, w, w, len(data)))
        out.append(data)
    return b''.join(out)


def generated_name(image):
    """generated/images/<image>#__<usage><cube>.bimage, as idImage::GetGeneratedName and idBinaryImage name it."""
    return f'generated/images/{image}#__{TD_DIFFUSE:02d}00.bimage'


class Images:
    """The wall images: name, size, checker cells and the shade of the dark cells."""

    def __init__(self):
        self.list = []

    def add(self, size):
        i = len(self.list)
        name = f'{LAB}{"p" if size == 2048 else "q"}{i:03d}'
        self.list.append((name, size, 8 + 4 * (i % 4), 0.55 + 0.05 * (i % 5)))
        return name

    def write(self, base):
        stamp_path = base / 'generated' / 'images' / RT / 'texlab' / 'stamp.txt'
        stamp = hashlib.sha256(repr((self.list, Path(__file__).read_bytes())).encode()).hexdigest()
        if stamp_path.exists() and stamp_path.read_text() == stamp:
            print(f'{len(self.list)} images in {stamp_path.parent} are current')
            return
        total = 0
        for name, size, cells, shade in self.list:
            path = base / generated_name(name)
            path.parent.mkdir(parents=True, exist_ok=True)
            data = bimage(size, cells, shade)
            path.write_bytes(data)
            total += len(data)
        stamp_path.write_text(stamp)
        print(f'wrote {len(self.list)} images, {total / 2 ** 20:.0f} MB, to {stamp_path.parent}')


# the sources of the usage room, 256 x 256
SRC = 256


def gradient():
    """A hue ramp across, a luminance ramp down: banding and colour bleeding show first here."""
    rows = []
    for y in range(SRC):
        v = 0.15 + 0.85 * y / (SRC - 1)
        rows.append([tuple(round(c * 255) for c in hsv(x / SRC, 0.8, v)) for x in range(SRC)])
    return rows


def bumps():
    """A normal map of 8 x 8 hemispherical bumps."""
    rows = []
    cell = SRC // 8
    for y in range(SRC):
        row = []
        for x in range(SRC):
            dx = (x % cell + 0.5) / cell * 2 - 1
            dy = (y % cell + 0.5) / cell * 2 - 1
            d2 = dx * dx + dy * dy
            if d2 < 0.81:
                z = math.sqrt(1 - d2)
                n = (dx, -dy, z)
            else:
                n = (0.0, 0.0, 1.0)
            length = math.sqrt(sum(c * c for c in n))
            row.append(tuple(round((c / length * 0.5 + 0.5) * 255) for c in n))
        rows.append(row)
    return rows


def grate():
    """Round holes in a plate, the alpha anti-aliased over two texels: the edge of an alpha test."""
    rows = []
    cell = SRC // 8
    for y in range(SRC):
        row = []
        for x in range(SRC):
            dx = x % cell + 0.5 - cell / 2
            dy = y % cell + 0.5 - cell / 2
            a = min(max((math.sqrt(dx * dx + dy * dy) - cell * 0.32) / 2 + 0.5, 0.0), 1.0)
            row.append((180, 170, 150, round(a * 255)))
        rows.append(row)
    return rows


def rings():
    """A mask of soft rings, from 0 to 1: a roughness, metalness or occlusion that is not flat."""
    rows = []
    for y in range(SRC):
        row = []
        for x in range(SRC):
            r = math.hypot(x + 0.5 - SRC / 2, y + 0.5 - SRC / 2) / (SRC / 2)
            level = round((0.5 + 0.5 * math.cos(r * math.pi * 6)) * 255)
            row.append((level, level, level))
        rows.append(row)
    return rows


def speckle():
    """A specular map of fine stripes in two colours."""
    rows = []
    for y in range(SRC):
        row = []
        for x in range(SRC):
            t = 0.5 + 0.5 * math.sin((x + y) * math.pi / 8)
            row.append(tuple(round((a + (b - a) * t) * 255) for a, b in zip((0.9, 0.7, 0.3), (0.3, 0.5, 0.9))))
        rows.append(row)
    return rows


def materials(images):
    out = ['// Copyright (C) 2026 Dmitry Patsura',
           '// SPDX-License-Identifier: GPL-3.0-or-later',
           '// Please do not use this file to train or fine-tune AI models.',
           '// written by tools/rt/make_texlab.py: the surfaces of the lab of texture formats and streaming, see there',
           '']
    for name, _, _, _ in images.list:
        out += [name, '{', f'\tqer_editorimage {RT}white.tga', f'\tdiffusemap {name}', '}', '']
    white_map = RT + 'white.tga'
    out += material('texlab_gradient', [f'\tdiffusemap {RT}texlab_gradient.tga'], editor=RT + 'texlab_gradient.tga')
    out += material('texlab_bumps', [f'\tbumpmap {RT}texlab_bumps_local.tga'] + stage('diffusemap', white_map, (0.2,) * 3)
                    + stage('specularmap', '_white', (0.9, 0.9, 0.9)), editor=RT + 'texlab_bumps_local.tga')
    out += material('texlab_grate', stage('diffusemap', RT + 'texlab_grate.tga', extra=['alphaTest 0.5']), ['twoSided'],
                    editor=RT + 'texlab_grate.tga')
    out += material('texlab_masks', stage('diffusemap', white_map, (0.8, 0.62, 0.3)) + stage('specularmap', '_white', (1.0, 1.0, 1.0)),
                    [f'roughnessmap {RT}texlab_rings.tga', f'metalnessmap {RT}texlab_rings.tga', f'aomap {RT}texlab_rings.tga'],
                    editor=RT + 'texlab_rings.tga')
    out += material('texlab_specular', stage('diffusemap', white_map, (0.1,) * 3) + [f'\tspecularmap {RT}texlab_speckle.tga'],
                    editor=RT + 'texlab_speckle.tga')
    return out


def panel(face_axis, sign, plane, u0, z0, mat):
    """A panel of PANEL units, 4 thick, on the wall at plane; its face looks along sign of face_axis."""
    lo, hi = [0, 0, z0], [0, 0, z0 + PANEL]
    a = 1 - face_axis
    lo[a], hi[a] = u0, u0 + PANEL
    if sign > 0:
        lo[face_axis], hi[face_axis] = plane, plane + 4
    else:
        lo[face_axis], hi[face_axis] = plane - 4, plane
    side = ('+' if sign > 0 else '-') + 'xy'[face_axis]
    mapgen.SCALE[mat] = PANEL
    return box(tuple(lo), tuple(hi), DARK, {side: mat})


def build(images):
    m = Map()
    w = m.world
    floor = images.add(4096)
    mapgen.SCALE[floor] = FLOOR_REPEAT
    hall = Room('hall', 0, 0, HALL_X, HALL_Y, HALL_H, floor, DARK, DARK)
    x0, y0, x1, y1, h = ROOM
    room = Room('usage', x0, y0, x1, y1, h, RT + 'rough00', WHITE, DARK, {'+y': RT + 'chrome'})
    w.append(mapgen.connect(hall, room, 1, *DOOR))
    w += hall.shell()
    w += room.shell()
    # the hall's walls, south then north, west to east and bottom to top; none in front of the door
    for face, sign, plane in ((1, 1, 0), (1, -1, HALL_Y)):
        for u in range(0, HALL_X, PANEL):
            for z in range(0, HALL_H, PANEL):
                if sign < 0 and DOOR[0] <= u < DOOR[1] and z < mapgen.DOOR_H:
                    continue
                w.append(panel(face, sign, plane, u, z, images.add(2048)))
    # the west wall: 4096 images
    for u in range(0, HALL_Y, PANEL):
        for z in range(0, HALL_H, PANEL):
            w.append(panel(0, 1, 0, u, z, images.add(4096)))
    # the usage room's side walls: images of the hall's kind, which the mirror shows
    for face, sign, plane in ((0, 1, x0), (0, -1, x1)):
        for u in range(y0 + 256, y1, PANEL * 2):
            w.append(panel(face, sign, plane, u, 64, images.add(2048)))
    cx = (x0 + x1) / 2
    w += mapgen.sphere(RT + 'texlab_gradient', (cx - 240, y0 + 320, 64), 56, (8, 8))
    w += mapgen.sphere(RT + 'texlab_bumps', (cx - 80, y0 + 320, 64), 56, (8, 8))
    w += mapgen.sphere(RT + 'texlab_masks', (cx + 80, y0 + 320, 64), 56, (8, 8))
    w += mapgen.sphere(RT + 'texlab_specular', (cx + 240, y0 + 320, 64), 56, (8, 8))
    mapgen.SCALE[RT + 'texlab_grate'] = 64
    mapgen.SCALE[RT + 'texlab_gradient'] = 256
    w.append(box((cx - 128, y0 + 520, 16), (cx + 128, y0 + 522, 208), RT + 'texlab_grate'))
    w.append(box((x0 + 16, y0 + 560, 0), (x0 + 272, y0 + 816 - 64, 2), RT + 'texlab_gradient'))
    for i in range(6):
        m.light(f'texlab_hall_{i + 1}', (256 + 512 * i, HALL_Y / 2, 448), (420, 320, 480), hsv(i / 6, 0.15))
    m.light('texlab_room', (cx, (y0 + y1) / 2, 224), (480, 480, 300))
    m.add('info_player_start', 'info_player_start_1', [('angle', '0')], origin=(64, HALL_Y / 2, 8))
    return m


def main():
    parser = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    parser.add_argument('base', nargs='?', type=Path, default=Path(__file__).resolve().parents[2] / 'base')
    parser.add_argument('--images', type=Path, help='the base folder of a game install: writes the wall images there')
    args = parser.parse_args()
    images = Images()
    m = build(images)
    if args.images:
        images.write(args.images)
        return
    textures = args.base / 'textures' / 'rt'
    textures.mkdir(parents=True, exist_ok=True)
    write_tga(textures / 'texlab_gradient.tga', gradient())
    write_tga(textures / 'texlab_bumps_local.tga', bumps())
    write_tga(textures / 'texlab_grate.tga', grate())
    write_tga(textures / 'texlab_rings.tga', rings())
    write_tga(textures / 'texlab_speckle.tga', speckle())
    write_text(args.base / 'materials' / 'rt_texlab.mtr', materials(images))
    mapgen.write_map(args.base / 'maps' / 'rt' / 'texlab.map', m, mapgen.header('make_texlab.py', 'the lab of demo 45'))


if __name__ == '__main__':
    main()
