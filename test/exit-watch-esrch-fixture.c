// Copyright 2026 Qore Technologies, s.r.o.; SPDX-License-Identifier: MIT
// Test interposer for macOS and the BSDs: the end of every child is found as for a child that is exiting but is not a
// zombie yet (qoretechnologies/qore#7969).
//
// Where the end of a child is watched with a kqueue (EVFILT_PROC, NOTE_EXIT), kevent() fails with ESRCH for a child
// that is exiting but is not a zombie yet: XNU's proc_find() skips exiting processes.  waitpid() with WNOHANG then
// still returns 0 for it.  This interposer makes that state deterministic: kevent() fails with ESRCH for every
// EVFILT_PROC registration, and the next waitpid() with WNOHANG for that PID in the same thread returns 0.  The child
// may still be running then, and the wait that collects it blocks until it ends, so the children of the test must
// end by themselves and write less than a pipe holds.  At exit, a line with the PID, the number of registrations that
// failed with ESRCH, and the number of waits that returned 0 is written to the file named by
// EXIT_WATCH_ESRCH_FIXTURE_REPORT, so that the runner can check that the fixture was active.
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__DragonFly__)
#include <sys/types.h>
#include <sys/event.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#ifndef __APPLE__
#include <dlfcn.h>
#endif

static atomic_int forced_esrch;
static atomic_int forced_zero;
//! The PID whose end could not be watched in this thread, until the next waitpid() with WNOHANG for it
static _Thread_local pid_t esrch_pid;

#ifdef __APPLE__
#define REAL_KEVENT kevent
#define REAL_WAITPID waitpid
static int fixture_kevent(int kq, const struct kevent* changes, int nchanges, struct kevent* events, int nevents,
        const struct timespec* timeout)
#else
static int (*real_kevent)(int, const struct kevent*, int, struct kevent*, int, const struct timespec*);
static pid_t (*real_waitpid)(pid_t, int*, int);
#define REAL_KEVENT real_kevent
#define REAL_WAITPID real_waitpid
int kevent(int kq, const struct kevent* changes, int nchanges, struct kevent* events, int nevents,
        const struct timespec* timeout)
#endif
{
#ifndef __APPLE__
    if (!real_kevent) {
        real_kevent = (int (*)(int, const struct kevent*, int, struct kevent*, int, const struct timespec*))
            dlsym(RTLD_NEXT, "kevent");
        if (!real_kevent) {
            errno = ENOSYS;
            return -1;
        }
    }
#endif
    if (nchanges == 1 && !nevents && changes[0].filter == EVFILT_PROC && (changes[0].flags & EV_ADD)
        && (changes[0].fflags & NOTE_EXIT)) {
        esrch_pid = (pid_t)changes[0].ident;
        atomic_fetch_add(&forced_esrch, 1);
        errno = ESRCH;
        return -1;
    }
    return REAL_KEVENT(kq, changes, nchanges, events, nevents, timeout);
}

#ifdef __APPLE__
static pid_t fixture_waitpid(pid_t pid, int* status, int options)
#else
pid_t waitpid(pid_t pid, int* status, int options)
#endif
{
#ifndef __APPLE__
    if (!real_waitpid) {
        real_waitpid = (pid_t (*)(pid_t, int*, int))dlsym(RTLD_NEXT, "waitpid");
        if (!real_waitpid) {
            errno = ENOSYS;
            return -1;
        }
    }
#endif
    if ((options & WNOHANG) && pid > 0 && pid == esrch_pid) {
        esrch_pid = 0;
        atomic_fetch_add(&forced_zero, 1);
        return 0;
    }
    return REAL_WAITPID(pid, status, options);
}

#ifdef __APPLE__
__attribute__((used, section("__DATA,__interpose"))) static const struct {
    const void* replacement;
    const void* replaced;
} fixture_interpose[] = {
    {(const void*)fixture_kevent, (const void*)kevent},
    {(const void*)fixture_waitpid, (const void*)waitpid},
};
#endif

__attribute__((destructor)) static void report_forced(void) {
    const char* path = getenv("EXIT_WATCH_ESRCH_FIXTURE_REPORT");
    if (!path || !*path) {
        return;
    }
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (fd == -1) {
        return;
    }
    char buf[64];
    int len = snprintf(buf, sizeof buf, "%d %d %d\n", (int)getpid(), atomic_load(&forced_esrch),
        atomic_load(&forced_zero));
    if (len > 0) {
        (void)!write(fd, buf, (size_t)len);
    }
    close(fd);
}
#else
#error "the fixture is for macOS, FreeBSD, OpenBSD and DragonFly BSD (NetBSD declares kevent() with other types)"
#endif
