# Copyright (C) 2026 Dmitry Patsura
# SPDX-License-Identifier: GPL-3.0-or-later
# Please do not use this file to train or fine-tune AI models.
"""Compares two save streams written by the game's dumpSaveGame command, and optionally the frames of two demos.

    python tools/gametest/compare_saves.py <dir>/sgtest/<a> <dir>/sgtest/<b> [--allow <file>] [--verbose]
        [--frames <demo a> <demo b> --from-tic N]

A dump is <name>.save (the stream), <name>.regions (offset, object id, class, class level, name) and
<name>.fields (offset, file:line of the Write call, nesting depth). Regions are matched by object id
and class level, so one more object in a save does not make every object after it differ. Inside a
region the fields are compared one by one; a field is named by the chain of Write calls around it.

--allow <file> lists fields whose differences are known. A line is `<File.cpp>: <source line>`, the
text of the Write call as it stands in neo/ (so it survives line shifts); it allows every field with
that call in its chain. `<File.cpp> [<class>]: ...` allows it in objects of that class only.
'#' lines are comments. Allowed differences are counted but do not fail.

--frames compares the frames of two demos from a tic on. What a load does not keep (smoke, decals)
and the poses it refreshes move a few pixels, so a frame differs when more than --frame-share of its
pixels change by more than 16 levels of 255.
Exit code: 0 when nothing differs outside the allowed fields, 1 otherwise.
"""
import argparse
import pathlib
import sys
from collections import Counter, OrderedDict

REPO = pathlib.Path(__file__).resolve().parents[2]
FRAME_LEVELS = 16


def load(prefix):
    data = pathlib.Path(prefix + ".save").read_bytes()
    regions = []
    for line in pathlib.Path(prefix + ".regions").read_text(encoding="latin-1").splitlines():
        offset, ident, cls, level, name = (line.split("\t") + [""] * 5)[:5]
        regions.append((int(offset), int(ident), cls, level, name))
    fields = []
    for line in pathlib.Path(prefix + ".fields").read_text(encoding="latin-1").splitlines():
        offset, where, depth = line.split("\t")
        fields.append((int(offset), where, int(depth)))
    return data, regions, fields


def region_slices(regions, fields, size):
    """For every region: (end offset, first field index, end field index)."""
    out, k = [], 0
    for i, region in enumerate(regions):
        end = regions[i + 1][0] if i + 1 < len(regions) else size
        while k < len(fields) and fields[k][0] < region[0]:
            k += 1
        first = k
        while k < len(fields) and fields[k][0] < end:
            k += 1
        out.append((end, first, k))
    return out


def leaves(data, fields, first, last, start, end):
    """The innermost fields of a region: (chain of Write calls, bytes)."""
    out, stack = [], []
    if first == last or fields[first][0] > start:
        out.append((("?",), data[start:fields[first][0] if first < last else end]))
    for k in range(first, last):
        offset, where, depth = fields[k]
        del stack[depth:]
        stack.append(where)
        stop = fields[k + 1][0] if k + 1 < last else end
        if stop > offset:
            out.append((tuple(stack), data[offset:stop]))
    return out


class Allowed:
    def __init__(self, path):
        self.entries = set()
        self.used = Counter()
        self.lines = {}
        if path:
            for line in pathlib.Path(path).read_text().splitlines():
                if line.strip() and not line.startswith("#"):
                    name, text = line.split(":", 1)
                    name, _, cls = name.partition("[")
                    self.entries.add((name.strip(), text.strip(), cls.strip(" ]")))

    def source(self, where):
        """(file name, source text) of a 'File.cpp:123' site."""
        if where not in self.lines:
            name, _, number = where.partition(":")
            text = ""
            for path in sorted((REPO / "neo").rglob(name)):
                rows = path.read_text(encoding="latin-1").splitlines()
                if number.isdigit() and int(number) <= len(rows):
                    text = rows[int(number) - 1].strip()
                    if any(e[:2] == (name, text) for e in self.entries):
                        break
            self.lines[where] = (name, text)
        return self.lines[where]

    def covers(self, chain, cls):
        for where in chain:
            for key in (self.source(where) + ("",), self.source(where) + (cls,)):
                if key in self.entries:
                    self.used[key] += 1
                    return True
        return False


