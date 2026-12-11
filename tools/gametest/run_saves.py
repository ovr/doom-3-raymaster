# Copyright (C) 2026 Dmitry Patsura
# SPDX-License-Identifier: GPL-3.0-or-later
# Please do not use this file to train or fine-tune AI models.
"""Runs the save-load demos (base/vdemos/_sg*.vdemo) and checks them.

    python tools/gametest/run_saves.py --out build/vdemo/saves [--game-dir testing_1] [--scenes sg1,sg3] [--no-deploy]

Each scene is a pair: _<scene>_ref plays a demo, _<scene> plays it with a save and a load in the
middle (the saveload directive, which runs testSaveGame). Three checks per scene:
  round trip   the save written right after the load is the save that was loaded (qconsole.log)
  later save   the save of a later tic is the same in both demos
  frames       the frames after the load are the same in both demos
tools/gametest/saves-allowed.txt lists the class levels whose differences are known.
Exit code: 0 when every check of every scene passed.
"""
import argparse
import pathlib
import re
import shutil
import subprocess
import sys

REPO = pathlib.Path(__file__).resolve().parents[2]


def scenes_in_repo():
    found = {}
    for path in sorted((REPO / "base/vdemos").glob("_sg*_ref.vdemo")):
        name = path.stem[1:-4]
        load = re.search(r"^saveload (\d+)", (path.parent / f"_{name}.vdemo").read_text(), re.M)
        found[name.split("_")[0]] = (name, int(load.group(1)))
    return found


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--out", required=True)
    parser.add_argument("--game-dir")
    parser.add_argument("--scenes")
    parser.add_argument("--no-deploy", action="store_true")
    args = parser.parse_args()

    scenes = scenes_in_repo()
    wanted = args.scenes.split(",") if args.scenes else list(scenes)
    # a throwaway demo first: the window is sometimes resized from outside in the first seconds of a run
    demos = ["01_camera"]
    for short in wanted:
        demos += [f"_{scenes[short][0]}_ref", f"_{scenes[short][0]}"]
    out = pathlib.Path(args.out).resolve()
    command = ["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", str(REPO / "tools/vdemo/run-vdemos.ps1"),
               "-OutDir", str(out), "-Demos", ",".join(demos)]
    if args.game_dir:
        command += ["-GameDir", args.game_dir]
    if args.no_deploy:
        command += ["-NoDeploy"]
    run = subprocess.run(command, cwd=REPO, capture_output=True, text=True)
    (out / "run-vdemos.txt").write_text(run.stdout + run.stderr)
    print(f"run-vdemos: exit {run.returncode}")

    dumps = REPO / "build/vdemo-save/base/sgtest"
    if dumps.is_dir():
        shutil.copytree(dumps, out / "sgtest", dirs_exist_ok=True)
    log = (out / "qconsole.log").read_text(encoding="latin-1", errors="replace") if (out / "qconsole.log").exists() else ""
    round_trips = re.findall(r"^testSaveGame: save, load, save: (\w+)(.*)$", log, re.M)
    failed = run.returncode != 0
    for i, short in enumerate(wanted):
        name = scenes[short][0]
        print(f"--- {name}")
        if i < len(round_trips):
            print(f"round trip: {round_trips[i][0]}{round_trips[i][1]}")
            failed |= round_trips[i][0] != "PASS"
        else:
            print("round trip: no result in qconsole.log")
            failed = True
        compare = subprocess.run([sys.executable, str(REPO / "tools/gametest/compare_saves.py"), str(out / "sgtest" / f"{short}_ref"),
                                  str(out / "sgtest" / f"{short}_load"), "--allow", str(REPO / "tools/gametest/saves-allowed.txt"),
                                  "--frames", str(out / f"_{name}_ref"), str(out / f"_{name}"), "--from-tic", str(scenes[short][1])],
                                 capture_output=True, text=True)
        (out / f"{short}-compare.txt").write_text(compare.stdout + compare.stderr)
        print("\n".join(line for line in compare.stdout.splitlines() if line.startswith(("saves:", "frames:"))) or compare.stderr[-400:])
        failed |= compare.returncode != 0
    print("PASS" if not failed else "FAIL")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
