#!/usr/bin/env qore
# Copyright 2026 Qore Technologies, s.r.o.; SPDX-License-Identifier: MIT
# Run by system-memory.qtest.  Prints lines with "available" and "limit" (-1: none) of
# Process::getSystemMemoryInfo(), or the error:
# - without an argument: one line
# - "denied <path>": one line of a Program whose sandbox allows all files, those in /proc by name, and denies the path
# - "allowed <path>...": one line of a Program whose sandbox allows only the paths
# - "default": two lines: "included" or "not included", for files of the proc file system in the default policy of this
#   Qore library, and the line of a Program whose sandbox has only this policy
# - "use <file> <bytes>": one line at the start, one after the file has been read, and one after memory has been taken
#   as well; each with the usage of the control group (cgroup v2) as a third value

%modern

%requires process

%exec-class SystemMemory

class SystemMemory {
    public {
        const Code = "%modern
%requires process
hash<SystemMemoryInfo> sub memory() { return Process::getSystemMemoryInfo(); }
bool sub is_allowed(string path) { return SandboxManager::isFilesystemAccessAllowed(path, QSEC_READ); }";
        #! the files of the proc file system that Process::getSystemMemoryInfo() reads
        const ProcFiles = ("/proc/meminfo", "/proc/self/cgroup");
    }

    constructor() {
        switch (ARGV[0]) {
            case "denied":
                showSandboxed(getProgram(True, ProcFiles, ARGV[1]));
                break;
            case "allowed":
                showSandboxed(getProgram(False, ARGV[1..]));
                break;
            case "default": {
                Program p = getProgram(True);
                print(p.callFunction("is_allowed", "/proc/self/status") ? "included\n" : "not included\n");
                showSandboxed(p);
                break;
            }
            case "use": {
                show(Process::getSystemMemoryInfo(), True);
                {
                    File f();
                    f.open2(ARGV[1]);
                    while (f.readBinary(1024 * 1024)) {
                    }
                }
                show(Process::getSystemMemoryInfo(), True);
                # every page is written
                string used = strmul("x", ARGV[2].toInt());
                show(Process::getSystemMemoryInfo(), True);
                @assert(used.size() == ARGV[2].toInt());
                break;
            }
            default: {
                show(Process::getSystemMemoryInfo());
            }
        }
    }

    private static Program getProgram(bool default_policy, *softlist<string> allowed, *string denied) {
        SandboxManager sm();
        sm.setFilesystemDefaultPolicy(default_policy);
        map sm.addFilesystemAllowedPath($1, QSEC_READ), allowed;
        if (denied) {
            sm.addFilesystemDeniedPath(denied);
        }
        Program p(PO_NO_CHILD_PO_RESTRICTIONS);
        p.setSandboxManager(sm);
        p.parse(Code, "sandboxed");
        return p;
    }

    private static showSandboxed(Program p) {
        try {
            show(p.callFunction("memory"));
        } catch (hash<ExceptionInfo> ex) {
            print(ex.err + "\n");
        }
    }

    private static show(hash<SystemMemoryInfo> info, bool usage = False) {
        printf("%d %d", info.available, info.limit ?? -1);
        if (usage) {
            # the line of cgroup v2 is "0::<path>"
            string path = trim(File::readTextFile("/proc/self/cgroup")).split("::")[1];
            printf(" %s", trim(File::readTextFile("/sys/fs/cgroup" + path + "/memory.current")));
        }
        print("\n");
        flush();
    }
}
