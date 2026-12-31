/* Copyright 2026 Qore Technologies, s.r.o.; SPDX-License-Identifier: MIT */
/* Test interposer for nice-lowest.qtest: nice() and getpriority() as on macOS, which has priorities up to 20.

   A process with the priority 19, the lowest on Linux, is taken for one with 20: getpriority() returns 20 for it, and
   nice() fails with EPERM, since macOS limits the new priority to 19 and refuses to raise it from 20.  With
   NICE_LOWEST_REFUSE, nice() fails with EPERM for any priority.
*/
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <stdlib.h>
#include <sys/resource.h>

/* the GNU C library declares the first argument of getpriority() as an enumeration */
#ifdef __GLIBC__
typedef __priority_which_t which_t;
#else
typedef int which_t;
#endif

typedef int (*getpriority_t)(which_t, id_t);
typedef int (*nice_t)(int);

static getpriority_t next_getpriority;
static nice_t next_nice;
static int refuse;

/* looked up before main(): nice() is called between fork() and execve() */
__attribute__((constructor)) static void init(void) {
    next_getpriority = (getpriority_t)dlsym(RTLD_NEXT, "getpriority");
    next_nice = (nice_t)dlsym(RTLD_NEXT, "nice");
    refuse = getenv("NICE_LOWEST_REFUSE") != NULL;
    if (!next_getpriority || !next_nice) {
        abort();
    }
}

int getpriority(which_t which, id_t who) {
    int prio = next_getpriority(which, who);
    return prio == 19 ? 20 : prio;
}

int nice(int inc) {
    if (refuse || next_getpriority(PRIO_PROCESS, 0) == 19) {
        errno = EPERM;
        return -1;
    }
    return next_nice(inc);
}
