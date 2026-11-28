#!/usr/bin/env python3
# Copyright 2026 Qore Technologies, s.r.o.; SPDX-License-Identifier: MIT
"""Check that the end status of a child is collected when its end cannot be watched because it is exiting, and, on
macOS, that Process::terminateTree() waits for a descendant whose end cannot be watched (see
exit-watch-esrch-fixture.c; macOS and the BSDs, where the end of a process is watched with a kqueue)."""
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
        if darwin:
            # the SIGKILL of a descendant is held back until its waiter reads its state (qoretechnologies/qore#7981)
            environment["EXIT_WATCH_ESRCH_DEFER_KILL"] = "1"
        print("Checking exec mode", mode, flush=True)
        try:
            rc = subprocess.run(command, env=environment, timeout=args.timeout).returncode
        except subprocess.TimeoutExpired:
            print(f"{mode}: hung (no result after {args.timeout}s)", flush=True)
            failed.append(mode)
            continue
        # the fixture must have been active (it reports at exit, a line for each process that loaded it), and the
        # waits must have found the children as exiting: a watch that failed with ESRCH, then a waitpid() with
        # WNOHANG that returned 0; on macOS, terminateTree() must also have read the state of each descendant whose
        # SIGKILL was held back, which sends it
        lines = [line.split() for line in report.read_text().splitlines()] if report.exists() else []
        fields = [list(map(int, line)) for line in lines if len(line) == 5]
        esrch = sum(f[1] for f in fields)
        zero = sum(f[2] for f in fields)
        held = sum(f[3] for f in fields)
        sent = sum(f[4] for f in fields)
        status = (f"watches failed with ESRCH: {esrch}, waits that returned 0: {zero}, "
                  f"descendant kills held back: {held}, sent when read: {sent}")
        tree_ok = not darwin or (held and sent == held)
        if rc or not fields or len(fields) != len(lines) or not esrch or not zero or not tree_ok:
            print(f"{mode}: exit code {rc}, report: {bool(fields)}, {status}", flush=True)
            failed.append(mode)
        else:
            print(f"{mode}: OK ({status})", flush=True)
    if failed:
        sys.exit("failed: " + ", ".join(failed))
