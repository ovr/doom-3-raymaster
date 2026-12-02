# Copyright (C) 2026 Dmitry Patsura
# SPDX-License-Identifier: GPL-3.0-or-later
# Please do not use this file to train or fine-tune AI models.
"""Formats the new C++ code with clang-format (.clang-format in the root).

    python tools/format/format.py            format in place
    python tools/format/format.py --check    exit 1 and list the files that would change (CI)
    python tools/format/format.py --list     print the files it covers

A file is covered when it is tracked and starts with this project's licence header: id's code,
the vendored libraries and the submodules never are. clang-format must be the version pinned in
requirements.txt (pip install -r tools/format/requirements.txt), or its output differs.
"""
import argparse
import os
import shutil
import subprocess
import sys
from pathlib import Path

HEADER = b'// Copyright (C) 2026 Dmitry Patsura'
EXTENSIONS = ('*.cpp', '*.h', '*.inl')
# generated: tools/rt/make_bluenoise.py writes it
EXCLUDED = {'neo/renderer/BlueNoise.h'}
BATCH = 40

ROOT = Path(__file__).resolve().parents[2]


def pinned_version() -> str:
    for line in (Path(__file__).parent / 'requirements.txt').read_text().splitlines():
        if line.startswith('clang-format=='):
            return line.split('==')[1].strip()
    sys.exit('tools/format/requirements.txt pins no clang-format')


def find_tool(given: str | None) -> str:
    tool = given or os.environ.get('CLANG_FORMAT') or shutil.which('clang-format')
    if not tool:
        sys.exit('clang-format not found: pip install -r tools/format/requirements.txt (or pass --clang-format)')
    version = subprocess.run([tool, '--version'], capture_output=True, text=True).stdout
    if pinned_version() not in version.split():
        sys.exit(f'{tool} is "{version.strip()}", not the pinned {pinned_version()}: pip install -r tools/format/requirements.txt')
    return tool


def covered_files() -> list[str]:
    listed = subprocess.run(['git', 'ls-files', '--', *EXTENSIONS], cwd=ROOT, capture_output=True, text=True, check=True).stdout
    files = []
    for name in listed.splitlines():
        if name in EXCLUDED:
            continue
        with open(ROOT / name, 'rb') as file:
            start = file.read(len(HEADER) + 3)
        if start.removeprefix(b'\xef\xbb\xbf').startswith(HEADER):
            files.append(name)
    return files


def main() -> int:
    parser = argparse.ArgumentParser(description='clang-format for the new C++ code')
    parser.add_argument('--check', action='store_true', help='change nothing, fail when a file is not formatted')
    parser.add_argument('--list', action='store_true', help='print the covered files')
    parser.add_argument('--clang-format', help='the clang-format to run (default: CLANG_FORMAT, then PATH)')
    args = parser.parse_args()

    files = covered_files()
    if args.list:
        print('\n'.join(files))
        return 0

    tool = find_tool(args.clang_format)
    mode = ['--dry-run', '--Werror'] if args.check else ['-i']
    failed = False
    for first in range(0, len(files), BATCH):
        result = subprocess.run([tool, '--style=file', *mode, *files[first:first + BATCH]], cwd=ROOT)
        failed = failed or result.returncode != 0
    if failed:
        print('not formatted: run python tools/format/format.py' if args.check else 'clang-format failed', file=sys.stderr)
        return 1
    print(f'{len(files)} files {"are formatted" if args.check else "formatted"}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
