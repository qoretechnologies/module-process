// Copyright 2026 Qore Technologies, s.r.o.; SPDX-License-Identifier: MIT
// Test interposer: the guard of qoretechnologies/qore#7971 (run by run-stale-signal-write.py on macOS and the BSDs).
//
// Boost.Asio's signal handler writes the signal number to the write end of a pipe that all signal sets share; it
// reads the descriptor without a lock, as a signal handler must.  A handler that has read it on one thread and is
// preempted before its write() can write after the last signal set is gone, when Boost.Asio has closed the pipe: the
// descriptor can by that time belong to a pipe that the process opened since.  Boost.Process's launcher then read
// SIGCHLD (20 on macOS) from its error pipe as the errno of its child, ENOTDIR (20), and Process() failed with
// "default_launcher: Not a directory".  Under load this happened about once in 10^5 children.  Since module-process
// #66, the signal set of a process handle holds no signal where the end of a child is watched with a kqueue (macOS
// and the BSDs), so no handler is installed there; the runner fails if one is.
//
// This interposer counts the calls of pipe() (each Process makes the launcher's error pipe, so a count of 0 means
// that the interposer is not active) and the SIGCHLD handlers installed with sigaction() or signal(), and makes a
// late write of each handler deterministic.  When a SIGCHLD handler is installed, it calls that handler (the one
// being installed) once itself, with the handler's write() intercepted, to learn the descriptor that the handler
// writes to and what file it is.  When the handler is removed (SIGCHLD set to SIG_DFL or SIG_IGN), it then acts as a
// handler that had read the descriptor before and writes only now: after each pipe() until the handler is installed
// again, it checks the descriptor and writes the signal number to it, as that handler would.  A descriptor that no
// longer refers to the pipe it was (closed, or another file) is counted.  At exit, the file named by
// STALE_SIGNAL_FIXTURE_REPORT gets a line with the PID, the number of handlers installed, the number of times the
// handler was removed, the number of writes made, the number of times the descriptor was closed and was another file
// at the time of a write, and the number of pipe() calls.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#ifndef __APPLE__
#include <dlfcn.h>
#endif

typedef void (*handler_t)(int);
typedef void (*action_t)(int, siginfo_t*, void*);

static atomic_int installed;
static atomic_int removed;
static atomic_int writes;
static atomic_int closed_fd;
static atomic_int reused_fd;
static atomic_int pipes;

//! the file that the signal handler writes to when the handler was installed; stored before signal_fd is published
static _Atomic(dev_t) signal_dev;
static _Atomic(ino_t) signal_ino;
//! the process that learned the descriptor: a forked child does not write to it; stored before signal_fd
static atomic_int owner_pid;
//! the descriptor that the signal handler writes to; published last (sequentially consistent stores and loads)
static atomic_int signal_fd = -1;
//! true from the removal of the handler to its next installation
static atomic_int pending;
//! the thread that calls the handler to learn its descriptor, while it does (an atomic instead of a thread-local
//! variable, whose first use in write() could allocate)
static atomic_uintptr_t learning_thread;
static atomic_int learning;

#ifdef __APPLE__
#define REAL(f) f
#else
static int (*real_sigaction)(int, const struct sigaction*, struct sigaction*);
static handler_t (*real_signal)(int, handler_t);
static ssize_t (*real_write)(int, const void*, size_t);
static int (*real_pipe)(int[2]);
#define REAL(f) real_##f
//! resolves the real functions when the interposer is loaded, before any of them can be called
__attribute__((constructor)) static void resolve(void) {
    real_sigaction = (int (*)(int, const struct sigaction*, struct sigaction*))dlsym(RTLD_NEXT, "sigaction");
    real_signal = (handler_t (*)(int, handler_t))dlsym(RTLD_NEXT, "signal");
    real_write = (ssize_t (*)(int, const void*, size_t))dlsym(RTLD_NEXT, "write");
    real_pipe = (int (*)(int[2]))dlsym(RTLD_NEXT, "pipe");
    if (!real_sigaction || !real_signal || !real_write || !real_pipe) {
        abort();
    }
}
#endif

//! true if the calling thread is calling the handler to learn its descriptor
static int is_learning(void) {
    return atomic_load(&learning) && (uintptr_t)pthread_self() == atomic_load(&learning_thread);
}

