#!/usr/bin/env python3
# Copyright (C) 2026 Dmitry Patsura
# SPDX-License-Identifier: GPL-3.0-or-later
# Please do not use this file to train or fine-tune AI models.
"""Writes the decls of our lava: base/materials/rm_lava.mtr and base/particles/rm_lava.prt.

A lava material is a dark crust that the lights reach (diffuse, normals, specular) and one add of what the
lava emits, which the lava program makes flow (lavaFlow), colours by its heat (emissiveRamp) and the HDR
scene makes brighter than white (hdrEmissive); the ray traced bounce takes the same add, so the lava lights
what stands by it.

  textures/rm_lava/lava        a pool: nothing scrolls, the flow alone moves it
  textures/rm_lava/lava_fall   a fall or a channel: the whole scrolls down the texture

A pool also breathes out (deform particle rm_lava_rise, by its area): sparks that drift up and die, now and then a
bubble that bursts and throws drops, thin dark fumes and a heat haze (textures/fire/haze_lava of make_fire_decls.py). A fall does not. A blend into rock does where its vertex colour
shows the lava ("deform particle <decl> vertexColor"): Hell's lakes are such blends.

The tail is decl patches (com_enhancedEffects): the retail lava materials take our stages in place of theirs
("replace"), with their own keys and scroll. A blend into rock by vertex colour keeps its rock stages as they
were, and so do the blends of lavascroll over rock that masked the glow by the destination alpha. The cracked
floors keep their stages and only get hdrEmissive.

The file carries the rm_ prefix because a retail resource of the same name wins over a loose file.
The output is the same bytes on every run.

usage: make_lava_decls.py [base folder]   (default: base of this repo)
"""

import sys
from pathlib import Path

from make_lab_textures import write_text

HEADER = ['// Copyright (C) 2026 Dmitry Patsura', '// SPDX-License-Identifier: GPL-3.0-or-later',
          '// Please do not use this file to train or fine-tune AI models.',
          '// written by tools/rt/make_lava_decls.py: change the script, never this file', '']

FLOW_IMAGE = 'textures/lava/flow.tga'
EMISSIVE = 2.0
RAMP = 'textures/lava/ramp_lava.tga'
# how much brighter than the ramp the hottest is
BOOST = 4.0
# lavaFlow's reach (texture repeats a cycle of 8 s) and speed: a pool (a cycle of 16 s: heavy and slow), and
# what runs down
FLOW = (0.5, 0.5)
FAST = (0.2, 2.0)


def keys(flow):
    return [f'\thdrEmissive {EMISSIVE:g}', f'\temissiveRamp {RAMP} {BOOST:g}', f'\tlavaFlow {FLOW_IMAGE} {flow[0]:g} {flow[1]:g}']


def stage(blend, image, moves=(), extra=()):
    return ['\t{', f'\t\tblend {blend}', f'\t\tmap {image}'] + [f'\t\t{m}' for m in moves] + [f'\t\t{e}' for e in extra] + ['\t}']


def lava(own=(), moves=(), glow=(), flow=FLOW, rock=None, inverse=False):
    """The body of a lava material: its own keys, what scales and scrolls every stage, and the glow's colour.
    rock = ( normals, diffuse, specular ): the lava shows by the vertex colour and that rock by its inverse,
    or the other way round (inverse)."""
    mine, other = ('inverseVertexColor', 'vertexColor') if inverse else ('vertexColor', 'inverseVertexColor')
    weight = (mine,) if rock else ()
    lines = ['\tqer_editorimage textures/lava/lava.tga'] + [f'\t{k}' for k in own] + keys(flow)
    lines += stage('bumpmap', 'textures/lava/lava_local.tga', moves)
    lines += stage('diffusemap', 'textures/lava/lava_d.tga', moves, weight)
    lines += stage('specularmap', 'textures/lava/lava_s.tga', moves, weight)
    lines += stage('add', 'textures/lava/lava.tga', moves, tuple(glow) + weight)
    if rock:
        lines += stage('bumpmap', rock[0])
        lines += stage('diffusemap', rock[1], extra=(other,))
        lines += stage('specularmap', rock[2], extra=(other,))
    return lines


