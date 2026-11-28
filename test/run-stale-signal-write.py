#!/usr/bin/env python3
# Copyright 2026 Qore Technologies, s.r.o.; SPDX-License-Identifier: MIT
"""Guard qoretechnologies/qore#7971: where the end of a child is watched with a kqueue, no SIGCHLD handler is
installed, so a late write of the handler cannot land in a reused descriptor (see stale-signal-fixture.c)."""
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
parser.add_argument("--timeout", type=int, default=300, help="seconds after which a run counts as hung")
args = parser.parse_args()
source = Path(__file__).resolve().parent
system = platform.system()
# where the end of a child is watched with a kqueue (BOOST_PROCESS_V2_EXIT_KQUEUE), the signal set of a process
# handle holds no signal (module-process #66, BOOST_PROCESS_V2_EXIT_SIGNAL_SET_ARGS_), so no SIGCHLD handler may be
# installed: Boost.Asio's handler reads the descriptor of its pipe without a lock, and one that is still running when
# the last signal set is destroyed can write SIGCHLD to a descriptor that the process has opened since; the launcher
# then read it from its error pipe as the errno of its child (on macOS SIGCHLD == ENOTDIR == 20: "default_launcher:
# Not a directory", qoretechnologies/qore#7971)
if system not in ("Darwin", "FreeBSD", "NetBSD", "OpenBSD", "DragonFly"):
    # on Linux the end of a child is watched with a process descriptor (pidfd_open(), chosen at compile time; a
    # Process fails if it fails, there is no signal set to fall back to), and no SIGCHLD handler is installed; only a
    # build without SYS_pidfd_open or with BOOST_PROCESS_V2_DISABLE_PIDFD_OPEN, which is not shipped, would use one
    print(f"Skipped: the end of a child is watched with a kqueue only on macOS and the BSDs, not on {system}",
          flush=True)
    sys.exit(0)
darwin = system == "Darwin"
with tempfile.TemporaryDirectory(prefix="qore-process-stale-signal-") as temporary:
    library = Path(temporary) / ("fixture.dylib" if darwin else "fixture.so")
    build = ["cc", "-std=c11", "-O2", "-g", "-Wall", "-Wextra", "-Werror", str(source / "stale-signal-fixture.c"),
             "-o", str(library)]
    build[1:1] = ["-dynamiclib"] if darwin else ["-shared", "-fPIC"]
    if not darwin:
        build.append("-ldl")
    subprocess.run(build, check=True)
    failed = []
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
        # qore runs in a session of its own, so that a hung run is ended with all the children it started
        with subprocess.Popen(command, env=environment, start_new_session=True) as proc:
            try:
                rc = proc.wait(timeout=args.timeout)
            except BaseException:
                try:
                    os.killpg(proc.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
                proc.wait()
                if not isinstance(sys.exc_info()[1], subprocess.TimeoutExpired):
                    raise
                print(f"{mode}: hung (no result after {args.timeout}s)", flush=True)
                failed.append(mode)
                continue
        # one line per process: pid, handlers installed, handler removals, late writes made, descriptor closed,
        # descriptor another file, pipe() calls; only the line of the qore process started here counts
        # a line that is not 7 numbers (a truncated write) is not a report
        rows = [[int(n) for n in line.split()] for line in report.read_text().splitlines()
                if len(line.split()) == 7 and all(n.isdigit() for n in line.split())] if report.exists() else []
        row = next((r for r in rows if r[0] == proc.pid), None)
        if row is None:
            print(f"{mode}: FAILED: exit code {rc}, the fixture wrote no report for PID {proc.pid}", flush=True)
            failed.append(mode)
            continue
        installed, removed, writes, closed, reused, pipes = row[1:7]
        status = (f"pipe() calls: {pipes}, SIGCHLD handlers installed: {installed}, removed: {removed}, "
                  f"late writes: {writes}, descriptor closed: {closed}, descriptor reused: {reused}")
        if not pipes:
            # each Process makes the launcher's error pipe: the interposer's hooks did not run
            print(f"{mode}: FAILED: the fixture saw no pipe() call, so its hooks are not active, {status}", flush=True)
            failed.append(mode)
        elif rc or closed or reused:
            # a late write that found its descriptor closed or reused, or a Process that failed
            print(f"{mode}: FAILED: exit code {rc}, {status}", flush=True)
            failed.append(mode)
        elif installed:
            print(f"{mode}: FAILED: a SIGCHLD handler was installed although the end of a child is watched with a "
                  f"kqueue (module-process #66), {status}", flush=True)
            failed.append(mode)
        else:
            print(f"{mode}: OK ({status})", flush=True)
    if failed:
        sys.exit("failed: " + ", ".join(failed))
