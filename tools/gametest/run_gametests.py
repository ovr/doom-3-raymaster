# Copyright (C) 2026 Dmitry Patsura
# SPDX-License-Identifier: GPL-3.0-or-later
# Please do not use this file to train or fine-tune AI models.
"""Runs the trace test demos again and again: a race between threads shows only now and then.

    python tools/gametest/run_gametests.py --out build/vdemo/gametests [--repeat 10] [--game-dir testing_1]
        [--build-dir build/vs2022-x64/bin/Debug] [--timeout-scale 6] [--demos _tt1_physics]

Every repetition is one run of tools/gametest/run_traces.py into <out>/rep<NN> (its checks: the hashes of
testTraces twice and against traces-expected.txt, the answers of the batches and of the threads). The first repetition
deploys the binaries (those of --build-dir, else of Release), the others run what is deployed. Stops at
the first repetition that fails. Only one game runs on a machine: while another Doom3BFG.exe runs,
this waits for it to end. Exit code: 0 when every repetition passed.
"""
import argparse
import pathlib
import re
import subprocess
import sys
import time

REPO = pathlib.Path(__file__).resolve().parents[2]


def game_runs():
    listed = subprocess.run(["tasklist", "/FI", "IMAGENAME eq Doom3BFG.exe", "/NH"], capture_output=True, text=True)
    return "Doom3BFG" in listed.stdout


def run_once(out, args, deploy):
    """one run of run_traces.py, started when no game runs; its exit code and output"""
    command = [sys.executable, str(REPO / "tools/gametest/run_traces.py"), "--out", str(out)]
    for flag, value in (("--game-dir", args.game_dir), ("--demos", args.demos), ("--timeout-scale", args.timeout_scale)):
        if value:
            command += [flag, value]
    if deploy and args.build_dir:
        command += ["--build-dir", args.build_dir]
    if not deploy:
        command += ["--no-deploy"]
    for attempt in range(20):
        while game_runs():
            time.sleep(5)
        run = subprocess.run(command, cwd=REPO, capture_output=True, text=True)
        log = out / "run-vdemos.txt"
        # Another game started in between and nothing ran: run-vdemos.ps1 refused (PowerShell wraps the line of
        # the error), or the game saw the other one and left at once, without a log.
        refused = log.exists() and re.search(r"Doom3BFG\.exe\s+is\s+running", log.read_text(errors="replace"))
        if refused or (log.exists() and not (out / "qconsole.log").exists()):
            time.sleep(5)
            continue
        break
    return run.returncode, run.stdout + run.stderr


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--out", required=True)
    parser.add_argument("--repeat", type=int, default=10)
    parser.add_argument("--game-dir")
    parser.add_argument("--build-dir", help="the binaries to deploy, e.g. those of Debug")
    parser.add_argument("--timeout-scale", help="stretches the timeouts of the runs, for Debug")
    parser.add_argument("--demos")
    parser.add_argument("--no-deploy", action="store_true", help="run what is deployed, also the first time")
    args = parser.parse_args()

    root = pathlib.Path(args.out).resolve()
    root.mkdir(parents=True, exist_ok=True)
    passed = 0
    for rep in range(1, args.repeat + 1):
        out = root / f"rep{rep:02d}"
        started = time.time()
        code, text = run_once(out, args, deploy=rep == 1 and not args.no_deploy)
        (root / f"rep{rep:02d}.txt").write_text(text)
        lines = text.splitlines()
        hashes = sum(1 for line in lines if re.search(r"twice: PASS; expected: PASS; batch: PASS", line))
        threads = sum(1 for line in lines if re.search(r"threads \d+: split PASS, all PASS", line))
        verdict = "PASS" if code == 0 else "FAIL"
        print(f"rep {rep}/{args.repeat}: {verdict}, {hashes} tics with the expected hash and batches, {threads} on threads, "
              f"{time.time() - started:.0f} s", flush=True)
        if code != 0:
            print("\n".join(line for line in lines if "FAIL" in line or "exit" in line))
            break
        passed += 1
    print(f"{passed} of {args.repeat} repetitions passed: {'PASS' if passed == args.repeat else 'FAIL'}")
    return 0 if passed == args.repeat else 1


if __name__ == "__main__":
    sys.exit(main())
