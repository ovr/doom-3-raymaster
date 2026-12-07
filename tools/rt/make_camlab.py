#!/usr/bin/env python3
# Copyright (C) 2026 Dmitry Patsura
# SPDX-License-Identifier: GPL-3.0-or-later
# Please do not use this file to train or fine-tune AI models.
"""Writes base/maps/rt/camlab.map, two sealed rooms that share no portal (demo _xh_rt_camera), with the
material of its monitor (base/materials/rt_camlab.mtr).

  watch  the room of the player, a monitor on its east wall shows what the camera sees
  seen   the camera's room, far from the view's areas: one lamp that casts shadows, a pillar, a sphere
         and a bar turning on a post, so the shadows on the monitor move

The camera's area is not connected to the view's, so its view gathers a scene of its own for the traced
shadows. The retail game's shaderDemos/remoteCamera draws black in BFG: its glass stage filters by
textures/sfx/monitor_glass, which BFG does not ship. The output is the same bytes on every run.

usage: make_camlab.py [base folder]   (default: base of this repo)
"""

import math
import sys
from pathlib import Path

import mapgen
from make_lab_textures import write_text
from mapgen import Map, Room, box, vec

RT = 'textures/rt/'
WHITE, GREY, DARK, RED, BLUE, CHECKER = RT + 'white', RT + 'grey', RT + 'dark', RT + 'red', RT + 'blue', RT + 'checker'
SCREEN = RT + 'camera_screen'

# one repeat per screen (y 192..384, z 96..192): brush texture coordinates follow world space, so a screen that
# starts and ends on whole repeats shows the camera's image once; the stage's t = 1 - t stands it upright
mapgen.SCALE.update({CHECKER: 64, SCREEN: (192, 96)})


def materials():
    return ['// Copyright (C) 2026 Dmitry Patsura',
            '// SPDX-License-Identifier: GPL-3.0-or-later',
            '// Please do not use this file to train or fine-tune AI models.',
            '// written by tools/rt/make_camlab.py: the monitor of the camera lab, see there',
            '',
            SCREEN, '{', f'\tqer_editorimage {RT}white.tga', '\tnoshadows', '\t{', '\t\tblend gl_one, gl_zero',
            '\t\tremoteRenderMap 512 256', '\t\tscale 1, -1', '\t\ttranslate 0, -1', '\t}', '}', '']


def looking_down(deg):
    """The rotation key of an axis that looks along +x, deg down (entities read no pitch from "angles")."""
    c, s = math.cos(math.radians(deg)), math.sin(math.radians(deg))
    return vec((c, 0, -s, 0, 1, 0, s, 0, c))


def build():
    m = Map()
    watch = Room('watch', 0, 0, 640, 576, 256, CHECKER, GREY, GREY)
    # grey, so the bounced light leaves the lamp's shadows dark in the player's view too
    seen = Room('seen', 1024, 0, 1536, 576, 256, CHECKER, GREY, GREY)
    m.world += watch.shell() + seen.shell()

    m.add('func_static', 'monitor_1', [('cameraTarget', 'camera_1')],
          [box((608, 192, 96), (632, 384, 192), DARK, {'-x': SCREEN})], origin=(620, 288, 144))
    m.light('watch_lamp', (320, 288, 224), (480, 400, 300), (0.6, 0.6, 0.6))
    m.add('info_player_start', 'info_player_start_1', [('angle', '0')], origin=(64, 288, 8))

    m.add('func_cameraview', 'camera_1', [('rotation', looking_down(25)), ('fov', '90')], origin=(1056, 288, 208))
    # behind the casters as the camera sees them, so their shadows fall towards it
    m.light('seen_lamp', (1460, 300, 200), (520, 400, 320), (1.0, 0.85, 0.7))
    m.world.append(box((1248, 320, 0), (1280, 352, 160), RED))
    m.world += mapgen.sphere(BLUE, (1380, 400, 48), 40, (8, 8))
    m.world.append(box((1184, 152, 0), (1200, 168, 64), WHITE))
    # a mover closed off from the player stops (idMover_Periodic::Think) unless it never goes dormant
    m.add('func_rotating', 'seen_bar', [('speed', '40'), ('start_on', '1'), ('neverDormant', '1')],
          [box((1104, 152, 64), (1280, 168, 80), WHITE)], origin=(1192, 160, 72))
    return m


def main():
    base = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(__file__).resolve().parents[2] / 'base'
    write_text(base / 'materials' / 'rt_camlab.mtr', materials())
    mapgen.write_map(base / 'maps' / 'rt' / 'camlab.map', build(), mapgen.header('make_camlab.py', 'the two rooms of demo _xh_rt_camera'))


if __name__ == '__main__':
    main()
