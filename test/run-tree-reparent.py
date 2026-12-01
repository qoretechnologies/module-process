#!/usr/bin/env python3
# Copyright 2026 Qore Technologies, s.r.o.; SPDX-License-Identifier: MIT
"""Check that Process::terminateTree() leaves no descendant stopped when the parent of a descendant ends after the
descendant has been stopped (see tree-reparent-fixture.c; Linux and macOS, where terminateTree() collects the
descendants of a process; qoretechnologies/qore#7987)."""
import argparse
import os
from pathlib import Path
import platform
import shutil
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
parser.add_argument("--timeout", type=int, default=300, help="seconds after which a run counts as hung")
args = parser.parse_args()
source = Path(__file__).resolve().parent
system = platform.system()
if system not in ("Linux", "Darwin"):
    print(f"Skipped: terminateTree() does not collect descendants on {system}", flush=True)
    sys.exit(0)
darwin = system == "Darwin"


def show_failure(name, output, report, pids):
    """Prints the output of a failed run, the fixture's report and the PIDs that the test wrote."""
    if isinstance(output, bytes):
        output = output.decode(errors="replace")
    print(f"----- {name}: output of the test", flush=True)
    print(output or "(none)", flush=True)
    for label, path in (("fixture report", report), ("PIDs (P G R)", pids)):
        print(f"----- {name}: {label} ({path.name})", flush=True)
        print(path.read_text() if path.exists() else "(missing)", flush=True)
    print(f"----- {name}: end", flush=True)


with tempfile.TemporaryDirectory(prefix="qore-process-tree-reparent-") as temporary:
    library = Path(temporary) / ("fixture.dylib" if darwin else "fixture.so")
    build = ["cc", "-std=c11", "-O2", "-g", "-Wall", "-Wextra", "-Werror", str(source / "tree-reparent-fixture.c"),
             "-o", str(library)]
    build[1:1] = ["-dynamiclib"] if darwin else ["-shared", "-fPIC"]
    if not darwin:
        build.append("-ldl")
    subprocess.run(build, check=True)
    failed = []
    # on Linux, G is stopped by its PID (pidfd_open() fails for it) in one run, and through its process descriptor in
    # another (see the fixture); each case of the test runs in a process of its own, as the fixture acts once: G is
    # given a parent outside the tree ("reparented"), or, on Linux, to the process, a subreaper ("adopted"), which the
    # test makes with python3 (it skips the case without it)
    runs = [(mode, fixture, case) for mode in args.exec_modes or ("ast", "ir", "jit", "tiered")
            for fixture in (("pid",) if darwin else ("pid", "pidfd"))
            for case in (("reparented",) if darwin or not shutil.which("python3") else ("reparented", "adopted"))]
    for mode, fixture, case in runs:
        name = f"{mode} ({fixture}, {case})"
        report = Path(temporary) / f"report-{mode}-{fixture}-{case}.txt"
        pids = Path(temporary) / f"pids-{mode}-{fixture}-{case}.txt"
        command = [args.qore, "-b", "--enable-debug", f"--exec-mode={mode}", "-l", str(args.module.resolve()),
                   str(source / "tree-reparent.qtest"), "-v"]
        if args.valgrind:
            command = ["valgrind", "--leak-check=full", "--child-silent-after-fork=yes",
                       "--errors-for-leak-kinds=definite,indirect,possible", "--error-exitcode=97", *command]
        environment = {**os.environ, "TREE_REPARENT_FIXTURE_REPORT": str(report), "TREE_REPARENT_PIDS": str(pids),
                       "TREE_REPARENT_MODE": fixture, "TREE_REPARENT_CASE": case,
                       ("DYLD_INSERT_LIBRARIES" if darwin else "LD_PRELOAD"): str(library)}
        if args.valgrind:
            environment["QORE_PCRE2_NO_JIT"] = "1"
        print("Checking exec mode", name, flush=True)
        try:
            # the output is shown in full with a failure only, with the fixture's report and the PIDs of the test
            result = subprocess.run(command, env=environment, timeout=args.timeout, stdout=subprocess.PIPE,
                                    stderr=subprocess.STDOUT, text=True, errors="replace")
            rc = result.returncode
            output = result.stdout
        except subprocess.TimeoutExpired as ex:
            print(f"{name}: hung (no result after {args.timeout}s)", flush=True)
            show_failure(name, ex.stdout, report, pids)
            failed.append(name)
            # G runs in a session of its own and is not ended with the test process
            try:
                os.kill(int(pids.read_text().split()[1]), signal.SIGKILL)
            except (OSError, ValueError, IndexError):
                pass
            continue
        # the fixture must have been active in the test process (it reports at exit, a line for each process that
        # loaded it, which is the test process only): P was killed after G was stopped, and G then had another
        # parent (the process, in the "adopted" case); on Linux, G was stopped by its PID (pidfd_open() failed for
        # it), or through its descriptor
        lines = [line.split() for line in report.read_text().splitlines()] if report.exists() else []
        fields = [list(map(int, line)) for line in lines if len(line) == 5]
        opens = sum(f[1] for f in fields)
        killed = sum(f[2] for f in fields)
        reparented = sum(f[3] for f in fields)
        pidfd_stops = sum(f[4] for f in fields)
        status = (f"pidfd_open() failed: {opens}, P killed: {killed}, G reparented: {reparented}, "
                  f"stops through the descriptor: {pidfd_stops}")
        # valgrind does not implement pidfd_send_signal(), so G is stopped by its PID in the pidfd run (see the fixture)
        expected = (0, 0 if args.valgrind else 1) if fixture == "pidfd" else ((0 if darwin else 1), 0)
        if (rc or len(fields) != 1 or len(lines) != 1 or killed != 1 or reparented != (2 if case == "adopted" else 1)
                or (opens, pidfd_stops) != expected):
            print(f"{name}: exit code {rc}, report: {lines}, {status}", flush=True)
            show_failure(name, output, report, pids)
            failed.append(name)
        else:
            print(f"{name}: OK ({status})", flush=True)
    if failed:
        sys.exit("failed: " + ", ".join(failed))
