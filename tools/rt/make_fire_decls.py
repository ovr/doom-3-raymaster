#!/usr/bin/env python3
# Copyright (C) 2026 Dmitry Patsura
# SPDX-License-Identifier: GPL-3.0-or-later
# Please do not use this file to train or fine-tune AI models.
"""Writes the decls of our fire: base/materials/rm_fire.mtr, base/particles/rm_fire.prt and base/def/rm_fire.def.

The materials draw the flipbook sheets of make_fire_textures.py (base/textures/fire) through the particle
program: a heat sheet, a ramp that colours it (emissiveRamp) and hdrEmissive, which makes the core brighter
than white in the HDR scene.

The particles are built from four stages, each scaled by one size S, a flame's half-width in units:
  flame    a few upright quads that stay in place and play the looping tongue at different phases
  embers   sparks that rise and wander
  smoke    puffs above the flame, their foot lit warm by it (mist, added)
  haze     a heat haze quad over the flame (heatHazeSoft: it fades with the particle and does not leak past
           what stands in front); shock is an explosion's ring of the same
Fires: fire_candle .. fire_wall. A monster's fireball is a ball (the model of its projectile), a trail
(smoke_fly) and an explosion (model_detonate), in a ramp of its own.

rm_fire.def and the tail of rm_fire.prt are decl patches (com_enhancedEffects): the projectiles of the imp, the
hell knight and the mancubus and the archvile's flame wall name our particles, the retail fires that maps
place by name (Hell's and the bases') keep their stages, a wide low glow, and get our tongues of flame on top
(only the archvile's wall takes ours in place of its own, "replace"), and the retail fire
materials that stay get hdrEmissive.

The files carry the rm_ prefix because a retail resource of the same name wins over a loose file: the game has
its own particles/fire.prt, and ours under that name was never read.

The output is the same bytes on every run.

usage: make_fire_decls.py [base folder]   (default: base of this repo)
"""

import sys
from pathlib import Path

from make_lab_textures import write_text

HEADER = ['// Copyright (C) 2026 Dmitry Patsura', '// SPDX-License-Identifier: GPL-3.0-or-later',
          '// Please do not use this file to train or fine-tune AI models.',
          '// written by tools/rt/make_fire_decls.py: change the script, never this file', '']

# name: (sheet, ramp, hdrEmissive, how much brighter the hottest is)
EMISSIVE = {
    'flame': ('flame', 'ramp_fire', 2.0, 2.5),
    'flame_hell': ('flame', 'ramp_hell', 2.0, 5.5),
    'flame_edge': ('flame', 'ramp_hell', 1.0, 1.0),
    'fireball': ('fireball', 'ramp_fire', 3.0, 3.5),
    'fireball_hell': ('fireball', 'ramp_hell', 3.0, 5.0),
    'fireball_blue': ('fireball', 'ramp_blue', 3.0, 3.5),
    'explosion': ('explosion', 'ramp_fire', 2.0, 3.0),
    'explosion_blue': ('explosion', 'ramp_blue', 2.0, 3.0),
    'glow': ('glow', 'ramp_fire', 1.5, 2.0),
    'glow_hell': ('glow', 'ramp_hell', 1.5, 2.0),
    'flash': ('glow', 'ramp_fire', 5.0, 8.0),
    'flash_blue': ('glow', 'ramp_blue', 5.0, 8.0),
    'ring': ('ring', 'ramp_fire', 1.0, 1.0),
    'ring_blue': ('ring', 'ramp_blue', 1.0, 1.0),
    'embers': ('embers', 'ramp_fire', 4.0, 6.0),
    'embers_blue': ('embers', 'ramp_blue', 4.0, 6.0),
    'lava_splash': ('splash', 'ramp_hell', 3.0, 6.0),
    'lava_bubble': ('bubble', 'ramp_hell', 3.0, 4.0),
    'lava_wound': ('glow', 'ramp_hell', 3.0, 5.0),
}
# retail fire materials that keep their textures: their adds get brighter cores
RETAIL_EMISSIVE = {
    'textures/particles/pfirebig': 2.0, 'textures/particles/pfirebig2': 2.0, 'textures/particles/pfirebig2_sort10': 2.0,
    'textures/particles/firestrip': 2.0, 'textures/sfx/flamesparks': 3.0, 'textures/particles/ember_small': 3.0,
}
SMOKE_AMBIENT = 0.3   # particleLit: the light our smoke has where no point light reaches
NEAR_FADE = 96.0     # our fire and smoke fade out from this view depth to a quarter of it
HAZE = 'textures/fire/haze'
# heatHazeSoft materials: the mask that shapes the distortion and its magnitude. The bump is retail's
HAZES = {'haze': ('textures/sfx/vp1_alpha.tga', 3.0), 'shock': ('textures/fire/ring.tga', 10.0),
         'haze_lava': ('textures/sfx/vp1_alpha.tga', 2.0)}


