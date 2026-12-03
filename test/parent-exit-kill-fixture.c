// Copyright 2026 Qore Technologies, s.r.o.; SPDX-License-Identifier: MIT
// Test interposer: the parent of a child started with the kill_on_parent_exit option is killed (SIGKILL) at a given
// point of the child's start, between fork() and exec(), so that run-parent-exit-kill.py can check that no process of
// the child survives a parent that ends before the child watches it, or while it starts to.
//
// PARENT_EXIT_KILL_FIXTURE_POINT gives the point:
// - "before": in the child, before it binds itself to the parent: on Linux, at prctl(PR_SET_PDEATHSIG); on macOS, at
//   the fork() of the watcher
// - "during": on Linux, at setpgid() in the child, after prctl(); on macOS, in the watcher, at kqueue(), before it
//   watches the parent
// - anything else: the parent is not killed by the fixture
// The PID of the child (the command's, once it runs the command) and on macOS of the watcher are appended to the file
// given by PARENT_EXIT_KILL_FIXTURE_REPORT, as "child <pid>" and "watcher <pid>" lines, so that the runner can check
// that each has ended.  Only processes forked from the process that loaded the fixture are affected; the calls in
// that process itself pass through.  Only async-signal-safe calls are made in the hooks.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/event.h>
#else
#include <dlfcn.h>
#include <stdarg.h>
#include <sys/prctl.h>
#endif

//! the process that loaded the fixture: the parent
static pid_t parent_pid;
//! the point where the parent is killed: 1 before, 2 during, 0 never
static int kill_point;
//! the report file, or NULL
static const char* report_path;
#ifndef __APPLE__
//! the functions that the hooks call, found when the fixture is loaded: dlsym() is not async-signal-safe
static int (*real_prctl)(int, ...);
static int (*real_setpgid)(pid_t, pid_t);
#endif

__attribute__((constructor)) static void fixture_init(void) {
    parent_pid = getpid();
    const char* point = getenv("PARENT_EXIT_KILL_FIXTURE_POINT");
    if (point && !strcmp(point, "before")) {
        kill_point = 1;
    } else if (point && !strcmp(point, "during")) {
        kill_point = 2;
    }
    report_path = getenv("PARENT_EXIT_KILL_FIXTURE_REPORT");
#ifndef __APPLE__
    real_prctl = (int (*)(int, ...))dlsym(RTLD_NEXT, "prctl");
    real_setpgid = (int (*)(pid_t, pid_t))dlsym(RTLD_NEXT, "setpgid");
#endif
}

//! Appends "<role> <pid>" to the report: async-signal-safe
static void report(const char* role) {
    if (!report_path || !*report_path) {
        return;
    }
    char line[64];
    size_t len = strlen(role);
    memcpy(line, role, len);
    line[len++] = ' ';
    char digits[24];
    int n = 0;
    for (long pid = (long)getpid(); pid; pid /= 10) {
        digits[n++] = (char)('0' + pid % 10);
    }
    while (n) {
        line[len++] = digits[--n];
    }
    line[len++] = '\n';
    int fd = open(report_path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (fd == -1) {
        return;
    }
    ssize_t rc;
    do {
        rc = write(fd, line, len);
    } while (rc < 0 && errno == EINTR);
    close(fd);
}

//! Kills the parent if the point is the one given
static void kill_parent_at(int point) {
    if (kill_point == point) {
        kill(parent_pid, SIGKILL);
    }
}

#ifdef __APPLE__
static pid_t fixture_fork(void) {
    if (getpid() != parent_pid) {
        // the child, before it forks the watcher
        report("child");
        kill_parent_at(1);
    }
    return fork();
}

static int fixture_kqueue(void) {
    if (getpid() != parent_pid && getppid() != parent_pid) {
        // the watcher, before it watches the parent
        report("watcher");
        kill_parent_at(2);
    }
    return kqueue();
}

__attribute__((used, section("__DATA,__interpose"))) static const struct {
    const void* replacement;
    const void* replaced;
} fixture_interpose[] = {
    {(const void*)fixture_fork, (const void*)fork},
    {(const void*)fixture_kqueue, (const void*)kqueue},
};
#else
int prctl(int option, ...) {
    va_list ap;
    va_start(ap, option);
    unsigned long a2 = va_arg(ap, unsigned long);
    unsigned long a3 = va_arg(ap, unsigned long);
    unsigned long a4 = va_arg(ap, unsigned long);
    unsigned long a5 = va_arg(ap, unsigned long);
    va_end(ap);
    if (!real_prctl) {
        errno = ENOSYS;
        return -1;
    }
    if (option == PR_SET_PDEATHSIG && getpid() != parent_pid) {
        // the child, before it binds itself to the parent
        report("child");
        kill_parent_at(1);
    }
    return real_prctl(option, a2, a3, a4, a5);
}

int setpgid(pid_t pid, pid_t pgid) {
    if (!real_setpgid) {
        errno = ENOSYS;
        return -1;
    }
    if (getpid() != parent_pid && !pid && !pgid) {
        // the child, after it bound itself to the parent
        kill_parent_at(2);
    }
    return real_setpgid(pid, pgid);
}
#endif
