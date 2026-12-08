// Copyright 2026 Qore Technologies, s.r.o.; SPDX-License-Identifier: MIT
// Test interposer: kill() finds no process for a child that has exited, as on macOS for a child that is exiting but is
// not a zombie yet (qoretechnologies/qore#8835).
//
// Process::sendVerifiedSignal() signals a child started by the object by its PID where it has no process descriptor
// (macOS, or on Linux with QORE_PROCESS_TEST_NO_PIDFD); a kill() that fails with ESRCH then means that the child has
// ended, and its end is collected (Ended is returned).  On macOS, kill() fails so only in the short time in which the
// child exits, which a test cannot hit.  This interposer makes it deterministic: the first kill() with a signal (not
// 0) to a child of the calling process that has exited (waitid() with WNOWAIT reports its end, which it does not
// collect) fails with ESRCH, once for each PID; any other call is passed on.
//
// At exit, a line with the PID and the number of calls that failed so is written to the file named by
// KILL_ESRCH_FIXTURE_REPORT, so that the runner can check that the fixture was active.
#if defined(__linux__) || defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) \
    || defined(__DragonFly__)
#ifdef __linux__
#define _GNU_SOURCE
#endif
#include <sys/types.h>
#include <sys/wait.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifndef __APPLE__
#include <dlfcn.h>
#endif

static atomic_int forced_esrch;

//! The PIDs for which kill() has failed with ESRCH
#define MAX_FORCED 256
static pid_t forced[MAX_FORCED];
static pthread_mutex_t forced_lock = PTHREAD_MUTEX_INITIALIZER;

//! Returns 1 if kill() is to fail with ESRCH for the PID: a child of this process that has exited, not yet failed
static int force_esrch(pid_t pid, int sig) {
    if (pid <= 0 || !sig) {
        return 0;
    }
    int saved_errno = errno;
    siginfo_t info;
    memset(&info, 0, sizeof info);
    // reports the end of the child without collecting it; fails with ECHILD for a process that is not a child
    int rc = waitid(P_PID, (id_t)pid, &info, WEXITED | WNOHANG | WNOWAIT);
    errno = saved_errno;
    if (rc || info.si_pid != pid) {
        return 0;
    }
    int result = 0;
    pthread_mutex_lock(&forced_lock);
    int seen = 0;
    for (int i = 0; i < MAX_FORCED; ++i) {
        if (forced[i] == pid) {
            seen = 1;
            break;
        }
    }
    for (int i = 0; !seen && i < MAX_FORCED; ++i) {
        if (!forced[i]) {
            forced[i] = pid;
            result = 1;
            break;
        }
    }
    pthread_mutex_unlock(&forced_lock);
    return result;
}

#ifdef __APPLE__
static int fixture_kill(pid_t pid, int sig)
#else
static int (*real_kill)(pid_t, int);
int kill(pid_t pid, int sig)
#endif
{
#ifndef __APPLE__
    if (!real_kill) {
        real_kill = (int (*)(pid_t, int))dlsym(RTLD_NEXT, "kill");
        if (!real_kill) {
            errno = ENOSYS;
            return -1;
        }
    }
#endif
    if (force_esrch(pid, sig)) {
        atomic_fetch_add(&forced_esrch, 1);
        errno = ESRCH;
        return -1;
    }
#ifdef __APPLE__
    // the interposing image itself calls the real function
    return kill(pid, sig);
#else
    return real_kill(pid, sig);
#endif
}

#ifdef __APPLE__
__attribute__((used, section("__DATA,__interpose"))) static const struct {
    const void* replacement;
    const void* replaced;
} fixture_interpose[] = {
    {(const void*)fixture_kill, (const void*)kill},
};
#endif

__attribute__((destructor)) static void report_forced(void) {
    const char* path = getenv("KILL_ESRCH_FIXTURE_REPORT");
    if (!path || !*path) {
        return;
    }
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (fd == -1) {
        return;
    }
    char buf[64];
    int len = snprintf(buf, sizeof buf, "%d %d\n", (int)getpid(), atomic_load(&forced_esrch));
    if (len > 0) {
        (void)!write(fd, buf, (size_t)len);
    }
    close(fd);
}
#else
#error "the fixture is for Linux, macOS, FreeBSD, OpenBSD and DragonFly BSD"
#endif