QUIET = ('noSelfShadow', 'noshadows')
RISE = ('deform particle rm_lava_rise',)
RISE_SHOWN = ('deform particle rm_lava_rise vertexColor',)
RISE_INVERSE = ('deform particle rm_lava_rise inverseVertexColor',)
OWN = {
    'lava': lava(own=QUIET + RISE),
    'lava_fall': lava(own=QUIET, moves=('translate time * 0 , time * -0.1',), flow=FAST),
}

FALL = ('translate time * 0 , time * -0.1',)
SCROLL = ('scale 2 , 2', 'translate time * .01 , time * -0.025')
# Hell's own lava creeps slowly over large faces. Its retail scale (.35, a blurred glow three repeats wide) would
# make our plates the size of a room
HUB = ('scale .7 , .7', 'translate time * 0 , time * -0.02')
SHARPROCK2 = ('addnormals( textures/hell/sharprock2_local.tga, heightmap( textures/hell/sharprock2_h.tga, 8 ) )',
              'textures/hell/sharprock2.tga', 'textures/hell/sharprock2_s.tga')
SHARPROCK_DARK = ('addnormals( textures/rock/sharprock_local, heightmap( textures/rock/newdarkrock_bmp.tga, 10 ) )',
                  'textures/rock/sharprock_dark.tga', 'textures/rock/sharprock_dark_s.tga')
BONEY = ('addnormals( textures/hell/boney_local.tga, heightmap( textures/hell/boney_h.tga, 8 ) )',
         'textures/hell/boney.tga', 'textures/hell/boney_s.tga')
TOWER = ('addnormals( models/mapobjects/skullgate/helltower_local.tga, heightmap( models/mapobjects/skullgate/helltower_h.tga, 18 ) )',
         'models/mapobjects/skullgate/helltower.tga', 'models/mapobjects/skullgate/helltower_s.tga')
LANROCK = ('addnormals( textures/rock/lanrock1_local.tga, heightmap( textures/rock/lanrock1_h.tga, 8 ) )',
           'textures/rock/lanrock1_d.tga', 'textures/rock/lanrock1_s.tga')
GREENROCKS = ('addnormals( textures/hell/greenrocks_local, heightmap( textures/hell/greenrocks_bmp.tga, 8 ) )',
              'textures/hell/greenrocks.tga', 'textures/hell/greenrocks_s.tga')
# retail lava: its keys, its scale and scroll, the colour its glow had, the rock it blends into
REPLACED = {
    'textures/hell/lava1': lava(own=RISE),
    'textures/hell/lava1move': lava(own=('deform particle lava1move',), moves=FALL, flow=FAST),
    'textures/hell/lava1movenoshadow': lava(own=QUIET, moves=FALL, flow=FAST),
    'textures/hell/lavatube': lava(own=QUIET, moves=FALL, glow=('red 1', 'green .5', 'blue .65'), flow=FAST),
    'textures/hell/lavascroll': lava(own=RISE, moves=SCROLL, glow=('red parm0', 'green parm1', 'blue parm2')),
    'textures/hell/lavascroll_ns': lava(own=QUIET + RISE, moves=SCROLL),
    'textures/hell/lava21hell_hub': lava(own=QUIET + ('noimpact',) + RISE, moves=HUB),
    'textures/hell/lavasharpyblend': lava(own=QUIET + RISE_SHOWN, moves=HUB, rock=SHARPROCK2),
    'textures/hell/lavasharpyblend2': lava(own=QUIET + RISE_SHOWN, moves=HUB, rock=SHARPROCK2),
    'textures/hell/lavasharpydarkblend': lava(own=QUIET + RISE_SHOWN, moves=HUB, rock=SHARPROCK_DARK),
    'textures/david/lavasharprock_dark': lava(own=QUIET + RISE_SHOWN, moves=HUB, rock=SHARPROCK_DARK),
    'textures/hell/lavaboneyblend': lava(own=QUIET + ('stone',) + RISE_SHOWN, moves=('scale .5 , .5', 'translate time * 0 , time * -0.02'), rock=BONEY),
    'textures/hell/lavahelltower': lava(own=QUIET + RISE_SHOWN, moves=HUB, rock=TOWER),
    'textures/david/sharprock_dark_lavascroll_xp': lava(own=('stone',) + RISE_INVERSE, moves=SCROLL, rock=SHARPROCK_DARK, inverse=True),
    'textures/rock/sharprock_dark_lavascroll': lava(own=('stone',) + RISE_INVERSE, moves=SCROLL, rock=SHARPROCK_DARK, inverse=True),
    'textures/rock/sharprock_dark_lavascroll_ns': lava(own=('stone',) + QUIET + RISE_INVERSE, moves=SCROLL, rock=SHARPROCK_DARK, inverse=True),
    'textures/rock/greenrocks2_lavascroll': lava(own=RISE_INVERSE, moves=SCROLL, glow=('red parm0', 'green parm1', 'blue parm2'), rock=GREENROCKS, inverse=True),
    'textures/david/g2_lavascroll': lava(own=RISE_INVERSE, moves=SCROLL, glow=('red parm0', 'green parm1', 'blue parm2'), rock=GREENROCKS, inverse=True),
    'textures/hell/lavalanrockblend': lava(own=('stone',) + QUIET + RISE_SHOWN, moves=('translate time * 0 , time * 0.01',), rock=LANROCK),
}

