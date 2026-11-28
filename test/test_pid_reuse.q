#!/usr/bin/env qore
# -*- mode: qore; indent-tabs-mode: nil -*-
# Copyright (C) 2026 Qore Technologies, s.r.o.
#
# Run as the first process of a new user and PID namespace (unshare -Urp --fork) by process.qtest: the PID of a
# child that has been reaped is given to a new process with /proc/sys/kernel/ns_last_pid, and terminate(),
# terminateTree() and sendSignal() on the object of the reaped child must leave the new process running.
# Prints "OK", "SKIP: <reason>" or "FAIL: <reason>".

%modern
%requires process

sub set_last_pid(int pid) {
    File f();
    f.open2("/proc/sys/kernel/ns_last_pid", O_WRONLY);
    f.write(string(pid));
    f.close();
}

Process reaped("sh", ("-c", "exit 0"));
reaped.wait();
int pid = reaped.id();
try {
    set_last_pid(pid - 1);
} catch (hash<ExceptionInfo> ex) {
    printf("SKIP: cannot set ns_last_pid: %s: %s\n", ex.err, ex.desc);
    exit(0);
}
# reads its standard input, which stays open, so it runs until it is killed
Process other("cat");
if (other.id() != pid) {
    printf("SKIP: the new process has PID %d, not the reaped PID %d\n", other.id(), pid);
    other.terminate();
    exit(0);
}

list<string> errs = ();
reaped.terminate();
if (!other.running()) {
    errs += "terminate() signaled the process that took the PID";
}
reaped.terminateTree();
if (!other.running()) {
    errs += "terminateTree() signaled the process that took the PID";
}
try {
    reaped.sendSignal(SIGKILL);
    errs += "sendSignal() reported a signal sent";
} catch (hash<ExceptionInfo> ex) {
    if (ex.desc !~ /has ended/) {
        errs += sprintf("sendSignal() raised %s: %s", ex.err, ex.desc);
    }
}
if (!other.running()) {
    errs += "sendSignal() signaled the process that took the PID";
}
if (reaped.exitCode() != 0 || reaped.termSignal()) {
    errs += sprintf("the end status of the reaped process changed: %d %y", reaped.exitCode(), reaped.termSignal());
}
other.terminate();
if (other.termSignal() != SIGKILL) {
    errs += sprintf("the process that took the PID was not killed by its own object: %y", other.termSignal());
}

if (errs) {
    printf("FAIL: %s\n", errs.join("; "));
} else {
    print("OK\n");
}
