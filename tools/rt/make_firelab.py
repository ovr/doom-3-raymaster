#!/usr/bin/env python3
# Copyright (C) 2026 Dmitry Patsura
# SPDX-License-Identifier: GPL-3.0-or-later
# Please do not use this file to train or fine-tune AI models.
"""Writes base/maps/rt/firelab.map, the test map of the fire and smoke work (demos 35-36), and
its one material of its own (base/materials/rt_firelab.mtr).

Closed rooms that share no wall, each lit in a way of its own; a demo moves between them with
setviewpos. The surfaces are those of make_lab_textures.py. Every flame, smoke and haze is a
func_emitter: PARTICLES below names their particles, ours (make_fire_decls.py) and a few retail ones.

  station       room (x0 y0 x1 y1 h)        camera (setviewpos x y z yaw)   what
  sizes_dark    0 0 1536 768 640            768 80 140 90                   six flames from a candle to a wall of fire
                                            300 240 80 90  (the small three)   before black walls, no light
                                            1100 80 200 90 (the large two)
  sizes_lit     1792 0 3328 768 640         2560 80 140 90                  the same row before white walls under a light
                                            2092 240 80 90 / 2892 80 200 90
  cross         0 1024 768 1536 256         384 1040 100 90                 flames whose quads cut the floor, the north
                                                                            wall and a pole of 4 units, smoke in a corner
  smoke1        1024 1024 1408 1536 384     1216 1064 120 90                a smoke column, no light
  smoke2        1536 1024 1920 1536 384     1728 1064 120 90                under a white light
  smoke3        2048 1024 2432 1536 384     2240 1064 120 90                a blue light from the west side
  smoke4        2560 1024 2944 1536 384     2752 1064 120 90                a fire beside it and nothing else
  lane          0 1792 2048 2432 256        64 2272 80 0     (behind)       the fireball lane along y 2272: floor strips
                                            420 1840 96 90   (side)         of 256 from mirror to rough (x 256..1792), a
                                                                            mirror on the north wall, poles on both
                                                                            sides, a checker target wall at x 2048
  pad           0 2688 1024 3712 384        512 2840 100 90                 an exploding barrel (pad_barrel) at 512 3200
                                                                            among poles, a wall, a sphere and crates
  haze          1280 2688 1792 3328 256     1536 2760 100 90                heat haze at y 3040 before a pole and a
                                                                            checker wall
  fog           2048 2688 2560 3712 256     2304 2728 100 90                a fog light over the room, flames 250, 540
                                                                            and 820 units from the camera
  brazier_dark  2816 2688 3328 3200 256     3072 2752 96 90                 a brazier, dark walls, no light
  brazier_lit   3584 2688 4096 3200 256     3840 2752 96 90                 the same brazier, white walls, a strong light

A flame emitter stands 20 units above its base: the retail flames start that far below their origin.

Retail assets: the particles of PARTICLES, the entities of ENTITIES, the fog material FOG.

The output is the same bytes on every run.

usage: make_firelab.py [base folder]   (default: base of this repo)
"""

import sys
from pathlib import Path

import mapgen
from make_lab_textures import material, stage, write_text
from mapgen import T, Map, Room, bevel_box, box, sphere

# retail particles (their .prt models); the only place that names them
PARTICLES = {
    'FLAME_CANDLE': 'fire_candle',      # ours (tools/rt/make_fire_decls.py): flames 12 units high
    'FLAME_SMALL': 'fire_small',        # 35
    'FLAME_MEDIUM': 'fire_medium',      # 75, smoke and haze from here on
    'FLAME_LARGE': 'fire_large',        # 160
    'FLAME_HUGE': 'fire_huge',          # 320
    'FLAME_WALL': 'fire_wall',          # 700
    'SMOKE': 'fire_smoke',              # ours: puffs of 20 to 62 that the lights around them light (particleLit)
    'BRAZIER': 'fire_medium',
    'HAZE': 'mc1_hotgrate',             # retail: a heat haze quad and thin smoke
    'HAZE_SOFT': 'fire_haze',           # ours: the haze alone, of the program that reads the depth
    'HAZE_FLAME': 'caverns_enginefire',  # retail: a small flame inside its haze
}
# retail entityDefs
ENTITIES = {
    'BARREL': 'moveable_explodingbarrel',
    'CRATE_A': 'moveable_diamondbox',
    'CRATE_B': 'moveable_cartonbox8',
    'CRATE_C': 'moveable_cartonbox4',
}
FOG = 'fogs/basicFog'