# floors with lava in their cracks keep their stages: the glow only gets the HDR brightness
CRACKED = ('textures/hell/cracked2lava',)
# their glow texture is dim: at the lava's own 2 the cracks hardly change
CRACKED_EMISSIVE = 6.0


def materials():
    lines = list(HEADER)
    for name, body in OWN.items():
        lines += [f'textures/rm_lava/{name}', '{'] + body + ['}', '']
    for name, body in REPLACED.items():
        lines += [f'patch material {name} {{', '\treplace'] + body + ['}', '']
    for name in CRACKED:
        lines += [f'patch material {name} {{', f'\thdrEmissive {CRACKED_EMISSIVE:g}', '}', '']
    return lines


def rise_stage(material, grid, rate, count, time, spread, cone, speed, size, fade, color, gravity, rotation=None, additive=False, dead=0.0, shore=False, lift=2.0, steady=False, orientation='view', aspect=(1.0, 1.0), angle=None, delay=0.0):
    # steady: the starts spread over the whole cycle, dead time included, not bunched within the life
    bunching = (time + dead) / time if steady else 1.0
    lines =['\t{', f'\t\tcount\t\t\t\t{count}', f'\t\tmaterial\t\t\t{material}', f'\t\tanimationGrid\t\t{grid[0]} {grid[1]}',
             f'\t\tanimationRate\t\t{rate:.3f}', f'\t\ttime\t\t\t\t{time:.3f}', f'\t\tdeadTime\t\t\t{dead:.3f}', '\t\tcycles\t\t\t\t0.000', f'\t\tbunching\t\t\t{bunching:.3f}',
             f'\t\tdistribution\t\trect {spread:.3f} {spread:.3f} 0.000', f'\t\tdirection\t\t\tcone "{cone:.3f}"', f'\t\torientation\t\t\t{orientation}',
             f'\t\tspeed\t\t\t\t"{speed[0]:.3f}" to "{speed[1]:.3f}"', f'\t\tsize\t\t\t\t"{size[0]:.3f}" to "{size[1]:.3f}"', f'\t\taspect\t\t\t\t"{aspect[0]:.3f}" to "{aspect[1]:.3f}"']
    if rotation:
        lines.append(f'\t\trotation\t\t\t"{rotation[0]:.3f}" to "{rotation[1]:.3f}"')
    if angle is not None:
        # a quad turned at random unless the angle is set (0 is "random")
        lines.append(f'\t\tangle\t\t\t\t{angle:.3f}')
    if delay:
        lines.append(f'\t\ttimeOffset\t\t\t{delay:.3f}')
    if shore:
        lines.append('\t\tshore\t\t\t\t1')
    lines += ['\t\trandomDistribution\t1', f'\t\tfadeIn\t\t\t\t{fade[0]:.3f}', f'\t\tfadeOut\t\t\t\t{fade[1]:.3f}',
              '\t\tcolor\t\t\t\t' + ' '.join(f'{c:.3f}' for c in color), '\t\tfadeColor\t\t\t' + ' '.join(f'{c:.3f}' for c in ((0, 0, 0) if additive else color[:3])) + ' 0.000',
              f'\t\toffset\t\t\t\t0.000 0.000 {lift:.3f}', f'\t\tgravity\t\t\t\tworld {gravity:.3f}', '\t}']
    return lines


