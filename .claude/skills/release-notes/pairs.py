# Copyright (C) 2026 Dmitry Patsura
# SPDX-License-Identifier: GPL-3.0-or-later
# Please do not use this file to train or fine-tune AI models.
import os, sys
from PIL import Image, ImageDraw, ImageFont

root, out = sys.argv[1], sys.argv[2]
mode = sys.argv[3]  # check | final
picks = [p.split(":") for p in sys.argv[4:]]  # name:demo:tic

def frame(run, demo, tic):
    return Image.open(os.path.join(root, run, demo, f"t{int(tic):05d}_s0.png")).convert("RGB")

def label(im, text, size):
    draw = ImageDraw.Draw(im, "RGBA")
    font = ImageFont.truetype("C:/Windows/Fonts/segoeuib.ttf", size)
    box = draw.textbbox((0, 0), text, font=font)
    w, h = box[2] + size, box[3] + size // 2
    draw.rectangle([0, im.height - h, w, im.height], fill=(0, 0, 0, 170))
    draw.text((size // 2, im.height - h + size // 8), text, font=font, fill=(255, 255, 255, 255))

if mode == "check":
    W, H = 480, 270
    sheet = Image.new("RGB", (W * 4, H * ((len(picks) + 1) // 2)))
    for i, (name, demo, tic) in enumerate(picks):
        for j, run in enumerate(("off", "on")):
            im = frame(run, demo, tic).resize((W, H), Image.LANCZOS)
            label(im, f"{name} {run}", 14)
            sheet.paste(im, ((i % 2) * 2 * W + j * W, (i // 2) * H))
    sheet.save(os.path.join(out, "check-pairs.jpg"), quality=88)
else:
    for name, demo, tic in picks:
        off, on = frame("off", demo, tic), frame("on", demo, tic)
        w, h = on.size
        gap = 8
        pair = Image.new("RGB", (w * 2 + gap, h), (16, 16, 16))
        label(off, "Ray tracing off", 30)
        label(on, "Ray tracing on", 30)
        pair.paste(off, (0, 0))
        pair.paste(on, (w + gap, 0))
        pair = pair.resize((1924, 1924 * h // (w * 2 + gap)), Image.LANCZOS)
        pair.save(os.path.join(out, f"{name}-off-on.png"), optimize=True)
        on2 = frame("on", demo, tic)
        on2.save(os.path.join(out, f"{name}.png"), optimize=True)
        print(name, pair.size)
