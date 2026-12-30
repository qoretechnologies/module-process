// Copyright 2026 Qore Technologies, s.r.o.; SPDX-License-Identifier: MIT
// Linux test interposer: the files that Process::getSystemMemoryInfo() reads are opened under the directory in
// SYSTEM_MEMORY_FIXTURE_ROOT, so that a test can give the memory limits and the usage of control groups.
#define _GNU_SOURCE
#include <assert.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// the 64-bit variant is a macro for the plain one with musl
#undef fopen64

static const char* redirect(const char* path, char* buffer, size_t size) {
    const char* root = getenv("SYSTEM_MEMORY_FIXTURE_ROOT");
    if (!root || (strcmp(path, "/proc/meminfo") && strcmp(path, "/proc/self/cgroup")
            && strncmp(path, "/sys/fs/cgroup/", 15))) {
        return path;
    }
    int length = snprintf(buffer, size, "%s%s", root, path);
    assert(length > 0 && (size_t)length < size);
    return buffer;
}

FILE* fopen(const char* path, const char* mode) {
    FILE* (*real_fopen)(const char*, const char*) = dlsym(RTLD_NEXT, "fopen");
    assert(real_fopen);
    char buffer[4096];
    return real_fopen(redirect(path, buffer, sizeof(buffer)), mode);
}

FILE* fopen64(const char* path, const char* mode) {
    return fopen(path, mode);
}
