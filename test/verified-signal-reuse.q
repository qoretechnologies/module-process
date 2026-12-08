#!/usr/bin/env qore
# Copyright 2026 Qore Technologies, s.r.o.; SPDX-License-Identifier: MIT
#
# Run by verified-signal.qtest as the first process of a new user and PID namespace with a /proc of its own, where the
# PID of a child that has been reaped can be given to a new process with /proc/sys/kernel/ns_last_pid
# (qoretechnologies/qore#8835).  A child started by a Process object is reaped elsewhere (with the static
# Process::terminate(int)), and its PID is taken by another child of this process (the bystander): the object must not
# report a verified signal as sent, nor signal the bystander, nor collect its end status, nor wait for its end.
#
# usage: verified-signal-reuse.q pidfd|no-pidfd <dir>
# <dir> is an empty directory for the FIFOs of the test (the launcher of the namespace may change TMPDIR).
# With "no-pidfd", the Process objects open no process descriptor (QORE_PROCESS_TEST_NO_PIDFD), as on macOS, where
# the same start-time check is made with the start time from sysctl(KERN_PROC_PID) (macOS has no PID namespace in
# which the reuse of a PID can be forced).
# Prints "START" when it runs, then a line for each case: "OK <case>" or "FAIL <case>: <reasons>".

%modern
%requires process

const Bound = 30s;

const NoPidfdEnv = "QORE_PROCESS_TEST_NO_PIDFD";
const ReapLatchEnv = "QORE_PROCESS_TEST_REAP_LATCH";

sub set_last_pid(int pid) {
    File f();
    f.open2("/proc/sys/kernel/ns_last_pid", O_WRONLY);
    f.write(string(pid));
    f.close();
}

#! returns once a process started now has a later start time than @p start (Linux counts it in clock ticks): a
#! process started after this cannot have the start time of a process that started at @p start
sub next_tick(int start) {
    date deadline = now_us() + milliseconds(Bound);
    while (now_us() < deadline) {
        Process q("sleep", 60);
        int s = Process::getStartTime(q.id());
        q.terminate();
        q.wait(Bound);
        if (s > start) {
            return;
        }
    }
    throw "TICK-ERROR", sprintf("no process started after start time %d", start);
}

