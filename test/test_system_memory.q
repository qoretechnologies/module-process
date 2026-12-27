#!/usr/bin/env qore
# Copyright 2026 Qore Technologies, s.r.o.; SPDX-License-Identifier: MIT
# Run by system-memory.qtest.  Prints lines with "available" and "limit" (-1: none) of
# Process::getSystemMemoryInfo(), or the error:
# - without an argument: one line
# - "denied <path>": one line of a Program whose sandbox denies the path
# - "use <file> <bytes>": one line at the start, one after the file has been read, and one after memory has been taken
#   as well; each with the usage of the control group (cgroup v2) as a third value

%modern

%requires process

%exec-class SystemMemory

class SystemMemory {
    public {
        const Code = "%modern
%requires process
hash<SystemMemoryInfo> sub memory() { return Process::getSystemMemoryInfo(); }";
    }

    constructor() {
        switch (ARGV[0]) {
            case "denied": {
                SandboxManager sm();
                sm.setFilesystemDefaultPolicy(True);
                sm.addFilesystemDeniedPath(ARGV[1]);
                Program p(PO_NO_CHILD_PO_RESTRICTIONS);
                p.setSandboxManager(sm);
                p.parse(Code, "denied");
                try {
                    show(p.callFunction("memory"));
                } catch (hash<ExceptionInfo> ex) {
                    print(ex.err + "\n");
                }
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
