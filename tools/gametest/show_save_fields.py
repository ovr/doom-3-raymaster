# Copyright (C) 2026 Dmitry Patsura
# SPDX-License-Identifier: GPL-3.0-or-later
# Please do not use this file to train or fine-tune AI models.
"""Prints the fields of one object of two save dumps side by side, the differing ones marked.

    python tools/gametest/show_save_fields.py <dump a> <dump b> <object name or section> [--level <class>] [--all]

A field is one Write call of the game code (depth 0 of <dump>.fields); its bytes are shown as hex and,
when 4 bytes long, as an int and a float. Without --all only the fields that differ are printed.
"""
import argparse
import pathlib
import struct
import sys

from compare_saves import load


def fields_of(prefix, name, level):
    data, regions, fields = load(prefix)
    out = []
    for i, (offset, _, cls, lvl, nm) in enumerate(regions):
        if (nm == name or (not nm and lvl == name)) and (level is None or lvl == level):
            end = regions[i + 1][0] if i + 1 < len(regions) else len(data)
            top = [f for f in fields if offset <= f[0] < end and f[2] == 0]
            for k, f in enumerate(top):
                stop = top[k + 1][0] if k + 1 < len(top) else end
                out.append((lvl, f[1], data[f[0]:stop]))
    return out


def strings_of(prefix):
    """checksum -> text of the strings a dump wrote."""
    out = {}
    for line in pathlib.Path(prefix + ".strings").read_text(encoding="latin-1").splitlines():
        key, _, value = line.partition("\t")
        if len(key) == 8:
            out[key] = value
    return out


def text(raw, strings):
    if len(raw) == 4 and raw.hex() in strings:
        return f"{raw.hex()} '{strings[raw.hex()][:60]}'"
    if len(raw) == 4:
        return f"{raw.hex()} int {struct.unpack('>i', raw)[0]} float {struct.unpack('>f', raw)[0]:g}"
    return raw[:24].hex() + ("..." if len(raw) > 24 else "") + f" ({len(raw)} bytes)"


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("a")
    parser.add_argument("b")
    parser.add_argument("name")
    parser.add_argument("--level")
    parser.add_argument("--all", action="store_true")
    args = parser.parse_args()
    fa, fb = fields_of(args.a, args.name, args.level), fields_of(args.b, args.name, args.level)
    sa, sb = strings_of(args.a), strings_of(args.b)
    for i in range(max(len(fa), len(fb))):
        a = fa[i] if i < len(fa) else ("", "", b"")
        b = fb[i] if i < len(fb) else ("", "", b"")
        differs = a[2] != b[2] or a[1] != b[1]
        if differs or args.all:
            print(f"{'*' if differs else ' '} {a[0] or b[0]} {a[1] or b[1]}: {text(a[2], sa)} | {text(b[2], sb)}")
            if differs and len(a[2]) == len(b[2]) > 4:
                # a long field: the first few 4-byte words that differ
                words = [k for k in range(0, len(a[2]), 4) if a[2][k:k + 4] != b[2][k:k + 4]]
                shown = ", ".join(f"+{k}: {a[2][k:k + 4].hex()} | {b[2][k:k + 4].hex()}" for k in words[:6])
                print(f"    {len(words)} words differ: {shown}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
