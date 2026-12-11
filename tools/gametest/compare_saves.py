# Copyright (C) 2026 Dmitry Patsura
# SPDX-License-Identifier: GPL-3.0-or-later
# Please do not use this file to train or fine-tune AI models.
"""Compares two save streams written by the game's dumpSaveGame command, and optionally the frames of two demos.

    python tools/gametest/compare_saves.py <dir>/sgtest/<a> <dir>/sgtest/<b> [--frames <demo a> <demo b> --from-tic N]

A dump is <name>.save (the stream), <name>.regions (offset, object id, class, class level, name) and
<name>.fields (offset, file:line of the Write call). Regions are matched by object id and class level,
so one more object in a save does not make every object after it differ. --allow <file> lists class
levels whose differences are known (one per line, '#' comments): they are printed but do not fail.
Exit code: 0 when nothing differs outside the allowed levels, 1 otherwise.
"""
import argparse
import bisect
import pathlib
import sys
from collections import OrderedDict


def load(prefix):
    data = pathlib.Path(prefix + ".save").read_bytes()
    regions = []
    for line in pathlib.Path(prefix + ".regions").read_text(encoding="latin-1").splitlines():
        offset, ident, cls, level, name = (line.split("\t") + [""] * 5)[:5]
        regions.append((int(offset), int(ident), cls, level, name))
    fields = []
    for line in pathlib.Path(prefix + ".fields").read_text(encoding="latin-1").splitlines():
        offset, where = line.split("\t")
        fields.append((int(offset), where))
    return data, regions, fields


def field_at(fields, offsets, offset):
    i = bisect.bisect_right(offsets, offset) - 1
    return fields[i][1] if i >= 0 else "?"


def compare_saves(a, b, allowed):
    data_a, regions_a, fields_a = load(a)
    data_b, regions_b, _ = load(b)
    offsets_a = [f[0] for f in fields_a]
    by_key = {}
    for i, r in enumerate(regions_b):
        by_key.setdefault((r[1], r[3]), []).append(i)
    diffs = OrderedDict()
    only_a = []
    matched = set()
    for i, (offset, ident, cls, level, name) in enumerate(regions_a):
        candidates = by_key.get((ident, level), [])
        if not candidates:
            only_a.append(f"{cls} '{name}' ({level})")
            continue
        j = candidates.pop(0)
        matched.add(j)
        end_a = regions_a[i + 1][0] if i + 1 < len(regions_a) else len(data_a)
        end_b = regions_b[j + 1][0] if j + 1 < len(regions_b) else len(data_b)
        part_a, part_b = data_a[offset:end_a], data_b[regions_b[j][0]:end_b]
        if part_a == part_b:
            continue
        at = next((k for k in range(min(len(part_a), len(part_b))) if part_a[k] != part_b[k]), min(len(part_a), len(part_b)))
        entry = diffs.setdefault(level, [0, ""])
        if entry[0] == 0:
            entry[1] = (f"{cls} '{name}' at {field_at(fields_a, offsets_a, offset + at)}, +{at} of {len(part_a)}/{len(part_b)} bytes: "
                        f"{part_a[at:at + 8].hex()} | {part_b[at:at + 8].hex()}")
        entry[0] += 1
    only_b = [f"{r[2]} '{r[4]}' ({r[3]})" for j, r in enumerate(regions_b) if j not in matched]

    failed = 0
    for text in only_a:
        print("  only in the first save:", text)
    for text in only_b:
        print("  only in the second save:", text)
    failed += len(only_a) + len(only_b)
    for level, (count, first) in diffs.items():
        known = level in allowed
        print(f"  {level}: {count}{' (allowed)' if known else ''}, first {first}")
        if not known:
            failed += count
    total = sum(d[0] for d in diffs.values())
    print(f"saves: {'PASS' if failed == 0 else 'FAIL'}, {total} of {len(regions_a)} regions differ in {len(diffs)} classes, "
          f"{len(only_a)} only in the first, {len(only_b)} only in the second")
    return failed


def compare_frames(dir_a, dir_b, from_tic):
    names_a = {p.name for p in pathlib.Path(dir_a).glob("t*_s*.png")}
    names_b = {p.name for p in pathlib.Path(dir_b).glob("t*_s*.png")}
    wanted = sorted(n for n in names_a if int(n[1:6]) >= from_tic)
    missing = [n for n in wanted if n not in names_b]
    differing = [n for n in wanted if n in names_b
                 and (pathlib.Path(dir_a) / n).read_bytes() != (pathlib.Path(dir_b) / n).read_bytes()]
    for n in missing[:10]:
        print("  missing in the second run:", n)
    if differing:
        print("  frames that differ:", ", ".join(differing[:12]) + (" ..." if len(differing) > 12 else ""))
    ok = not missing and not differing and wanted
    print(f"frames: {'PASS' if ok else 'FAIL'}, {len(differing)} of {len(wanted)} differ from tic {from_tic}, {len(missing)} missing")
    return 0 if ok else 1


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("a")
    parser.add_argument("b")
    parser.add_argument("--allow")
    parser.add_argument("--frames", nargs=2, metavar=("DIR_A", "DIR_B"))
    parser.add_argument("--from-tic", type=int, default=0)
    args = parser.parse_args()
    allowed = set()
    if args.allow:
        for line in pathlib.Path(args.allow).read_text().splitlines():
            line = line.split("#")[0].strip()
            if line:
                allowed.add(line)
    failed = compare_saves(args.a, args.b, allowed)
    if args.frames:
        failed += compare_frames(args.frames[0], args.frames[1], args.from_tic)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
