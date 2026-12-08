#!/usr/bin/env python3
# Copyright 2026 Qore Technologies, s.r.o.; SPDX-License-Identifier: MIT
"""Check that Process::sendVerifiedSignal() returns Ended and collects the real end status of a child for which
kill() finds no process because it has exited (see kill-esrch-fixture.c; on macOS, kill() fails so while a child
exits, before it is a zombie).  The child is signaled by its PID: on Linux, kill-esrch.qtest makes it without a
process descriptor (QORE_PROCESS_TEST_NO_PIDFD)."""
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
if system not in ("Linux", "Darwin", "FreeBSD", "OpenBSD", "DragonFly"):
    print(f"Skipped: the fixture does not support {system}", flush=True)
    sys.exit(0)
darwin = system == "Darwin"
with tempfile.TemporaryDirectory(prefix="qore-process-kill-esrch-") as temporary:
    library = Path(temporary) / ("fixture.dylib" if darwin else "fixture.so")
    build = ["cc", "-std=c11", "-O2", "-g", "-Wall", "-Wextra", "-Werror", str(source / "kill-esrch-fixture.c"),
             "-o", str(library)]
    build[1:1] = ["-dynamiclib"] if darwin else ["-shared", "-fPIC"]
    if system == "Linux":
        # dlsym() is in libdl before glibc 2.34
        build.append("-ldl")
    subprocess.run(build, check=True)
    failed = []
    for mode in args.exec_modes or ("ast", "ir", "jit", "tiered"):
        report = Path(temporary) / f"report-{mode}.txt"
        command = [args.qore, "-b", "--enable-debug", f"--exec-mode={mode}", "-l", str(args.module.resolve()),
                   str(source / "kill-esrch.qtest"), "-v"]
        environment = {**os.environ, "KILL_ESRCH_FIXTURE_REPORT": str(report),
                       ("DYLD_INSERT_LIBRARIES" if darwin else "LD_PRELOAD"): str(library)}
        print("Checking exec mode", mode, flush=True)
        try:
            rc = subprocess.run(command, env=environment, timeout=args.timeout).returncode
        except subprocess.TimeoutExpired:
            print(f"{mode}: hung (no result after {args.timeout}s)", flush=True)
            failed.append(mode)
            continue
        # the fixture must have been active (it reports at exit, a line for each process that loaded it), and a
        # kill() must have failed with ESRCH for the exited child
        lines = [line.split() for line in report.read_text().splitlines()] if report.exists() else []
        fields = [list(map(int, line)) for line in lines if len(line) == 2]
        forced = sum(f[1] for f in fields)
        if rc or not fields or len(fields) != len(lines) or not forced:
            print(f"{mode}: exit code {rc}, report: {bool(fields)}, kill() calls failed with ESRCH: {forced}",
                  flush=True)
            failed.append(mode)
        else:
            print(f"{mode}: OK (kill() calls failed with ESRCH: {forced})", flush=True)
    if failed:
        sys.exit("failed: " + ", ".join(failed))
