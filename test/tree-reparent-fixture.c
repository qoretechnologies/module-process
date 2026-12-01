// Copyright 2026 Qore Technologies, s.r.o.; SPDX-License-Identifier: MIT
// Test interposer for Linux and macOS: a descendant that Process::terminateTree() has stopped is given another
// parent before it is ended (qoretechnologies/qore#7987).
//
// The file named by TREE_REPARENT_PIDS holds the PIDs of an intermediate process P, of its child G and of the process
// whose tree is ended, R ("P G R"), which the test writes before it calls terminateTree().  When terminateTree() stops
// G with kill(G, SIGSTOP), the fixture sends the signal, then kills P and waits for its end (with a process descriptor
// on Linux, a kqueue on macOS), so that G has another parent when terminateTree() ends it.  On Linux, where
// terminateTree() signals a descendant through a process descriptor, pidfd_open() fails with ENOSYS for G the first
// time it is called for it, so that G is stopped by its PID; a later call (ex: Process(int pid), with which the test
// ends G) is not changed.
//
// On Linux, with TREE_REPARENT_MODE=pidfd, G keeps its process descriptor instead: P is killed and waited for when
// terminateTree() stops G with pidfd_send_signal() through the descriptor that the first pidfd_open() for G returned
// (also when pidfd_send_signal() fails, as under valgrind, which does not implement it; terminateTree() then stops G
// by its PID after P has been killed, and the stop is not counted as one through the descriptor).
//
// The test removes LD_PRELOAD and DYLD_INSERT_LIBRARIES from the environment of the processes it starts, so that
// they do not load the fixture (the fixture cannot remove them itself: valgrind loads it in its launcher, which then
// starts the test process with that environment).  At exit, a line with the PID, the number of pidfd_open() calls
// that failed, the number of times that P was killed and waited for, whether G then had another parent (1; 2 if that
// parent is R, a subreaper; 0 if not) and the number of stops of G through its descriptor that killed P is written to
// the file named by TREE_REPARENT_FIXTURE_REPORT, so that the runner can check that the fixture was active.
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
#include <poll.h>
#include <sys/syscall.h>
#elif defined(__APPLE__)
#include <sys/event.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#else
#error "the fixture is for Linux and macOS, where Process::terminateTree() collects the descendants of a process"
#endif

static atomic_int failed_opens;
static atomic_int killed_parents;
static atomic_int reparented;
static atomic_int pidfd_stops;
//! set once the PIDs have been used, so that the fixture acts once
static atomic_int done_stop;
#ifdef __linux__
static atomic_int done_open;

//! Returns 1 with TREE_REPARENT_MODE=pidfd (see above)
static int pidfd_mode(void) {
    const char* mode = getenv("TREE_REPARENT_MODE");
    return mode && !strcmp(mode, "pidfd");
}
#endif

static void after_stop(pid_t p, pid_t g);

//! Reads the PIDs of P, G and R; returns 0 if they are not known yet
static int read_pids3(pid_t* p, pid_t* g, pid_t* r) {
    const char* path = getenv("TREE_REPARENT_PIDS");
    if (!path || !*path) {
        return 0;
    }
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd == -1) {
        return 0;
    }
    char buf[64];
    ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) {
        return 0;
    }
    buf[n] = '\0';
    int pp, gg, rr;
    if (sscanf(buf, "%d %d %d", &pp, &gg, &rr) != 3 || pp <= 1 || gg <= 1 || rr <= 1) {
        return 0;
    }
    *p = (pid_t)pp;
    *g = (pid_t)gg;
    *r = (pid_t)rr;
    return 1;
}

//! Reads the PIDs of P and G; returns 0 if they are not known yet
static int read_pids(pid_t* p, pid_t* g) {
    pid_t r;
    return read_pids3(p, g, &r);
}

#ifdef __linux__
static long (*real_syscall)(long, ...);

//! Returns 0 if the real syscall() has been found
static int find_real_syscall(void) {
    if (!real_syscall) {
        real_syscall = (long (*)(long, ...))dlsym(RTLD_NEXT, "syscall");
    }
    return real_syscall ? 0 : -1;
}

static int real_pidfd_open(pid_t pid) {
    if (find_real_syscall()) {
        errno = ENOSYS;
        return -1;
    }
    return (int)real_syscall(SYS_pidfd_open, (long)pid, 0L);
}

//! Returns the parent of the process, or -1
static pid_t parent_of(pid_t pid) {
    char path[32];
    snprintf(path, sizeof path, "/proc/%d/stat", (int)pid);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd == -1) {
        return -1;
    }
    char buf[512];
    ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) {
        return -1;
    }
    buf[n] = '\0';
    const char* p = strrchr(buf, ')');
    char state;
    int ppid;
    if (!p || sscanf(p + 1, " %c %d", &state, &ppid) != 2) {
        return -1;
    }
    return (pid_t)ppid;
}

//! the descriptor that the first pidfd_open() for G returned (TREE_REPARENT_MODE=pidfd), or -1
static atomic_int g_fd = -1;

