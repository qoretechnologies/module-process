#!/usr/bin/env python3
# Copyright 2026 Qore Technologies, s.r.o.; SPDX-License-Identifier: MIT
"""Check that the end status of a child is collected when its end cannot be watched because it is exiting
(see exit-watch-esrch-fixture.c; macOS and the BSDs, where the end of a child is watched with a kqueue)."""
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
parser.add_argument("--timeout", type=int, default=300, help="seconds after which a run counts as hung")
args = parser.parse_args()
source = Path(__file__).resolve().parent
system = platform.system()
if system not in ("Darwin", "FreeBSD", "OpenBSD", "DragonFly"):
    print(f"Skipped: the fixture does not support {system}", flush=True)
    sys.exit(0)
darwin = system == "Darwin"
with tempfile.TemporaryDirectory(prefix="qore-process-exit-watch-") as temporary:
    library = Path(temporary) / ("fixture.dylib" if darwin else "fixture.so")
    build = ["cc", "-std=c11", "-O2", "-g", "-Wall", "-Wextra", "-Werror", str(source / "exit-watch-esrch-fixture.c"),
             "-o", str(library)]
    build[1:1] = ["-dynamiclib"] if darwin else ["-shared", "-fPIC"]
    subprocess.run(build, check=True)
    failed = []
    for mode in args.exec_modes or ("ast", "ir", "jit", "tiered"):
        report = Path(temporary) / f"report-{mode}.txt"
        command = [args.qore, "-b", "--enable-debug", f"--exec-mode={mode}", "-l", str(args.module.resolve()),
                   str(source / "exit-watch-esrch.qtest"), "-v"]
        environment = {**os.environ, "EXIT_WATCH_ESRCH_FIXTURE_REPORT": str(report),
                       ("DYLD_INSERT_LIBRARIES" if darwin else "LD_PRELOAD"): str(library)}
        print("Checking exec mode", mode, flush=True)
        try:
            rc = subprocess.run(command, env=environment, timeout=args.timeout).returncode
        except subprocess.TimeoutExpired:
            print(f"{mode}: hung (no result after {args.timeout}s)", flush=True)
            failed.append(mode)
            continue
        # the fixture must have been active (it reports at exit), and the waits must have found the children as
        # exiting: a watch that failed with ESRCH, then a waitpid() with WNOHANG that returned 0
        fields = report.read_text().split() if report.exists() else []
        esrch = sum(int(n) for n in fields[1::3])
        zero = sum(int(n) for n in fields[2::3])
        status = f"watches failed with ESRCH: {esrch}, waits that returned 0: {zero}"
        if rc or not fields or not esrch or not zero:
            print(f"{mode}: exit code {rc}, report: {bool(fields)}, {status}", flush=True)
            failed.append(mode)
        else:
            print(f"{mode}: OK ({status})", flush=True)
    if failed:
        sys.exit("failed: " + ", ".join(failed))
