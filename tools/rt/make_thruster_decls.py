# Copyright (C) 2026 Dmitry Patsura
# SPDX-License-Identifier: GPL-3.0-or-later
# Please do not use this file to train or fine-tune AI models.
"""Writes base/particles/thruster.prt, the dropship's engines: python tools/rt/make_thruster_decls.py"""
from pathlib import Path

HEADER = """// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

// The engines of the dropship of mars_city1: jets with shock cells in place of the sprites.
// A jet is a volume its program walks (shaders/thruster.hlsl); the one quad that stands around it, facing the
// viewer, is only the window on it. The jet's length, radius and start are in materials/thruster.mtr.
"""


def stage(**k):
    d = dict(
        count=1, material="", time=1, cycles=0, bunching=1, distribution="rect 0 0 0", direction="cone 0",
        orientation="view", speed='"0"', size='"1"', aspect='"1"', randomDistribution=1, boundsExpansion=0,
        fadeIn=0, fadeOut=0, fadeIndex=0, color="1 1 1 1", fadeColor="0 0 0 1", offset="0 0 0", gravity=0,
    )
    d.update(k)
    return "\t{\n" + "".join(f"\t\t{a:<20}{v}\n" for a, v in d.items()) + "\t}\n"


JET_START = -8  # vertexParm 2 of the jet's material: where it starts on z


def system(name, note, jet_material, length, radius, tint, speed, light):
    # the window: a billboard around the sphere that holds the jet, a tenth wider for the perspective
    window = round(1.1 * ((length / 2) ** 2 + radius**2) ** 0.5)
    out = f"\n// {note}\npatch particle {name} {{\n\treplace\n"
    # an hour: after a cut off the next cycle is not born, and the jet would go before its fade
    out += stage(material=jet_material, time=3600, size=f'"{window}"', randomDistribution=0, color=f"{tint} 1",
                 fadeColor="0 0 0 0", offset=f"0 0 {JET_START + length // 2}")
    out += stage(count=14, material="textures/particles/fbeam", time=0.45, distribution="sphere 12 12 4",
                 direction="cone 16", orientation="aimed 0 0.035", speed=f'"{speed * 3 // 2}" to "{speed * 2 // 3}"',
                 size='"2.4" to "0.8"', fadeOut=0.5, color="0.55 1 0.86 1", offset="0 0 6")
    out += stage(count=3, material="textures/sfx/vpring1", time=0.7, distribution="sphere 10 10 10", direction="cone 8",
                 speed=f'"{speed * 3 // 4}" to "{speed * 2 // 5}"', size=f'"{radius // 2}" to "{radius}"',
                 fadeIn=0.3, fadeOut=0.6, color="0.3 0.3 0.3 1", fadeColor="0 0 0 0", offset="0 0 20")
    # the light the jet throws on the hull and the floor, from a third of the way down
    out += f"\tlight\tlights/thruster {light} {JET_START + length // 3}\n"
    return out + "}\n"


text = HEADER
text += system("dropship1", "a nozzle under the hull", "textures/particles/thruster_jet", 200, 70, "0.2 0.78 0.62", 420,
               "260 0.2 0.65 0.52")
text += system("dropship_back", "a main engine at the stern", "textures/particles/thruster_main", 300, 64, "0.18 0.7 0.5", 620,
               "360 0.25 0.8 0.62")
out = Path(__file__).resolve().parents[2] / "base" / "particles" / "thruster.prt"
out.write_text(text, encoding="utf-8", newline="\r\n")
print("wrote", out)