#! a child reaped elsewhere whose PID is taken by the bystander; returns the errors
#! @param kind "detached": the child is detached when it is started; "not-detached": it is not detached;
#! "detached-later": it is detached once its PID has been reused, before anything has found it reaped elsewhere
list<string> sub reuse(bool no_pidfd, string kind, string dir) {
    bool detached = kind == "detached";
    bool late = kind == "detached-later";
    list<string> errs = ();
    ProcessSignalResult gone = no_pidfd ? ProcessSignalResult::Unverifiable : ProcessSignalResult::Ended;

    # without the detach, the end of the child is held at the latch by the I/O thread of the object, so that it is
    # reaped elsewhere and its PID reused before the object can see it
    string latch = dir + DirSep + "latch";
    Process p;
    if (detached) {
        p = new Process("sleep", 60);
        p.detach();
    } else {
        mkfifo(latch);
        setenv(ReapLatchEnv, latch);
        on_exit unsetenv(ReapLatchEnv);
        p = new Process("sleep", 60);
    }
    int pid = p.id();
    if (!p.hasVerifiedSignals()) {
        return ("a started child has no verified signals",);
    }
    # the child started at least one clock tick before the bystander
    next_tick(Process::getStartTime(pid));

    File lf();
    on_exit if (!detached) {
        # the latch is removed, so that the I/O thread cannot wait later for a writer that never comes
        unlink(latch);
        lf.close();
    }
    if (!detached) {
        p.sendSignal(SIGKILL);
        # the I/O thread opens the latch for reading once the child has ended, without collecting it; until then, an
        # open for writing without blocking fails (ENXIO), and it is retried at short intervals: a blocking open in
        # another thread would end that thread, and the thread that Qore may start to join it could take the PID
        # that is to be reused
        date deadline = now_us() + milliseconds(Bound);
        while (True) {
            try {
                lf.open2(latch, O_WRONLY | O_NONBLOCK);
                break;
            } catch (hash<ExceptionInfo> ex) {
                if (now_us() >= deadline) {
                    return (sprintf("the I/O thread does not hold the end of the child at the latch: %s: %s", ex.err,
                        ex.desc),);
                }
                usleep(1ms);
            }
        }
    }

    # the child is reaped elsewhere: killed and collected by its PID
    Process::terminate(pid);

    # the bystander takes the PID; it exits with 7 once it reads a line from the FIFO, which is held open here, and it
    # is detached, so that only its own running() and wait() collect its end
    set_last_pid(pid - 1);
    string fifo = dir + DirSep + "fifo";
    mkfifo(fifo);
    File ff();
    ff.open2(fifo, O_RDWR);
    Process b("sh", ("-c", "read x < \"$0\"; exit 7", fifo));
    b.detach();
    on_exit if (b.running()) {
        b.terminate();
        b.wait(Bound);
    }
    if (b.id() != pid) {
        # ex: a thread started by Qore in the meantime has taken it
        throw "PID-TAKEN", sprintf("the bystander has PID %d, not the reused PID %d", b.id(), pid);
    }
    int b_start = Process::getStartTime(pid);

    if (late) {
        # the wait for the end of the detached child must not wait for the bystander (ex: through a process
        # descriptor opened by the PID when the child is detached)
        p.detach();
        lf.close();
        if (!p.wait(Bound)) {
            errs += "wait() after the detach waits for the bystander";
        }
        if (!b.running()) {
            errs += "the bystander was signaled after the detach";
            return errs;
        }
    }

    # verified signals find that the PID is not the child's any more
    ProcessSignalResult r = p.sendVerifiedSignal(0);
    if (!no_pidfd && r == ProcessSignalResult::Unverifiable && !p.hasVerifiedSignals()) {
        # the process descriptor cannot be used to signal (ex: valgrind, which does not implement
        # pidfd_send_signal()): the start time is checked, as without one
        gone = r;
    }
    if (r != gone) {
        errs += sprintf("sendVerifiedSignal(0) returned %y, expected %y", r, gone);
    }
    r = p.terminateVerified();
    if (r != gone) {
        errs += sprintf("terminateVerified() returned %y, expected %y", r, gone);
    }
    r = p.sendVerifiedSignal(SIGTERM);
    if (r != gone) {
        errs += sprintf("sendVerifiedSignal(SIGTERM) returned %y, expected %y", r, gone);
    }
    if (p.hasVerifiedSignals() != (gone == ProcessSignalResult::Ended)) {
        errs += sprintf("hasVerifiedSignals() returned %y", p.hasVerifiedSignals());
    }
    if (!b.running()) {
        errs += "the bystander was signaled by the verified signals";
        return errs;
    }

    if (!detached && !late) {
        # the I/O thread now collects the end: it must find the child reaped elsewhere, and not wait for the bystander
        lf.close();
    }
    # the wait returns at once: the PID is not the child's
    if (!p.wait(Bound)) {
        errs += "wait() waits for the bystander";
    }
    if (p.running()) {
        errs += "running() returns True for the bystander";
    }
    # the signals by the PID find the child ended too
    p.terminate();
    try {
        p.sendSignal(SIGTERM);
        errs += "sendSignal() reported a signal sent";
    } catch (hash<ExceptionInfo> ex) {
        if (ex.desc !~ /has ended/) {
            errs += sprintf("sendSignal() raised %s: %s", ex.err, ex.desc);
        }
    }
    if (!p.terminateTree()) {
        errs += "terminateTree() failed";
    }
    if (!b.running()) {
        errs += "the bystander was signaled by terminate(), sendSignal() or terminateTree()";
        return errs;
    }
    if (Process::getStartTime(pid) != b_start) {
        errs += "the PID was not the bystander's";
    }

    # the bystander ends; its end is not collected by the object of the child
    ff.write("\n");
    Process::waitForTermination(pid);
    if (p.running()) {
        errs += "running() returns True after the bystander ended";
    }
    p.wait(Bound);
    try {
        int code = p.exitCode();
        errs += sprintf("exitCode() of the child reaped elsewhere returned %d", code);
    } catch (hash<ExceptionInfo> ex) {
        if (ex.err != "PROCESS-STATUS-ERROR") {
            errs += sprintf("exitCode() of the child reaped elsewhere raised %s: %s", ex.err, ex.desc);
        }
    }
    if (!b.wait(Bound)) {
        errs += "the bystander did not end";
    }
    try {
        int code = b.exitCode();
        if (code != 7 || b.termSignal()) {
            errs += sprintf("the end status of the bystander: exit code %d, signal %y", code, b.termSignal());
        }
    } catch (hash<ExceptionInfo> ex) {
        errs += sprintf("the end status of the bystander was collected elsewhere: %s: %s", ex.err, ex.desc);
    }
    return errs;
}

if ((ARGV[0] != "pidfd" && ARGV[0] != "no-pidfd") || !ARGV[1]) {
    stderr.print("usage: verified-signal-reuse.q pidfd|no-pidfd <dir>\n");
    exit(2);
}
bool no_pidfd = ARGV[0] == "no-pidfd";
if (no_pidfd) {
    setenv(NoPidfdEnv, "1");
}
print("START\n");
string top = ARGV[1];
foreach string label in (("detached", "not-detached", "detached-later")) {
    string dir = top + DirSep + label;
    mkdir(dir);
    list<string> errs;
    int attempts;
    # the PID is reused by the bystander unless a thread has taken it first: then the case is made again
    for (int attempt = 1; ; ++attempt) {
        attempts = attempt;
        string adir = dir + DirSep + attempt;
        mkdir(adir);
        try {
            errs = reuse(no_pidfd, label, adir);
        } catch (hash<ExceptionInfo> ex) {
            if (ex.err == "PID-TAKEN" && attempt < 5) {
                continue;
            }
            errs = (sprintf("%s: %s", ex.err, ex.desc),);
        }
        break;
    }
    if (errs) {
        printf("FAIL %s: %s (attempt %d)\n", label, errs.join("; "), attempts);
    } else {
        printf("OK %s (attempt %d)\n", label, attempts);
    }
}
