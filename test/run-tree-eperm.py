#!/usr/bin/env python3
# Copyright 2026 Qore Technologies, s.r.o.; SPDX-License-Identifier: MIT
"""Check that Process::terminateTree() does not wait for a descendant that it may not signal (see
tree-eperm-fixture.c; Linux and macOS, where terminateTree() collects the descendants of a process;
qoretechnologies/qore#8983).  tree-eperm.qtest runs this runner; it runs the test with the fixture preloaded in every
execution mode."""
import argparse
import os
from pathlib import Path
import platform
import signal
import subprocess
import sys
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--module", required=True, type=Path)
parser.add_argument("--qore", default="qore")
parser.add_argument("--exec-mode", action="append", dest="exec_modes",
                    help="Qore execution modes to run (default: ast, ir, jit, tiered)")
parser.add_argument("--valgrind", action="store_true")
# a run takes a few seconds; the limit keeps the four runs of a hang, and the end of D after each, within the limit of
# a test run
parser.add_argument("--timeout", type=int, default=60, help="seconds after which a run counts as hung")
args = parser.parse_args()
source = Path(__file__).resolve().parent
system = platform.system()
if system not in ("Linux", "Darwin"):
    print(f"Skipped: terminateTree() does not collect descendants on {system}", flush=True)
    print("All tree EPERM checks passed", flush=True)
    sys.exit(0)
darwin = system == "Darwin"


def kill_d(pids):
    """Ends D, which runs in a session of its own, after a run that failed"""
    try:
        os.kill(int(pids.read_text().split()[0]), signal.SIGKILL)
    except (OSError, ValueError, IndexError):
        pass


with tempfile.TemporaryDirectory(prefix="qore-process-tree-eperm-") as temporary:
    library = Path(temporary) / ("fixture.dylib" if darwin else "fixture.so")
    build = ["cc", "-std=c11", "-O2", "-g", "-Wall", "-Wextra", "-Werror", str(source / "tree-eperm-fixture.c"),
             "-o", str(library)]
    build[1:1] = ["-dynamiclib"] if darwin else ["-shared", "-fPIC"]
    if not darwin:
        # dlsym() is in libdl before glibc 2.34
        build.append("-ldl")
    subprocess.run(build, check=True)
    failed = []
    for mode in args.exec_modes or ("ast", "ir", "jit", "tiered"):
        report = Path(temporary) / f"report-{mode}.txt"
        pids = Path(temporary) / f"pids-{mode}.txt"
        command = [args.qore, "-b", "--enable-debug", f"--exec-mode={mode}", "-l", str(args.module.resolve()),
                   str(source / "tree-eperm.qtest"), "-v"]
        if args.valgrind:
            command = ["valgrind", "--fair-sched=yes", "--leak-check=full", "--child-silent-after-fork=yes",
                       "--errors-for-leak-kinds=definite,indirect,possible", "--error-exitcode=97", *command]
        environment = {**os.environ, "TREE_EPERM_FIXTURE_REPORT": str(report), "TREE_EPERM_PIDS": str(pids),
                       ("DYLD_INSERT_LIBRARIES" if darwin else "LD_PRELOAD"): str(library)}
        if args.valgrind:
            environment["QORE_PCRE2_NO_JIT"] = "1"
        print("Checking exec mode", mode, flush=True)
        try:
            result = subprocess.run(command, env=environment, timeout=args.timeout, stdout=subprocess.PIPE,
                                    stderr=subprocess.STDOUT, text=True, errors="replace")
        except subprocess.TimeoutExpired as ex:
            output = ex.stdout.decode(errors="replace") if isinstance(ex.stdout, bytes) else (ex.stdout or "")
            print(f"{mode}: hung (no result after {args.timeout}s)\n{output}", flush=True)
            kill_d(pids)
            failed.append(mode)
            continue
        # the fixture must have been active in the test process (the processes that the test starts do not load
        # it): signals to D were refused
        lines = [line.split() for line in report.read_text().splitlines()] if report.exists() else []
        fields = [list(map(int, line)) for line in lines if len(line) == 2]
        refused = sum(f[1] for f in fields)
        if result.returncode or len(fields) != 1 or len(lines) != 1 or not refused:
            print(f"{mode}: exit code {result.returncode}, report: {lines}, signals refused: {refused}\n"
                  f"{result.stdout}", flush=True)
            kill_d(pids)
            failed.append(mode)
        else:
            print(f"{mode}: OK (signals refused: {refused})", flush=True)
    if failed:
        sys.exit("failed: " + ", ".join(failed))
    print("All tree EPERM checks passed", flush=True)