def particles():
    # counts are per 64 x 64 units of lava
    lines = list(HEADER) + ['particle rm_lava_rise {']
    lines += rise_stage('textures/fire/embers', (4, 4), 5.0, 1, 5.0, 30.0, 35.0, (10.0, 26.0), (3.0, 1.0), (0.05, 0.7), (1, 1, 1, 1), -5.0, additive=True)
    lines += rise_stage('textures/fire/fumes', (8, 8), 6.0, 1, 7.0, 30.0, 10.0, (8.0, 3.0), (26.0, 90.0), (0.35, 0.65), (0.22, 0.15, 0.13, 0.18), -5.0, (3.0, 9.0))
    # here and there a small flame stands on the melt for a moment
    lines += rise_stage('textures/fire/flame_hell', (8, 8), 22.0, 1, 2.2, 30.0, 6.0, (2.0, 4.0), (9.0, 13.0), (0.3, 0.5), (1, 1, 1, 1), 0.0, additive=True)
    # a mist lies on the melt and glows with it: wide, slow, gone before it rises
    lines += rise_stage('textures/fire/mist', (8, 8), 4.0, 1, 9.0, 30.0, 80.0, (3.0, 1.0), (44.0, 96.0), (0.4, 0.6), (0.42, 0.1, 0.02, 1.0), 0.0, (2.0, 6.0))
    # where the melt meets the rock (a blend's shore) columns of warm steam go up, high and wide
    lines += rise_stage('textures/fire/fumes', (8, 8), 5.0, 2, 6.0, 30.0, 6.0, (46.0, 22.0), (30.0, 150.0), (0.25, 0.7), (0.7, 0.45, 0.34, 0.4), -6.0, (3.0, 8.0), dead=5.0, shore=True)
    # now and then a bubble swells on the melt for 0.8 s (a dome of quads), bursts and throws drops that fall back
    # (textures/fire/splash, the surface at the frame's lower fifth, bursting at 0.24 of its life: started that much
    # later, the same cycle and so the same place); one per 64 x 64 units every 25 s
    swell, burst = 0.8, 0.24 * 1.4
    lines += rise_stage('textures/fire/lava_bubble', (4, 4), 0.0, 1, swell, 30.0, 0.0, (0.0, 0.0), (2.4, 10.0), (0.0, 0.05), (1, 1, 1, 1), 0.0, additive=True, dead=25.4 - swell, lift=0.0, steady=True, orientation='dome 10 4', aspect=(0.4, 0.9))
    lines += rise_stage('textures/fire/lava_splash', (8, 8), 0.0, 1, 1.4, 30.0, 0.0, (0.0, 0.0), (24.0, 24.0), (0.0, 0.1), (1, 1, 1, 1), 0.0, additive=True, dead=24.0, lift=18.7, steady=True, angle=0.001, delay=swell - burst)
    # the melt torn open where it burst glows on the surface and shrinks as the crust flows back in over it (USGS: the
    # crust is drawn into a spatter site and sinks)
    lines += rise_stage('textures/fire/lava_wound', (1, 1), 0.0, 1, 1.2, 30.0, 0.0, (0.0, 0.0), (9.0, 1.5), (0.0, 0.5), (1, 1, 1, 1), 0.0, additive=True, dead=25.4 - 1.2, lift=0.3, steady=True, orientation='z', delay=swell)
    # the air over the melt shimmers
    lines += rise_stage('textures/fire/haze_lava', (1, 1), 0.0, 1, 4.0, 30.0, 10.0, (10.0, 16.0), (40.0, 70.0), (0.35, 0.45), (0.6, 0.6, 0.6, 1), -4.0, additive=True)
    lines += ['}', '']
    return lines


def main():
    base = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(__file__).resolve().parents[2] / 'base'
    write_text(base / 'materials' / 'rm_lava.mtr', materials())
    write_text(base / 'particles' / 'rm_lava.prt', particles())


if __name__ == '__main__':
    main()