#ifdef __APPLE__
static ssize_t fixture_write(int fd, const void* buf, size_t len)
#else
ssize_t write(int fd, const void* buf, size_t len)
#endif
{
    if (is_learning()) {
        // the handler's own write: record the descriptor and do not write, so that no signal is reported
        struct stat st;
        if (!fstat(fd, &st)) {
            atomic_store(&signal_dev, st.st_dev);
            atomic_store(&signal_ino, st.st_ino);
            atomic_store(&owner_pid, (int)getpid());
            atomic_store(&signal_fd, fd);
        }
        return (ssize_t)len;
    }
    return REAL(write)(fd, buf, len);
}

#ifdef __APPLE__
static int fixture_pipe(int fds[2])
#else
int pipe(int fds[2])
#endif
{
    int rc = REAL(pipe)(fds);
    int saved_errno = errno;
    atomic_fetch_add(&pipes, 1);
    int fd = atomic_load(&signal_fd);
    if (atomic_load(&pending) && fd != -1 && atomic_load(&owner_pid) == (int)getpid()) {
        // a handler that read the descriptor before the handler was removed writes to it now
        struct stat st;
        if (fstat(fd, &st)) {
            atomic_fetch_add(&closed_fd, 1);
        } else {
            if (st.st_dev != atomic_load(&signal_dev) || st.st_ino != atomic_load(&signal_ino)) {
                atomic_fetch_add(&reused_fd, 1);
            }
            int signal_number = SIGCHLD;
            if (REAL(write)(fd, &signal_number, sizeof signal_number) == (ssize_t)sizeof signal_number) {
                atomic_fetch_add(&writes, 1);
            }
        }
    }
    errno = saved_errno;
    return rc;
}

//! records a SIGCHLD disposition that was set; learns the descriptor of a handler that was installed
static void sigchld_set(handler_t handler, action_t action) {
    if (!action && (handler == SIG_DFL || handler == SIG_IGN)) {
        if (atomic_load(&signal_fd) != -1) {
            atomic_fetch_add(&removed, 1);
            atomic_store(&pending, 1);
        }
        return;
    }
    atomic_fetch_add(&installed, 1);
    atomic_store(&pending, 0);
    // learn the descriptor that the handler writes to: the SIGCHLD handler being installed is called here once
    atomic_store(&learning_thread, (uintptr_t)pthread_self());
    atomic_store(&learning, 1);
    if (action) {
        siginfo_t info;
        memset(&info, 0, sizeof info);
        info.si_signo = SIGCHLD;
        action(SIGCHLD, &info, NULL);
    } else {
        handler(SIGCHLD);
    }
    atomic_store(&learning, 0);
}

#ifdef __APPLE__
static int fixture_sigaction(int sig, const struct sigaction* act, struct sigaction* oact)
#else
int sigaction(int sig, const struct sigaction* act, struct sigaction* oact)
#endif
{
    int rc = REAL(sigaction)(sig, act, oact);
    if (!rc && sig == SIGCHLD && act) {
        int saved_errno = errno;
        sigchld_set(act->sa_handler, (act->sa_flags & SA_SIGINFO) ? act->sa_sigaction : NULL);
        errno = saved_errno;
    }
    return rc;
}

// Boost.Asio uses signal() where it does not use sigaction() (signal_set_service.ipp, !BOOST_ASIO_HAS_SIGACTION)
#ifdef __APPLE__
static handler_t fixture_signal(int sig, handler_t handler)
#else
handler_t signal(int sig, handler_t handler)
#endif
{
    handler_t rc = REAL(signal)(sig, handler);
    if (rc != SIG_ERR && sig == SIGCHLD) {
        int saved_errno = errno;
        sigchld_set(handler, NULL);
        errno = saved_errno;
    }
    return rc;
}

#ifdef __APPLE__
__attribute__((used, section("__DATA,__interpose"))) static const struct {
    const void* replacement;
    const void* replaced;
} fixture_interpose[] = {
    {(const void*)fixture_sigaction, (const void*)sigaction},
    {(const void*)fixture_signal, (const void*)signal},
    {(const void*)fixture_write, (const void*)write},
    {(const void*)fixture_pipe, (const void*)pipe},
};
#endif

__attribute__((destructor)) static void report(void) {
    const char* path = getenv("STALE_SIGNAL_FIXTURE_REPORT");
    if (!path || !*path) {
        return;
    }
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (fd == -1) {
        return;
    }
    char buf[160];
    int len = snprintf(buf, sizeof buf, "%d %d %d %d %d %d %d\n", (int)getpid(), atomic_load(&installed),
        atomic_load(&removed), atomic_load(&writes), atomic_load(&closed_fd), atomic_load(&reused_fd),
        atomic_load(&pipes));
    if (len > 0) {
        (void)!REAL(write)(fd, buf, (size_t)len);
    }
    close(fd);
}