// the arguments are read as six longs, as glibc's and musl's syscall() read them: an int argument is passed in a
// register of its own on the 64-bit platforms that the fixture is built for
long syscall(long number, ...) {
    if (find_real_syscall()) {
        errno = ENOSYS;
        return -1;
    }
    va_list ap;
    va_start(ap, number);
    long a[6];
    for (int i = 0; i < 6; ++i) {
        a[i] = va_arg(ap, long);
    }
    va_end(ap);
    if (number == SYS_pidfd_open && !atomic_load(&done_open)) {
        pid_t p, g;
        if (read_pids(&p, &g) && (pid_t)a[0] == g && !atomic_exchange(&done_open, 1)) {
            if (!pidfd_mode()) {
                atomic_fetch_add(&failed_opens, 1);
                errno = ENOSYS;
                return -1;
            }
            long fd = real_syscall(number, a[0], a[1], a[2], a[3], a[4], a[5]);
            atomic_store(&g_fd, (int)fd);
            return fd;
        }
    }
    long rc = real_syscall(number, a[0], a[1], a[2], a[3], a[4], a[5]);
    if (number == SYS_pidfd_send_signal && (int)a[1] == SIGSTOP && atomic_load(&g_fd) != -1
        && (int)a[0] == atomic_load(&g_fd) && !atomic_exchange(&done_stop, 1)) {
        int saved = errno;
        pid_t p, g;
        if (read_pids(&p, &g)) {
            after_stop(p, g);
            // a stop that failed (ex: under valgrind) is not counted: terminateTree() then stops G by its PID, after P
            // has been killed
            if (!rc) {
                atomic_fetch_add(&pidfd_stops, 1);
            }
        }
        errno = saved;
    }
    return rc;
}

static int (*real_kill)(pid_t, int);
#define REAL_KILL real_kill

//! Returns 0 if the real kill() has been found
static int find_real_kill(void) {
    if (!real_kill) {
        real_kill = (int (*)(pid_t, int))dlsym(RTLD_NEXT, "kill");
    }
    return real_kill ? 0 : -1;
}

//! Kills P and returns when it has ended (its children then have another parent)
static void kill_and_wait(pid_t p) {
    if (find_real_kill()) {
        return;
    }
    int fd = real_pidfd_open(p);
    if (fd == -1) {
        return;
    }
    if (!real_kill(p, SIGKILL)) {
        struct pollfd pfd = {fd, POLLIN, 0};
        while (poll(&pfd, 1, -1) == -1 && errno == EINTR) {
        }
        atomic_fetch_add(&killed_parents, 1);
    }
    close(fd);
}

int kill(pid_t pid, int sig)
#else
#define REAL_KILL kill

//! Returns the parent of the process, or -1
static pid_t parent_of(pid_t pid) {
    struct kinfo_proc kp;
    size_t len = sizeof kp;
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, (int)pid};
    if (sysctl(mib, 4, &kp, &len, NULL, 0) == -1 || !len) {
        return -1;
    }
    return kp.kp_eproc.e_ppid;
}

//! Kills P and returns when it has ended (its children then have another parent); the fixture's own calls are not
//! interposed
static void kill_and_wait(pid_t p) {
    int kq = kqueue();
    if (kq == -1) {
        return;
    }
    struct kevent kev;
    EV_SET(&kev, p, EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0, NULL);
    if (!kevent(kq, &kev, 1, NULL, 0, NULL) && !kill(p, SIGKILL)) {
        struct kevent ev;
        while (kevent(kq, NULL, 0, &ev, 1, NULL) == -1 && errno == EINTR) {
        }
        atomic_fetch_add(&killed_parents, 1);
    }
    close(kq);
}

static int fixture_kill(pid_t pid, int sig)
#endif
{
#ifdef __linux__
    if (find_real_kill()) {
        errno = ENOSYS;
        return -1;
    }
#endif
    int rc = REAL_KILL(pid, sig);
    if (sig == SIGSTOP && !rc && !atomic_load(&done_stop)) {
        pid_t p, g;
        if (read_pids(&p, &g) && pid == g && !atomic_exchange(&done_stop, 1)) {
            int saved = errno;
            after_stop(p, g);
            errno = saved;
        }
    }
    return rc;
}

//! Kills P after G has been stopped, and records whether G then has another parent
static void after_stop(pid_t p, pid_t g) {
    kill_and_wait(p);
    pid_t ppid = parent_of(g);
    pid_t pp, gg, r;
    if (ppid != -1 && ppid != p) {
        atomic_store(&reparented, read_pids3(&pp, &gg, &r) && ppid == r ? 2 : 1);
    }
}

#ifdef __APPLE__
__attribute__((used, section("__DATA,__interpose"))) static const struct {
    const void* replacement;
    const void* replaced;
} fixture_interpose[] = {
    {(const void*)fixture_kill, (const void*)kill},
};
#endif

__attribute__((destructor)) static void report(void) {
    const char* path = getenv("TREE_REPARENT_FIXTURE_REPORT");
    if (!path || !*path) {
        return;
    }
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (fd == -1) {
        return;
    }
    char buf[96];
    int len = snprintf(buf, sizeof buf, "%d %d %d %d %d\n", (int)getpid(), atomic_load(&failed_opens),
        atomic_load(&killed_parents), atomic_load(&reparented), atomic_load(&pidfd_stops));
    if (len > 0) {
        (void)!write(fd, buf, (size_t)len);
    }
    close(fd);
}
