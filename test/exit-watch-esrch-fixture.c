// Copyright 2026 Qore Technologies, s.r.o.; SPDX-License-Identifier: MIT
// Test interposer for macOS and the BSDs: the end of every child is found as for a child that is exiting but is not a
// zombie yet (qoretechnologies/qore#7969).
//
// Where the end of a child is watched with a kqueue (EVFILT_PROC, NOTE_EXIT), kevent() fails with ESRCH for a child
// that is exiting but is not a zombie yet: XNU's proc_find() skips exiting processes.  waitpid() with WNOHANG then
// still returns 0 for it.  This interposer makes that state deterministic: kevent() fails with ESRCH for every
// EVFILT_PROC registration, and the next waitpid() with WNOHANG for that PID in the same thread returns 0.  The child
// may still be running then, and the wait that collects it blocks until it ends, so the children of the test must
// end by themselves and write less than a pipe holds.
//
// On macOS, with EXIT_WATCH_ESRCH_DEFER_KILL=1 in the environment of the process, a descendant that Process::
// terminateTree() kills is also put in that state (qoretechnologies/qore#7981): its NOTE_EXIT registration fails with
// ESRCH as above, while the process still exists.  A SIGKILL sent with kill() to a process that is not a child of
// this process is held back, and is sent only when the state of that process is next read with sysctl(KERN_PROC_PID):
// a process whose registration failed is then still running when its end is waited for, and it ends only after the
// waiter has looked at it, so a waiter that takes ESRCH from the registration for the end of the process returns
// while it is still there (stopped, as terminateTree() stops it first).  The variable is removed from the
// environment when the fixture is loaded, so that the processes started by the test do not hold back their signals.
// In that mode, the registration for the end of a child of this process is not changed (nor the next waitpid() for
// it): the end of a child whose registration fails is collected with a waitpid() that blocks until the child ends, so
// a Process constructor would return only once the child had ended, and the process whose tree terminateTree() ends
// must still run then.  The runner checks the children whose registration fails in a run without that mode.
//
// At exit, a line with the PID, the number of registrations that failed with ESRCH, the number of waits that
// returned 0, the number of signals held back and the number of those sent later is written to the file named by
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
#include <string.h>
#ifdef __APPLE__
#include <pthread.h>
#include <signal.h>
#include <sys/sysctl.h>
#else
#include <dlfcn.h>
#endif

static atomic_int forced_esrch;
static atomic_int forced_zero;
static atomic_int held_kills;
static atomic_int sent_kills;
//! The PID whose end could not be watched in this thread, until the next waitpid() with WNOHANG for it
static _Thread_local pid_t esrch_pid;

#ifdef __APPLE__
//! Whether SIGKILL is held back for processes that are not children (EXIT_WATCH_ESRCH_DEFER_KILL=1); then, the
//! registration for the end of a child is not changed
static int defer_kill;
static pid_t parent_of(pid_t pid);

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
        && (changes[0].fflags & NOTE_EXIT)
#ifdef __APPLE__
        // with EXIT_WATCH_ESRCH_DEFER_KILL=1, only a process that is not a child of this process is changed
        && !(defer_kill && parent_of((pid_t)changes[0].ident) == getpid())
#endif
        ) {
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
//! The processes whose SIGKILL has been held back
#define MAX_HELD 64
static pid_t held[MAX_HELD];
static pthread_mutex_t held_lock = PTHREAD_MUTEX_INITIALIZER;

__attribute__((constructor)) static void read_defer_kill(void) {
    const char* value = getenv("EXIT_WATCH_ESRCH_DEFER_KILL");
    defer_kill = value && !strcmp(value, "1");
    unsetenv("EXIT_WATCH_ESRCH_DEFER_KILL");
}

//! Returns the parent of the process, or -1 if it cannot be read; the fixture's own calls are not interposed
static pid_t parent_of(pid_t pid) {
    struct kinfo_proc kp;
    size_t len = sizeof kp;
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, (int)pid};
    if (sysctl(mib, 4, &kp, &len, NULL, 0) == -1 || !len) {
        return -1;
    }
    return kp.kp_eproc.e_ppid;
}

static int fixture_kill(pid_t pid, int sig) {
    if (defer_kill && sig == SIGKILL && pid > 0 && pid != getpid()) {
        pid_t ppid = parent_of(pid);
        if (ppid != -1 && ppid != getpid()) {
            pthread_mutex_lock(&held_lock);
            int stored = 0;
            for (int i = 0; i < MAX_HELD; ++i) {
                if (held[i] == pid) {
                    stored = 1;
                    break;
                }
            }
            for (int i = 0; !stored && i < MAX_HELD; ++i) {
                if (!held[i]) {
                    held[i] = pid;
                    stored = 1;
                    atomic_fetch_add(&held_kills, 1);
                }
            }
            pthread_mutex_unlock(&held_lock);
            if (stored) {
                return 0;
            }
        }
    }
    return kill(pid, sig);
}

static int fixture_sysctl(int* name, u_int namelen, void* oldp, size_t* oldlenp, void* newp, size_t newlen) {
    if (namelen == 4 && name[0] == CTL_KERN && name[1] == KERN_PROC && name[2] == KERN_PROC_PID && name[3] > 0) {
        pid_t pid = (pid_t)name[3];
        int found = 0;
        pthread_mutex_lock(&held_lock);
        for (int i = 0; i < MAX_HELD; ++i) {
            if (held[i] == pid) {
                held[i] = 0;
                found = 1;
                break;
            }
        }
        pthread_mutex_unlock(&held_lock);
        if (found) {
            // the signal that was held back is sent now, so that the process starts to exit only after it has been
            // found running here
            if (!kill(pid, SIGKILL)) {
                atomic_fetch_add(&sent_kills, 1);
            }
        }
    }
    return sysctl(name, namelen, oldp, oldlenp, newp, newlen);
}

__attribute__((used, section("__DATA,__interpose"))) static const struct {
    const void* replacement;
    const void* replaced;
} fixture_interpose[] = {
    {(const void*)fixture_kevent, (const void*)kevent},
    {(const void*)fixture_waitpid, (const void*)waitpid},
    {(const void*)fixture_kill, (const void*)kill},
    {(const void*)fixture_sysctl, (const void*)sysctl},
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
    char buf[96];
    int len = snprintf(buf, sizeof buf, "%d %d %d %d %d\n", (int)getpid(), atomic_load(&forced_esrch),
        atomic_load(&forced_zero), atomic_load(&held_kills), atomic_load(&sent_kills));
    if (len > 0) {
        (void)!write(fd, buf, (size_t)len);
    }
    close(fd);
}
#else
#error "the fixture is for macOS, FreeBSD, OpenBSD and DragonFly BSD (NetBSD declares kevent() with other types)"
#endif
