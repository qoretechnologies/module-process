#!/usr/bin/env python3
# Copyright 2026 Qore Technologies, s.r.o.; SPDX-License-Identifier: MIT
"""Check that no process of a child started with the kill_on_parent_exit option survives its parent's SIGKILL.

The parent is killed (see parent-exit-kill-fixture.c) before the child binds itself to it, while it does, and after
the child runs its command; a child started without the option survives.  On Linux and macOS.

Usage: python3 test/run-parent-exit-kill.py --module build/process-api-$(qore --latest-module-api).qmod
"""
import argparse
import ctypes
import os
from pathlib import Path
import platform
import select
import signal
import subprocess
import sys
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--module", required=True, type=Path)
parser.add_argument("--qore", default="qore")
parser.add_argument("--timeout", type=int, default=30,
                    help="seconds after which a process that does not end counts as surviving")
args = parser.parse_args()
source = Path(__file__).resolve().parent
darwin = platform.system() == "Darwin"
if not darwin and platform.system() != "Linux":
    sys.exit("Linux or macOS is required")

if not darwin:
    # the processes of the children are given to this process when their parents end, so that it reaps them
    libc = ctypes.CDLL(None, use_errno=True)
    if libc.prctl(36, 1, 0, 0, 0):  # PR_SET_CHILD_SUBREAPER
        raise OSError(ctypes.get_errno(), "cannot become a subreaper")


def wait_end(pid, timeout):
    """Returns True if the process ends within the timeout (or has ended); no polling: a process descriptor on Linux,
    a kqueue on macOS"""
    if darwin:
        kq = select.kqueue()
        try:
            event = select.kevent(pid, filter=select.KQ_FILTER_PROC, flags=select.KQ_EV_ADD,
                                  fflags=select.KQ_NOTE_EXIT)
            try:
                return bool(kq.control([event], 1, timeout))
            except ProcessLookupError:
                return True
        finally:
            kq.close()
    try:
        fd = os.pidfd_open(pid)
    except ProcessLookupError:
        return True
    try:
        return bool(select.select([fd], [], [], timeout)[0])
    finally:
        os.close(fd)


def kill(pid):
    try:
        os.kill(pid, signal.SIGKILL)
    except ProcessLookupError:
        pass


def reap():
    """Reaps the processes that were given to this process (Linux)"""
    while not darwin:
        try:
            pid, _ = os.waitpid(-1, os.WNOHANG)
        except ChildProcessError:
            return
        if not pid:
            return


PARENT = """%modern
%requires process >= 2.2
# the child runs without the fixture
hash<auto> env = ENV - ("LD_PRELOAD", "DYLD_INSERT_LIBRARIES", "PARENT_EXIT_KILL_FIXTURE_POINT",
    "PARENT_EXIT_KILL_FIXTURE_REPORT");
Process child("/bin/sleep", ("300",), {"kill_on_parent_exit": ENABLED, "env": env});
printf("%d\\n", child.id());
flush();
child.wait();
"""

failed = []
with tempfile.TemporaryDirectory(prefix="qore-process-parent-exit-kill-") as temporary:
    library = Path(temporary) / ("fixture.dylib" if darwin else "fixture.so")
    build = ["cc", "-std=c11", "-O2", "-g", "-Wall", "-Wextra", "-Werror", str(source / "parent-exit-kill-fixture.c"),
             "-o", str(library)]
    build[1:1] = ["-dynamiclib"] if darwin else ["-shared", "-fPIC"]
    if not darwin:
        build.append("-ldl")
    subprocess.run(build, check=True)
    for point, enabled in (("before", True), ("during", True), ("after", True), ("after", False)):
        name = f"{point}{'' if enabled else ' (without the option)'}"
        report = Path(temporary) / f"report-{point}-{enabled}.txt"
        environment = {**os.environ, "PARENT_EXIT_KILL_FIXTURE_POINT": point,
                       "PARENT_EXIT_KILL_FIXTURE_REPORT": str(report),
                       ("DYLD_INSERT_LIBRARIES" if darwin else "LD_PRELOAD"): str(library),
                       "QORE_MODULE_DIR": str(args.module.resolve().parent)}
        command = [args.qore, "-l", str(args.module.resolve()), "-e",
                   PARENT.replace("ENABLED", "True" if enabled else "False")]
        parent = subprocess.Popen(command, env=environment, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        pids = {}
        errors = []
        # the processes that were seen running last: only they are killed at the end, as the PID of a process that
        # has ended may belong to another process
        survivors = []
        try:
            if point == "after":
                # the child runs its command: the parent is killed then
                line = parent.stdout.readline()
                if not line:
                    errors.append("the parent ended without starting the child: "
                                  + parent.stderr.read().decode(errors="replace"))
                else:
                    pids["command"] = int(line)
                kill(parent.pid)
            # the fixture killed the parent before or while the child watched it
            try:
                rc = parent.wait(timeout=args.timeout)
            except subprocess.TimeoutExpired:
                # the parent was not killed: it waits for its child, which it printed
                parent.kill()
                rc = parent.wait()
                line = parent.stdout.readline()
                if line:
                    pids["command"] = int(line)
                    survivors.append(int(line))
            if rc != -signal.SIGKILL or point != "after" and "command" in pids:
                errors.append(f"the parent ended with {rc}, not with SIGKILL: "
                              + parent.stderr.read().decode(errors="replace"))
            for row in (report.read_text().split("\n") if report.exists() else []):
                if row:
                    role, pid = row.split()
                    pids.setdefault(role, int(pid))
            if enabled and "child" not in pids:
                errors.append("the fixture saw no child: " + str(pids))
            if enabled and darwin and "watcher" not in pids:
                errors.append("the fixture saw no watcher: " + str(pids))
            for role, pid in pids.items():
                if enabled:
                    if not wait_end(pid, args.timeout):
                        errors.append(f"the {role} (PID {pid}) survived its parent")
                        survivors.append(pid)
                elif wait_end(pid, 0.5):
                    errors.append(f"the {role} (PID {pid}) ended without the option")
                else:
                    survivors.append(pid)
        finally:
            if parent.poll() is None:
                parent.kill()
                parent.wait()
            for pid in set(survivors):
                kill(pid)
                wait_end(pid, args.timeout)
            reap()
            parent.stdout.close()
            parent.stderr.close()
        if errors:
            print(f"{name}: FAILED: " + "; ".join(errors), flush=True)
            failed.append(name)
        else:
            print(f"{name}: OK ({', '.join(f'{r} {p}' for r, p in sorted(pids.items()))})", flush=True)
if failed:
    sys.exit("failed: " + ", ".join(failed))
print("All parent-exit kill checks passed")
