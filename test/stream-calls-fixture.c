/* Copyright 2026 Qore Technologies, s.r.o.; SPDX-License-Identifier: MIT */
/* Test interposer for stream-calls.qtest: stops one write() to a pipe, although it has room, until the test lets it go.

   The directory STREAM_CALLS_GATE has two FIFOs, "in" and "out", which the test has open.  When it also has a file
   "armed" with the number of a descriptor, the next write() to this descriptor removes the file, writes a byte to "in",
   so that the test sees that it is there, and then waits for a byte from "out".  The wait has a limit.
*/
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

typedef ssize_t (*write_t)(int, const void*, size_t);

static void gate(write_t next, int stream) {
    const char* dir = getenv("STREAM_CALLS_GATE");
    char path[4096];
    char text[16] = "";
    struct pollfd pfd;
    int fd;
    if (!dir) {
        return;
    }
    snprintf(path, sizeof(path), "%s/armed", dir);
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return;
    }
    if (read(fd, text, sizeof(text) - 1) <= 0 || atoi(text) != stream) {
        close(fd);
        return;
    }
    close(fd);
    if (unlink(path)) {
        return;
    }
    snprintf(path, sizeof(path), "%s/in", dir);
    fd = open(path, O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0 || next(fd, "x", 1) != 1) {
        abort();
    }
    close(fd);
    snprintf(path, sizeof(path), "%s/out", dir);
    fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    pfd.fd = fd;
    pfd.events = POLLIN;
    if (fd < 0 || poll(&pfd, 1, 60000) != 1 || read(fd, text, 1) != 1) {
        abort();
    }
    close(fd);
}

ssize_t write(int fd, const void* ptr, size_t size) {
    write_t next = (write_t)dlsym(RTLD_NEXT, "write");
    int err = errno;
    gate(next, fd);
    errno = err;
    return next(fd, ptr, size);
}