def num(value):
    return f'{value:.3f}'


def stage(material, count, time, size, **keys):
    """One particle stage; size and speed are a number or a (from, to) pair."""
    def span(value):
        return f'"{num(value[0])}" to "{num(value[1])}"' if isinstance(value, tuple) else f'"{num(value)}"'
    lines = ['\t{', f'\t\tcount\t\t\t\t{count}', f'\t\tmaterial\t\t\t{material}']
    if 'grid' in keys:
        lines.append(f'\t\tanimationGrid\t\t{keys["grid"][0]} {keys["grid"][1]}')
    if 'rate' in keys:
        lines.append(f'\t\tanimationRate\t\t{num(keys["rate"])}')
    lines += [f'\t\ttime\t\t\t\t{num(time)}', f'\t\tcycles\t\t\t\t{num(keys.get("cycles", 0.0))}']
    if 'time_offset' in keys:
        lines.append(f'\t\ttimeOffset\t\t\t{num(keys["time_offset"])}')
    lines += [f'\t\tbunching\t\t\t{num(keys.get("bunching", 1.0))}',
              f'\t\tdistribution\t\t{keys.get("distribution", "rect 0.000 0.000 0.000")}',
              f'\t\tdirection\t\t\t{keys.get("direction", "cone")} "{num(keys.get("spread", 0.0))}"',
              f'\t\torientation\t\t\t{keys.get("orientation", "view")}',
              f'\t\tspeed\t\t\t\t{span(keys.get("speed", 0.0))}', f'\t\tsize\t\t\t\t{span(size)}',
              f'\t\taspect\t\t\t\t{span(keys.get("aspect", 1.0))}']
    if 'angle' in keys:
        lines.append(f'\t\tangle\t\t\t\t{num(keys["angle"])}')
    if 'rotation' in keys:
        lines.append(f'\t\trotation\t\t\t{span(keys["rotation"])}')
    color = keys.get('color', (1.0, 1.0, 1.0, 1.0))
    fade = keys.get('fade_color', (0.0, 0.0, 0.0, 0.0))
    offset = keys.get('offset', (0.0, 0.0, 0.0))
    lines += ['\t\trandomDistribution\t1', f'\t\tfadeIn\t\t\t\t{num(keys.get("fade_in", 0.0))}',
              f'\t\tfadeOut\t\t\t\t{num(keys.get("fade_out", 0.0))}', '\t\tcolor\t\t\t\t' + ' '.join(num(c) for c in color),
              '\t\tfadeColor\t\t\t' + ' '.join(num(c) for c in fade), '\t\toffset\t\t\t\t' + ' '.join(num(c) for c in offset),
              f'\t\tgravity\t\t\t\t{"world " if keys.get("world", True) else ""}{num(keys.get("gravity", 0.0))}', '\t}']
    return lines


FLAME_ASPECT = 1.5      # the sheet's tongue stands 2.5 times as high as its half-width


