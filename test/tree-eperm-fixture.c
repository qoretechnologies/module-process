// Copyright 2026 Qore Technologies, s.r.o.; SPDX-License-Identifier: MIT
// Test interposer for Linux and macOS: a descendant that Process::terminateTree() ends may not be signaled, as the
// root child of sudo may not by a normal user (qoretechnologies/qore#8983).
//
// The file named by TREE_EPERM_PIDS holds the PID of that descendant, D, and the PID of the process in which the
// fixture acts, T ("D T"), which the test writes before it calls terminateTree(), and empties afterwards, so that it
// can end D itself.  In process T, every kill() of D with a signal (not 0) fails with EPERM, and on Linux, so does
// every pidfd_send_signal() through a process descriptor of D (the descriptor is matched by the "Pid:" line of
// /proc/self/fdinfo/<fd>, so that a descriptor number that is reused after a close is not taken for D's).  Any other
// call is passed on.
//
// At exit, a line with the PID and the number of signals that failed so is written to the file named by
// TREE_EPERM_FIXTURE_REPORT, so that the runner can check that the fixture was active.
#if defined(__linux__)
#define _GNU_SOURCE
#endif
#include <sys/types.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifdef __linux__
#include <dlfcn.h>
#include <sys/syscall.h>
#elif !defined(__APPLE__)
#error "the fixture is for Linux and macOS, where Process::terminateTree() collects the descendants of a process"
#endif

static atomic_int refused;

//! Returns D if the fixture acts in this process, else 0
static pid_t protected_pid(void) {
    const char* path = getenv("TREE_EPERM_PIDS");
    if (!path || !*path) {
        return 0;
    }
    int saved_errno = errno;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd == -1) {
        errno = saved_errno;
        return 0;
    }
    char buf[64];
    ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    errno = saved_errno;
    if (n <= 0) {
        return 0;
    }
    buf[n] = '\0';
    int d, t;
    if (sscanf(buf, "%d %d", &d, &t) != 2 || d <= 1 || (pid_t)t != getpid()) {
        return 0;
    }
    return (pid_t)d;
}

#ifdef __linux__
static long (*real_syscall)(long, ...);

//! Returns the PID that a process descriptor refers to, or 0
static pid_t pidfd_pid(int pidfd) {
    char path[64];
    snprintf(path, sizeof path, "/proc/self/fdinfo/%d", pidfd);
    int saved_errno = errno;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd == -1) {
        errno = saved_errno;
        return 0;
    }
    char buf[512];
    ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    errno = saved_errno;
    if (n <= 0) {
        return 0;
    }
    buf[n] = '\0';
    const char* p = strstr(buf, "\nPid:");
    int pid;
    if (!p || sscanf(p + 5, "%d", &pid) != 1) {
        return 0;
    }
    return (pid_t)pid;
}

// the arguments are read as six longs, as glibc's and musl's syscall() read them: an int argument is passed in a
// register of its own on the 64-bit platforms that the fixture is built for
long syscall(long number, ...) {
    if (!real_syscall) {
        real_syscall = (long (*)(long, ...))dlsym(RTLD_NEXT, "syscall");
        if (!real_syscall) {
            errno = ENOSYS;
            return -1;
        }
    }
    va_list ap;
    va_start(ap, number);
    long a[6];
    for (int i = 0; i < 6; ++i) {
        a[i] = va_arg(ap, long);
    }
    va_end(ap);
    if (number == SYS_pidfd_send_signal && (int)a[1]) {
        pid_t d = protected_pid();
        if (d && pidfd_pid((int)a[0]) == d) {
            atomic_fetch_add(&refused, 1);
            errno = EPERM;
            return -1;
        }
    }
    return real_syscall(number, a[0], a[1], a[2], a[3], a[4], a[5]);
}

static int (*real_kill)(pid_t, int);

int kill(pid_t pid, int sig) {
    if (!real_kill) {
        real_kill = (int (*)(pid_t, int))dlsym(RTLD_NEXT, "kill");
        if (!real_kill) {
            errno = ENOSYS;
            return -1;
        }
    }
    if (sig && pid > 1 && pid == protected_pid()) {
        atomic_fetch_add(&refused, 1);
        errno = EPERM;
        return -1;
    }
    return real_kill(pid, sig);
}
#else
static int fixture_kill(pid_t pid, int sig) {
    if (sig && pid > 1 && pid == protected_pid()) {
        atomic_fetch_add(&refused, 1);
        errno = EPERM;
        return -1;
    }
    // the interposing image itself calls the real function
    return kill(pid, sig);
}

__attribute__((used, section("__DATA,__interpose"))) static const struct {
    const void* replacement;
    const void* replaced;
} fixture_interpose[] = {
    {(const void*)fixture_kill, (const void*)kill},
};
#endif

__attribute__((destructor)) static void report_refused(void) {
    const char* path = getenv("TREE_EPERM_FIXTURE_REPORT");
    if (!path || !*path) {
        return;
    }
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (fd == -1) {
        return;
    }
    char line[64];
    int n = snprintf(line, sizeof line, "%d %d\n", (int)getpid(), atomic_load(&refused));
    if (n > 0) {
        ssize_t rc = write(fd, line, (size_t)n);
        (void)rc;
    }
    close(fd);
}