RT = 'textures/rt/'
WHITE, GREY, DARK, BLACK = RT + 'white', RT + 'grey', RT + 'dark', RT + 'black'
CHECKER, CHROME = RT + 'checker', RT + 'chrome'
ROUGH = [RT + f'rough{p:02d}' for p in (0, 10, 20, 35, 50, 70)]
COALS = RT + 'firelab_coals'

# units per texture repeat: 32 unit squares
mapgen.SCALE.update({CHECKER: 64})

# the retail flames start this far below their emitter
FLAME_BASE = 20
# the lane: the fireballs fly along this y, the strips start at this x
LANE_Y = 2272
STRIP_X, STRIP_W = 256, 256


def emitter(m, name, particle, origin):
    m.add('func_emitter', name, [('model', PARTICLES[particle] + '.prt')], origin=origin)


def pole(x, y, h, mat=WHITE, half=4):
    return box((x - half, y - half, 0), (x + half, y + half, h), mat)


def sizes(m, name, x0, lit):
    wall = WHITE if lit else BLACK
    r = Room(name, x0, 0, x0 + 1536, 768, 640, CHECKER if lit else DARK, wall, wall)
    w = m.world
    w += r.shell()
    # ( particle, x, the emitter's height over its plinth )
    row = (('FLAME_CANDLE', 128, 2), ('FLAME_SMALL', 288, FLAME_BASE), ('FLAME_MEDIUM', 480, FLAME_BASE),
           ('FLAME_LARGE', 720, FLAME_BASE), ('FLAME_HUGE', 1008, FLAME_BASE), ('FLAME_WALL', 1344, 200))
    for particle, x, up in row:
        w.append(box((x0 + x - 12, 548, 0), (x0 + x + 12, 572, 8), GREY))
        emitter(m, f'{name}_{particle.lower()}', particle, (x0 + x, 560, 8 + up))
    if lit:
        m.light(f'{name}_light', (x0 + 768, 256, 480), (1000, 640, 520), (1, 1, 1))


def cross(m):
    r = Room('cross', 0, 1024, 768, 1536, 256, CHECKER, WHITE, WHITE)
    w = m.world
    w += r.shell()
    # the quads' centres lie under the floor, in the north wall, around a pole of 4 units
    emitter(m, 'cross_floor', 'FLAME_LARGE', (192, 1344, 4))
    emitter(m, 'cross_wall', 'FLAME_LARGE', (352, r.y1 - 8, 40))
    w.append(pole(576, 1344, 200, DARK, half=2))
    emitter(m, 'cross_pole', 'FLAME_LARGE', (576, 1356, 40))
    emitter(m, 'cross_smoke', 'SMOKE', (r.x1 - 68, r.y1 - 36, 24))
    m.light('cross_light', (384, 1200, 208), (480, 400, 300), (1, 1, 1))


def smoke(m):
    for k in range(4):
        x0 = 1024 + 512 * k
        name = f'smoke{k + 1}'
        r = Room(name, x0, 1024, x0 + 384, 1536, 384, CHECKER, GREY, GREY)
        m.world += r.shell()
        m.world.append(pole(x0 + 320, 1408, 160))
        emitter(m, f'{name}_column', 'SMOKE', (x0 + (216 if k == 3 else 192), 1360, 16))
        if k == 1:
            m.light(f'{name}_light', (x0 + 192, 1200, 320), (300, 360, 360), (1, 1, 1))
        elif k == 2:
            m.light(f'{name}_light', (x0 + 40, 1360, 120), (420, 300, 300), (0.2, 0.5, 1))
        elif k == 3:
            emitter(m, f'{name}_fire', 'BRAZIER', (x0 + 120, 1360, FLAME_BASE))


