#!/usr/bin/env python3
# Copyright 2026 Qore Technologies, s.r.o.; SPDX-License-Identifier: MIT
"""Check that Process::terminateTree() leaves no descendant stopped when the parent of a descendant ends after the
descendant has been stopped (see tree-reparent-fixture.c; Linux and macOS, where terminateTree() collects the
descendants of a process; qoretechnologies/qore#7987)."""
import argparse
import os
from pathlib import Path
import platform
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
with tempfile.TemporaryDirectory(prefix="qore-process-tree-reparent-") as temporary:
    library = Path(temporary) / ("fixture.dylib" if darwin else "fixture.so")
    build = ["cc", "-std=c11", "-O2", "-g", "-Wall", "-Wextra", "-Werror", str(source / "tree-reparent-fixture.c"),
             "-o", str(library)]
    build[1:1] = ["-dynamiclib"] if darwin else ["-shared", "-fPIC"]
    if not darwin:
        build.append("-ldl")
    subprocess.run(build, check=True)
    failed = []
    for mode in args.exec_modes or ("ast", "ir", "jit", "tiered"):
        report = Path(temporary) / f"report-{mode}.txt"
        pids = Path(temporary) / f"pids-{mode}.txt"
        command = [args.qore, "-b", "--enable-debug", f"--exec-mode={mode}", "-l", str(args.module.resolve()),
                   str(source / "tree-reparent.qtest"), "-v"]
        if args.valgrind:
            command = ["valgrind", "--leak-check=full", "--child-silent-after-fork=yes",
                       "--errors-for-leak-kinds=definite,indirect,possible", "--error-exitcode=97", *command]
        environment = {**os.environ, "TREE_REPARENT_FIXTURE_REPORT": str(report), "TREE_REPARENT_PIDS": str(pids),
                       ("DYLD_INSERT_LIBRARIES" if darwin else "LD_PRELOAD"): str(library)}
        if args.valgrind:
            environment["QORE_PCRE2_NO_JIT"] = "1"
        print("Checking exec mode", mode, flush=True)
        try:
            rc = subprocess.run(command, env=environment, timeout=args.timeout).returncode
        except subprocess.TimeoutExpired:
            print(f"{mode}: hung (no result after {args.timeout}s)", flush=True)
            failed.append(mode)
            continue
        # the fixture must have been active in the test process (it reports at exit, a line for each process that
        # loaded it, which is the test process only): P was killed after G was stopped, and G then had another
        # parent; on Linux, G was stopped by its PID
        lines = [line.split() for line in report.read_text().splitlines()] if report.exists() else []
        fields = [list(map(int, line)) for line in lines if len(line) == 4]
        opens = sum(f[1] for f in fields)
        killed = sum(f[2] for f in fields)
        reparented = sum(f[3] for f in fields)
        status = f"pidfd_open() failed: {opens}, P killed: {killed}, G reparented: {reparented}"
        if rc or len(fields) != 1 or len(lines) != 1 or killed != 1 or reparented != 1 or (not darwin and opens != 1):
            print(f"{mode}: exit code {rc}, report: {lines}, {status}", flush=True)
            failed.append(mode)
        else:
            print(f"{mode}: OK ({status})", flush=True)
    if failed:
        sys.exit("failed: " + ", ".join(failed))