def fire_stages(s, flame='flame', smoke=True, haze=True, count=6, spread=0.3, glow=0.0, light=True, sparks=1):
    """A standing fire whose flames are about 1.2 s wide and 2.5 s high, their base at the origin.

    spread: how far from the origin the flames stand, in s. glow: the half-width of a glow that lies on the ground.
    """
    stages = stage(f'textures/fire/{flame}', count, 1.8, (s, s * 0.85), grid=(8, 8), rate=22.0, aspect=FLAME_ASPECT, angle=360.0,
                   distribution=f'rect {num(s * spread)} {num(s * spread)} 0.000', speed=s * 0.05, fade_in=0.3, fade_out=0.45,
                   offset=(0.0, 0.0, s * FLAME_ASPECT * 0.8), gravity=-s * 0.05)
    if flame == 'flame':
        # dim red tongues about the fire and over it: its ragged, cooler edge. A redder ramp of the fire itself goes pink
        stages += stage('textures/fire/flame_edge', max(2, count // 2), 1.5, (s * 0.9, s * 1.1), grid=(8, 8), rate=18.0, aspect=FLAME_ASPECT,
                        angle=360.0, distribution=f'rect {num(s * (spread + 0.16))} {num(s * (spread + 0.16))} 0.000', speed=s * 0.25,
                        fade_in=0.35, fade_out=0.5, color=(0.7, 0.7, 0.7, 1.0), offset=(0.0, 0.0, s * FLAME_ASPECT * 1.0), gravity=-s * 0.2)
    # a second, smaller layer low in the fire, so its bed never opens between two tongues
    stages += stage(f'textures/fire/{flame}', max(2, count // 2), 1.3, (s * 0.6, s * 0.5), grid=(8, 8), rate=28.0, aspect=FLAME_ASPECT,
                    angle=360.0, distribution=f'rect {num(s * (spread + 0.1))} {num(s * (spread + 0.1))} 0.000', fade_in=0.3, fade_out=0.45,
                    offset=(0.0, 0.0, s * FLAME_ASPECT * 0.45))
    stages += stage('textures/fire/embers', max(3, count) * sparks, 2.2, (max(0.6, s * 0.03), max(0.2, s * 0.01)), grid=(4, 4), rate=5.0,
                    distribution=f'rect {num(s * 0.35)} {num(s * 0.35)} {num(s * 0.2)}', spread=25.0, speed=(s * 0.5, s * 0.9),
                    fade_in=0.05, fade_out=0.6, offset=(0.0, 0.0, s * 0.6), gravity=-s * 0.35)
    if glow > 0.0:
        # the retail fires light the ground under them with a flat quad: a lava pit glows to its rim
        sheet = 'glow_hell' if flame == 'flame_hell' else 'glow'
        stages += stage(f'textures/fire/{sheet}', 4, 1.6, (glow, glow * 0.7), orientation='z', angle=360.0,
                        distribution='sphere 10.000 10.000 0.000', rotation=(6.0, 14.0), fade_in=0.4, fade_out=0.5,
                        color=(0.5, 0.5, 0.5, 1.0), offset=(0.0, 0.0, 2.0))
    if smoke:
        # the foot of the column takes the fire's glow from below and loses it as it rises
        warm = (0.42, 0.13, 0.05, 0.55) if flame == 'flame_hell' else (0.42, 0.2, 0.06, 0.55)
        stages += stage('textures/fire/mist', 4, 1.8, (s * 0.7, s * 1.5), grid=(8, 8), rate=10.0,
                        distribution=f'cylinder {num(s * 0.25)} {num(s * 0.25)} {num(s * 0.2)} 0.000', speed=(s * 0.12, 0.0),
                        rotation=(4.0, 10.0), fade_in=0.2, fade_out=0.8, color=warm, fade_color=(0.0, 0.0, 0.0, 0.0),
                        offset=(0.0, 0.0, s * 1.7), gravity=-s * 0.45)
        stages += stage('textures/fire/smoke', 8, 3.6, (s * 0.6, s * 1.9), grid=(8, 8), rate=10.0,
                        distribution=f'cylinder {num(s * 0.25)} {num(s * 0.25)} {num(s * 0.2)} 0.000', speed=(s * 0.12, 0.0),
                        rotation=(4.0, 10.0), fade_in=0.4, fade_out=0.7, color=(0.21, 0.2, 0.19, 0.3), fade_color=(0.21, 0.2, 0.19, 0.0),
                        offset=(0.0, 0.0, s * 1.9), gravity=-s * 0.45)
    # what the rays see in place of the particles (reflections): a still flame as wide and high as the fire
    stages.append(f'\tproxy\t\t\t\t{num(s * 1.6)} {num(s * 2.6)}' + (' 1.000 0.400 0.200' if flame == 'flame_hell' else ''))
    if light:
        # what an emitter of the fire lights (idFuncEmitter): its reach, colour and height by the fire's size
        k = min(0.55, 0.25 + s / 160.0)
        stages.append(f'\tlight\t\t\t\t{num(min(640.0, max(70.0, s * 8.0)))} {num(1.0 * k)} {num(0.52 * k)} {num(0.2 * k)} {num(s * 1.2)}')
    if haze:
        stages += stage(HAZE, 2, 1.4, (s * 1.1, s * 1.5), distribution=f'rect {num(s * 0.2)} {num(s * 0.2)} 0.000', fade_in=0.5,
                        fade_out=0.5, color=(0.6, 0.6, 0.6, 1.0), offset=(0.0, 0.0, s * 2.2), gravity=-s * 0.6)
    return stages


def ball_stages(s, ball):
    """A projectile's model: the ball fills about two thirds of its quad, so s is 1.5 times the ball's radius."""
    stages = stage(f'textures/fire/{ball}', 2, 0.9, s, grid=(8, 8), rate=36.0, rotation=(20.0, 50.0), fade_in=0.35, fade_out=0.35)
    stages += stage(f'textures/fire/{ball}', 3, 0.3, (s * 1.35, s * 0.5), grid=(8, 8), rate=48.0, fade_in=0.2, fade_out=0.8,
                    color=(0.45, 0.45, 0.45, 1.0))
    return stages


def trail_stages(s, ball, embers):
    """smoke_fly: idSmokeParticles leaves these along the flight."""
    # many and small steps: the flight leaves a tapering tongue (the game spreads a tic's particles along the way)
    stages = stage(f'textures/fire/{ball}', 80, 0.45, (s * 0.8, s * 0.14), grid=(8, 8), rate=40.0, distribution='rect 1.500 1.500 1.500',
                   speed=(4.0, 10.0), rotation=(30.0, 80.0), fade_in=0.0, fade_out=1.0, color=(0.5, 0.5, 0.5, 1.0), gravity=-10.0)
    stages += stage(f'textures/fire/{embers}', 8, 0.9, (1.6, 0.3), grid=(4, 4), rate=5.0, distribution='rect 5.000 5.000 5.000',
                    spread=90.0, speed=(15.0, 45.0), fade_in=0.0, fade_out=0.7, gravity=110.0)
    stages += stage('textures/fire/smoke', 12, 1.2, (s * 0.5, s * 1.4), grid=(8, 8), rate=14.0, distribution='rect 3.000 3.000 3.000',
                    speed=(6.0, 14.0), rotation=(6.0, 14.0), fade_in=0.35, fade_out=0.7, color=(0.26, 0.24, 0.23, 0.22),
                    fade_color=(0.26, 0.24, 0.23, 0.0), gravity=-10.0)
    return stages


def explosion_stages(s, explosion, embers, flash='flash', ring='ring'):
    """model_detonate, one shot, in layers a few frames apart: a flash and a shock ring that are gone in a tenth
    of a second, the ball and the lobes it throws out, sparks that streak away and embers that fall, and dark smoke
    that outlasts them all. The whole stands back along the flight (the entity's x) from the wall it hit: centred
    on the wall, half of it would be inside."""
    ball = f'sphere {num(s * 0.12)} {num(s * 0.12)} {num(s * 0.12)}'
    back = (-s * 0.4, 0.0, 0.0)
    stages = stage(f'textures/fire/{flash}', 1, 0.11, (s * 0.6, s * 2.4), cycles=1.0, fade_out=0.75, offset=back)
    stages += stage(f'textures/fire/{ring}', 1, 0.22, (s * 0.3, s * 2.6), cycles=1.0, fade_out=0.85, color=(0.7, 0.7, 0.7, 1.0), offset=back)
    stages += stage(f'textures/fire/{explosion}', 1, 0.6, (s * 0.9, s * 1.5), grid=(8, 8), cycles=1.0, fade_out=0.1, offset=back)
    stages += stage(f'textures/fire/{explosion}', 5, 0.5, (s * 0.35, s * 0.85), grid=(8, 8), cycles=1.0, bunching=0.0, time_offset=0.03,
                    distribution=ball, direction='outward', speed=(s * 3.0, s * 0.1), rotation=(-40.0, 40.0), fade_out=0.15,
                    color=(0.8, 0.8, 0.8, 1.0), offset=back)
    # the air itself: the shock front bends what is behind it, and the heat stays a second
    stages += stage('textures/fire/shock', 1, 0.28, (s * 0.4, s * 3.2), cycles=1.0, fade_out=0.6, offset=back)
    stages += stage(HAZE, 2, 1.2, (s * 1.2, s * 2.0), cycles=1.0, bunching=0.0, fade_in=0.1, fade_out=0.7, offset=back, gravity=-s * 0.3)
    # sparks: quads stretched along their flight, fast and soon stopped by the air
    stages += stage(f'textures/fire/{embers}', 34, 0.5, 2.4, grid=(4, 4), rate=6.0, cycles=1.0, bunching=0.0,
                    distribution=ball, direction='outward', orientation='aimed 0 0.035', speed=(s * 7.0, s * 1.0), fade_out=0.6,
                    gravity=s * 3.0, offset=back)
    stages += stage(f'textures/fire/{embers}', 14, 1.3, (2.6, 0.5), grid=(4, 4), rate=6.0, cycles=1.0, bunching=0.0, time_offset=0.05,
                    distribution=ball, direction='outward', speed=(s * 2.4, s * 0.5), fade_out=0.6, gravity=s * 5.0, offset=back)
    stages += stage('textures/fire/smoke', 7, 2.1, (s * 0.4, s * 1.7), grid=(8, 8), rate=12.0, cycles=1.0, bunching=0.0, time_offset=0.06,
                    distribution=f'sphere {num(s * 0.4)} {num(s * 0.4)} {num(s * 0.4)}', direction='outward', speed=(s * 1.9, 0.0), rotation=(5.0, 14.0), fade_in=0.1, fade_out=0.7,
                    color=(0.3, 0.28, 0.26, 0.2), fade_color=(0.34, 0.33, 0.32, 0.0), gravity=-9.0, offset=back)
    return stages


# our particles: name -> stages
PARTICLES = {
    'fire_candle': fire_stages(5.0, smoke=False, haze=False, count=3),
    'fire_small': fire_stages(14.0, haze=False, count=4),
    'fire_medium': fire_stages(30.0),
    'fire_large': fire_stages(64.0, count=7),
    'fire_huge': fire_stages(128.0, count=8),
    'fire_wall': fire_stages(280.0, count=10),
    'fire_ball_imp': ball_stages(16.0, 'fireball'),
    'fire_trail_imp': trail_stages(16.0, 'fireball', 'embers'),
    'fire_explosion_imp': explosion_stages(44.0, 'explosion', 'embers'),
    'fire_ball_hellknight': ball_stages(20.0, 'fireball_blue'),
    'fire_trail_hellknight': trail_stages(20.0, 'fireball_blue', 'embers_blue'),
    'fire_explosion_hellknight': explosion_stages(56.0, 'explosion_blue', 'embers_blue', 'flash_blue', 'ring_blue'),
    'fire_ball_mancubus': ball_stages(24.0, 'fireball_hell'),
    'fire_explosion_mancubus': explosion_stages(48.0, 'explosion', 'embers'),
    # smoke alone, as fire_medium's: the lab shows it under several lights
    'fire_smoke': stage('textures/fire/smoke', 10, 3.6, (20.0, 62.0), grid=(8, 8), rate=10.0, distribution='cylinder 8.000 8.000 6.000 0.000',
                        speed=(4.0, 0.0), rotation=(4.0, 10.0), fade_in=0.4, fade_out=0.7, color=(0.5, 0.48, 0.46, 0.4),
                        fade_color=(0.5, 0.48, 0.46, 0.0), offset=(0.0, 0.0, 10.0), gravity=-16.0),
    'fire_haze': stage(HAZE, 3, 1.6, (34.0, 48.0), distribution='rect 8.000 8.000 0.000', fade_in=0.4, fade_out=0.5,
                       color=(0.7, 0.7, 0.7, 1.0), offset=(0.0, 0.0, 30.0), gravity=-24.0),
    'fire_flamewall': fire_stages(46.0, flame='flame_hell', smoke=False, haze=False, count=5, light=False),
}
# retail particles that maps place by name: flames of this size are added to their stages. Replaced, Hell lost
# the mist that lies on its lava and fills its pits; the retail stages are that mist, ours the tongues in it
HELL_SCALE = 1.2
ADDED = {
    'hh_fire1': (56.0, 'flame_hell'), 'hh_fire1small': (30.0, 'flame_hell'), 'hh_fire1huge': (140.0, 'flame_hell'),
    'kpillar_fire1': (15.0, 'flame_hell'), 'mancroom_fire1': (34.0, 'flame_hell'),
    'pfire': (38.0, 'flame'), 'comm_fire1': (20.0, 'flame'), 'comm_fire2': (15.0, 'flame'),
}
# retail projectiles: entityDef -> (model, smoke_fly, model_detonate). One without a retail smoke_fly gets none: a
# trail draws one of the game's random numbers a tic, and the monsters would act otherwise from the first shot on
PROJECTILES = {
    'projectile_impfireball': ('fire_ball_imp', 'fire_trail_imp', 'fire_explosion_imp'),
    'projectile_fireball_hellknight': ('fire_ball_hellknight', 'fire_trail_hellknight', 'fire_explosion_hellknight'),
    'projectile_mancubus_rocket': ('fire_ball_mancubus', None, 'fire_explosion_mancubus'),
}


# what the rays see of a ball in flight (reflections): its size and colour
BALL_PROXIES = {
    'projectile_impfireball': (32, '1 0.5 0.12'),
    'projectile_fireball_hellknight': (38, '0.15 0.6 1'),
    'projectile_mancubus_rocket': (38, '1 0.4 0.08'),
    'projectile_cacodemon_fireball': (34, '1 0.4 0.1'),
    'projectile_maledict_fireball': (44, '1 0.45 0.1'),
}
# the burst the rays see while the explosion's light fades: its size at the end
BURST_PROXIES = {'projectile_impfireball': 90, 'projectile_fireball_hellknight': 110, 'projectile_mancubus_rocket': 100}


# the retail explosion lights stay a full second at several times white: the room goes orange and the fire in it
# reads as a pale blob. Shorter and weaker, the light is the flash's and the fire is the brightest thing
EXPLODE_LIGHTS = {
    'projectile_impfireball': ('1.5 0.95 0.25', 0.4),
    'projectile_fireball_hellknight': ('0.1 0.6 0.9', 0.4),
}


# flames that cover what burns behind them (premultiplied) instead of adding to it: layers of an add sum to a pale white
COVERING = ('flame', 'flame_hell', 'explosion', 'explosion_blue', 'lava_splash', 'lava_bubble')


MOTION_SHEETS = ('flame', 'fireball', 'explosion', 'splash')


def materials():
    lines = list(HEADER)
    for name, (sheet, ramp, emissive, boost) in EMISSIVE.items():
        lines += [f'textures/fire/{name}', '{', '\tqer_editorimage textures/fire/' + sheet + '.tga', '\tnoSelfShadow', '\tnoShadows',
                  '\ttranslucent', '\tnonsolid', '\tnoimpact', f'\thdrEmissive {emissive:g}',
                  f'\temissiveRamp textures/fire/{ramp}.tga {boost:g}']
        if sheet in MOTION_SHEETS:
            # make_fire_textures.py: MOTION_REACH texels of its 128
            lines += [f'\tflipbookMotion textures/fire/{sheet}_motion.tga 0.0625']
        lines += [f'\tparticleNearFade {NEAR_FADE:g}', '\t{', '\t\tblend ' + ('gl_one, gl_one_minus_src_alpha' if name in COVERING else 'add'), f'\t\tmap textures/fire/{sheet}.tga',
                  '\t\tvertexColor', '\t\tuncompressed', '\t}', '}', '']
    lines += ['textures/fire/smoke', '{', '\tqer_editorimage textures/fire/smoke.tga', '\tnoSelfShadow', '\tnoShadows', '\ttranslucent',
              '\tnonsolid', '\tnoimpact', f'\tparticleNearFade {NEAR_FADE:g}', f'\tparticleLit {SMOKE_AMBIENT:g}', '\tflipbookMotion textures/fire/smoke_motion.tga 0.0625', '\t{', '\t\tblend blend', '\t\tmap textures/fire/smoke.tga', '\t\tvertexColor', '\t}', '}', '']
    # the light of a fire (a particle's "light"): a point light that flickers, each emitter from its own time (parm4)
    flicker = ', '.join(f'{v:g}' for v in (0.86, 1.0, 0.9, 0.78, 0.95, 0.84, 1.0, 0.88, 0.97, 0.8, 0.92, 1.0, 0.83, 0.9, 0.98, 0.87))
    lines += [f'table rm_fire_flicker {{ {{ {flicker} }} }}', '', 'lights/rm_fire', '{', '\t{', '\t\tmap lights/squarelight1.tga', '\t\tcolored',
              '\t\tzeroClamp', '\t\tred parm0 * rm_fire_flicker[ time * 1.3 + parm4 ]', '\t\tgreen parm1 * rm_fire_flicker[ time * 1.3 + parm4 ]',
              '\t\tblue parm2 * rm_fire_flicker[ time * 1.3 + parm4 ]', '\t}', '}', '']
    for name, (mask, magnitude) in HAZES.items():
        lines += [f'textures/fire/{name}', '{', '	noSelfShadow', '	noShadows', '	translucent', '	nonsolid', '	noimpact', '	{',
                  '		vertexProgram heatHazeSoft.vfp', '		vertexParm 0 time * 0.8 , time * 0.5', f'		vertexParm 1 {magnitude:g}',
                  '		fragmentProgram heatHazeSoft.vfp', '		fragmentMap 0 _currentRender', '		fragmentMap 1 textures/sfx/vp1.tga',
                  f'		fragmentMap 3 {mask}', '	}', '}', '']
    # the fire's stand-in for the rays: opaque with holes for the scene, black to the lights, all its colour emitted
    lines += ['textures/fire/proxy', '{', '	qer_editorimage textures/fire/proxy.tga', '	noSelfShadow', '	noShadows', '	nonsolid', '	noimpact',
              '	twoSided', '	hdrEmissive 6', '	{', '		blend diffusemap', '		map textures/fire/proxy.tga', '		alphaTest 0.5', '		rgb 0', '	}',
              '	{', '		blend add', '		map textures/fire/proxy.tga', '		red parm0', '		green parm1', '		blue parm2', '	}', '}', '']
    lines += ['textures/fire/proxy_ball', '{', '\tqer_editorimage textures/fire/proxy_ball.tga', '\tnoSelfShadow', '\tnoShadows', '\tnonsolid', '\tnoimpact',
              '\ttwoSided', '\thdrEmissive 8', '\t{', '\t\tblend diffusemap', '\t\tmap textures/fire/proxy_ball.tga', '\t\talphaTest 0.3', '\t\trgb 0', '\t}',
              '\t{', '\t\tblend add', '\t\tmap textures/fire/proxy_ball.tga', '\t\tred parm0', '\t\tgreen parm1', '\t\tblue parm2', '\t}', '}', '']
    # the fumes over lava: dark by their colour. Lit, Hell's strong lights would make a yellow murk of them
    lines += ['textures/fire/fumes', '{', '	qer_editorimage textures/fire/smoke.tga', '	noSelfShadow', '	noShadows', '	translucent',
              '	nonsolid', '	noimpact', f'	particleNearFade {NEAR_FADE:g}', '	flipbookMotion textures/fire/smoke_motion.tga 0.0625', '	{', '		blend blend', '		map textures/fire/smoke.tga', '		vertexColor', '	}', '}', '']
    # the mist that lies on lava and takes its glow: the smoke's cover added in the lava's colour, never darker than the scene
    lines += ['textures/fire/mist', '{', '	qer_editorimage textures/fire/smoke.tga', '	noSelfShadow', '	noShadows', '	translucent',
              '	nonsolid', '	noimpact', f'	particleNearFade {NEAR_FADE:g}', '	flipbookMotion textures/fire/smoke_motion.tga 0.0625', '	{', '		blend gl_src_alpha, gl_one', '		map textures/fire/smoke.tga',
              '		vertexColor', '	}', '}', '']
    for name, emissive in RETAIL_EMISSIVE.items():
        lines += [f'patch material {name} {{', f'\thdrEmissive {emissive:g}', '}', '']
    return lines


def particles():
    lines = list(HEADER)
    for name, stages in PARTICLES.items():
        lines += [f'particle {name} {{'] + stages + ['}', '']
    for name, (size, flame) in ADDED.items():
        if flame == 'flame_hell':
            # Hell's fires stand out: more and larger tongues, twice the sparks, and a light of their own over the map's
            stages = fire_stages(size * HELL_SCALE, flame=flame, count=8, spread=0.7, smoke=False, haze=False, sparks=2)
        else:
            stages = fire_stages(size, flame=flame, count=5, spread=0.7, smoke=False, haze=False, light=False)
        lines += [f'patch particle {name} {{'] + stages + ['}', '']
    lines += ['patch particle archvile_flamewall {', '\treplace'] + PARTICLES['fire_flamewall'] + ['}', '']
    # a burning barrel keeps its retail particles: only the rays' stand-in
    lines += ['patch particle barrelfire {', '\tproxy\t\t\t\t28.000 52.000', '}', '']
    return lines


def defs():
    lines = list(HEADER)
    for name, (model, trail, explosion) in PROJECTILES.items():
        lines += [f'patch entityDef {name} {{', f'\t"model"\t\t\t\t"{model}.prt"']
        if trail:
            lines.append(f'\t"smoke_fly"\t\t\t"{trail}.prt"')
        lines.append(f'\t"model_detonate"\t"{explosion}.prt"')
        if name in EXPLODE_LIGHTS:
            color, fade = EXPLODE_LIGHTS[name]
            lines += [f'\t"explode_light_color"\t"{color}"', f'\t"explode_light_fadetime"\t"{fade:g}"']
        if name in BALL_PROXIES:
            size, color = BALL_PROXIES[name]
            lines += [f'\t"proxy_size"\t\t\t"{size:g}"', f'\t"proxy_color"\t\t"{color}"']
        if name in BURST_PROXIES:
            lines.append(f'\t"explode_proxy_size"\t"{BURST_PROXIES[name]:g}"')
        lines += ['}', '']
    # balls that keep their retail particles: only the rays' stand-in
    for name, (size, color) in BALL_PROXIES.items():
        if name not in PROJECTILES:
            lines += [f'patch entityDef {name} {{', f'\t"proxy_size"\t\t\t"{size:g}"', f'\t"proxy_color"\t\t"{color}"', '}', '']
    return lines


def main():
    base = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(__file__).resolve().parents[2] / 'base'
    write_text(base / 'materials' / 'rm_fire.mtr', materials())
    write_text(base / 'particles' / 'rm_fire.prt', particles())
    write_text(base / 'def' / 'rm_fire.def', defs())


if __name__ == '__main__':
    main()