def lane(m):
    r = Room('lane', 0, 1792, 2048, 2432, 256, None, GREY, GREY, {'+x': CHECKER})
    w = m.world
    w += r.shell(floor=False)
    # the floor runs under the walls: checker, six strips from mirror to rough, checker
    edges = [r.x0 - T] + [STRIP_X + STRIP_W * i for i in range(len(ROUGH) + 1)] + [r.x1 + T]
    for lo, hi, mat in zip(edges, edges[1:], [CHECKER] + ROUGH + [CHECKER]):
        w.append(box((lo, r.y0 - T, -T), (hi, r.y1 + T, 0), mat))
    strips_end = STRIP_X + STRIP_W * len(ROUGH)
    w.append(box((STRIP_X, r.y1 - 4, 32), (strips_end, r.y1, 160), DARK, {'-y': CHROME}))
    # poles behind the path, one a strip, and thicker ones before it for the side view
    for i in range(len(ROUGH)):
        w.append(pole(STRIP_X + STRIP_W * i + STRIP_W // 2, LANE_Y + 96, 200))
    for x in (512, 1024, 1536):
        w.append(pole(x, LANE_Y - 128, r.h, DARK, half=6))
    for i, x in enumerate((384, 1024, 1664)):
        m.light(f'lane_light_{i + 1}', (x, 2112, 220), (520, 420, 300), (0.45, 0.45, 0.5))
    m.add('info_player_start', 'info_player_start_1', [('angle', '0')], origin=(64, LANE_Y, 8))


def pad(m):
    r = Room('pad', 0, 2688, 1024, 3712, 384, CHECKER, WHITE, GREY)
    w = m.world
    w += r.shell()
    cx, cy = 512, 3200
    m.add(ENTITIES['BARREL'], 'pad_barrel', [('angle', '0')], origin=(cx, cy, 1))
    w.append(pole(cx - 160, cy + 96, 160))
    w.append(pole(cx + 160, cy - 96, 160, DARK, half=6))
    w.append(box((cx - 224, cy + 192, 0), (cx - 96, cy + 224, 96), WHITE))
    w.append(box((cx + 48, cy + 128, 0), (cx + 240, cy + 320, 2), ROUGH[2]))
    w += sphere(CHROME, (cx + 128, cy + 160, 26), 24, (8, 8))
    for key, name, x, y, angle in (('CRATE_A', 'pad_crate_1', cx - 80, cy - 48, 20), ('CRATE_B', 'pad_crate_2', cx + 88, cy + 48, 60),
                                   ('CRATE_C', 'pad_crate_3', cx - 32, cy + 96, 5)):
        m.add(ENTITIES[key], name, [('angle', str(angle))], origin=(x, y, 4))
    m.light('pad_light', (cx, cy - 100, 320), (640, 640, 420), (1, 1, 1))


def haze(m):
    r = Room('haze', 1280, 2688, 1792, 3328, 256, GREY, WHITE, WHITE, {'+y': CHECKER})
    w = m.world
    w += r.shell()
    w.append(pole(1536, 3232, r.h, DARK, half=6))
    # the haze quad hangs 30 units under its emitter
    emitter(m, 'haze_1', 'HAZE', (1440, 3040, 110))
    emitter(m, 'haze_2', 'HAZE_SOFT', (1536, 3040, 60))
    # a thin pole before our haze: it must stay sharp, the wall behind must swim
    w.append(pole(1536, 2990, 150, DARK, half=3))
    emitter(m, 'haze_flame', 'HAZE_FLAME', (1640, 3040, 80))
    w.append(pole(1640, 3040, 72, GREY))
    m.light('haze_light', (1536, 3000, 220), (360, 420, 300), (1, 1, 1))


def fog(m):
    r = Room('fog', 2048, 2688, 2560, 3712, 256, CHECKER, GREY, GREY)
    m.world += r.shell()
    cx, cy = r.center
    # shaderParm3: the distance at which the fog is opaque
    m.light('fog_volume', (cx, cy, 128), (272, 528, 144), (0.45, 0.45, 0.5), [('texture', FOG), ('shaderParm3', '800')])
    m.light('fog_light', (cx, cy, 220), (300, 560, 300), (0.8, 0.8, 0.8))
    for i, (x, y) in enumerate(((2176, 2976), (2304, 3264), (2432, 3552))):
        emitter(m, f'fog_flame_{i + 1}', 'FLAME_MEDIUM', (x, y, FLAME_BASE))


def brazier(m, name, x0, lit):
    wall = WHITE if lit else DARK
    r = Room(name, x0, 2688, x0 + 512, 3200, 256, CHECKER if lit else DARK, wall, wall)
    w = m.world
    w += r.shell()
    cx, cy = x0 + 256, 3008
    w.append(bevel_box((cx - 24, cy - 24, 0), (cx + 24, cy + 24, 40), 6, DARK))
    w.append(box((cx - 14, cy - 14, 40), (cx + 14, cy + 14, 42), COALS))
    emitter(m, f'{name}_fire', 'BRAZIER', (cx, cy, 48))
    if lit:
        m.light(f'{name}_light', (cx, 2880, 224), (400, 400, 300), (2, 2, 2))
        # mirrors behind the fire and on the floor under it: the rays see the fire's proxy, not its particles
        w.append(box((cx - 120, r.y1 - 4, 16), (cx + 120, r.y1, 200), DARK, {'-y': CHROME}))
        w.append(box((cx - 110, cy - 110, 0), (cx + 110, cy + 110, 1), DARK, {"+z": CHROME}))
    else:
        # a pan that slides across the room (a bobber's reach is 0.64 of height times speed, both ways): the fire's light goes with the
        # emitter bound to it
        px, py = x0 + 256, 3120
        m.add('func_bobbing', f'{name}_pan', [('x_axis', '1'), ('height', '38'), ('speed', '5')],
              prims=[box((px - 12, py - 12, 60), (px + 12, py + 12, 64), DARK)], origin=(px, py, 62))
        m.add('func_emitter', f'{name}_pan_fire', [('model', PARTICLES['FLAME_SMALL'] + '.prt'), ('bind', f'{name}_pan')], origin=(px, py, 68))


def build():
    m = Map()
    sizes(m, 'sizes_dark', 0, False)
    sizes(m, 'sizes_lit', 1792, True)
    for room in (cross, smoke, lane, pad, haze, fog):
        room(m)
    brazier(m, 'brazier_dark', 2816, False)
    brazier(m, 'brazier_lit', 3584, True)
    return m


def materials():
    out = ['// Copyright (C) 2026 Dmitry Patsura',
           '// SPDX-License-Identifier: GPL-3.0-or-later',
           '// Please do not use this file to train or fine-tune AI models.',
           '// written by tools/rt/make_firelab.py: the surface the fire lab adds, see there',
           '']
    # the coals of a brazier: nearly black, glowing orange without an entity colour
    out += material('firelab_coals', stage('diffusemap', 'textures/rt/white.tga', (0.04,) * 3) + stage('add', '_white', (1.0, 0.35, 0.05)))
    return out


def main():
    base = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(__file__).resolve().parents[2] / 'base'
    write_text(base / 'materials' / 'rt_firelab.mtr', materials())
    mapgen.write_map(base / 'maps' / 'rt' / 'firelab.map', build(), mapgen.header('make_firelab.py', 'the fire rooms of demos 35-36'))


if __name__ == '__main__':
    main()
