# Copyright (C) 2026 Dmitry Patsura
# SPDX-License-Identifier: GPL-3.0-or-later
# Please do not use this file to train or fine-tune AI models.
"""Runs the save-load demos (base/vdemos/_sg*.vdemo) and checks them.

    python tools/gametest/run_saves.py --out build/vdemo/saves [--game-dir testing_1] [--scenes sg1,sg3] [--no-deploy]

Each scene is a pair: _<scene>_ref plays a demo, _<scene> plays it with a save and a load in the
middle (the saveload directive, which runs testSaveGame). The checks of a scene:
  save twice      saving does not change what is saved (qconsole.log)
  round trip      the save written right after the load is the save that was loaded
  two tics later  the saves of two tics after the load are the same in both demos
  later           the saves of a much later tic and the frames after the load are the same in both demos
tools/gametest/saves-allowed.txt lists the fields whose differences are known; <out>/<scene>-*.txt
hold the full comparisons, show_save_fields.py prints one object of two dumps side by side.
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
    twice = re.findall(r"^testSaveGame: save twice: (\w+)(.*)$", log, re.M)
    failed = run.returncode != 0
    tool = [sys.executable, str(REPO / "tools/gametest/compare_saves.py")]
    allow = ["--allow", str(REPO / "tools/gametest/saves-allowed.txt")]
    for i, short in enumerate(wanted):
        name = scenes[short][0]
        print(f"--- {name}")
        if i < len(twice):
            print(f"save twice: {twice[i][0]}{twice[i][1]}")
            failed |= twice[i][0] != "PASS"
        else:
            print("save twice: no result in qconsole.log")
            failed = True
        # from the tic after the load: in the tic of the load the view weapon has no earlier pose to blend from
        frames = ["--frames", str(out / f"_{name}_ref"), str(out / f"_{name}"), "--from-tic", str(scenes[short][1] + 1)]
        for label, a, b, extra in (
                ("round trip", f"{short}_before", f"{short}_after", []),
                ("two tics later", f"{short}_ref_early", f"{short}_load_early", []),
                ("later", f"{short}_ref", f"{short}_load", frames)):
            compare = subprocess.run(tool + [str(out / "sgtest" / a), str(out / "sgtest" / b)] + allow + extra,
                                     capture_output=True, text=True)
            (out / f"{short}-{label.replace(' ', '-')}.txt").write_text(compare.stdout + compare.stderr)
            verdicts = [line for line in compare.stdout.splitlines() if line.startswith(("saves:", "frames:"))]
            print("\n".join(f"{label}: {line}" for line in verdicts) or compare.stderr[-400:])
            failed |= compare.returncode != 0
    print("PASS" if not failed else "FAIL")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