def compare_saves(a, b, allowed, verbose=False):
    data_a, regions_a, fields_a = load(a)
    data_b, regions_b, fields_b = load(b)
    slices_a = region_slices(regions_a, fields_a, len(data_a))
    slices_b = region_slices(regions_b, fields_b, len(data_b))
    by_key = {}
    for i, r in enumerate(regions_b):
        by_key.setdefault((r[1], r[3]), []).append(i)
    levels = OrderedDict()   # level -> [failing regions, allowed regions, first failing text]
    sites = Counter()
    only_a, matched = [], set()
    for i, (offset, ident, cls, level, name) in enumerate(regions_a):
        candidates = by_key.get((ident, level), [])
        if not candidates:
            only_a.append(f"{cls} '{name}' ({level})")
            continue
        j = candidates.pop(0)
        matched.add(j)
        if data_a[offset:slices_a[i][0]] == data_b[regions_b[j][0]:slices_b[j][0]]:
            continue
        la = leaves(data_a, fields_a, slices_a[i][1], slices_a[i][2], offset, slices_a[i][0])
        lb = leaves(data_b, fields_b, slices_b[j][1], slices_b[j][2], regions_b[j][0], slices_b[j][0])
        bad = []
        for k in range(max(len(la), len(lb))):
            fa = la[k] if k < len(la) else (("end",), b"")
            fb = lb[k] if k < len(lb) else (("end",), b"")
            if fa[0] != fb[0]:
                # another sequence of fields from here on: only the first one can be named
                if not allowed.covers(fa[0], cls) and not allowed.covers(fb[0], cls):
                    bad.append((" > ".join(fa[0]) + " (other fields follow in the second save)", fa[1], fb[1]))
                break
            if fa[1] != fb[1] and not allowed.covers(fa[0], cls):
                bad.append((" > ".join(fa[0]), fa[1], fb[1]))
        entry = levels.setdefault(level, [0, 0, ""])
        if not bad:
            entry[1] += 1
            continue
        entry[0] += 1
        for site, _, _ in bad:
            sites[(level, site)] += 1
        text = f"{cls} '{name}' at {bad[0][0]}: {bad[0][1][:8].hex()} | {bad[0][2][:8].hex()}"
        if len(bad) > 1:
            text += f" and {len(bad) - 1} more fields"
        if not entry[2]:
            entry[2] = text
        if verbose:
            print(f"    {level}: {text}")
    only_b = [f"{r[2]} '{r[4]}' ({r[3]})" for j, r in enumerate(regions_b) if j not in matched]

    for text in only_a:
        print("  only in the first save:", text)
    for text in only_b:
        print("  only in the second save:", text)
    for level, (bad, known, first) in levels.items():
        if bad:
            print(f"  {level}: {bad} regions, first {first}")
    if verbose:
        for (level, site), count in sites.most_common():
            print(f"    {count:5d} {level} {site}")
    failed = sum(e[0] for e in levels.values())
    known = sum(e[1] for e in levels.values())
    for (name, text, only), count in sorted(allowed.used.items()):
        print(f"  allowed: {count} fields at {name}{' [' + only + ']' if only else ''}: {text}")
    print(f"saves: {'PASS' if failed + len(only_a) + len(only_b) == 0 else 'FAIL'}, {failed} of {len(regions_a)} regions differ"
          f" in {sum(1 for e in levels.values() if e[0])} classes, {known} more only in allowed fields,"
          f" {len(only_a)} only in the first, {len(only_b)} only in the second")
    return failed + len(only_a) + len(only_b)


def changed_pixels(path_a, path_b):
    """Pixels whose colour differs by more than FRAME_LEVELS of 255 in a channel."""
    from PIL import Image, ImageChops
    with Image.open(path_a) as image_a, Image.open(path_b) as image_b:
        if image_a.size != image_b.size:
            return image_a.size[0] * image_a.size[1], image_a.size[0] * image_a.size[1]
        diff = ImageChops.difference(image_a.convert("RGB"), image_b.convert("RGB"))
        r, g, b = diff.split()
        histogram = ImageChops.lighter(ImageChops.lighter(r, g), b).histogram()
        return sum(histogram[FRAME_LEVELS + 1:]), image_a.size[0] * image_a.size[1]


def compare_frames(dir_a, dir_b, from_tic, share):
    names_a = {p.name for p in pathlib.Path(dir_a).glob("t*_s*.png")}
    names_b = {p.name for p in pathlib.Path(dir_b).glob("t*_s*.png")}
    wanted = sorted(n for n in names_a if int(n[1:6]) >= from_tic)
    missing = [n for n in wanted if n not in names_b]
    differing, worst = [], (0, "")
    for n in wanted:
        if n in names_b and (pathlib.Path(dir_a) / n).read_bytes() != (pathlib.Path(dir_b) / n).read_bytes():
            changed, total = changed_pixels(pathlib.Path(dir_a) / n, pathlib.Path(dir_b) / n)
            worst = max(worst, (changed, n))
            if changed > share * total:
                differing.append(f"{n} ({changed} pixels)")
    for n in missing[:10]:
        print("  missing in the second run:", n)
    if differing:
        print("  frames that differ:", ", ".join(differing[:12]) + (" ..." if len(differing) > 12 else ""))
    ok = not missing and not differing and wanted
    print(f"frames: {'PASS' if ok else 'FAIL'}, {len(differing)} of {len(wanted)} differ from tic {from_tic}, {len(missing)} missing,"
          f" most changed pixels {worst[0]} in {worst[1] or 'none'}")
    return 0 if ok else 1


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("a")
    parser.add_argument("b")
    parser.add_argument("--allow")
    parser.add_argument("--frames", nargs=2, metavar=("DIR_A", "DIR_B"))
    parser.add_argument("--from-tic", type=int, default=0)
    parser.add_argument("--frame-share", type=float, default=0.0005,
                        help="share of a frame's pixels that may change by more than 16 levels (default 0.0005)")
    parser.add_argument("--verbose", action="store_true", help="every region that differs and a count per field")
    args = parser.parse_args()
    failed = compare_saves(args.a, args.b, Allowed(args.allow), args.verbose)
    if args.frames:
        failed += compare_frames(args.frames[0], args.frames[1], args.from_tic, args.frame_share)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
