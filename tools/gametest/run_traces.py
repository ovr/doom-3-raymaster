# Copyright (C) 2026 Dmitry Patsura
# SPDX-License-Identifier: GPL-3.0-or-later
# Please do not use this file to train or fine-tune AI models.
"""Runs the trace test demos (base/vdemos/_tt*.vdemo) and checks the hashes of testTraces.

    python tools/gametest/run_traces.py --out build/vdemo/traces [--game-dir testing_1] [--demos _tt1_physics] [--update]

A demo asks testTraces at a few tics, twice at each. The checks of a tic:
  twice     the two hashes of the tic are the same: a query changes nothing that a query reads
  expected  the hash is the one of tools/gametest/traces-expected.txt
--update writes the hashes of this run to that file: do it only when the answers are meant to change
(the game data, the demo or the queries changed), and say why in the commit.
The frames are not written (vdemo_capture 0). <out>/traces.txt holds the lines of testTraces with
the time of every kind of query. Exit code: 0 when every check passed.
"""
import argparse
import pathlib
import re
import subprocess
import sys

REPO = pathlib.Path(__file__).resolve().parents[2]
EXPECTED = REPO / "tools/gametest/traces-expected.txt"
HEADER = """# Copyright (C) 2026 Dmitry Patsura
# SPDX-License-Identifier: GPL-3.0-or-later
# Please do not use this file to train or fine-tune AI models.
# The hashes of testTraces in the demos base/vdemos/_tt*.vdemo: <demo> <tic> <queries> <hash>.
# Written by tools/gametest/run_traces.py --update.
"""


def read_expected():
    found = {}
    if EXPECTED.exists():
        for line in EXPECTED.read_text().splitlines():
            if line.strip() and not line.startswith("#"):
                demo, tic, queries, value = line.split()
                found[(demo, int(tic))] = (int(queries), value)
    return found


def read_log(log):
    """(demo, tic) -> list of (queries, hash), and the lines of testTraces per (demo, tic)"""
    hashes, lines = {}, {}
    key = None
    for line in log.splitlines():
        asked = re.match(r"vdemo (\S+): tic (\d+): testTraces", line)
        if asked:
            key = (asked.group(1), int(asked.group(2)))
            continue
        if key is None or not (line.startswith("testTraces:") or line.startswith("  ")):
            continue
        lines.setdefault(key, []).append(line)
        answer = re.match(r"testTraces: hash ([0-9a-f]+) of (\d+) results", line)
        if answer:
            hashes.setdefault(key, []).append((int(answer.group(2)), answer.group(1)))
    return hashes, lines


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--out", required=True)
    parser.add_argument("--game-dir")
    parser.add_argument("--demos")
    parser.add_argument("--no-deploy", action="store_true")
    parser.add_argument("--update", action="store_true")
    args = parser.parse_args()

    demos = args.demos.split(",") if args.demos else sorted(p.stem for p in (REPO / "base/vdemos").glob("_tt*.vdemo"))
    out = pathlib.Path(args.out).resolve()
    out.mkdir(parents=True, exist_ok=True)
    script = str(REPO / "tools/vdemo/run-vdemos.ps1")
    call = f"& '{script}' -OutDir '{out}' -Demos {','.join(demos)} -ExtraArgs '+set','vdemo_capture','0'"
    if args.game_dir:
        call += f" -GameDir '{args.game_dir}'"
    if args.no_deploy:
        call += " -NoDeploy"
    run = subprocess.run(["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-Command", call + "; exit $LASTEXITCODE"],
                         cwd=REPO, capture_output=True, text=True)
    (out / "run-vdemos.txt").write_text(run.stdout + run.stderr)
    print(f"run-vdemos: exit {run.returncode}")

    log_path = out / "qconsole.log"
    log = log_path.read_text(encoding="latin-1", errors="replace") if log_path.exists() else ""
    hashes, lines = read_log(log)
    (out / "traces.txt").write_text("".join(f"{demo} tic {tic}\n" + "\n".join(text) + "\n" for (demo, tic), text in lines.items()))

    expected = read_expected()
    failed = run.returncode != 0
    for demo in demos:
        tics = sorted(tic for (name, tic) in hashes if name == demo)
        if not tics:
            print(f"{demo}: FAIL, no testTraces in qconsole.log")
            failed = True
        for tic in tics:
            got = hashes[(demo, tic)]
            twice = len(got) > 1 and all(g == got[0] for g in got)
            want = expected.get((demo, tic))
            if args.update:
                state = "written"
            elif want is None:
                state = "FAIL, not in traces-expected.txt"
            else:
                state = "PASS" if want == got[0] else f"FAIL, expected {want[1]}"
            print(f"{demo} tic {tic}: hash {got[0][1]} of {got[0][0]}; twice: {'PASS' if twice else 'FAIL'}; expected: {state}")
            failed = failed or not twice or state.startswith("FAIL")
    if args.update and not failed:
        kept = {key: value for key, value in expected.items() if key[0] not in demos}
        kept.update({key: value[0] for key, value in hashes.items() if key[0] in demos})
        EXPECTED.write_text(HEADER + "".join(f"{demo} {tic} {queries} {value}\n" for (demo, tic), (queries, value) in sorted(kept.items())))
    print("FAIL" if failed else "PASS")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
