#!/usr/bin/env python3
# Copyright 2026 Qore Technologies, s.r.o.; SPDX-License-Identifier: MIT
"""Guard qoretechnologies/qore#7971: where the end of a child is watched with a kqueue, no SIGCHLD handler is
installed, so a late write of the handler cannot land in a reused descriptor (see stale-signal-fixture.c)."""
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
darwin = platform.system() == "Darwin"
# where the end of a child is watched with a kqueue (BOOST_PROCESS_V2_EXIT_KQUEUE), the signal set of a process
# handle holds no signal (module-process #66, BOOST_PROCESS_V2_EXIT_SIGNAL_SET_ARGS_), so no SIGCHLD handler may be
# installed: Boost.Asio's handler reads the descriptor of its pipe without a lock, and one that is still running when
# the last signal set is destroyed can write SIGCHLD to a descriptor that the process has opened since; the launcher
# then read it from its error pipe as the errno of its child (on macOS SIGCHLD == ENOTDIR == 20: "default_launcher:
# Not a directory", qoretechnologies/qore#7971)
kqueue = platform.system() in ("Darwin", "FreeBSD", "NetBSD", "OpenBSD", "DragonFly")
with tempfile.TemporaryDirectory(prefix="qore-process-stale-signal-") as temporary:
    library = Path(temporary) / ("fixture.dylib" if darwin else "fixture.so")
    build = ["cc", "-std=c11", "-O2", "-g", "-Wall", "-Wextra", "-Werror", str(source / "stale-signal-fixture.c"),
             "-o", str(library)]
    build[1:1] = ["-dynamiclib"] if darwin else ["-shared", "-fPIC"]
    if not darwin:
        build.append("-ldl")
    subprocess.run(build, check=True)
    failed = []
    skipped = []
    for mode in args.exec_modes or ("ast", "ir", "jit", "tiered"):
        report = Path(temporary) / f"report-{mode}.txt"
        command = [args.qore, "-b", "--enable-debug", f"--exec-mode={mode}", "-l", str(args.module.resolve()),
                   str(source / "stale-signal-write.qtest"), "-v"]
        if args.valgrind:
            command = ["valgrind", "--leak-check=full", "--show-leak-kinds=all",
                       "--errors-for-leak-kinds=definite,indirect,possible",
                       "--error-exitcode=97", "--track-fds=yes", *command]
        environment = {**os.environ, "STALE_SIGNAL_FIXTURE_REPORT": str(report),
                       ("DYLD_INSERT_LIBRARIES" if darwin else "LD_PRELOAD"): str(library)}
        print("Checking exec mode", mode, flush=True)
        try:
            rc = subprocess.run(command, env=environment, timeout=args.timeout).returncode
        except subprocess.TimeoutExpired:
            print(f"{mode}: hung (no result after {args.timeout}s)", flush=True)
            failed.append(mode)
            continue
        # one line per process: pid, handlers installed, handler removals, late writes made, descriptor closed,
        # descriptor another file; the fixture must have been active (it reports at exit)
        rows = [[int(n) for n in line.split()] for line in report.read_text().splitlines()] if report.exists() else []
        installed, removed, writes, closed, reused = (sum(r[i] for r in rows) for i in range(1, 6))
        status = (f"SIGCHLD handlers installed: {installed}, removed: {removed}, late writes: {writes}, "
                  f"descriptor closed: {closed}, descriptor reused: {reused}")
        if rc or not rows or closed or reused:
            # a late write that found its descriptor closed or reused, or a Process that failed
            print(f"{mode}: FAILED: exit code {rc}, report: {bool(rows)}, {status}", flush=True)
            failed.append(mode)
        elif kqueue and installed:
            print(f"{mode}: FAILED: a SIGCHLD handler was installed although the end of a child is watched with a "
                  f"kqueue (module-process #66), {status}", flush=True)
            failed.append(mode)
        elif not installed and not kqueue:
            # Linux with pidfd_open(): the end of a child is watched with a process descriptor, no signal set is made
            print(f"{mode}: SKIPPED: no SIGCHLD handler was installed: the end of a child is watched with a process "
                  f"descriptor (pidfd_open()), so there is no handler whose write could be late ({status})",
                  flush=True)
            skipped.append(mode)
        elif installed and (not removed or not writes):
            # without pidfd_open(), the handler is used; the fixture must then have replayed its late writes
            print(f"{mode}: FAILED: the fixture replayed no late write, {status}", flush=True)
            failed.append(mode)
        else:
            print(f"{mode}: OK ({status})", flush=True)
    if failed:
        sys.exit("failed: " + ", ".join(failed))
    if skipped:
        print("skipped: " + ", ".join(skipped), flush=True)
