/*
    Qore Programming Language process Module

    Copyright (C) 2003 - 2026 Qore Technologies, s.r.o.

    Permission is hereby granted, free of charge, to any person obtaining a
    copy of this software and associated documentation files (the "Software"),
    to deal in the Software without restriction, including without limitation
    the rights to use, copy, modify, merge, publish, distribute, sublicense,
    and/or sell copies of the Software, and to permit persons to whom the
    Software is furnished to do so, subject to the following conditions:

    The above copyright notice and this permission notice shall be included in
    all copies or substantial portions of the Software.

    THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
    IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
    FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
    AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
    LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
    FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
    DEALINGS IN THE SOFTWARE.
*/

#include "processpriv.h"

#include <unistd.h>
#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <string.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <sched.h>
#include <poll.h>
#if defined(__APPLE__) && defined(__MACH__)
#include <sys/event.h>
#include <sys/sysctl.h>
#include <libproc.h>
#endif
#ifdef __linux__
#include <sys/prctl.h>
#include <sys/syscall.h>
#endif

// std
#include <algorithm>
#include <chrono>
#include <exception>
#include <cctype>
#include <climits>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

// boost
#include <boost/numeric/conversion/cast.hpp>
#include <boost/process/v2/ext/cmd.hpp>
#include <boost/process/v2/ext/exe.hpp>

// module
#include "unix-config.h"

#include <qore/QoreForkHandler.h>

//! Closes a descriptor that a child process was launched with, if any
static void close_output_fd(int fd) {
    if (fd != -1) {
        ::close(fd);
    }
}

//! The interval in microseconds between checks of a process whose end is polled
#define WAIT_END_POLL_US 10000

std::atomic<unsigned> process_fork_generation{0};

//! The child fork handler of the Process objects: the objects made in the parent become unusable in the child
/** Their background I/O threads do not exist in the child, and their child processes are children of the parent; see
    ProcessPriv::inheritedByFork().  No lock is involved.
*/
static void process_objects_fork_child(void*) {
    process_fork_generation.fetch_add(1, std::memory_order_relaxed);
}

//! The fork handlers of the global signal state of Boost.Asio, through which the end of a child can be watched
/** Where neither a process descriptor nor a kqueue is available (Linux without pidfd_open()), Boost.Process waits for
    the end of a child with an asio::signal_set for SIGCHLD; on macOS and the BSDs, the end is watched with a kqueue,
    and no signal set holds SIGCHLD (see process_handle_signal.hpp).  All signal sets in the process share one
    state: a lock, a pipe that the signal handler writes to, the list of the services of the io_contexts with signal
    sets, and the count of the registrations of each signal.  In a child created with fork(), the lock can be held by
    a thread of the parent that does not exist there, the pipe is shared with the parent (a child reading it would
    take the parent's notifications, and the parent the child's), and the services belong to io_contexts that are
    abandoned in the child (see ProcessPriv::inheritedByFork()).  The child handler gives the child a state of its own
    with no signal sets; the next signal set opens a new pipe and installs the signal handler again.

    The lock is only held briefly by Boost.Asio, which takes no lock of the library while it holds it, so it is a leaf
    (QFR_MODULE_LEAF) acquired before fork().
*/
static void asio_signal_state_fork_prepare(void*) {
    boost::asio::detail::get_signal_state()->mutex_.lock();
}

static void asio_signal_state_fork_parent(void*) {
    boost::asio::detail::get_signal_state()->mutex_.unlock();
}

static void asio_signal_state_fork_child(void*) {
    boost::asio::detail::signal_state* state = boost::asio::detail::get_signal_state();
    // the forking thread holds the lock from the prepare handler; it is initialized again by assigning its static
    // initializer
    state->mutex_ = boost::asio::detail::static_mutex BOOST_ASIO_STATIC_MUTEX_INIT;
    // the descriptors of the pipe are only closed in the child; the parent keeps its own
    if (state->read_descriptor_ != -1) {
        ::close(state->read_descriptor_);
        state->read_descriptor_ = -1;
    }
    if (state->write_descriptor_ != -1) {
        ::close(state->write_descriptor_);
        state->write_descriptor_ = -1;
    }
    state->fork_prepared_ = false;
    state->service_list_ = nullptr;
    for (int i = 0; i < boost::asio::detail::max_signal_number; ++i) {
        state->registration_count_[i] = 0;
        state->flags_[i] = boost::asio::signal_set_base::flags_t();
    }
}

//! The registrations of the fork handlers of this file
static QoreForkHandlerRegistration* process_objects_fork_reg = nullptr;
static QoreForkHandlerRegistration* asio_signal_state_fork_reg = nullptr;

int process_priv_register_fork_handlers() {
    assert(!process_objects_fork_reg && !asio_signal_state_fork_reg);
    process_objects_fork_reg = qore_register_fork_handler(QFR_MODULE_LEAF, "process_objects", nullptr, nullptr,
        process_objects_fork_child, nullptr);
    asio_signal_state_fork_reg = qore_register_fork_handler(QFR_MODULE_LEAF, "process_asio_signal_state",
        asio_signal_state_fork_prepare, asio_signal_state_fork_parent, asio_signal_state_fork_child, nullptr);
    if (!process_objects_fork_reg || !asio_signal_state_fork_reg) {
        process_priv_unregister_fork_handlers();
        return -1;
    }
    return 0;
}

void process_priv_unregister_fork_handlers() {
    qore_unregister_fork_handler(asio_signal_state_fork_reg);
    asio_signal_state_fork_reg = nullptr;
    qore_unregister_fork_handler(process_objects_fork_reg);
    process_objects_fork_reg = nullptr;
}

DLLLOCAL extern const TypedHashDecl* hashdeclMemorySummaryInfo;
DLLLOCAL extern const TypedHashDecl* hashdeclProcessInfo;
DLLLOCAL extern const TypedHashDecl* hashdeclProcessResult;
DLLLOCAL extern const TypedHashDecl* hashdeclResourceUsageInfo;
DLLLOCAL extern const TypedHashDecl* hashdeclSystemMemoryInfo;

//! Checks that an active sandbox allows the given access to a file or directory
/** @param path the path
    @param mode the access mode (ex: \c QSEC_READ)
    @param xsink if access is denied, a \c FILESYSTEM-ACCESS-DENIED exception is raised here

    @return 0 if access is allowed, -1 if it is denied
*/
static int check_sandbox_access(const char* path, int mode, ExceptionSink* xsink) {
    QoreSandboxManagerHelper smh(QoreSandboxManagerHelper::Policy);
    if (smh && !smh->checkFilesystemAccess(path, mode, xsink)) {
        return -1;
    }
    return 0;
}

//! Checks that an active sandbox allows the given file or directory to be read
static int check_sandbox_read(const char* path, ExceptionSink* xsink) {
    return check_sandbox_access(path, QSEC_READ, xsink);
}

//! Returns true if an active sandbox allows the given file or directory to be read; raises no exception
/** Used when scanning /proc, where a sandbox can hide entries without failing the scan
*/
static bool sandbox_allows_read(const char* path) {
    ExceptionSink xsink;
    if (check_sandbox_read(path, &xsink)) {
        xsink.clear();
        return false;
    }
    return true;
}

static int page_size = sysconf(_SC_PAGESIZE);

// default I/O buffer size
static constexpr unsigned process_buf_size = 64 * 1024;

// Resource limit settings
struct resource_limits {
    bool hasMemory = false;
    rlim_t memory = 0;
    bool hasData = false;
    rlim_t data = 0;
    bool hasStack = false;
    rlim_t stack = 0;
    bool hasCore = false;
    rlim_t core = 0;
    bool hasCpu = false;
    rlim_t cpu = 0;
    bool hasFiles = false;
    rlim_t files = 0;
    bool hasProcesses = false;
    rlim_t processes = 0;
};

#if defined(__APPLE__) && defined(__MACH__)
// The kill_on_parent_exit option on macOS, which has no parent-death signal: the child forks a watcher before it runs
// the command.  The parent made a pipe before it forked the child and keeps its write end, which is close-on-exec, so
// the commands of other launches do not keep it: the pipe ends when the parent process ends, however it ends.  The
// watcher holds the read end and waits with a kqueue for the end of the pipe or the end of the child: at the end of
// the pipe, it kills the child's process group while the child runs (it is then the watcher's parent), and at the end
// of the child, it ends.  The child runs the command only once the watcher waits, which tells it so over a second
// pipe, so a parent that ends at any time before or after kills the child.  Everything here runs between fork() and
// exec(), so only async-signal-safe calls are made.

//! Closes the descriptors of the watcher except the given ones, so that it holds no pipe of the child or the parent
static void q_close_other_descriptors(int keep1, int keep2) {
    struct proc_fdinfo fds[256];
    while (true) {
        int bytes = proc_pidinfo(getpid(), PROC_PIDLISTFDS, 0, fds, sizeof fds);
        if (bytes <= 0) {
            return;
        }
        int count = bytes / (int)PROC_PIDLISTFD_SIZE;
        int closed = 0;
        for (int i = 0; i < count; ++i) {
            int fd = fds[i].proc_fd;
            if (fd != keep1 && fd != keep2) {
                ::close(fd);
                ++closed;
            }
        }
        // a full list may not have listed every descriptor
        if (!closed || count < (int)(sizeof fds / sizeof fds[0])) {
            return;
        }
    }
}

//! The watcher: never returns
[[noreturn]] static void q_parent_exit_watcher(int parent_pipe, int ready, pid_t child) {
    q_close_other_descriptors(parent_pipe, ready);
    int kq = kqueue();
    if (kq < 0) {
        _exit(1);
    }
    struct kevent ev[2];
    EV_SET(&ev[0], parent_pipe, EVFILT_READ, EV_ADD, 0, 0, nullptr);
    // the child waits for the ready byte below, so it runs, and the PID is its own
    EV_SET(&ev[1], child, EVFILT_PROC, EV_ADD, NOTE_EXIT, 0, nullptr);
    if (kevent(kq, ev, 2, nullptr, 0, nullptr) < 0) {
        _exit(1);
    }
    char c = 0;
    ssize_t rc;
    do {
        rc = ::write(ready, &c, 1);
    } while (rc < 0 && errno == EINTR);
    if (rc != 1) {
        _exit(1);
    }
    ::close(ready);
    while (true) {
        struct kevent out;
        int n = kevent(kq, nullptr, 0, &out, 1, nullptr);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            _exit(1);
        }
        if (!n) {
            continue;
        }
        if (out.filter == EVFILT_PROC) {
            // the child (the command) ended
            _exit(0);
        }
        // nothing is written to the pipe: a read returns its end
        char buf[16];
        rc = ::read(parent_pipe, buf, sizeof buf);
        if (rc > 0 || (rc < 0 && errno == EINTR)) {
            continue;
        }
        // the parent ended: the child, if it still runs (the watcher's parent changes when it ends), is killed with
        // its process group, which the watcher is a member of
        if (getppid() == child) {
            kill(-child, SIGKILL);
        }
        _exit(0);
    }
}

//! Starts the watcher in the child and waits until it watches; returns 0 or an errno value
static int q_start_parent_exit_watcher(int parent_pipe_read, int parent_pipe_write) {
    // only the parent may hold the write end, so that the pipe ends when the parent ends
    ::close(parent_pipe_write);
    int ready[2];
    if (::pipe(ready)) {
        return errno;
    }
    pid_t child = getpid();
    pid_t watcher = ::fork();
    if (watcher < 0) {
        int err = errno;
        ::close(ready[0]);
        ::close(ready[1]);
        return err;
    }
    if (!watcher) {
        q_parent_exit_watcher(parent_pipe_read, ready[1], child);
    }
    ::close(ready[1]);
    char c;
    ssize_t rc;
    do {
        rc = ::read(ready[0], &c, 1);
    } while (rc < 0 && errno == EINTR);
    int err = rc == 1 ? 0 : (rc < 0 ? errno : ECHILD);
    ::close(ready[0]);
    ::close(parent_pipe_read);
    return err;
}
#endif

//! The lowest priority that nice() sets
#define LOWEST_NICE 19

struct callback_initializer {
    ResolvedCallReferenceNode* f_on_success;
    ResolvedCallReferenceNode* f_on_setup;
    ResolvedCallReferenceNode* f_on_error;
    ResolvedCallReferenceNode* f_on_fork_error;
    ResolvedCallReferenceNode* f_on_exec_setup;
    ResolvedCallReferenceNode* f_on_exec_error;
    ExceptionSink* xsink;
    bool setNice = false;
    int niceValue = 0;
    resource_limits limits;
    bool killOnParentExit = false;
    pid_t parentPid = 0;
#if defined(__APPLE__) && defined(__MACH__)
    //! the pipe that ends when the parent ends (see q_start_parent_exit_watcher()), when killOnParentExit is set
    int parentPipeRead = -1;
    int parentPipeWrite = -1;
#endif

    template<typename Launcher = bp::posix::default_launcher>
    DLLLOCAL void on_success(Launcher& launcher, const bp::filesystem::path& executable,
            const char* const* (&cmd_line)) {
        call("on_success", launcher, executable, f_on_success);
    }

    template<typename Launcher = bp::posix::default_launcher>
    DLLLOCAL bp::error_code on_setup(Launcher& launcher, const bp::filesystem::path& executable,
            const char* const* (&cmd_line)) {
        call("on_setup", launcher, executable, f_on_setup);
        return bp::error_code();
    }

    template<typename Launcher = bp::posix::default_launcher>
    DLLLOCAL void on_error(Launcher& launcher, const bp::filesystem::path& executable,
            const char* const* (&cmd_line), const bp::error_code& ec) {
        call("on_error", launcher, executable, f_on_error, ec);
    }

    template<typename Launcher = bp::posix::default_launcher>
    DLLLOCAL void on_fork_error(Launcher& launcher, const bp::filesystem::path& executable,
            const char* const* (&cmd_line), const bp::error_code& ec) {
        call("on_fork_error", launcher, executable, f_on_fork_error, ec);
    }

    template<typename Launcher = bp::posix::default_launcher>
    DLLLOCAL bp::error_code on_exec_setup(Launcher& launcher, const bp::filesystem::path& executable,
            const char* const* (&cmd_line)) {
#ifdef __linux__
        if (killOnParentExit) {
            // Set before exec, and close the fork/prctl race: if the parent has already died, never run the
            // command. This kernel binding targets this child, without a later PID lookup or tree scan.
            if (prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0)) {
                return bp::error_code(errno, boost::system::system_category());
            }
            if (getppid() != parentPid) {
                _exit(127);
            }
        }
#endif
        // Make this process its own process group leader to isolate it from the parent's
        // process group. This prevents signals sent to the child's process group from
        // affecting the parent and other processes in the parent's group.
        setpgid(0, 0);

        // Start the child with the default signal state, whatever the calling thread had: Qore blocks signals in
        // its threads and ignores SIGPIPE, and a blocked or ignored signal is kept across exec, so a child without
        // its own handlers could otherwise never be stopped with SIGTERM.  Other ignored signals are kept, so a
        // child of a process started with nohup still ignores SIGHUP.
        sigset_t empty;
        sigemptyset(&empty);
        sigprocmask(SIG_SETMASK, &empty, nullptr);
        struct sigaction dfl;
        memset(&dfl, 0, sizeof dfl);
        dfl.sa_handler = SIG_DFL;
        sigemptyset(&dfl.sa_mask);
        sigaction(SIGPIPE, &dfl, nullptr);

#if defined(__APPLE__) && defined(__MACH__)
        // in the child's process group, and before the priority and limits of the command are set
        if (killOnParentExit) {
            int err = q_start_parent_exit_watcher(parentPipeRead, parentPipeWrite);
            if (err) {
                // the launcher reports errno to the parent process
                errno = err;
                return bp::error_code(err, boost::system::system_category());
            }
        }
#endif

        // Set process priority if requested
        if (setNice) {
            errno = 0;
            if (nice(niceValue) == -1 && errno != 0) {
                // nice() can return -1 on success if the new priority is -1
                // so we need to check errno
                int err = errno;
                // a priority that is the lowest already stays as it is: Linux accepts this, but macOS, which has
                // priorities up to 20, limits the new one to 19 in nice() and refuses to go from 20 to 19 with EPERM
                errno = 0;
                int prio = getpriority(PRIO_PROCESS, 0);
                if (niceValue < 0 || errno || prio < LOWEST_NICE) {
                    // the launcher reports errno to the parent process
                    errno = err;
                    return bp::error_code(err, boost::system::system_category());
                }
            }
        }

        // Set resource limits if requested
        struct rlimit rl;

        if (limits.hasMemory) {
            rl.rlim_cur = rl.rlim_max = limits.memory;
            if (setrlimit(RLIMIT_AS, &rl) != 0) {
#ifdef __APPLE__
                // macOS can reject RLIMIT_AS with EINVAL even for valid values; treat it as unsupported
                if (errno != EINVAL) {
                    return bp::error_code(errno, boost::system::system_category());
                }
#else
                return bp::error_code(errno, boost::system::system_category());
#endif
            }
        }

        if (limits.hasData) {
            rl.rlim_cur = rl.rlim_max = limits.data;
            if (setrlimit(RLIMIT_DATA, &rl) != 0) {
                return bp::error_code(errno, boost::system::system_category());
            }
        }

        if (limits.hasStack) {
            rl.rlim_cur = rl.rlim_max = limits.stack;
            if (setrlimit(RLIMIT_STACK, &rl) != 0) {
                return bp::error_code(errno, boost::system::system_category());
            }
        }

        if (limits.hasCore) {
            rl.rlim_cur = rl.rlim_max = limits.core;
            if (setrlimit(RLIMIT_CORE, &rl) != 0) {
                return bp::error_code(errno, boost::system::system_category());
            }
        }

        if (limits.hasCpu) {
            rl.rlim_cur = rl.rlim_max = limits.cpu;
            if (setrlimit(RLIMIT_CPU, &rl) != 0) {
                return bp::error_code(errno, boost::system::system_category());
            }
        }

        if (limits.hasFiles) {
            rl.rlim_cur = rl.rlim_max = limits.files;
            if (setrlimit(RLIMIT_NOFILE, &rl) != 0) {
                return bp::error_code(errno, boost::system::system_category());
            }
        }

#ifdef RLIMIT_NPROC
        if (limits.hasProcesses) {
            rl.rlim_cur = rl.rlim_max = limits.processes;
            if (setrlimit(RLIMIT_NPROC, &rl) != 0) {
                return bp::error_code(errno, boost::system::system_category());
            }
        }
#endif

        call("on_exec_setup", launcher, executable, f_on_exec_setup);
        return bp::error_code();
    }

    template<typename Launcher = bp::posix::default_launcher>
    DLLLOCAL void on_exec_error(Launcher& launcher, const bp::filesystem::path& executable,
            const char* const* (&cmd_line)) {
        call("on_exec_error", launcher, executable, f_on_exec_error);
    }

private:
    template<typename Launcher = bp::posix::default_launcher>
    DLLLOCAL void call(const char* type, Launcher& launcher, const bp::filesystem::path& executable,
            const ResolvedCallReferenceNode* callref,
            const bp::error_code& ec) const {
        if (!callref) {
            //printd(5, "no handler installed for '%s'\n", executable.c_str());
            return;
        }

        ReferenceHolder<QoreHashNode> report(new QoreHashNode(autoTypeInfo), xsink);
        report->setKeyValue("name", new QoreStringNode(type), xsink);
        report->setKeyValue("exe", new QoreStringNode(executable.c_str()), xsink);
        report->setKeyValue("pid", launcher.pid, xsink);

        // error_code to hash too
        report->setKeyValue("error_code", ec.value(), xsink);
        report->setKeyValue("error_message", new QoreStringNode(ec.message()), xsink);
        report->setKeyValue("error_category", new QoreStringNode(ec.category().name()), xsink);

        ReferenceHolder<QoreListNode> args(new QoreListNode(autoTypeInfo), xsink);
        args->push(report.release(), xsink);
        callref->execValue(*args, xsink);
    }

    template<typename Launcher = bp::posix::default_launcher>
    DLLLOCAL void call(const char* type, Launcher& launcher, const bp::filesystem::path& executable,
            const ResolvedCallReferenceNode* callref) const {
        if (!callref) {
            //printd(5, "no handler installed for '%s'\n", executable.c_str());
            return;
        }

        ReferenceHolder<QoreHashNode> report(new QoreHashNode(autoTypeInfo), xsink);
        report->setKeyValue("name", new QoreStringNode(type), xsink);
        report->setKeyValue("exe", new QoreStringNode(executable.c_str()), xsink);
        report->setKeyValue("pid", launcher.pid, xsink);

        ReferenceHolder<QoreListNode> args(new QoreListNode(autoTypeInfo), xsink);
        args->push(report.release(), xsink);
        callref->execValue(*args, xsink);
    }
};

//! Returns true if a process with the PID exists (qoretechnologies/qore#7182)
/** kill(pid, 0) fails with ESRCH only when there is no such process: it fails with EPERM for a process of another
    user that the caller may not signal, which exists; a zombie exists too (see hasExited())
*/
static bool pid_exists(int pid) {
    return !kill(pid, 0) || errno != ESRCH;
}

#if defined(__APPLE__) && defined(__MACH__)
//! Reads a process with sysctl(KERN_PROC_PID), which also finds a zombie (qoretechnologies/qore#8976)
/** proc_pidinfo() fails with ESRCH for a zombie and for a process that is exiting and is not a zombie yet; sysctl()
    reports both, with the parent, group, credentials, short name and start time that the process had.

    @return 1 if the process was read, 0 if no process has the PID, -1 on error (errno is set)
*/
static int darwin_read_kinfo(pid_t pid, struct kinfo_proc& kp) {
    size_t len = sizeof(kp);
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, static_cast<int>(pid)};
    if (sysctl(mib, 4, &kp, &len, nullptr, 0) == -1) {
        return -1;
    }
    return len ? 1 : 0;
}

//! Returns true if proc_pidinfo(PROC_PIDTBSDINFO) failed with an error for which sysctl(KERN_PROC_PID) is read instead
/** proc_pidinfo() fails with ESRCH for a zombie and for a process that is exiting (qoretechnologies/qore#8976), and
    with EPERM for a process of another user when the caller is not root, as the kernel gives that information only to
    the same user; sysctl() reports the same fields of any process that the caller can see
    (qoretechnologies/qore#8980)
*/
static bool darwin_bsdinfo_refused(int err) {
    return err == ESRCH || err == EPERM;
}

//! Returns true if the process is a zombie
static bool darwin_is_zombie(pid_t pid) {
    struct kinfo_proc kp;
    return darwin_read_kinfo(pid, kp) > 0 && kp.kp_proc.p_stat == SZOMB;
}
#endif

#if defined(__linux__) || (defined(__APPLE__) && defined(__MACH__))
//! The start time of a process can be read (see process_tree_read_proc())
#define HAVE_PROCESS_START_TIME 1

//! The start time of a process, which tells it from a process that has reused its PID
/** On Linux, the resolution is one clock tick (\c sysconf(_SC_CLK_TCK), typically 10 ms): a process that reuses the
    PID of a process that started in the same tick cannot be told from it.  On macOS, it is one microsecond.
*/
struct process_tree_start {
    //! on Linux, the start time in clock ticks after the boot (/proc/<pid>/stat); on macOS, the seconds
    uint64_t sec;
    //! on macOS, the microseconds; 0 on Linux
    uint64_t usec;

    bool operator==(const process_tree_start& other) const {
        return sec == other.sec && usec == other.usec;
    }
};

//! The result of process_tree_read_proc()
enum process_tree_read {
    //! the process has been read
    PTR_FOUND,
    //! no process has the PID
    PTR_GONE,
    //! the process cannot be read (ex: no descriptor is free)
    PTR_ERROR,
};

//! Reads the parent and the start time of a process, and its state if @p state is not null; defined below
/** For a zombie, the start time is that of the process when it ran (Linux: /proc/<pid>/stat stays readable until it
    is reaped; macOS: sysctl(KERN_PROC_PID) also finds zombies and exiting processes).  On PTR_ERROR, \c errno is set.
*/
static process_tree_read process_tree_read_proc(pid_t pid, pid_t& ppid, process_tree_start& start,
        char* state = nullptr, long long* threads = nullptr);
#endif

//! Test setting: if set when an object is made, it opens no process descriptor
#define TEST_NO_PIDFD_ENV "QORE_PROCESS_TEST_NO_PIDFD"
//! Test setting: if set when an object is made, pidfd_send_signal() fails with EPERM for it, as under a seccomp
//! filter that refuses the call; with the value "late", only after the check made when a process is attached
#define TEST_PIDFD_EPERM_ENV "QORE_PROCESS_TEST_PIDFD_EPERM"
//! Test setting: the path of a FIFO that the I/O thread reads once the child has ended, before it collects the end
#define TEST_REAP_LATCH_ENV "QORE_PROCESS_TEST_REAP_LATCH"
//! Test setting: the path of a FIFO signaled (non-blocking 1-byte write) when wait()/wait(timeout) enters its wait
#define TEST_WAIT_ENTER_FIFO_ENV "QORE_PROCESS_TEST_WAIT_ENTER_FIFO"
//! Test setting: the path of a FIFO signaled (non-blocking 1-byte write) when finalizeStreams() enters its join
#define TEST_FINALIZE_ENTER_FIFO_ENV "QORE_PROCESS_TEST_FINALIZE_ENTER_FIFO"
//! Test setting: injects a fault ("alloc", "thread", "register", or "pchalloc") on the deferred destruction path
#define TEST_DEFER_FAIL_ENV "QORE_PROCESS_TEST_DEFER_FAIL"
//! Test setting: "ready_fifo:go_fifo" hold point before the deferred reaper attaches to QoreProgram
#define TEST_REAPER_ATTACH_FIFO_ENV "QORE_PROCESS_TEST_REAPER_ATTACH_FIFO"
//! Test setting: path of a FIFO signaled with '1' when the deferred reaper worker pool shrinks back to 1 idle worker
#define TEST_REAPER_SHRINK_FIFO_ENV "QORE_PROCESS_TEST_REAPER_SHRINK_FIFO"

//! Test setting: "io:ready_fifo:go_fifo" or "stdin:ready_fifo:go_fifo": the hold point of a thread before it signals
//! its start
#define TEST_START_HOLD_ENV "QORE_PROCESS_TEST_START_HOLD"
//! Test setting: the place in the start of a background thread where a C++ exception is thrown; see testStartFail()
#define TEST_START_FAIL_ENV "QORE_PROCESS_TEST_START_FAIL"

//! The test settings, which the children started by the module do not inherit
static const char* test_env_names[] = {
    TEST_NO_PIDFD_ENV,
    TEST_PIDFD_EPERM_ENV,
    TEST_REAP_LATCH_ENV,
    TEST_WAIT_ENTER_FIFO_ENV,
    TEST_FINALIZE_ENTER_FIFO_ENV,
    TEST_DEFER_FAIL_ENV,
    TEST_REAPER_ATTACH_FIFO_ENV,
    TEST_REAPER_SHRINK_FIFO_ENV,
    TEST_START_HOLD_ENV,
    TEST_START_FAIL_ENV,
};

void process_test_hold_point(const std::string& spec) {
    if (spec.empty()) {
        return;
    }
    size_t sep = spec.find(':');
    if (sep == std::string::npos || sep == 0 || sep + 1 >= spec.size()) {
        return;
    }
    std::string ready_path = spec.substr(0, sep);
    std::string go_path = spec.substr(sep + 1);
    int rfd = ::open(ready_path.c_str(), O_WRONLY | O_NONBLOCK);
    if (rfd >= 0) {
        char b = 'r';
        ssize_t n = ::write(rfd, &b, 1);
        (void)n;
        ::close(rfd);
    }
    int gfd = ::open(go_path.c_str(), O_RDONLY);
    if (gfd >= 0) {
        char b = 0;
        ssize_t n;
        do {
            n = ::read(gfd, &b, 1);
        } while (n < 0 && errno == EINTR);
        ::close(gfd);
    }
}

ProcessPriv::ProcessPriv(pid_t pid, ExceptionSink* xsink) :
        m_asio_ctx(),
        m_in_pipe(m_asio_ctx),
        m_out_pipe(m_asio_ctx),
        m_err_pipe(m_asio_ctx),
        m_end_watch(m_asio_ctx),
        m_end_timer(m_asio_ctx),

        m_in_buf(&bg_xsink),
        m_out_buf(&bg_xsink),
        m_err_buf(&bg_xsink),

        m_in_asiobuf(boost::asio::buffer(m_in_vec)),
        m_out_asiobuf(boost::asio::buffer(m_out_vec)),
        m_err_asiobuf(boost::asio::buffer(m_err_vec)) {
    try {
        if (pid <= 0) {
            throw std::runtime_error("Process PID must be a positive integer");
        }
#ifdef __APPLE__
        // check if process is valid and throw an exception is not; a process of another user exists too
        if (!pid_exists(pid)) {
            throw std::runtime_error("Process with PID " + std::to_string(pid) + " does not exist");
        }
#endif
        //printd(5, "ProcessPriv::ProcessPriv(pid: %d)\n", pid);
        readTestSettings();
        // the descriptor is opened before the process is attached, so it can only refer to the process given
        openEndFd(pid);
        openSignalFd(pid);
#if defined(__linux__) && defined(SYS_pidfd_send_signal)
        // a signal sent through the process descriptor can only reach the process given, which is checked here: a
        // descriptor that cannot be used to signal (ex: valgrind, which does not implement pidfd_send_signal()), or
        // whose use is refused with EPERM (a seccomp filter) while kill() may signal the process, is closed, and the
        // process is then signaled by its PID, which cannot be verified
        if (signal_fd != -1 && pidfdSendSignal(signal_fd, 0)
            && (errno == ENOSYS || (errno == EPERM && !::kill(pid, 0)))) {
            ::close(signal_fd);
            signal_fd = -1;
        }
#endif
        if (test_pidfd_eperm_late) {
            test_pidfd_eperm = true;
        }
        // without a process descriptor, the PID may belong to another process by the time it is signaled (macOS,
        // Linux before 5.3): sendVerifiedSignal() sends no signal then
        verified_signals = signal_fd != -1;
        m_process = new bp::process(m_asio_ctx.get_executor(), (boost::process::v2::pid_type)pid);
        from_pid = true;
        // the output of a process that was not started here is not read
        m_out_buf.setEnded();
        m_err_buf.setEnded();
    } catch (const std::exception& ex) {
        xsink->raiseException("PROCESS-CONSTRUCTOR-ERROR", "%s", ex.what());
    }
}

ProcessPriv::ProcessPriv(const char* command, const QoreListNode* arguments, const QoreHashNode *opts,
        ExceptionSink* xsink) :
        m_asio_ctx(),
        m_in_pipe(m_asio_ctx),
        m_out_pipe(m_asio_ctx),
        m_err_pipe(m_asio_ctx),
        m_end_watch(m_asio_ctx),
        m_end_timer(m_asio_ctx),

        m_in_buf(&bg_xsink),
        m_out_buf(&bg_xsink),
        m_err_buf(&bg_xsink),

        m_out_vec(process_buf_size),
        m_err_vec(process_buf_size),

        m_in_asiobuf(boost::asio::buffer(m_in_vec)),
        m_out_asiobuf(boost::asio::buffer(m_out_vec)),
        m_err_asiobuf(boost::asio::buffer(m_err_vec)) {
    readTestSettings();

    // parse options
    env_t env = optsEnv(opts, xsink);
    std::string cwd = optsCwd(opts, xsink);

    if (xsink->isException()) {
        return;
    }

    if (opts && opts->existsKey("encoding")) {
        QoreValue n = opts->getKeyValue("encoding");
        if (n.getType() != NT_STRING) {
            xsink->raiseException("PROCESS-OPTION-ERROR", "Process option 'encoding' requires a 'string' argument; "
                "type '%s' instead", n.getTypeName());
            return;
        }
        QoreStringValueHelper str(n);
        enc = QEM.findCreate(str->c_str());
    }

    if (opts && opts->existsKey("encoding_errors")) {
        QoreValue n = opts->getKeyValue("encoding_errors");
        if (n.getType() != NT_STRING) {
            xsink->raiseException("PROCESS-OPTION-ERROR", "Process option 'encoding_errors' requires a 'string' "
                "argument; type '%s' instead", n.getTypeName());
            return;
        }
        QoreStringValueHelper str(n);
        const char* mode = str->c_str();
        if (!strcmp(mode, "raise")) {
            encoding_errors = InvalidText::Raise;
        } else if (!strcmp(mode, "latin1")) {
            encoding_errors = InvalidText::Latin1;
        } else if (!strcmp(mode, "keep")) {
            encoding_errors = InvalidText::Keep;
        } else if (!strcmp(mode, "replace")) {
            encoding_errors = InvalidText::Replace;
        } else {
            xsink->raiseException("PROCESS-OPTION-ERROR", "Process option 'encoding_errors' must be 'raise', 'latin1', "
                "'keep' or 'replace'");
            return;
        }
    }

    // Handle shell option - wrap command in sh -c
    // Check this BEFORE optsPath since shell commands shouldn't be searched in PATH
    bool useShell = false;
    std::string shellCommand;
    if (opts && opts->existsKey("shell")) {
        QoreValue n = opts->getKeyValue("shell");
        useShell = n.getAsBool();
    }

    // Get executable path - skip PATH search if using shell
    boost::filesystem::path p;
    if (useShell) {
        // When using shell, the command is passed to /bin/sh -c, not executed directly
        p = command;
    } else {
        p = optsPath(command, opts, xsink);
        if (xsink->isException()) {
            return;
        }
    }

    bool killOnParentExit = false;
    if (opts && opts->existsKey("kill_on_parent_exit")) {
        QoreValue n = opts->getKeyValue("kill_on_parent_exit");
        if (n.getType() != NT_BOOLEAN) {
            xsink->raiseException("PROCESS-OPTION-ERROR", "Process option 'kill_on_parent_exit' requires a 'bool' "
                "argument; type '%s' instead", n.getTypeName());
            return;
        }
        killOnParentExit = n.getAsBool();
#if !defined(__linux__) && !(defined(__APPLE__) && defined(__MACH__))
        if (killOnParentExit) {
            xsink->raiseException("PROCESS-OPTION-ERROR", "Process option 'kill_on_parent_exit' is not supported "
                "on this platform");
            return;
        }
#endif
    }

    // Handle nice option
    int niceValue = 0;
    bool setNice = false;
    if (opts && opts->existsKey("nice")) {
        QoreValue n = opts->getKeyValue("nice");
        if (n.getType() != NT_INT) {
            xsink->raiseException("PROCESS-OPTION-ERROR", "Process option 'nice' requires an 'int' argument; "
                "type '%s' instead", n.getTypeName());
            return;
        }
        // Validate nice range
        const int64 value = n.getAsBigInt();
        if (value < -20 || value > 19) {
            xsink->raiseException("PROCESS-OPTION-ERROR", "Process option 'nice' must be between -20 and 19; "
                "got " QLLD, value);
            return;
        }
        niceValue = static_cast<int>(value);
        setNice = true;
    }

    // Handle resource limits option
    resource_limits limits;
    if (opts && opts->existsKey("limits")) {
        QoreValue n = opts->getKeyValue("limits");
        if (n.getType() != NT_HASH) {
            xsink->raiseException("PROCESS-OPTION-ERROR", "Process option 'limits' requires a 'hash' argument; "
                "type '%s' instead", n.getTypeName());
            return;
        }
        const QoreHashNode* limitsHash = n.get<const QoreHashNode>();

        // Helper lambda to get and validate limit values
        auto getLimit = [&](const char* key, bool& hasFlag, rlim_t& value) -> bool {
            if (limitsHash->existsKey(key)) {
                int64 v = limitsHash->getKeyValue(key).getAsBigInt();
                if (v < 0) {
                    xsink->raiseException("PROCESS-OPTION-ERROR",
                        "Process option 'limits.%s' must be a non-negative integer (got " QLLD ")",
                        key, v);
                    return false;
                }
                hasFlag = true;
                value = static_cast<rlim_t>(v);
            }
            return true;
        };

        if (!getLimit("memory", limits.hasMemory, limits.memory)) return;
        if (!getLimit("data", limits.hasData, limits.data)) return;
        if (!getLimit("stack", limits.hasStack, limits.stack)) return;
        if (!getLimit("core", limits.hasCore, limits.core)) return;
        if (!getLimit("cpu", limits.hasCpu, limits.cpu)) return;
        if (!getLimit("files", limits.hasFiles, limits.files)) return;
        if (!getLimit("processes", limits.hasProcesses, limits.processes)) return;
    }

    // Parse direct streaming options: 'stream', 'stdout_stream', 'stderr_stream', 'stdin_stream'
    auto parseBoolOpt = [&](const char* key, bool& hasKey, bool& val) -> bool {
        hasKey = false;
        val = false;
        if (opts && opts->existsKey(key)) {
            QoreValue n = opts->getKeyValue(key);
            if (n.getType() != NT_BOOLEAN) {
                xsink->raiseException("PROCESS-OPTION-ERROR", "Process option '%s' requires a 'bool' argument; "
                    "type '%s' instead", key, n.getTypeName());
                return false;
            }
            hasKey = true;
            val = n.getAsBool();
        }
        return true;
    };

    bool hasStreamAll = false, streamAll = false;
    bool hasOutStream = false, outStream = false;
    bool hasErrStream = false, errStream = false;
    bool hasInStream = false, inStream = false;
    if (!parseBoolOpt("stream", hasStreamAll, streamAll)
            || !parseBoolOpt("stdout_stream", hasOutStream, outStream)
            || !parseBoolOpt("stderr_stream", hasErrStream, errStream)
            || !parseBoolOpt("stdin_stream", hasInStream, inStream)) {
        return;
    }

    bool hasStdoutOpt = opts && opts->existsKey("stdout");
    bool hasStderrOpt = opts && opts->existsKey("stderr");
    bool hasStdinOpt = opts && opts->existsKey("stdin") && !opts->getKeyValue("stdin").isNothing();

    if (hasOutStream && outStream && hasStdoutOpt) {
        xsink->raiseException("PROCESS-OPTION-ERROR",
            "Process options 'stdout' and 'stdout_stream' cannot be combined");
        return;
    }
    if (hasErrStream && errStream && hasStderrOpt) {
        xsink->raiseException("PROCESS-OPTION-ERROR",
            "Process options 'stderr' and 'stderr_stream' cannot be combined");
        return;
    }
    if (hasInStream && inStream && hasStdinOpt) {
        xsink->raiseException("PROCESS-OPTION-ERROR",
            "Process options 'stdin' and 'stdin_stream' cannot be combined");
        return;
    }

    m_out_stream_enabled = hasOutStream ? outStream : (streamAll && !hasStdoutOpt);
    m_err_stream_enabled = hasErrStream ? errStream : (streamAll && !hasStderrOpt);
    m_in_stream_enabled = hasInStream ? inStream : (streamAll && !hasStdinOpt);

    // duplicates of the descriptors of the File objects given; they are closed when the constructor returns, since
    // the child has its own copies once it has been launched
    int stdinFD = optsStdin(opts, xsink);
    ON_BLOCK_EXIT(close_output_fd, stdinFD);
    if (stdinFD != -1) {
        m_stdin_redirected = true;
    } else if (m_in_buf.hasStream()) {
        m_stdin_stream_opt = true;
    }
    int stdoutFD = optsStdout("stdout", opts, xsink);
    ON_BLOCK_EXIT(close_output_fd, stdoutFD);
    int stderrFD = optsStdout("stderr", opts, xsink);
    ON_BLOCK_EXIT(close_output_fd, stderrFD);
    if (xsink->isException()) {
        return;
    }

    // process exe arguments
    std::vector<std::string> exeArgs;
    boost::filesystem::path effectivePath = p;

    if (useShell) {
        // Build shell command: sh -c "command arg1 arg2 ..."
        shellCommand = p.string();
        if (arguments) {
            ConstListIterator li(arguments);
            size_t idx = 0;
            while (li.next()) {
                QoreStringValueHelper str(li.getValue());
                std::string what = "argument " + std::to_string(idx);
                if (!checkNoNul(**str, "PROCESS-CONSTRUCTOR-ERROR", what.c_str(), xsink)) {
                    return;
                }
                shellCommand += " ";
                shellCommand.append(str->c_str(), str->size());
                ++idx;
            }
        }
        // Use shell as the executable
        effectivePath = "/bin/sh";
        exeArgs.push_back("-c");
        exeArgs.push_back(shellCommand);
    } else {
        if (!processArgs(arguments, exeArgs, xsink)) {
            return;
        }
    }

    // the program must be executable and the working directory readable in any sandbox, and the process is not
    // started if the call is cancelled; the output files are closed in all of these cases
    if (check_sandbox_access(effectivePath.string().c_str(), QSEC_EXECUTE, xsink)
            || (opts && opts->existsKey("cwd") && check_sandbox_read(cwd.c_str(), xsink))
            || qore_check_cancel(xsink, "Process::constructor")) {
        return;
    }

    // setup stdout, stderr and stdin closures
    prepareClosures();

    // launch child process
    try {
        launchChild(xsink, effectivePath, exeArgs, env, cwd.c_str(), stdinFD, stdoutFD, stderrFD, opts, setNice,
            niceValue, limits, killOnParentExit);
    } catch (const std::exception& ex) {
        xsink->raiseException("PROCESS-CONSTRUCTOR-ERROR", "%s", ex.what());
    }

    // a failed start: the I/O thread does not wait for the end of the child, and the caller joins it
    if (*xsink) {
        m_asio_ctx.stop();
    }
}

ProcessPriv::~ProcessPriv() {
    // The background I/O thread runs handlers that use the pipes, buffers, and closures of this object and the child
    // process object.  Members are destroyed in reverse order of declaration, which destroys all of them before the
    // future that joins the thread, so the thread must be stopped and joined here, before anything it uses is
    // destroyed.
    stopStdinFeeder();
    if (m_stdin_feeder_future.valid()) {
        m_stdin_feeder_future.wait();
    }
    if (m_asio_ctx_run_future.valid()) {
        m_asio_ctx.stop();
        m_asio_ctx_run_future.wait();
    }
    // in case the object is obliterated (exception in constructor), the destructor is not run
    releaseProcess();
    if (m_stdin_stop_pipe[0] != -1) {
        ::close(m_stdin_stop_pipe[0]);
        m_stdin_stop_pipe[0] = -1;
    }
    if (m_stdin_stop_pipe[1] != -1) {
        ::close(m_stdin_stop_pipe[1]);
        m_stdin_stop_pipe[1] = -1;
    }
    if (m_out_stream_fd != -1) {
        ::close(m_out_stream_fd);
        m_out_stream_fd = -1;
    }
    if (m_err_stream_fd != -1) {
        ::close(m_err_stream_fd);
        m_err_stream_fd = -1;
    }
    if (m_in_stream_fd != -1) {
        ::close(m_in_stream_fd);
        m_in_stream_fd = -1;
    }
    if (end_fd != -1) {
        ::close(end_fd);
    }
    if (signal_fd != -1) {
        ::close(signal_fd);
    }
    // the write end of the pipe of the kill_on_parent_exit option: the child is killed when the object is deleted,
    // unless it was detached; then the descriptor is kept until this process ends, so that the child is killed then
    if (parent_exit_fd != -1 && !detached_pid) {
        ::close(parent_exit_fd);
    }
    assert(!bg_xsink);
}

void ProcessPriv::releaseProcess() {
    if (!m_process) {
        return;
    }
    // the process object kills a child that it takes for running when it is deleted, which it checks by its PID: once
    // the child has been reaped, the PID may belong to another child of this process, so the object is detached first
    bool is_reaped;
    try {
        AutoLocker lock(mtx_process_status);
        // a child started by this object that has been reaped elsewhere is found here (see checkChildPidLocked()); if
        // it cannot be checked (-1), the object is detached too: deleting it may signal the PID, and no PID is
        // signaled that is not known to be the child's (an unreaped child is then left to the process's own reaping)
        is_reaped = reaped || (!from_pid && !detached_pid && child_pid > 0
            && checkChildPidLocked(child_pid) != 1);
    } catch (const std::exception&) {
        // called from the destructor: the process is taken for reaped, so that no PID is signaled
        is_reaped = true;
    }
    if (is_reaped && !detached_pid) {
        try {
            m_process->detach();
        } catch (const std::exception&) {
            // the object has no handle any more
        }
    }
    delete m_process;
    m_process = nullptr;
}

ResolvedCallReferenceNode* ProcessPriv::optsExecutor(const char* name, const QoreHashNode* oh, ExceptionSink* xsink) {
    ResolvedCallReferenceNode* ret = nullptr;

    if (oh) {
        if (oh->existsKey(name)) {
            QoreValue n = oh->getKeyValue(name);
            if (n.getType() != NT_RUNTIME_CLOSURE && n.getType() != NT_FUNCREF) {
                xsink->raiseException("PROCESS-OPTION-ERROR",
                    "executor '%s' required code as value, got: '%s'(%d)",
                    name,
                    n.getTypeName(),
                    n.getType()
                );
                return ret;
            }

            ret = n.get<ResolvedCallReferenceNode>();
            ret->refSelf();
        }
    }

    return ret;
}

env_t ProcessPriv::optsEnv(const QoreHashNode* opts, ExceptionSink* xsink) {
    // As agreed - we are not merging current process env. We are replacing.
    // The "merge" can be done with global ENV hash.
    // bp::process_environment ret = bp::environment::current();
    env_t ret;

    if (opts && opts->existsKey("env")) {
        QoreValue n = opts->getKeyValue("env");
        if (n.getType() != NT_HASH) {
            xsink->raiseException("PROCESS-OPTION-ERROR",
                "Environment variables option must be a hash, got: '%s'(%d)",
                n.getTypeName(),
                n.getType()
            );
            return ret;
        }

        ConstHashIterator it(n.get<const QoreHashNode>());
        while (it.next()) {
            QoreStringValueHelper val(it.get());
            ret[it.getKey()] = bp::environment::value(val->c_str());
        }

        return ret;
    }

    // copy the environment variables from the current process; the environment lock keeps another thread from
    // changing the environment (which can free the strings and the array read here) while it is copied
    QoreEnvironmentReadLock env_lock;
    for (const auto& i : bp::environment::current()) {
        ret[i.key()] = i.value();
    }
    // the test settings of this module apply to the objects of this process only, not to the objects of a child that
    // uses the module (an environment given with the "env" option is used as given)
    for (const char* name : test_env_names) {
        ret.erase(bp::environment::key(name));
    }
    return ret;
}

QoreHashNode* ProcessPriv::getEnvironment(ExceptionSink* xsink) {
    ReferenceHolder<QoreHashNode> rv(new QoreHashNode(stringTypeInfo), xsink);
    // the environment lock keeps another thread from changing the environment while it is copied
    QoreEnvironmentReadLock env_lock;
    for (const auto& i : bp::environment::current()) {
        std::string key = i.key().string();
        // the first definition of a variable is the one that getenv() returns
        if (rv->existsKey(key.c_str())) {
            continue;
        }
        rv->setKeyValue(key.c_str(), new QoreStringNode(i.value().string()), xsink);
    }
    return rv.release();
}

std::string ProcessPriv::optsCwd(const QoreHashNode* opts, ExceptionSink* xsink) {
    std::string ret(".");

    if (opts && opts->existsKey("cwd")) {
        QoreValue n = opts->getKeyValue("cwd");
        if (n.getType() != NT_STRING) {
            xsink->raiseException("PROCESS-OPTION-ERROR",
                "Working dir 'cwd' option must be a string, got: '%s'(%d)",
                n.getTypeName(),
                n.getType()
            );
            return ret;
        }
        QoreStringValueHelper s(n);
        ret = s->c_str();
    }

    return ret;
}

int ProcessPriv::optsStdin(const QoreHashNode* opts, ExceptionSink* xsink) {
    int ret = -1;
    if (!opts || !opts->existsKey("stdin")) {
        return ret;
    }
    QoreValue n = opts->getKeyValue("stdin");
    if (n.isNothing()) {
        return ret;
    }
    if (n.getType() != NT_OBJECT) {
        xsink->raiseException("PROCESS-OPTION-ERROR",
            "Process constructor option 'stdin' must be a "
            "File or InputStream object; got type '%s' instead",
            n.getTypeName()
        );
        return ret;
    }

    QoreObject* obj = n.get<QoreObject>();

    // check for InputStream first
    ClassAccess access;
    bool in_hierarchy = obj->getClass()->inHierarchy(*QC_INPUTSTREAM, access);
    if (in_hierarchy && access == Public) {
        PrivateDataRefHolder<InputStream> stream(obj, CID_INPUTSTREAM, xsink);
        if (*xsink) {
            xsink->appendLastDescription(" (while processing Process constructor option 'stdin' expecting "
                "a valid InputStream object)");
            return ret;
        }
        stream->unassignThread(xsink);
        if (*xsink) {
            return ret;
        }
        m_in_buf.setStream(stream.release(), obj);
        return ret;
    }

    // check for File
    in_hierarchy = obj->getClass()->inHierarchy(*QC_FILE, access);
    if (!in_hierarchy || access != Public) {
        xsink->raiseException("PROCESS-OPTION-ERROR", "Process constructor option 'stdin' expecting an object "
            "of class 'File' or 'InputStream'; got an object of class '%s' instead",
            obj->getClassName());
        return ret;
    }

    PrivateDataRefHolder<File> file(obj, CID_FILE, xsink);
    if (*xsink) {
        xsink->appendLastDescription(" (while processing Process constructor option 'stdin' expecting "
            "a valid File object)");
        return ret;
    }
    if (!file->isOpen()) {
        xsink->raiseException("PROCESS-OPTION-ERROR", "File object given with Process constructor option "
            "'stdin' is not open");
        return ret;
    }
    // duplicate descriptor with FD_CLOEXEC so caller keeps File open and owned
    ret = fcntl(file->getFD(), F_DUPFD_CLOEXEC, 3);
    if (ret == -1) {
        xsink->raiseErrnoException("PROCESS-OPTION-ERROR", errno, "cannot use the File object given with "
            "Process constructor option 'stdin'");
        return -1;
    }
    return ret;
}

int ProcessPriv::optsStdout(const char* keyName, const QoreHashNode* opts, ExceptionSink* xsink) {
    int ret = -1;

    if (opts && opts->existsKey(keyName)) {
        QoreValue n = opts->getKeyValue(keyName);
        if (n.getType() != NT_OBJECT) {
            xsink->raiseException("PROCESS-OPTION-ERROR",
                "Process constructor option '%s' must be a File object (open for writing) or an "
                "OutputStream object; got type '%s' instead",
                keyName,
                n.getTypeName()
            );
            return -1;
        }

        // if the above returns NT_OBJECT, then the following line must succeed
        QoreObject* obj = n.get<QoreObject>();

        // see if a usable class is accessible in this call
        {
            ClassAccess access;
            bool in_hierarchy = obj->getClass()->inHierarchy(*QC_FILE, access);
            if (!in_hierarchy || access != Public) {
                in_hierarchy = obj->getClass()->inHierarchy(*QC_OUTPUTSTREAM, access);
                if (in_hierarchy && access == Public) {
                    PrivateDataRefHolder<OutputStream> stream(obj, CID_OUTPUTSTREAM, xsink);
                    if (*xsink) {
                        // an exception has already been thrown here
                        xsink->appendLastDescription(" (while processing Process constructor option '%s' expecting "
                            "a valid OutputStream object)", keyName);
                        return -1;
                    }
                    stream->unassignThread(xsink);
                    if (!strcmp(keyName, "stdout")) {
                        m_out_buf.setStream(stream.release(), obj);
                    } else {
                        m_err_buf.setStream(stream.release(), obj);
                    }
                    return -1;
                } else {
                    xsink->raiseException("PROCESS-OPTION-ERROR", "Process constructor option '%s' expecting an object "
                        "of class 'File' or 'OutputStream'; got an object of class '%s' instead",
                        keyName,
                        obj->getClassName());
                    return -1;
                }
            }
        }

        PrivateDataRefHolder<File> file(obj, CID_FILE, xsink);
        if (*xsink) {
            // an exception has already been thrown here
            xsink->appendLastDescription(" (while processing Process constructor option '%s' expecting a valid File "
                "object open for writing)", keyName);
            return -1;
        }

        if (!file->isOpen()) {
            xsink->raiseException("PROCESS-OPTION-ERROR",
                "Process constructor option '%s' must be an open File object; the File object "
                "passed is not open for writing",
                keyName
            );
            return -1;
        }
        // the child writes to a duplicate of the File's descriptor, so the File stays open and owned by the caller,
        // and one File can be given for both stdout and stderr; the duplicate is numbered above the standard
        // descriptors and closed on exec, so that only the child launched with it gets it
        ret = fcntl(file->getFD(), F_DUPFD_CLOEXEC, 3);
        if (ret == -1) {
            xsink->raiseErrnoException("PROCESS-OPTION-ERROR", errno, "cannot use the File object given with "
                "Process constructor option '%s'", keyName);
            return -1;
        }
    }

    return ret;
}

boost::filesystem::path ProcessPriv::optsPath(const char* command, const QoreHashNode* opts, ExceptionSink* xsink) {
    boost::filesystem::path ret;

    try {
        if (opts && opts->existsKey("path")) {
            QoreValue n = opts->getKeyValue("path");
            if (n.getType() != NT_LIST) {
                xsink->raiseException("PROCESS-OPTION-ERROR",
                    "Path option must be a list of strings, got: '%s'(%d)",
                    n.getTypeName(),
                    n.getType()
                );
                return ret;
            }

            const QoreListNode* l = n.get<const QoreListNode>();
            std::string paths;

            for (qore_size_t i = 0; i < l->size(); i++) {
                QoreStringValueHelper s(l->retrieveEntry(i));
                if (i) {
                    paths.append(":");
                }
                paths.append(s->c_str());
            }

            std::unordered_map<bp::environment::key, bp::environment::value> my_env = {
                {"PATH", bp::environment::value(paths)},
            };

            ret = bp::environment::find_executable(command, my_env);
        } else {
            // the search path of the current process is copied under the environment lock: the search reads it
            // while it checks the files found, which is not done with the lock held
            QoreEnvironmentValue path("PATH");
            std::unordered_map<bp::environment::key, bp::environment::value> my_env;
            if (path) {
                my_env.emplace("PATH", bp::environment::value(path.c_str()));
            }
            ret = bp::environment::find_executable(command, my_env);
        }
    } catch (std::runtime_error& ex) {
        xsink->raiseException("PROCESS-SEARCH-PATH-ERROR", "%s", ex.what());
    	return ret;
    }

    if (ret.empty()) {
        // issue #2524 if the command is already absolute, then use it
        ret = command;
        if (ret.is_absolute())
            return ret;

        ret.clear();
        xsink->raiseException("PROCESS-SEARCH-PATH-ERROR", "Command '%s' cannot be found in PATH", command);
    }
    try {
        ret = boost::filesystem::absolute(ret);
        // searching the path reveals files, so the file found must be readable in any sandbox
        if (check_sandbox_read(ret.string().c_str(), xsink)) {
            ret.clear();
        }
        return ret;
    } catch (const std::exception& ex) {
        xsink->raiseException("PROCESS-DIRECTORY-ERROR", "%s", ex.what());
        return ret;
    }
}

bool ProcessPriv::processCheck(ExceptionSink* xsink) {
    if (inheritedByFork()) {
        if (xsink) {
            xsink->raiseException("PROCESS-FORK-ERROR", "this Process object was made in a parent of the current "
                "process, which was created with fork(); its child process and the thread that reads its output "
                "belong to the parent, so it cannot be used in the current process");
        }
        return false;
    }
    if (!m_process) {
        if (xsink) {
            xsink->raiseException("PROCESS-CHECK-ERROR", "Process is not initialized");
        }
        return false;
    }
    return true;
}

bool ProcessPriv::processReadStdoutCheck(ExceptionSink* xsink) {
    if (!processCheck(xsink)) {
        return false;
    }
    if (m_out_buf.hasStream() || m_out_stream_enabled) {
        if (xsink) {
            xsink->raiseException("PROCESS-STREAM-ERROR", "stdout cannot be read from the process as it is "
                "attached to a stream");
        }
        return false;
    }
    return true;
}

bool ProcessPriv::processReadStderrCheck(ExceptionSink* xsink) {
    if (!processCheck(xsink)) {
        return false;
    }
    if (m_err_buf.hasStream() || m_err_stream_enabled) {
        if (xsink) {
            xsink->raiseException("PROCESS-STREAM-ERROR", "stderr cannot be read from the process as it is "
                "attached to a stream");
        }
        return false;
    }
    return true;
}

bool ProcessPriv::processWriteStdinCheck(ExceptionSink* xsink) {
    if (!processCheck(xsink)) {
        return false;
    }
    if (m_stdin_stream_opt || m_in_stream_enabled || m_stdin_redirected) {
        if (xsink) {
            xsink->raiseException("PROCESS-STREAM-ERROR", "stdin cannot be written directly as it is "
                "attached to a stream or file");
        }
        return false;
    }
    return true;
}

bool ProcessPriv::checkNoNul(const QoreString& str, const char* err, const char* what, ExceptionSink* xsink) {
    if (memchr(str.c_str(), '\0', str.size())) {
        xsink->raiseException(err, "%s contains an embedded NUL byte", what);
        return false;
    }
    return true;
}

bool ProcessPriv::processArgs(const QoreListNode* arguments, std::vector<std::string>& out, ExceptionSink* xsink) {
    if (arguments) {
        for (qore_size_t i = 0; i < arguments->size(); i++) {
            QoreStringNodeValueHelper s(arguments->retrieveEntry(i));
            std::string what = "argument " + std::to_string(static_cast<size_t>(i));
            if (!checkNoNul(**s, "PROCESS-CONSTRUCTOR-ERROR", what.c_str(), xsink)) {
                return false;
            }
            out.push_back(std::string(s->c_str(), s->size()));
        }
    }
    return true;
}

size_t ProcessPriv::prepareStdinBuffer() {
    // fill stdin vector in 64 KiB pieces
    size_t n = m_in_buf.extract(m_in_vec, process_buf_size);

    // create new ASIO buffer
    m_in_asiobuf = boost::asio::buffer(m_in_vec);
    return n;
}

void ProcessPriv::prepareClosures() {
    // stdout setup
    m_on_stdout_complete = [this](const boost::system::error_code& ec, size_t n) {
        // append read data to output buffer
        m_out_buf.append(m_out_vec.data(), n);

        // continue reading if no error; otherwise the output has ended (end of file, or the read was cancelled
        // because the child exited), and readers waiting for data return
        if (!ec) {
            boost::asio::async_read(m_out_pipe, m_out_asiobuf, boost::asio::transfer_at_least(1),
                m_on_stdout_complete);
        } else {
            m_out_buf.setEnded();
        }
    };

    // stderr setup
    m_on_stderr_complete = [this](const boost::system::error_code& ec, size_t n) {
        // append read data to output buffer
        m_err_buf.append(m_err_vec.data(), n);

        // continue reading if no error; otherwise the output has ended (end of file, or the read was cancelled
        // because the child exited), and readers waiting for data return
        if (!ec) {
            boost::asio::async_read(m_err_pipe, m_err_asiobuf, boost::asio::transfer_at_least(1),
                m_on_stderr_complete);
        } else {
            m_err_buf.setEnded();
        }
    };

    // stdin setup
    m_on_stdin_complete = [this](const boost::system::error_code& ec, size_t n) {
        AutoLocker al(m_async_write_lck);

        // check error: release both the in-flight chunk and any unsent queued data
        if (ec) {
            m_in_buf.clear();
            std::vector<char>().swap(m_in_vec);
            if (--m_async_write_running == 0) {
                m_async_write_cond.broadcast();
            }
            return;
        }

        // boost::asio::async_write() only completes without error once the entire buffer is written
        assert(n == m_in_vec.size());

        // check if there is new data ready to be written
        if (prepareStdinBuffer()) {
            boost::asio::async_write(m_in_pipe, m_in_asiobuf, m_on_stdin_complete);
            return;
        }

        std::vector<char>().swap(m_in_vec);
        if (--m_async_write_running == 0) {
            m_async_write_cond.broadcast();
        }
    };
}

/*
struct PreservedFds : boost::process::detail::handler, boost::process::detail::uses_handles {
    std::vector<int> fds;
    PreservedFds() : fds({0, 1, 2}) {
    }

    std::vector<int>& get_used_handles() {
        return fds;
    }
};
*/

namespace {
//! The start of a background thread, for which the thread that starts the process waits
/** That wait ends early if the calling thread is cancelled or runs into a time limit, so the state belongs to both
    threads: the background thread can signal its start at any time after that.
*/
struct ThreadStart {
    //! 1 until the background thread has signaled its start
    QoreCounter pending{1};
    //! Set before the signal if the background thread cannot do its work since it is not registered with Qore
    std::atomic<bool> unregistered{false};
    //! Set before the signal if the background thread has failed before it could do its work
    std::atomic<bool> failed{false};
    //! The description of this failure, written before @ref failed is set
    std::string error;

    //! Stores the failure of the background thread; called on this thread before it signals its start
    DLLLOCAL void setFailed(const char* what) {
        try {
            error = what;
        } catch (...) {
            // without memory for the text, the start fails without it
            error.clear();
        }
        failed = true;
    }
};

//! Waits until a background thread has signaled its start; returns 0, or -1 if an exception was raised
/** @param start the reference of the calling thread, which gives it up: the background thread uses only its own
    @param unregistered_err the description of the error if the background thread is not registered with Qore
    @param failed_err the description of the error if the background thread has failed before it signaled its start
    @param xsink gets one of these errors or that of a wait that is cancelled or runs into a time limit
*/
int wait_for_start(std::shared_ptr<ThreadStart> start, const char* unregistered_err, const char* failed_err,
        ExceptionSink* xsink) {
    if (start->pending.waitForZero(xsink)) {
        return -1;
    }
    if (start->unregistered) {
        xsink->raiseException("PROCESS-CONSTRUCTOR-ERROR", "%s", unregistered_err);
        return -1;
    }
    if (start->failed) {
        xsink->raiseException("PROCESS-CONSTRUCTOR-ERROR", "%s: %s", failed_err, start->error.c_str());
        return -1;
    }
    return 0;
}
} // anonymous namespace

void ProcessPriv::launchChild(ExceptionSink* xsink,
        boost::filesystem::path p,
        std::vector<std::string>& args,
        env_t env,
        const char* cwd,
        int stdinFd,
        int stdoutFd,
        int stderrFd,
        const QoreHashNode* opts,
        bool setNice,
        int niceValue,
        const resource_limits& limits,
        bool killOnParentExit) {
    // get handler pointers
    ReferenceHolder<ResolvedCallReferenceNode> f_on_success(optsExecutor("on_success", opts, xsink), xsink);
    if (*xsink) {
        return;
    }
    ReferenceHolder<ResolvedCallReferenceNode> f_on_setup(optsExecutor("on_setup", opts, xsink), xsink);
    if (*xsink) {
        return;
    }
    ReferenceHolder<ResolvedCallReferenceNode> f_on_error(optsExecutor("on_error", opts, xsink), xsink);
    if (*xsink) {
        return;
    }
    ReferenceHolder<ResolvedCallReferenceNode> f_on_fork_error(optsExecutor("on_fork_error", opts, xsink), xsink);
    if (*xsink) {
        return;
    }
    ReferenceHolder<ResolvedCallReferenceNode> f_on_exec_setup(optsExecutor("on_exec_setup", opts, xsink), xsink);
    if (*xsink) {
        return;
    }
    ReferenceHolder<ResolvedCallReferenceNode> f_on_exec_error(optsExecutor("on_exec_error", opts, xsink), xsink);
    if (*xsink) {
        return;
    }

    callback_initializer cbi{
        *f_on_success,
        *f_on_setup,
        *f_on_error,
        *f_on_fork_error,
        *f_on_exec_setup,
        *f_on_exec_error,
        xsink,
        setNice,
        niceValue,
        limits,
        killOnParentExit,
        getpid()
    };

    bp::process_environment penv = bp::process_environment(env);

    auto make_stdio = [&]() -> bp::process_stdio {
        if (stdinFd != -1) {
            if (stdoutFd != -1 && stderrFd != -1) {
                return bp::process_stdio{stdinFd, stdoutFd, stderrFd};
            } else if (stdoutFd != -1) {
                return bp::process_stdio{stdinFd, stdoutFd, m_err_pipe};
            } else if (stderrFd != -1) {
                return bp::process_stdio{stdinFd, m_out_pipe, stderrFd};
            }
            return bp::process_stdio{stdinFd, m_out_pipe, m_err_pipe};
        }
        if (stdoutFd != -1 && stderrFd != -1) {
            return bp::process_stdio{m_in_pipe, stdoutFd, stderrFd};
        } else if (stdoutFd != -1) {
            return bp::process_stdio{m_in_pipe, stdoutFd, m_err_pipe};
        } else if (stderrFd != -1) {
            return bp::process_stdio{m_in_pipe, m_out_pipe, stderrFd};
        }
        return bp::process_stdio{m_in_pipe, m_out_pipe, m_err_pipe};
    };

    // Create the stdin feeder wakeup pipe BEFORE spawning the child so a pipe failure does not leave an
    // orphaned child and the descriptors are already FD_CLOEXEC and O_NONBLOCK before any concurrent fork.
    if (m_stdin_stream_opt) {
#ifdef HAVE_PIPE2
        if (::pipe2(m_stdin_stop_pipe, O_CLOEXEC | O_NONBLOCK) != 0) {
            xsink->raiseErrnoException("PROCESS-CONSTRUCTOR-ERROR", errno,
                "cannot create wakeup pipe for stdin InputStream feeder");
            return;
        }
#else
        if (::pipe(m_stdin_stop_pipe) != 0) {
            xsink->raiseErrnoException("PROCESS-CONSTRUCTOR-ERROR", errno,
                "cannot create wakeup pipe for stdin InputStream feeder");
            return;
        }
        for (int i = 0; i < 2; ++i) {
            if (::fcntl(m_stdin_stop_pipe[i], F_SETFD, FD_CLOEXEC) < 0) {
                int err = errno;
                ::close(m_stdin_stop_pipe[0]);
                ::close(m_stdin_stop_pipe[1]);
                m_stdin_stop_pipe[0] = m_stdin_stop_pipe[1] = -1;
                xsink->raiseErrnoException("PROCESS-CONSTRUCTOR-ERROR", err,
                    "cannot set FD_CLOEXEC on wakeup pipe for stdin InputStream feeder");
                return;
            }
            int fl = ::fcntl(m_stdin_stop_pipe[i], F_GETFL, 0);
            if (fl < 0 || ::fcntl(m_stdin_stop_pipe[i], F_SETFL, fl | O_NONBLOCK) < 0) {
                int err = errno;
                ::close(m_stdin_stop_pipe[0]);
                ::close(m_stdin_stop_pipe[1]);
                m_stdin_stop_pipe[0] = m_stdin_stop_pipe[1] = -1;
                xsink->raiseErrnoException("PROCESS-CONSTRUCTOR-ERROR", err,
                    "cannot set O_NONBLOCK on wakeup pipe for stdin InputStream feeder");
                return;
            }
        }
#endif
    }

#if defined(__APPLE__) && defined(__MACH__)
    // the pipe that ends when this process ends, made before the child is forked (see q_start_parent_exit_watcher());
    // the read end is only the child's, and the write end, which is kept, is close-on-exec
    int parent_pipe[2] = {-1, -1};
    ON_BLOCK_EXIT([&parent_pipe]() {
        for (int i = 0; i < 2; ++i) {
            if (parent_pipe[i] != -1) {
                ::close(parent_pipe[i]);
            }
        }
    });
    if (killOnParentExit) {
        if (::pipe(parent_pipe)) {
            xsink->raiseErrnoException("PROCESS-CONSTRUCTOR-ERROR", errno,
                "cannot create the pipe of the kill_on_parent_exit option");
            return;
        }
        for (int i = 0; i < 2; ++i) {
            if (::fcntl(parent_pipe[i], F_SETFD, FD_CLOEXEC) < 0) {
                xsink->raiseErrnoException("PROCESS-CONSTRUCTOR-ERROR", errno,
                    "cannot set FD_CLOEXEC on the pipe of the kill_on_parent_exit option");
                return;
            }
        }
        cbi.parentPipeRead = parent_pipe[0];
        cbi.parentPipeWrite = parent_pipe[1];
    }
#endif

    m_process = new bp::process(m_asio_ctx, p.string(), args, cbi,
        make_stdio(),
        bp::process_start_dir(cwd),
        penv
    );

#if defined(__APPLE__) && defined(__MACH__)
    // the write end is kept as long as the object, or, for a child that runs detached, as long as this process
    if (parent_pipe[1] != -1) {
        parent_exit_fd = parent_pipe[1];
        parent_pipe[1] = -1;
    }
#endif

    // the child cannot have been reaped yet: its end is watched in the I/O thread, which collects it under
    // mtx_process_status (see onEndWatch()), as does every other thread that collects it, so that a signal sent
    // under the lock before the end was collected reaches the child (qoretechnologies/qore#8835)
    child_pid = m_process->id();
    openSignalFd(child_pid);
    // the start time tells the child from a process that reuses its PID once it has been reaped elsewhere; without it
    // and without a process descriptor, no signal is verified
    readChildStart(child_pid);
    verified_signals = signal_fd != -1 || child_start_known;

    startEndWatch();

    // Release OS pipe fds directly for construction-time streaming pipes before setting io_running and starting
    // the I/O thread, so a failure here never leaves io_running set without a running I/O thread.
    boost::system::error_code release_ec;
    if (m_out_stream_enabled) {
        m_out_stream_fd = m_out_pipe.release(release_ec);
        if (release_ec) {
            xsink->raiseException("PROCESS-CONSTRUCTOR-ERROR", "cannot detach stdout pipe for streaming: %s",
                release_ec.message().c_str());
            return;
        }
        m_out_buf.setEnded();
    } else if (stdoutFd == -1) {
        boost::asio::async_read(m_out_pipe, m_out_asiobuf, boost::asio::transfer_at_least(1),
            m_on_stdout_complete);
    } else {
        m_out_buf.setEnded();
    }

    if (m_err_stream_enabled) {
        m_err_stream_fd = m_err_pipe.release(release_ec);
        if (release_ec) {
            xsink->raiseException("PROCESS-CONSTRUCTOR-ERROR", "cannot detach stderr pipe for streaming: %s",
                release_ec.message().c_str());
            return;
        }
        m_err_buf.setEnded();
    } else if (stderrFd == -1) {
        boost::asio::async_read(m_err_pipe, m_err_asiobuf, boost::asio::transfer_at_least(1),
            m_on_stderr_complete);
    } else {
        m_err_buf.setEnded();
    }

    int stdin_feeder_fd = -1;
    ON_BLOCK_EXIT([&stdin_feeder_fd]() {
        if (stdin_feeder_fd >= 0) {
            ::close(stdin_feeder_fd);
            stdin_feeder_fd = -1;
        }
    });
    if (m_in_stream_enabled) {
        m_in_stream_fd = m_in_pipe.release(release_ec);
        if (release_ec) {
            xsink->raiseException("PROCESS-CONSTRUCTOR-ERROR", "cannot detach stdin pipe for streaming: %s",
                release_ec.message().c_str());
            return;
        }
    } else if (m_stdin_stream_opt) {
        stdin_feeder_fd = m_in_pipe.release(release_ec);
        if (release_ec) {
            xsink->raiseException("PROCESS-CONSTRUCTOR-ERROR", "cannot detach stdin pipe for InputStream: %s",
                release_ec.message().c_str());
            return;
        }
    }

    {
        std::unique_lock<QoreThreadLock> lock(mtx_process_status);
        assert(!running_flag);
        running_flag = true;
        // the I/O thread, started below, reaps the child
        io_running = true;
    }

    // the output streams given run Qore code on the I/O thread, which serves only this object: they are governed by
    // the sandbox of the code that starts the process, as if it had started the thread with q_start_thread()
    m_sandbox.reset(new QoreSandboxCapture);

    // increment counter before launching thread
    stream_cnt.inc();

    // issue #4303: to avoid a race condition in async I/O where a "dup2() failed" error is raised,
    // we wait until the I/O thread is running before continuing
    std::shared_ptr<ThreadStart> io_start;

    // launch async operations
    try {
        io_start = std::make_shared<ThreadStart>();
        m_asio_ctx_run_future = std::async(std::launch::async, [this, io_start] {
            bool signaled = false;
            auto signal_started = [&io_start, &signaled] () {
                if (!signaled) {
                    signaled = true;
                    io_start->pending.dec(nullptr);
                }
            };
            // an error before the start is signaled is that of the start; a later one is raised by wait()
            auto failed = [this, &io_start, &signaled] (const char* what, bool registered) {
                // the output is no longer read: the child gets an error when it writes instead of waiting for a
                // reader, and readers waiting for more output return
                boost::system::error_code ec;
                m_out_pipe.close(ec);
                m_err_pipe.close(ec);
                m_out_buf.setEnded();
                m_err_buf.setEnded();
                if (!signaled) {
                    io_start->setFailed(what);
                } else if (registered) {
                    ExceptionSink xs;
                    xs.raiseException("PROCESS-IO-ERROR", "the output of the process can no longer be read: %s", what);
                    bg_xsink.take(xs);
                } else {
                    // a thread that is not registered with Qore cannot raise the exception
                    try {
                        m_io_error = what;
                    } catch (...) {
                        // without memory for the text, the exception is raised without it
                        m_io_error.clear();
                    }
                    m_io_failed = true;
                }
            };
            // the threads that wait for this one go on however it ends: the one that starts the process, those that
            // wait for the end of the child, and those that finish the streams
            ON_BLOCK_EXIT([this, &signal_started] () {
                // wake any closeStdin() waiter if the I/O thread ended with a pending async write, and release
                // any unsent queued stdin data that can no longer be written
                {
                    AutoLocker al(m_async_write_lck);
                    m_async_write_stopped = true;
                    m_in_buf.clear();
                    std::vector<char>().swap(m_in_vec);
                    m_async_write_cond.broadcast();
                }
                // the child is no longer waited for here
                setIoEnded();
                signal_started();
                // signal that the I/O thread has terminated
                stream_cnt.dec(nullptr);
            });

            try {
                testStartFail("io-early");
                // the output streams run Qore code, which needs a thread registered with Qore; without them, the
                // thread only copies the output to the buffers
                bool registered = test_start_fail != "io-unregistered" && q_register_foreign_thread() == QFT_OK;
                if (!registered && (m_out_buf.hasStream() || m_err_buf.hasStream())) {
                    io_start->unregistered = true;
                    return;
                }
                if (registered) {
                    m_asio_qtid.store(q_gettid(), std::memory_order_release);
                }
                ON_BLOCK_EXIT([this, registered] () {
                    if (registered) {
                        m_asio_qtid.store(-1, std::memory_order_release);
                        q_deregister_foreign_thread();
                    }
                });
                QoreSandboxCaptureHelper sch(*m_sandbox);
                // also streams that the thread has only got in part
                ON_BLOCK_EXIT([this] () {
                    m_out_buf.unassignThread();
                    m_err_buf.unassignThread();
                });

                try {
                    m_out_buf.reassignThread();
                    m_err_buf.reassignThread();
                    testStartHold("io");
                    testStartFail("io");
                    // signal the parent thread that background I/O is up and running; this is done before any handler
                    // runs, since a handler can call the output streams given, which run Qore code: that code can wait
                    // for the lock that the parent thread holds while it waits here (ex: to start another process)
                    signal_started();
                    testStartFail("io-late");
                    testStartFail("io-unregistered");
                    // run the background I/O in blocking mode in the dedicated I/O thread
                    m_asio_ctx.run();
                } catch (const std::exception& ex) {
                    failed(ex.what(), registered);
                } catch (...) {
                    failed("unknown error", registered);
                }
            } catch (const std::exception& ex) {
                failed(ex.what(), false);
            } catch (...) {
                failed("unknown error", false);
            }
        });
    } catch (const std::exception& ex) {
        // the thread was not started: nothing waits for it
        setIoEnded();
        stream_cnt.dec(nullptr);
        xsink->raiseException("PROCESS-CONSTRUCTOR-ERROR", "cannot start the thread that reads the output of the "
            "process: %s", ex.what());
        return;
    }

    // wait for background I/O to be up and running before continuing; if this fails, the start has failed, and the
    // caller releases what has been started
    if (wait_for_start(std::move(io_start), "cannot register the thread that writes the output of the process to the "
            "output streams given with Qore", "the thread that reads the output of the process has failed", xsink)) {
        return;
    }

    if (m_stdin_stream_opt) {
        int feed_fd = stdin_feeder_fd;
        stdin_feeder_fd = -1;
        QoreProgram* caller_pgm = getProgram();
        if (caller_pgm) {
            caller_pgm->depRef();
        }
        stream_cnt.inc();
        std::shared_ptr<ThreadStart> stdin_start;
        try {
            stdin_start = std::make_shared<ThreadStart>();
            m_stdin_feeder_future = std::async(std::launch::async,
                [this, feed_fd, caller_pgm, stdin_start] {
                    int wfd = feed_fd;
                    bool signaled = false;
                    auto signal_started = [&stdin_start, &signaled]() {
                        if (!signaled) {
                            signaled = true;
                            stdin_start->pending.dec(nullptr);
                        }
                    };
                    // Guarantee cleanup on every exit path, including unexpected C++ exceptions.
                    ON_BLOCK_EXIT([this, &wfd, caller_pgm, &signal_started]() {
                        if (wfd >= 0) {
                            ::close(wfd);
                            wfd = -1;
                        }
                        if (caller_pgm) {
                            caller_pgm->depDeref();
                        }
                        signal_started();
                        stream_cnt.dec(nullptr);
                    });

                    bool registered;
                    try {
                        testStartFail("stdin-early");
                        registered = q_register_foreign_thread() == QFT_OK;
                    } catch (const std::exception& ex) {
                        stdin_start->setFailed(ex.what());
                        return;
                    } catch (...) {
                        stdin_start->setFailed("unknown error");
                        return;
                    }
                    if (!registered) {
                        stdin_start->unregistered = true;
                        return;
                    }
                    m_stdin_feeder_qtid.store(q_gettid(), std::memory_order_release);
                    ON_BLOCK_EXIT([this, registered]() {
                        if (registered) {
                            m_stdin_feeder_qtid.store(-1, std::memory_order_release);
                            q_deregister_foreign_thread();
                        }
                    });

                    try {
                        ExceptionSink pgm_xs;
                        std::unique_ptr<QoreExternalProgramContextHelper> pch;
                        if (caller_pgm) {
                            pch.reset(new QoreExternalProgramContextHelper(&pgm_xs, caller_pgm));
                            if (pgm_xs) {
                                QoreStringDataHelper desc(pgm_xs.getExceptionDesc());
                                stdin_start->setFailed(desc.c_str());
                                pgm_xs.clear();
                                return;
                            }
                        }
                        QoreSandboxCaptureHelper sch(*m_sandbox);
                        m_in_buf.reassignThread();
                        ON_BLOCK_EXIT([this]() {
                            // First cleanup step: clear m_stdin_feeder_tid under m_stdin_feeder_mtx so no
                            // concurrent stopStdinFeeder() can call qore_cancel_thread() on this TID after
                            // we finish or deregister (preventing stale-TID cancellation on a reused TID).
                            {
                                std::lock_guard<std::mutex> lock(m_stdin_feeder_mtx);
                                m_stdin_feeder_tid = -1;
                            }
                            // Clear any stop-induced cancel flag that arrived before m_stdin_feeder_tid was
                            // cleared, so unassignThread() and teardown complete cleanly.
                            if (m_stdin_stop.load(std::memory_order_acquire)) {
                                qore_clear_thread_cancel();
                            }
                            m_in_buf.unassignThread();
                        });

                        {
                            std::lock_guard<std::mutex> lock(m_stdin_feeder_mtx);
                            if (m_stdin_stop.load(std::memory_order_acquire)) {
                                signal_started();
                                return;
                            }
                            m_stdin_feeder_tid = q_gettid();
                        }
                        testStartHold("stdin");
                        testStartFail("stdin");
                        signal_started();
                        testStartFail("stdin-late");

                        auto is_stop_cancel = [this](ExceptionSink& xs) -> bool {
                            if (!m_stdin_stop.load(std::memory_order_acquire)) {
                                return false;
                            }
                            // an input stream can raise an exception with any value as its code
                            QoreStringDataHelper err(xs.getExceptionErr());
                            return err && !strcmp(err.c_str(), "THREAD-CANCELLED");
                        };

                        std::vector<char> buf(16384);
                        InputStream* s = m_in_buf.getStreamPtr();
                        while (s && !m_stdin_stop.load(std::memory_order_acquire)) {
                            int64 n = 0;
                            int sfd = s->supportsNonBlockingIo() ? s->getPollableDescriptor() : -1;
                            if (sfd >= 0) {
                                // Pollable stream: try immediate non-blocking read first (drains any peeked byte or
                                // already-buffered data), then multiplex {sfd, m_stdin_stop_pipe[0]} so shutdown
                                // wakes immediately without blocking in user read().
                                ExceptionSink xs;
                                n = s->readNonBlock(buf.data(), buf.size(), &xs);
                                if (xs) {
                                    if (is_stop_cancel(xs)) {
                                        xs.clear();
                                        qore_clear_thread_cancel();
                                    } else {
                                        bg_xsink.take(xs);
                                    }
                                    break;
                                }
                                if (n < 0 || n > static_cast<int64>(buf.size())) {
                                    // Guard against a C++ InputStream returning a number that is not possible
                                    // (Qore InputStream subclasses return *binary via InputStreamWrapper
                                    // and cannot return one).
                                    ExceptionSink pxs;
                                    pxs.raiseException("PROCESS-IO-ERROR",
                                        "stdin InputStream::readNonBlock() returned " QLLD
                                        " bytes with a limit of " QLLD, n, static_cast<int64>(buf.size()));
                                    bg_xsink.take(pxs);
                                    break;
                                }
                                if (n == 0) {
                                    struct pollfd spfds[2] = {
                                        {sfd, POLLIN, 0},
                                        {m_stdin_stop_pipe[0], POLLIN, 0}
                                    };
                                    int sprc;
                                    while ((sprc = ::poll(spfds, 2, -1)) < 0 && errno == EINTR) {
                                    }
                                    if (sprc < 0) {
                                        ExceptionSink pxs;
                                        pxs.raiseErrnoException("PROCESS-IO-ERROR", errno,
                                            "error polling stdin InputStream");
                                        bg_xsink.take(pxs);
                                        break;
                                    }
                                    if ((spfds[1].revents & POLLIN) || m_stdin_stop.load(std::memory_order_acquire)) {
                                        break;
                                    }
                                    if (spfds[0].revents & POLLNVAL) {
                                        ExceptionSink pxs;
                                        pxs.raiseException("PROCESS-IO-ERROR",
                                            "invalid descriptor on stdin InputStream");
                                        bg_xsink.take(pxs);
                                        break;
                                    }
                                    n = s->readNonBlock(buf.data(), buf.size(), &xs);
                                    if (xs) {
                                        if (is_stop_cancel(xs)) {
                                            xs.clear();
                                            qore_clear_thread_cancel();
                                        } else {
                                            bg_xsink.take(xs);
                                        }
                                        break;
                                    }
                                    if (n < 0 || n > static_cast<int64>(buf.size())) {
                                        ExceptionSink pxs;
                                        pxs.raiseException("PROCESS-IO-ERROR",
                                            "stdin InputStream::readNonBlock() returned " QLLD
                                            " bytes with a limit of " QLLD, n, static_cast<int64>(buf.size()));
                                        bg_xsink.take(pxs);
                                        break;
                                    }
                                    if (n == 0) {
                                        // Defensive re-poll: no current pollable InputStream (FileInputStream,
                                        // ProcessInputStream) returns 0 after poll() readiness except at EOF.
                                        // Limitation: this zero-timeout re-poll is not a sound EOF detector for
                                        // hypothetical byte-consuming/framing streams (where a partial record could
                                        // return 0 and the remaining bytes arrive before the re-poll, firing POLLIN
                                        // and causing a false EOF).
                                        struct pollfd check_pfd = {sfd, POLLIN, 0};
                                        int crc;
                                        while ((crc = ::poll(&check_pfd, 1, 0)) < 0 && errno == EINTR) {
                                        }
                                        if (crc < 0) {
                                            ExceptionSink pxs;
                                            pxs.raiseErrnoException("PROCESS-IO-ERROR", errno,
                                                "error polling stdin InputStream");
                                            bg_xsink.take(pxs);
                                            break;
                                        }
                                        if (crc == 0) {
                                            continue;
                                        }
                                        if (check_pfd.revents & POLLNVAL) {
                                            ExceptionSink pxs;
                                            pxs.raiseException("PROCESS-IO-ERROR",
                                                "invalid descriptor on stdin InputStream");
                                            bg_xsink.take(pxs);
                                            break;
                                        }
                                        if ((check_pfd.revents & POLLERR) && !(check_pfd.revents & POLLHUP)) {
                                            // Raise only on POLLERR without POLLHUP: some transports report
                                            // POLLERR|POLLHUP together after a clean EOF, which must end as
                                            // EOF rather than PROCESS-IO-ERROR. (Standard pipes report POLLHUP
                                            // alone on writer close, so POLLERR|POLLHUP after a 0-byte read is
                                            // not deterministically reproducible via FileInputStream or
                                            // ProcessInputStream.)
                                            ExceptionSink pxs;
                                            pxs.raiseException("PROCESS-IO-ERROR",
                                                "poll error on stdin InputStream");
                                            bg_xsink.take(pxs);
                                            break;
                                        }
                                        // POLLHUP (including POLLERR|POLLHUP) or POLLIN still ready after
                                        // readNonBlock() returned 0 => EOF
                                        break;
                                    }
                                }
                            } else {
                                // Non-pollable stream (memory-backed, PipeInputStream, or Qore subclass):
                                // stopStdinFeeder() interrupts blocking waits via qore_cancel_thread().
                                ExceptionSink xs;
                                n = m_in_buf.readStream(buf.data(), buf.size(), &xs);
                                if (xs) {
                                    if (is_stop_cancel(xs)) {
                                        xs.clear();
                                        qore_clear_thread_cancel();
                                    } else {
                                        bg_xsink.take(xs);
                                    }
                                    break;
                                }
                                if (n < 0 || n > static_cast<int64>(buf.size())) {
                                    ExceptionSink pxs;
                                    pxs.raiseException("PROCESS-IO-ERROR",
                                        "stdin InputStream::read() returned " QLLD
                                        " bytes with a limit of " QLLD, n, static_cast<int64>(buf.size()));
                                    bg_xsink.take(pxs);
                                    break;
                                }
                                if (n == 0) {
                                    break;
                                }
                            }

                            int64 written = 0;
                            bool stop = false;
                            while (written < n && !m_stdin_stop.load(std::memory_order_acquire)) {
                                struct pollfd pfds[2] = {
                                    {wfd, POLLOUT, 0},
                                    {m_stdin_stop_pipe[0], POLLIN, 0}
                                };
                                int prc;
                                while ((prc = ::poll(pfds, 2, -1)) < 0 && errno == EINTR) {
                                }
                                if (prc < 0) {
                                    ExceptionSink wxs;
                                    wxs.raiseErrnoException("PROCESS-IO-ERROR", errno,
                                        "error polling child stdin pipe");
                                    bg_xsink.take(wxs);
                                    stop = true;
                                    break;
                                }
                                if ((pfds[1].revents & POLLIN) || m_stdin_stop.load(std::memory_order_acquire)) {
                                    stop = true;
                                    break;
                                }
                                if (pfds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                                    // child closed stdin or exited early
                                    stop = true;
                                    break;
                                }
                                size_t chunk = std::min<size_t>(static_cast<size_t>(n - written),
                                    static_cast<size_t>(PIPE_BUF));
                                ssize_t w;
                                while ((w = ::write(wfd, buf.data() + written, chunk)) < 0 && errno == EINTR) {
                                }
                                if (w < 0) {
                                    if (errno == EAGAIN || errno == EWOULDBLOCK) {
                                        continue;
                                    }
                                    if (errno == EPIPE) {
                                        // child closed stdin or exited early
                                        stop = true;
                                        break;
                                    }
                                    ExceptionSink wxs;
                                    wxs.raiseErrnoException("PROCESS-IO-ERROR", errno,
                                        "error writing to child stdin pipe");
                                    bg_xsink.take(wxs);
                                    stop = true;
                                    break;
                                }
                                written += w;
                            }
                            if (stop) {
                                break;
                            }
                        }
                        // Close pipe write end before unassigning so child sees EOF promptly
                        if (wfd >= 0) {
                            ::close(wfd);
                            wfd = -1;
                        }
                    } catch (const std::exception& ex) {
                        if (!signaled) {
                            stdin_start->setFailed(ex.what());
                            return;
                        }
                        ExceptionSink exs;
                        exs.raiseException("PROCESS-IO-ERROR",
                            "unexpected error in stdin InputStream feeder: %s", ex.what());
                        bg_xsink.take(exs);
                    } catch (...) {
                        if (!signaled) {
                            stdin_start->setFailed("unknown error");
                            return;
                        }
                        ExceptionSink exs;
                        exs.raiseException("PROCESS-IO-ERROR",
                            "unexpected unknown error in stdin InputStream feeder");
                        bg_xsink.take(exs);
                    }
                });
        } catch (const std::exception& ex) {
            if (feed_fd >= 0) {
                ::close(feed_fd);
            }
            if (caller_pgm) {
                caller_pgm->depDeref();
            }
            stream_cnt.dec(nullptr);
            xsink->raiseException("PROCESS-CONSTRUCTOR-ERROR",
                "cannot start the thread that feeds the stdin InputStream to the process: %s", ex.what());
            return;
        }
        wait_for_start(std::move(stdin_start), "cannot register the thread that feeds the stdin InputStream with "
            "Qore", "the thread that feeds the stdin InputStream to the process has failed", xsink);
    }
}

//! The interval in milliseconds at which the I/O thread checks the end of a child whose end it cannot watch
#define END_WATCH_POLL_MS 10

void ProcessPriv::readTestSettings() {
    test_no_pidfd = SystemEnvironment::valueExists(TEST_NO_PIDFD_ENV);
    QoreString eperm;
    if (!SystemEnvironment::get(TEST_PIDFD_EPERM_ENV, eperm)) {
        // "late": the check made when a process is attached succeeds, and the signals after it fail
        if (!strcmp(eperm.c_str(), "late")) {
            test_pidfd_eperm_late = true;
        } else {
            test_pidfd_eperm = true;
        }
    }
    QoreString path;
    if (!SystemEnvironment::get(TEST_REAP_LATCH_ENV, path) && !path.empty()) {
        test_reap_latch = path.c_str();
    }
    QoreString wait_fifo;
    if (!SystemEnvironment::get(TEST_WAIT_ENTER_FIFO_ENV, wait_fifo) && !wait_fifo.empty()) {
        test_wait_enter_fifo = wait_fifo.c_str();
    }
    QoreString finalize_fifo;
    if (!SystemEnvironment::get(TEST_FINALIZE_ENTER_FIFO_ENV, finalize_fifo) && !finalize_fifo.empty()) {
        test_finalize_enter_fifo = finalize_fifo.c_str();
    }
    QoreString defer_fail;
    if (!SystemEnvironment::get(TEST_DEFER_FAIL_ENV, defer_fail) && !defer_fail.empty()) {
        test_defer_fail = defer_fail.c_str();
    }
    QoreString reaper_fifo;
    if (!SystemEnvironment::get(TEST_REAPER_ATTACH_FIFO_ENV, reaper_fifo) && !reaper_fifo.empty()) {
        test_reaper_attach_fifo = reaper_fifo.c_str();
    }
    QoreString shrink_fifo;
    if (!SystemEnvironment::get(TEST_REAPER_SHRINK_FIFO_ENV, shrink_fifo) && !shrink_fifo.empty()) {
        test_reaper_shrink_fifo = shrink_fifo.c_str();
    }
    QoreString start_hold;
    if (!SystemEnvironment::get(TEST_START_HOLD_ENV, start_hold) && !start_hold.empty()) {
        test_start_hold = start_hold.c_str();
    }
    QoreString start_fail;
    if (!SystemEnvironment::get(TEST_START_FAIL_ENV, start_fail) && !start_fail.empty()) {
        test_start_fail = start_fail.c_str();
    }
}

void ProcessPriv::testStartFail(const char* place) const {
    if (test_start_fail == place) {
        throw std::runtime_error(std::string("test failure: ") + place);
    }
}

void ProcessPriv::testStartHold(const char* thread) const {
    size_t len = strlen(thread);
    if (test_start_hold.size() > len && !test_start_hold.compare(0, len, thread) && test_start_hold[len] == ':') {
        process_test_hold_point(test_start_hold.substr(len + 1));
    }
}

void ProcessPriv::notifyTestWaitEnter() const {
    if (test_wait_enter_fifo.empty()) {
        return;
    }
    int fd = ::open(test_wait_enter_fifo.c_str(), O_WRONLY | O_NONBLOCK);
    if (fd >= 0) {
        char b = 'w';
        ssize_t n = ::write(fd, &b, 1);
        (void)n;
        ::close(fd);
    }
}

void ProcessPriv::notifyTestFinalizeEnter() const {
    if (test_finalize_enter_fifo.empty()) {
        return;
    }
    int fd = ::open(test_finalize_enter_fifo.c_str(), O_WRONLY | O_NONBLOCK);
    if (fd >= 0) {
        char b = 'f';
        ssize_t n = ::write(fd, &b, 1);
        (void)n;
        ::close(fd);
    }
}

int ProcessPriv::pidfdSendSignal(int fd, int sig) const {
#if defined(__linux__) && defined(SYS_pidfd_send_signal)
    if (test_pidfd_eperm) {
        errno = EPERM;
        return -1;
    }
    return static_cast<int>(::syscall(SYS_pidfd_send_signal, fd, sig, nullptr, 0));
#else
    (void)fd;
    (void)sig;
    errno = ENOSYS;
    return -1;
#endif
}

int ProcessPriv::openPidFd(int pid) const {
#if defined(__linux__) && defined(SYS_pidfd_open)
    if (!test_no_pidfd) {
        // pidfd_open() sets close-on-exec; it fails on a kernel without it (before Linux 5.3)
        return static_cast<int>(::syscall(SYS_pidfd_open, static_cast<pid_t>(pid), 0));
    }
#else
    (void)pid;
#endif
    return -1;
}

#if defined(__APPLE__) && defined(__MACH__)
//! Returns a kqueue that becomes readable when the given process ends, or -1 if it cannot be made
/** kevent() fails with ESRCH for a child that is a zombie or exiting (it finds the process with proc_find(), which
    skips exiting processes; qoretechnologies/qore#7969): its end is then polled
*/
static int open_exit_kqueue(int pid) {
    int kq = ::kqueue();
    if (kq == -1) {
        return -1;
    }
    if (::fcntl(kq, F_SETFD, FD_CLOEXEC) == -1) {
        ::close(kq);
        return -1;
    }
    struct kevent change;
    EV_SET(&change, static_cast<uintptr_t>(pid), EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0, nullptr);
    int rc;
    while ((rc = ::kevent(kq, &change, 1, nullptr, 0, nullptr)) == -1 && errno == EINTR) {
    }
    if (rc == -1) {
        ::close(kq);
        return -1;
    }
    return kq;
}
#endif

void ProcessPriv::startEndWatch() {
    // the end is watched before the child is checked (in onEndWatch()), so that it cannot end unnoticed in between
    int fd = -1;
#if defined(__linux__)
    fd = openPidFd(child_pid);
#elif defined(__APPLE__) && defined(__MACH__)
    fd = open_exit_kqueue(child_pid);
#endif
    if (fd != -1) {
        boost::system::error_code ec;
        m_end_watch.assign(fd, ec);
        if (ec) {
            ::close(fd);
            fd = -1;
        }
    }
    if (fd == -1) {
        // the end cannot be watched: the child is checked now, as it may have ended already (on macOS, kevent()
        // fails with ESRCH for a zombie, and for a child that is exiting, which is not collectable yet), and then
        // at intervals in the I/O thread, which reports an end collected here at its first check
        {
            AutoLocker lock(mtx_process_status);
            reapLocked(child_pid);
        }
        armEndTimer();
        return;
    }
    m_end_watch.async_wait(boost::asio::posix::descriptor_base::wait_read,
        [this] (const boost::system::error_code& ec) {
            onEndWatch(ec, true);
        }
    );
}

void ProcessPriv::armEndTimer() {
    m_end_timer.expires_after(std::chrono::milliseconds(END_WATCH_POLL_MS));
    m_end_timer.async_wait([this] (const boost::system::error_code& ec) {
        onEndWatch(ec, false);
    });
}

void ProcessPriv::cancelEndWatch() {
    boost::system::error_code ec;
    m_end_watch.cancel(ec);
    try {
        m_end_timer.cancel();
    } catch (const std::exception&) {
        // no wait is pending
    }
}

bool ProcessPriv::holdReapLatch() {
    // only once the child has ended, without collecting it: the test then sees a child that has ended, whose end has
    // not been collected
    siginfo_t info;
    memset(&info, 0, sizeof info);
    int rc;
    while ((rc = ::waitid(P_PID, static_cast<id_t>(child_pid), &info, WEXITED | WNOHANG | WNOWAIT)) == -1
        && errno == EINTR) {
    }
    if (rc) {
        // the end cannot be checked (ex: it has been collected elsewhere): the collection finds why
        return true;
    }
    if (info.si_pid != child_pid) {
        return false;
    }
    // the latch is used once
    std::string path;
    path.swap(test_reap_latch);
    // a test setting: only a FIFO is waited for, which the test opens and closes for writing; any other path (ex: a
    // device that never reaches its end, such as /dev/zero) is ignored
    struct stat st;
    if (::stat(path.c_str(), &st) || !S_ISFIFO(st.st_mode)) {
        return true;
    }
    int fd;
    // the open returns when the test opens the FIFO for writing
    while ((fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC)) == -1 && errno == EINTR) {
    }
    if (fd == -1) {
        return true;
    }
    // the read returns 0 when the test closes it
    char buf[64];
    while (true) {
        ssize_t n = ::read(fd, buf, sizeof buf);
        if (n > 0 || (n == -1 && errno == EINTR)) {
            continue;
        }
        break;
    }
    ::close(fd);
    return true;
}

void ProcessPriv::onEndWatch(const boost::system::error_code& ec, bool from_watch) {
    if (ec != boost::asio::error::operation_aborted) {
        if (from_watch) {
            // the descriptor is used once: if the child has not ended yet (on macOS, kqueue reports the end before
            // the child is a zombie), or the wait failed, its end is polled from now on
            boost::system::error_code close_ec;
            m_end_watch.close(close_ec);
        }
    }
    // with the latch of the tests, the end is collected only after the child was seen ended and the latch was used
    bool latch_pending = ec != boost::asio::error::operation_aborted && !test_reap_latch.empty() && !holdReapLatch();

    {
        AutoLocker lock(mtx_process_status);
        // the wait was cancelled (the child has been detached), the child has been detached (its end is collected by
        // running() and wait()), or its end has been collected under the lock by another thread: it is not checked
        // by its PID, which may have been reused once the child was collected
        if (ec == boost::asio::error::operation_aborted || detached_pid || reaped) {
            reportEndLocked();
            return;
        }
        // the end is collected under the lock, with reaped set in the same critical section: a signal sent under the
        // lock before reaches the child or its zombie, and none is sent after
        int rc = latch_pending ? 0 : reapLocked(child_pid);
        if (rc) {
            if (rc < 0) {
                // the end could not be collected: its end status is not known, which exitCode() reports with the
                // error, and the PID is not signaled again
                end_error = boost::system::error_code(errno, boost::system::system_category());
                setReapedElsewhere();
            }
            reportEndLocked();
            return;
        }
    }
    // the child has not ended yet
    armEndTimer();
}

void ProcessPriv::reportEndLocked() {
    //printd(5, "ProcessPriv::reportEndLocked() setting running_flag = false (waiting: %d)\n", process_status_waiting);
    assert(running_flag);
    running_flag = false;
    // Cancel pending stdout/stderr reads now that the child has exited. If the child
    // forked grandchildren that inherited the stdio pipes (e.g. "cmd & wait"), those
    // grandchildren keep the write ends open and our async_read would never see EOF,
    // leaving finalizeStreams() blocked in m_asio_ctx_run_future.get() until they
    // eventually exit. Already-delivered data in m_out_buf / m_err_buf is preserved.
    {
        boost::system::error_code cancel_ec;
        m_out_pipe.cancel(cancel_ec);
        m_err_pipe.cancel(cancel_ec);
    }
    stopStdinFeeder();
    if (process_status_waiting) {
        cond_process_status.broadcast();
    }
}

void ProcessPriv::readChildStart(int pid) {
#ifdef HAVE_PROCESS_START_TIME
#ifdef __linux__
    // /proc must show the processes of the PID namespace of this process, or the start time read would be that of
    // another process (ex: in a PID namespace made without a /proc of its own, as with unshare -p without
    // --mount-proc): the PID that /proc/self names is the PID of this process then
    char self[32];
    ssize_t n = ::readlink("/proc/self", self, sizeof self - 1);
    if (n <= 0) {
        return;
    }
    self[n] = '\0';
    if (strtol(self, nullptr, 10) != static_cast<long>(getpid())) {
        return;
    }
#endif
    pid_t ppid;
    process_tree_start start;
    // the child cannot have been reaped by this object yet; a reap elsewhere this early, and the reuse of its PID by
    // another child of this process before this read, cannot be told (as with a process descriptor opened now)
    if (process_tree_read_proc(static_cast<pid_t>(pid), ppid, start) == PTR_FOUND && ppid == getpid()) {
        child_start_sec = start.sec;
        child_start_usec = start.usec;
        child_start_known = true;
    }
#else
    (void)pid;
#endif
}

int ProcessPriv::checkChildPidLocked(int pid) {
    assert(!from_pid);
    if (reaped) {
        return 0;
    }
#if defined(__linux__) && defined(SYS_pidfd_send_signal)
    if (signal_fd != -1) {
        // the descriptor refers to the child itself: a signal 0 through it fails with ESRCH once it has been reaped
        if (!pidfdSendSignal(signal_fd, 0)) {
            return 1;
        }
        if (errno == ESRCH) {
            // the descriptor tells it: verified signals report PSR_ENDED from now on
            setReaped();
            return 0;
        }
        // ENOSYS (ex: valgrind) or EPERM (a seccomp filter): the start time is checked
    }
#endif
    if (!child_start_known) {
        // the PID cannot be checked; verified signals are not sent (verified_signals is false without a process
        // descriptor)
        return 1;
    }
#ifdef HAVE_PROCESS_START_TIME
    // the PID is checked first to be a child of this process, and then its start time is read: a process that has
    // reused the PID between both is found with a later start time.  A zombie keeps its start time until it is
    // reaped (on macOS, sysctl() also finds a child that is exiting).  macOS has a microsecond resolution; on Linux,
    // the start time is in clock ticks, so a process that reuses the PID in the tick in which the child started is
    // not found (see checkChildPidLocked() in processpriv.h).
    // This check suffices on macOS as well: a kqueue watch of the end of the child kept for the life of the object
    // would only tell that the child has ended; the reuse of its PID, the only case in which the PID would be
    // signaled or waited for wrongly, is found here through the start time of the process that took it, which no
    // process can share with the child, since it started after the child had ended
    siginfo_t info;
    memset(&info, 0, sizeof info);
    while (::waitid(P_PID, static_cast<id_t>(pid), &info, WEXITED | WNOHANG | WNOWAIT) == -1) {
        if (errno == EINTR) {
            continue;
        }
        if (errno == ECHILD) {
            // reaped elsewhere (ex: with the static Process::terminate(int)), and its PID is not used by another child
            setReapedElsewhere();
            return 0;
        }
        return -1;
    }
    pid_t ppid;
    process_tree_start start;
    switch (process_tree_read_proc(static_cast<pid_t>(pid), ppid, start)) {
        case PTR_FOUND:
            if (start == process_tree_start{child_start_sec, child_start_usec}) {
                return 1;
            }
            // the PID has been reused by another child of this process after the child was reaped elsewhere
            setReapedElsewhere();
            return 0;
        case PTR_GONE:
            // a child of this process a moment ago and gone now: it was reaped elsewhere since (a zombie is found);
            // a process that /proc hides (ex: mounted with hidepid=invisible, for a child that runs a set-user-ID
            // program) still exists, and cannot be checked
            if (::kill(pid, 0) && errno == ESRCH) {
                setReapedElsewhere();
                return 0;
            }
            errno = EACCES;
            return -1;
        default:
            // the start time cannot be read (errno is set): the PID is not signaled (see the header for its
            // collection)
            return -1;
    }
#else
    (void)pid;
    return 1;
#endif
}

void ProcessPriv::setReapedElsewhere() {
    // a child started by this object can no longer be told apart from a later process with its PID
    if (!from_pid) {
        verified_signals = false;
    }
    setReaped();
}

int ProcessPriv::reapLocked(int pid) {
    if (reaped) {
        return 1;
    }
    assert(pid > 0);
    // a child started by this object that has been reaped elsewhere is not waited for by its PID, which another child
    // of this process may have taken: its end status would be collected here.  If the PID cannot be checked (its
    // start time cannot be read), the child is collected by its PID all the same: it may be the child, whose end
    // would otherwise never be collected (no signal is sent to it then)
    if (!from_pid && !checkChildPidLocked(pid)) {
        return 1;
    }
    int status = 0;
    int rc;
    while ((rc = ::waitpid(pid, &status, WNOHANG)) == -1 && errno == EINTR) {
    }
    if (rc == pid) {
        setEndStatus(status);
        return 1;
    }
    if (!rc) {
        return 0;
    }
    if (rc == -1 && errno == ECHILD) {
        // reaped elsewhere (ex: with the static Process::terminate(int)): its end status is not known, and its PID
        // may have been reused
        setReapedElsewhere();
        return 1;
    }
    if (rc != -1) {
        errno = EINVAL;
    }
    return -1;
}

bool ProcessPriv::reapBlocking(int pid, ExceptionSink* xsink) {
    if (!from_pid) {
        // a child started by this object is not waited for by its PID, which another child of this process may take
        // once the child has been reaped elsewhere: a wait for it could then last until the end of that other child,
        // and collect its end status (qoretechnologies/qore#8835).  Its process descriptor is polled, or, without
        // one, the child is checked at intervals, each time with its start time (see checkChildPidLocked())
        std::chrono::microseconds interval(1000);
        bool polled = false;
        while (true) {
            int fd = -1;
            int err = 0;
            {
                AutoLocker lock(mtx_process_status);
                int rc = reapLocked(pid);
                if (rc > 0) {
                    return true;
                }
                if (rc < 0) {
                    err = errno;
                }
#if defined(__linux__) && defined(SYS_pidfd_open)
                // a descriptor that has been reported readable for a child not collectable yet is not polled again,
                // which would return at once
                else if (signal_fd != -1 && !polled) {
                    // a copy, as the descriptor is closed under the lock when the child is reaped
                    fd = ::fcntl(signal_fd, F_DUPFD_CLOEXEC, 0);
                }
#endif
            }
            // the exception is raised without the lock
            if (err) {
                xsink->raiseErrnoException("PROCESS-WAIT-ERROR", err, "cannot wait for the process with PID %d", pid);
                return false;
            }
            if (fd != -1) {
                // the descriptor becomes readable when the child ends
                struct pollfd pfd = {fd, POLLIN, 0};
#ifdef _QORE_HAS_CANCELLABLE_POLL
                int prc = qore_cancellable_poll(&pfd, 1, -1, xsink, "Process::wait");
                int perr = errno;
                ::close(fd);
                if (prc == QORE_POLL_CANCELLED) {
                    return false;
                }
#else
                int prc;
                while ((prc = ::poll(&pfd, 1, -1)) == -1 && errno == EINTR) {
                }
                int perr = errno;
                ::close(fd);
#endif
                if (prc < 0) {
                    xsink->raiseErrnoException("PROCESS-WAIT-ERROR", perr, "cannot wait for the process with PID %d",
                        pid);
                    return false;
                }
                polled = true;
                continue;
            }
            if (qore_check_cancel(xsink, "Process::wait")) {
                return false;
            }
            usleep(interval.count());
            if (interval.count() < WAIT_END_POLL_US) {
                interval *= 2;
                if (interval.count() > WAIT_END_POLL_US) {
                    interval = std::chrono::microseconds(WAIT_END_POLL_US);
                }
            }
        }
    }
    while (true) {
        // a child collected by another thread is not waited for by its PID, which may have been taken by a new child
        // of this process since; a collection between this check and the wait below is found after the wait, which
        // can then last until the end of such a new child (the limit of a wait by PID)
        {
            AutoLocker lock(mtx_process_status);
            if (reaped) {
                return true;
            }
        }
        // waits until the child has ended, without collecting it: other threads can still signal it under the lock
        siginfo_t info;
        memset(&info, 0, sizeof info);
        int rc;
        while ((rc = ::waitid(P_PID, static_cast<id_t>(pid), &info, WEXITED | WNOWAIT)) == -1 && errno == EINTR) {
        }
        int err = rc ? errno : 0;
        {
            AutoLocker lock(mtx_process_status);
            if (reaped) {
                return true;
            }
            if (rc) {
                if (err == ECHILD) {
                    setReapedElsewhere();
                    return true;
                }
            } else {
                rc = reapLocked(pid);
                if (rc > 0) {
                    return true;
                }
                err = rc ? errno : 0;
            }
        }
        // the exception is raised without the lock
        if (err) {
            xsink->raiseErrnoException("PROCESS-WAIT-ERROR", err, "cannot wait for the process with PID %d", pid);
            return false;
        }
        // not collectable yet: waited for again
    }
}

void ProcessPriv::setIoEnded() {
    std::unique_lock<QoreThreadLock> lock(mtx_process_status);
    io_running = false;
    if (process_status_waiting) {
        cond_process_status.broadcast();
    }
}

bool ProcessPriv::waitForEndReport(std::unique_lock<QoreThreadLock>& lock) {
    // If called on this Process's own I/O thread (e.g. running()/terminate()/terminateTree() from
    // OutputStream::write()), do not wait for an end report that only this thread can post: return
    // running_flag so the caller collects the ended child directly under the lock (qore#8900 fu2).
    if (!isOnAsioThread()) {
        assert(lock.owns_lock());
        ++process_status_waiting;
        bool entered = false;
        while (running_flag && io_running) {
            if (!entered) {
                notifyTestWaitEnter();
                entered = true;
            }
            cond_process_status.wait(mtx_process_status);
        }
        --process_status_waiting;
    }
    return running_flag;
}

ProcessPriv::EndReport ProcessPriv::waitForEndReport(std::unique_lock<QoreThreadLock>& lock, int64 ms,
        ExceptionSink* xsink) {
    assert(!isOnBackgroundThread());
    assert(lock.owns_lock());
    std::chrono::steady_clock::time_point deadline;
    if (ms >= 0) {
        deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    }
    EndReport rv = EndReport::Done;
    ++process_status_waiting;
    bool entered = false;
    // a child found reaped elsewhere has ended too, and once the I/O thread has stopped, the end is not reported
    while (running_flag && !reaped && io_running) {
        int64 remaining = -1;
        if (ms >= 0) {
            remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline
                - std::chrono::steady_clock::now()).count();
            if (remaining <= 0) {
                rv = EndReport::Timeout;
                break;
            }
        }
        if (!entered) {
            notifyTestWaitEnter();
            entered = true;
        }
        // a cancellation of the thread, an interrupt of the program and the limits of a sandbox end the wait
        if (cond_process_status.waitWithInterrupt(mtx_process_status, remaining, xsink)
            == QORE_COND_RESULT_INTERRUPTED) {
            rv = EndReport::Interrupted;
            break;
        }
    }
    --process_status_waiting;
    return rv;
}

bool ProcessPriv::endStatusLost(boost::system::error_code& err) const {
    // a process attached by its PID that is not a child of this process has no end status to collect: -1 is its
    // documented value
    if (exit_code != -1 || !reaped || from_pid) {
        return false;
    }
    // without the error of the asynchronous wait, the end was found collected elsewhere (ECHILD) or the process gone
    // (ESRCH from a process descriptor) on another path
    err = end_error ? end_error : boost::system::error_code(ECHILD, boost::system::system_category());
    return true;
}

void ProcessPriv::raiseEndStatusLost(const boost::system::error_code& err, ExceptionSink* xsink) const {
    // only a child started by this object loses its end status: its PID was saved when it was started
    int pid = child_pid;
    try {
        xsink->raiseException("PROCESS-STATUS-ERROR", "the process with PID %d has ended, but its end status could "
            "not be collected: %s (%d)", pid, err.message().c_str(), err.value());
    } catch (const std::exception&) {
        xsink->raiseException("PROCESS-STATUS-ERROR", "the process with PID %d has ended, but its end status could "
            "not be collected: error %d", pid, err.value());
    }
}

int ProcessPriv::exitCode(ExceptionSink* xsink) {
    if (!processCheck(xsink)) {
        return -1;
    }

    boost::system::error_code err;
    {
        AutoLocker lock(mtx_process_status);
        if (!endStatusLost(err)) {
            return exit_code == -1 && killed_not_child ? SIGKILL : exit_code;
        }
    }
    // raised without the lock
    raiseEndStatusLost(err, xsink);
    return -1;
}

int ProcessPriv::termSignal(ExceptionSink* xsink) {
    if (!processCheck(xsink)) {
        return -1;
    }

    boost::system::error_code err;
    {
        AutoLocker lock(mtx_process_status);
        if (!endStatusLost(err)) {
            return term_signal == -1 && exit_code == -1 && killed_not_child ? SIGKILL : term_signal;
        }
    }
    // raised without the lock
    raiseEndStatusLost(err, xsink);
    return -1;
}

void ProcessPriv::setEndStatus(int status) {
    exit_code = bp::evaluate_exit_code(status);
    term_signal = WIFSIGNALED(status) ? WTERMSIG(status) : -1;
    setReaped();
}

void ProcessPriv::setCollectedEndStatus() {
    int status = m_process->native_exit_code();
    // the process object holds a placeholder while it has not collected the end of the process, as when it was
    // collected elsewhere (ex: with the static Process::terminate(int)); evaluating it gave a meaningless exit code
    if (!bp::process_is_running(status)) {
        setEndStatus(status);
    }
}

int ProcessPriv::id(ExceptionSink* xsink) {
    if (!processCheck(xsink)) {
        return -1;
    }

    try {
        int dpid = detached_pid.load(std::memory_order_acquire);
        return dpid ? dpid : m_process->id();
    } catch (const std::exception& ex) {
        xsink->raiseException("PROCESS-ID-ERROR", "%s", ex.what());
    }

    return -1;
}

bool ProcessPriv::valid(ExceptionSink* xsink) {
    if (!processCheck(xsink)) {
        return false;
    }

    return m_process->is_open();
}

bool ProcessPriv::running(ExceptionSink* xsink) {
    if (!processCheck(xsink)) {
        //printd(5, "ProcessPriv::running() processCheck() failed\n");
        return false;
    }

    std::unique_lock<QoreThreadLock> lock(mtx_process_status);
    // a process that has been reaped, or a process attached by its PID whose end has been seen after terminate()
    // killed it, is not checked by its PID, which may have been reused
    if (exit_code != -1 || reaped || killed_ended) {
        return false;
    }

    // a child started by this object that has been reaped elsewhere is neither checked nor collected by its PID, which
    // another child of this process may have taken; if the PID cannot be checked, it is checked as before (see
    // reapLocked())
    int dpid = detached_pid.load(std::memory_order_acquire);
    if (!from_pid && !checkChildPidLocked(dpid ? dpid : child_pid)) {
        return false;
    }

    if (dpid) {
        int code = 0;
        while (true) {
            int res = ::waitpid(dpid, &code, WNOHANG);
            //printd(5, "ProcessPriv::running() detached PID %d; waitpid() result: %d code: %d exited: %d signaled: %d\n",
            //    dpid, res, code, (int)WIFEXITED(code), (int)WIFSIGNALED(code));
            if (res == -1) {
                if (errno == EINTR) {
                    // interrupted by a signal, try again
                    continue;
                }
                // ECHILD: the process is not a child of this process (it was attached by its PID), or it has
                // already been reaped
                if (errno == ECHILD) {
                    // a child started by this object has been reaped elsewhere, and its PID may have been reused
                    if (!from_pid) {
                        setReapedElsewhere();
                        return false;
                    }
                    return checkAttachedPidLocked(dpid, xsink);
                }
                xsink->raiseException("PROCESS-RUNNING-ERROR", "Cannot check detached process with PID %d: %s",
                    dpid, strerror(errno));
                return false;
            } else if (!res) {
                return true;
            }
            break;
        }

        if (!WIFEXITED(code) && !WIFSIGNALED(code)) {
            return true;
        }
        //printd(5, "ProcessPriv::running() detached PID %d is not running; exit code: %d\n", detached_pid, code);
        // evaluated as for a process that is not detached: the exit status, or the signal that ended it
        setEndStatus(code);

        return false;
    }

    // the I/O thread watches the end of the child, collects it under the lock and reports it: whether the child has
    // ended is found without collecting it, so that the end is reported with its exit status
    if (io_running) {
        if (!running_flag) {
            return false;
        }
        int pid = child_pid;
        siginfo_t info;
        memset(&info, 0, sizeof info);
        while (::waitid(P_PID, static_cast<id_t>(pid), &info, WEXITED | WNOHANG | WNOWAIT) == -1) {
            if (errno == EINTR) {
                continue;
            }
            // ECHILD: the child has been reaped elsewhere (ex: with Process::terminate(int)): the object collects its
            // end only under the lock, which is held, and it has not been found reaped
            if (errno == ECHILD) {
                setReapedElsewhere();
                return false;
            }
            xsink->raiseErrnoException("PROCESS-RUNNING-ERROR", errno, "cannot check process with PID %d", pid);
            return false;
        }
        // si_pid is set if the child has ended; then the end reported by the I/O thread, which collects it at once,
        // is waited for, so that its exit code is known when it is reported as not running
        if (!info.si_pid) {
            return true;
        }
        int err = 0;
        try {
            // a child found reaped elsewhere (as by terminate() in another thread while the lock was released) is not
            // waited for by its PID, which may have been reused
            if (waitForEndReport(lock) && reapLocked(pid) < 0) {
                // the I/O thread no longer runs and did not report the end: it has been collected above, under the
                // lock, unless this error
                err = errno;
            }
        } catch (const std::exception& ex) {
            xsink->raiseException("PROCESS-RUNNING-ERROR", "cannot check process with PID %d: %s", pid, ex.what());
            return false;
        }
        if (err) {
            lock.unlock();
            xsink->raiseErrnoException("PROCESS-RUNNING-ERROR", err, "cannot check process with PID %d", pid);
        }
        return false;
    }

    boost::system::error_code ec;
    bool rc = m_process->running(ec);
    // ECHILD is raised with processes created from a PID, so we check it manually
    if (!rc && (ec == std::errc::no_child_process)) {
        // a child started by this object has been reaped elsewhere, and its PID may have been reused
        if (!from_pid) {
            setReapedElsewhere();
            return false;
        }
        //printd(5, "ProcessPriv::running() ECHILD; checking manually\n");
        return checkAttachedPidLocked(m_process->id(), xsink);
    }
    // a process attached by its PID that is a child of this process has been collected by the process object
    if (!rc && !ec) {
        setCollectedEndStatus();
    }
    //printd(5, "ProcessPriv::running() returning %s\n", rc ? "true" : "false");
    return rc;
}

void ProcessPriv::stopStdinFeeder() {
    {
        // Hold m_stdin_feeder_mtx across qore_cancel_thread() so the feeder cannot clear its TID and
        // deregister (allowing TID reuse) between reading m_stdin_feeder_tid and delivering the cancel.
        std::lock_guard<std::mutex> lock(m_stdin_feeder_mtx);
        m_stdin_stop.store(true, std::memory_order_release);
        if (m_stdin_feeder_tid >= 0) {
            // Holding m_stdin_feeder_mtx prevents the stale-TID race (the feeder clears
            // m_stdin_feeder_tid under this mutex before deregistering). The assert only catches
            // a regression that cancels a deregistered, not-yet-reused TID; a reused TID still
            // returns 0 and is not caught by the assert.
            int rc = qore_cancel_thread(m_stdin_feeder_tid, "process stdin feeder stopped");
            assert(!rc);
            (void)rc;
        }
    }
    int wake_fd = m_stdin_stop_pipe[1];
    if (wake_fd != -1) {
        char b = 1;
        ssize_t ignored = ::write(wake_fd, &b, 1);
        (void)ignored;
    }
}

void ProcessPriv::joinThread(std::future<void>& thread) {
    if (!thread.valid()) {
        return;
    }
    // an error that left the thread must not keep the caller from giving back the streams
    try {
        thread.get();
    } catch (const std::exception& ex) {
        ExceptionSink xs;
        xs.raiseException("PROCESS-IO-ERROR", "a background thread of the process has failed: %s", ex.what());
        bg_xsink.take(xs);
    } catch (...) {
        ExceptionSink xs;
        xs.raiseException("PROCESS-IO-ERROR", "a background thread of the process has failed");
        bg_xsink.take(xs);
    }
}

void ProcessPriv::finalizeStreams(ExceptionSink* xsink) {
    assert(!isOnBackgroundThread());
    {
        std::lock_guard<std::mutex> flck(m_finalize_mtx);
        stopStdinFeeder();

        // the asio context is stopped in the process handler unless the process has been detached
        if (detached_pid.load(std::memory_order_acquire)) {
            m_asio_ctx.stop();
            try {
                m_asio_ctx.run();
            } catch (const std::exception& ex) {
                printd(0, "exception in m_asio_ctx.run() in ProcessPriv::finalizeStreams(): %s", ex.what());
            }
        }

        // notify test hook (if configured) right before joining background threads
        notifyTestFinalizeEnter();

        // wait for futures
        joinThread(m_stdin_feeder_future);
        if (!m_out_vec.empty()) {
            joinThread(m_asio_ctx_run_future);
        }

        // the I/O thread has ended here, so its error can be read without a lock
        if (!m_asio_ctx_run_future.valid() && m_io_failed) {
            m_io_failed = false;
            ExceptionSink xs;
            xs.raiseException("PROCESS-IO-ERROR", "the output of the process can no longer be read: %s",
                m_io_error.c_str());
            bg_xsink.take(xs);
        }
    }

    stream_cnt.waitForZero(xsink);

    ReferenceHolder<InputStream> in(xsink);
    ReferenceHolder<OutputStream> out(xsink);
    ReferenceHolder<OutputStream> err(xsink);
    // the objects of the streams are released outside the lock, since their destructors can run Qore code
    ReferenceHolder<QoreObject> in_obj(xsink);
    ReferenceHolder<QoreObject> out_obj(xsink);
    ReferenceHolder<QoreObject> err_obj(xsink);

    {
        AutoLocker al(bg_lck);
        bg_xsink.drainInto(xsink);

        in = m_in_buf.finalize(xsink);
        out = m_out_buf.finalize(xsink);
        err = m_err_buf.finalize(xsink);
        in_obj = m_in_buf.takeStreamObject();
        out_obj = m_out_buf.takeStreamObject();
        err_obj = m_err_buf.takeStreamObject();
    }
}

QoreStringNode* ProcessPriv::readText(OutputBuffer& buf, const char* meth, size_t n, int64 millis,
        ExceptionSink* xsink) {
    try {
        SimpleRefHolder<QoreStringNode> str(new QoreStringNode(enc));
        switch (buf.readText(**str, enc, n, millis, encoding_errors)) {
            case TextRead::None:
                break;
            case TextRead::Text:
                return str.release();
            case TextRead::Invalid:
                xsink->raiseException("INVALID-ENCODING", "Process::%s(): the output of the process has bytes that are "
                    "not valid %s; they have been skipped, and the next read returns the output after them; see the "
                    "'encoding_errors' option", meth, enc->getCode());
                break;
        }
    } catch (const std::exception& ex) {
        xsink->raiseException("PROCESS-READ-ERROR", "%s", ex.what());
    }
    return nullptr;
}

void ProcessPriv::getExitCode(ExceptionSink* xsink) {
    AutoLocker lock(mtx_process_status);
    if (exit_code != -1) {
        return;
    }

    assert(m_process);
    try {
        setCollectedEndStatus();
    } catch (const std::exception& ex) {
        xsink->raiseException("PROCESS-EXITCODE-ERROR", "%s", ex.what());
    }
}

bool ProcessPriv::wait(ExceptionSink* xsink) {
    if (!processCheck(xsink)) {
        return false;
    }
    if (isOnBackgroundThread()) {
        xsink->raiseException("PROCESS-WAIT-ERROR",
            "cannot call Process::wait() from the process's own I/O or stdin feeder thread");
        return false;
    }

    // if the child has already exited, only the background I/O needs to finish; without waiting for it, output
    // could still be incomplete, and the I/O thread could still be running when this object is destroyed
    {
        bool exited;
        {
            AutoLocker lock(mtx_process_status);
            exited = exit_code != -1;
        }
        if (exited) {
            // rethrows any background exceptions
            finalizeStreams(xsink);
            return true;
        }
    }

    //printd(0, "ProcessPriv::wait() is_open: %d detached_pid: %d exit_code: %d\n", m_process->is_open(),
    //    detached_pid, exit_code);

    try {
        // check for interrupt before blocking wait
        if (qore_check_cancel(xsink, "Process::wait")) {
            return false;
        }

        if (from_pid || detached_pid) {
            // the background handler does not report the end of the process
            if (!waitForEnd(-1, xsink)) {
                return false;
            }
        } else {
            bool reap = false;
            bool detached_during_wait = false;
            {
                std::unique_lock<QoreThreadLock> lock(mtx_process_status);
                if (waitForEndReport(lock, -1, xsink) == EndReport::Interrupted) {
                    return false;
                }
                // a child found reaped elsewhere is not waited for by its PID, which may have been reused
                reap = running_flag && !reaped;
                // if detach() raced in during waitForEndReport(), onEndWatch() aborted the watch and
                // cleared running_flag without reaping: hand off to waitForEnd() to wait for the detached
                // child instead of returning early while it still runs (qore#8900 fu2)
                detached_during_wait = (detached_pid.load(std::memory_order_acquire) != 0) && !reaped;
            }
            if (detached_during_wait) {
                if (!waitForEnd(-1, xsink)) {
                    return false;
                }
            } else {
                // the I/O thread no longer watches the child, so its end is waited for and collected here (a child
                // reaped elsewhere is found then: its end status is not known)
                if (reap && !waitForEnd(-1, xsink)) {
                    return false;
                }

                // get exit code if possible
                getExitCode(xsink);
            }
        }

        // rethrows any background exceptions
        finalizeStreams(xsink);
        return true;
    } catch (const std::exception& ex) {
        const char* err = ex.what();
        xsink->raiseException("PROCESS-WAIT-ERROR", "%s", err);
    }

    return false;
}

bool ProcessPriv::wait(int64 t, ExceptionSink* xsink) {
    if (!processCheck(xsink)) {
        return false;
    }
    if (isOnBackgroundThread()) {
        xsink->raiseException("PROCESS-WAIT-ERROR",
            "cannot call Process::wait() from the process's own I/O or stdin feeder thread");
        return false;
    }

    // if the child has already exited, only the background I/O needs to finish; without waiting for it, output
    // could still be incomplete, and the I/O thread could still be running when this object is destroyed
    {
        bool exited;
        {
            AutoLocker lock(mtx_process_status);
            exited = exit_code != -1;
        }
        if (exited) {
            // rethrows any background exceptions
            finalizeStreams(xsink);
            return true;
        }
    }

    // the background handler does not report the end of a detached process or of one created from a PID, so
    // without waiting for it otherwise, the wait would return at once as if the process had ended
    if (detached_pid || from_pid) {
        if (!waitForEnd(t < 0 ? 0 : t, xsink)) {
            return false;
        }
        // rethrows any background exceptions
        finalizeStreams(xsink);
        return true;
    }

    try {
        std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
        std::unique_lock<QoreThreadLock> lock(mtx_process_status);
        // a negative timeout does not wait, as for a detached process
        if (waitForEndReport(lock, t < 0 ? 0 : t, xsink) != EndReport::Done) {
            return false;
        }
        // The I/O thread stopped without reporting the end, or detach() raced with wait_for() and cleared
        // running_flag without reaping. Wait for the process itself for the rest of the timeout.
        if (!reaped && (running_flag || detached_pid.load(std::memory_order_acquire))) {
            lock.unlock();
            int64 remaining = t - std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - start).count();
            if (!waitForEnd(remaining < 0 ? 0 : remaining, xsink)) {
                return false;
            }
        } else {
            // the I/O thread, which finalizeStreams() waits for, takes the lock when it ends
            lock.unlock();
        }
        // rethrows any background exceptions
        finalizeStreams(xsink);
        return true;
    } catch (const std::exception& ex) {
        const char* err = ex.what();
        xsink->raiseException("PROCESS-WAIT-ERROR", "%s", err);
    }

    return false;
}

void ProcessPriv::openEndFd(int pid) {
// the descriptor is waited on with qore_cancellable_poll(), so that a cancellation ends the wait at once
#if defined(__linux__) && defined(SYS_pidfd_open) && defined(_QORE_HAS_CANCELLABLE_POLL)
    assert(end_fd == -1);
    // without it (before Linux 5.3), the process is polled
    end_fd = openPidFd(pid);
#elif defined(__APPLE__) && defined(__MACH__) && defined(_QORE_HAS_CANCELLABLE_POLL)
    assert(end_fd == -1);
    end_fd = open_exit_kqueue(pid);
#endif
}

bool ProcessPriv::waitForEnd(int64 ms, ExceptionSink* xsink) {
    // a process whose end has been collected, or found collected elsewhere, is not waited for: its PID may have been
    // reused; also snapshot end_fd under the lock so concurrent detach() cannot race on it (qore#8900 fu2)
    int fd = -1;
    try {
        AutoLocker lock(mtx_process_status);
        if (reaped) {
            return true;
        }
#if defined(__APPLE__) && defined(__MACH__) && defined(_QORE_HAS_CANCELLABLE_POLL)
        // The I/O thread owns and closes its watch. Give all waiters a separate kqueue and leave NOTE_EXIT
        // pending so that every poll sees it. A child reaped elsewhere may already have lost its PID to another
        // process: verify its identity *after* registration, before publishing the descriptor to other waiters.
        if (!from_pid && end_fd == -1 && child_start_known) {
            openEndFd(child_pid);
            if (end_fd != -1 && checkChildPidLocked(child_pid) != 1) {
                ::close(end_fd);
                end_fd = -1;
                if (reaped) {
                    return true;
                }
            }
        }
#endif
        fd = end_fd;
    } catch (const std::exception& ex) {
        xsink->raiseException("PROCESS-WAIT-ERROR", "%s", ex.what());
        return false;
    }
#ifdef _QORE_HAS_CANCELLABLE_POLL
    if (fd == -1) {
        return pollForEnd(ms, xsink);
    }

    std::chrono::steady_clock::time_point deadline;
    if (ms >= 0) {
        deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    }
    while (true) {
        int timeout_ms = -1;
        if (ms >= 0) {
            int64 remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline
                - std::chrono::steady_clock::now()).count();
            // a timeout longer than poll() takes is waited for in parts
            timeout_ms = remaining <= 0 ? 0 : (remaining > INT_MAX ? INT_MAX : static_cast<int>(remaining));
        }
        struct pollfd pfd = {fd, POLLIN, 0};
        // a cancellation of the thread ends the wait at once
        int rc = qore_cancellable_poll(&pfd, 1, timeout_ms, xsink, "Process::wait");
        if (rc == QORE_POLL_CANCELLED) {
            return false;
        }
        if (rc < 0) {
            int dpid = detached_pid.load(std::memory_order_acquire);
            if (!dpid) {
                AutoLocker lock(mtx_process_status);
                dpid = child_pid > 0 ? child_pid : (m_process ? m_process->id() : 0);
            }
            xsink->raiseErrnoException("PROCESS-WAIT-ERROR", errno, "cannot wait for the end of the process with "
                "PID %d", dpid);
            return false;
        }
        if (rc > 0) {
            // the process has ended; running() collects the exit code of a detached child of this process.
            // A Linux pidfd or macOS NOTE_EXIT may be readable before the child can be collected;
            // if running() still returns true, finish waiting via pollForEnd() so wait() never returns
            // before the child is collected (qore#8900 fu2).
            if (!running(xsink)) {
                return !*xsink;
            }
            if (*xsink) {
                return false;
            }
            int64 remaining_ms = -1;
            if (ms >= 0) {
                remaining_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                    deadline - std::chrono::steady_clock::now()).count();
                if (remaining_ms < 0) {
                    remaining_ms = 0;
                }
            }
            return pollForEnd(remaining_ms, xsink);
        }
        // the timeout expired, unless it was longer than one poll() call takes
        if (ms < 0 || std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
    }
#else
    // an older libqore cannot end a wait on a descriptor when the thread is cancelled
    return pollForEnd(ms, xsink);
#endif
}

bool ProcessPriv::pollForEnd(int64 ms, ExceptionSink* xsink) {
    std::chrono::steady_clock::time_point deadline;
    if (ms >= 0) {
        deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    }
    while (true) {
        bool rc = running(xsink);
        if (*xsink) {
            return false;
        }
        if (!rc) {
            return true;
        }
        if (qore_check_cancel(xsink, "Process::wait")) {
            return false;
        }
        std::chrono::microseconds interval(WAIT_END_POLL_US);
        if (ms >= 0) {
            std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                return false;
            }
            std::chrono::microseconds remaining =
                std::chrono::duration_cast<std::chrono::microseconds>(deadline - now);
            if (remaining < interval) {
                interval = remaining;
            }
        }
        usleep(interval.count());
    }
}

bool ProcessPriv::detach(ExceptionSink* xsink) {
    if (!processCheck(xsink)) {
        return false;
    }

    // Serialize detach() under mtx_process_status so two concurrent detach() calls cannot both call
    // m_process->detach(), and m_process handle release + detached_pid + end_fd publication are atomic
    // with respect to wait()/running()/waitForEnd() (qore#8900 fu2).
    bool post_cancel = false;
    try {
        AutoLocker lock(mtx_process_status);
        // the handle of a detached process has been released and has no PID any more, so the process is detached once
        if (detached_pid.load(std::memory_order_acquire)) {
            return true;
        }
        int pid = m_process->id();
        m_process->detach();
        detached_pid.store(pid, std::memory_order_release);
        post_cancel = !from_pid;
        // the background handler does not report the end of a detached process; one attached by its PID has the
        // descriptor already
        if (end_fd == -1) {
            if (from_pid) {
                openEndFd(pid);
            } else {
#if defined(__linux__) && defined(SYS_pidfd_open) && defined(_QORE_HAS_CANCELLABLE_POLL)
                // a child started by this object: a descriptor opened now by its PID could refer to another child of
                // this process that has taken the PID, if the child has been reaped elsewhere, so the one opened when
                // the child was started is copied (without one, the end is polled with running(), which checks the PID)
                if (signal_fd != -1) {
                    end_fd = ::fcntl(signal_fd, F_DUPFD_CLOEXEC, 0);
                }
#endif
            }
        }
    } catch (const std::exception& ex) {
        const char* err = ex.what();
        xsink->raiseException("PROCESS-WAIT-ERROR", "%s", err);
        return false;
    }
    // the I/O thread no longer watches the end of the child, which running() and wait() collect from now on; the
    // watch is cancelled in the I/O thread, which owns it (if the thread has ended, the handler is never run)
    if (post_cancel) {
        try {
            boost::asio::post(m_asio_ctx, [this] () {
                cancelEndWatch();
            });
        } catch (const std::exception&) {
            // ignore post errors during shutdown
        }
    }
    return true;
}

void ProcessPriv::openSignalFd(int pid) {
#if defined(__linux__) && defined(SYS_pidfd_open) && defined(SYS_pidfd_send_signal)
    assert(signal_fd == -1);
    // without it (before Linux 5.3), the process is signaled by its PID
    signal_fd = openPidFd(pid);
#endif
}

void ProcessPriv::markReaped() {
    try {
        AutoLocker lock(mtx_process_status);
        setReaped();
    } catch (const std::exception&) {
        // the mutex cannot be locked: the state is left as it is
    }
}

void ProcessPriv::setReaped() {
    reaped = true;
    if (process_status_waiting) {
        cond_process_status.broadcast();
    }
    if (signal_fd != -1) {
        ::close(signal_fd);
        signal_fd = -1;
    }
}

int ProcessPriv::signalLocked(int pid, int sig, bool* via_fd) {
    if (via_fd) {
        *via_fd = false;
    }
    // the PID of a process that has been reaped may have been reused by another process
    if (reaped) {
        return 1;
    }
    assert(pid > 0);
#if defined(__linux__) && defined(SYS_pidfd_send_signal)
    if (signal_fd != -1) {
        // the descriptor refers to the process itself: once it has been reaped, the signal fails with ESRCH
        if (!pidfdSendSignal(signal_fd, sig)) {
            if (via_fd) {
                *via_fd = true;
            }
            return 0;
        }
        if (errno == ENOSYS) {
            // pidfd_send_signal() is not available although pidfd_open() is (ex: valgrind, which does not implement
            // it): the process is signaled by its PID from now on
            ::close(signal_fd);
            signal_fd = -1;
        } else if (errno != EPERM) {
            if (via_fd) {
                *via_fd = true;
            }
            return -1;
        }
        // EPERM: a seccomp filter (ex: an older container runtime) refuses the system call, or the process may not be
        // signaled by the caller, which kill() then reports as well
    }
#endif
    // the process is a child that has not been reaped (the object collects its end only under the lock, which is
    // held), so its PID cannot have been reused, unless it was reaped elsewhere, which is checked here for a child
    // started by this object (see checkChildPidLocked()), or it was attached by its PID and is not a child
    if (!from_pid) {
        int crc = checkChildPidLocked(pid);
        if (crc <= 0) {
            return crc ? -1 : 1;
        }
    }
    return ::kill(pid, sig) == -1 ? -1 : 0;
}

int ProcessPriv::signalChild(int pid, int sig) {
    try {
        AutoLocker lock(mtx_process_status);
        return signalLocked(pid, sig, nullptr);
    } catch (const std::exception&) {
        return -1;
    }
}

bool ProcessPriv::sendSignal(int sig, ExceptionSink* xsink) {
    if (!processCheck(xsink)) {
        return false;
    }

#ifdef HAVE_KILL
    int dpid = detached_pid.load(std::memory_order_acquire);
    int pid = dpid ? dpid : m_process->id();
    // CRITICAL: Validate PID before calling kill()
    // If pid is -1 (invalid/moved-from process), kill(-1, sig) would kill ALL user processes!
    // pid=0 would send signal to all processes in the process group.
    if (pid <= 0) {
        xsink->raiseException("PROCESS-SIGNAL-ERROR",
            "cannot send signal: PID must be positive (got %d); non-positive PIDs have special meanings to kill()",
            pid);
        return false;
    }
    int rc;
    int err = 0;
    // the end of a process attached by its PID that terminate() killed has been seen, but not collected
    bool end_seen = false;
    try {
        AutoLocker lock(mtx_process_status);
        bool via_fd;
        rc = signalLocked(pid, sig, &via_fd);
        if (rc < 0) {
            err = errno;
            // ESRCH through a process descriptor: the process has been reaped (see signalLocked()), and it is not
            // signaled again; the object collects the end of a child only under the lock, so a child started by
            // this object has been reaped elsewhere (the I/O thread then only reports the end)
            if (err == ESRCH && via_fd) {
                setReaped();
            }
        } else if (rc > 0) {
            end_seen = killed_ended;
        }
    } catch (const std::exception& ex) {
        xsink->raiseException("PROCESS-SIGNAL-ERROR", "cannot send signal %d to PID %d: %s", sig, pid, ex.what());
        return false;
    }
    if (rc > 0) {
        if (end_seen) {
            // it may still be the zombie of its parent
            xsink->raiseException("PROCESS-SIGNAL-ERROR", "the process with PID %d has ended (its end was observed; "
                "no further signals are sent by its PID, which may be reused)", pid);
        } else {
            xsink->raiseException("PROCESS-SIGNAL-ERROR", "the process with PID %d has ended and its end status has "
                "been collected; no signal is sent, since its PID may have been reused", pid);
        }
        return false;
    }
    if (rc < 0) {
        switch (err) {
            case EPERM:
                xsink->raiseException("PROCESS-SIGNAL-ERROR", "insufficient permissions to send signal %d to PID %d",
                    sig, pid);
                break;
            case ESRCH:
                xsink->raiseException("PROCESS-SIGNAL-ERROR", "process with PID %d does not exist", pid);
                break;
            default:
                xsink->raiseErrnoException("PROCESS-SIGNAL-ERROR", err, "cannot send signal %d to PID %d", sig, pid);
                break;
        }
        return false;
    }
    return true;
#else
    xsink->raiseException("PROCESS-SIGNAL-UNSUPPORTED-ERROR", "sending signals is not supported on this platform");
    return false;
#endif
}

bool ProcessPriv::terminate(ExceptionSink* xsink) {
    if (!processCheck(xsink)) {
        return false;
    }

    // CRITICAL: Validate PID before calling kill()
    // If pid is -1 (invalid/moved-from process), kill(-1, sig) would kill ALL user processes!
    int dpid = detached_pid.load(std::memory_order_acquire);
    int pid = dpid ? dpid : m_process->id();
    if (pid <= 0) {
        xsink->raiseException("PROCESS-TERMINATE-ERROR", "cannot terminate invalid process (pid=%d)", pid);
        return false;
    }

    // the process is signaled under the lock, under which the object also collects its end, so that it is never
    // signaled once it has been reaped; the method does not wait for the end, which running() and wait() collect
    // (qoretechnologies/qore#8835): a process that cannot end (ex: in an uninterruptible wait) does not block the
    // caller.  Exceptions are raised after the lock is released.  ESRCH proves that the process has been reaped only
    // when it comes from a process descriptor (see signalLocked()); from kill(), the process has ended, but a child
    // may not have been reaped yet (on macOS, kill() fails with ESRCH while the process exits, before it is a
    // zombie): its end is collected here if it can be without waiting, and later otherwise
    int err = 0;
    try {
        AutoLocker lock(mtx_process_status);
        // a process that has been reaped has already ended; it is not signaled, since its PID may have been reused
        if (reaped) {
            return true;
        }
        bool via_fd;
        int rc = signalLocked(pid, SIGKILL, &via_fd);
        if (rc > 0) {
            // a child started by this object has been found reaped elsewhere (see checkChildPidLocked()): it has
            // ended, and it is not signaled
            return true;
        }
        if (rc < 0) {
            err = errno;
        }
        if (err && err != ESRCH) {
            // handled below
        } else if (err && via_fd) {
            // the process has already been reaped: by its parent, or elsewhere for a child started by this object
            // (the object collects its end only under the lock); its end status is not known, and it is not
            // signaled again
            setReaped();
            return true;
        } else if (from_pid) {
            // a process attached by its PID: a child of this process is collected here if it has ended (else by
            // running() and wait()); one that is not a child has no end status to collect: exitCode() reports the
            // SIGKILL sent here, as it did when the method waited for it.  It is not taken to have ended, as it may
            // still run (the signal is pending, or the process is in an uninterruptible wait): running() and wait()
            // find its end, and sendVerifiedSignal() tells it through the process descriptor (ESRCH once its parent
            // has reaped it), or reports Unverifiable without one
            int status = 0;
            int res;
            while ((res = ::waitpid(pid, &status, WNOHANG)) == -1 && errno == EINTR) {
            }
            if (res == pid) {
                setEndStatus(status);
            } else if (res == -1 && errno == ECHILD) {
                if (!detached_pid && !err) {
                    killed_not_child = true;
                }
                // ESRCH from kill(): no process has the PID any more
                if (err) {
                    setReaped();
                }
            }
            return true;
        } else if (!err) {
            // a child started by this object: its end is collected by the I/O thread, running() or wait()
            return true;
        } else {
            // ESRCH from kill() for a child started by this object: it has ended; it is collected here if it is a
            // zombie, and found reaped elsewhere on ECHILD
            if (reapLocked(pid) >= 0) {
                return true;
            }
            err = errno;
        }
    } catch (const std::exception& ex) {
        xsink->raiseException("PROCESS-TERMINATE-ERROR", "Cannot terminate process: %s", ex.what());
        return false;
    }
    xsink->raiseException("PROCESS-TERMINATE-ERROR", "Cannot terminate process: %s", strerror(err));
    return false;
}

bool ProcessPriv::waitKilledEnd(ExceptionSink* xsink) {
    // a detached process was not waited for once it was signaled
    if (detached_pid) {
        return true;
    }
    try {
        if (from_pid) {
            // a child of this process attached by its PID is collected.  A process that is not a child, which
            // terminate() has killed, has no end status to collect: it is not waited for (as before, when the wait
            // for it failed at once with ECHILD), and it is not taken to have ended, as it may still run; running()
            // and wait() find its end
            {
                AutoLocker lock(mtx_process_status);
                if (reaped || killed_not_child) {
                    return true;
                }
            }
            return reapBlocking(m_process->id(), xsink);
        }
        {
            std::unique_lock<QoreThreadLock> lock(mtx_process_status);
            // the I/O thread collects and reports the end while it runs
            if (!waitForEndReport(lock) || reaped) {
                return true;
            }
        }
        return reapBlocking(child_pid, xsink);
    } catch (const std::exception& ex) {
        xsink->raiseException("PROCESS-TERMINATE-ERROR", "Cannot terminate process: %s", ex.what());
        return false;
    }
}

int ProcessPriv::signalVerifiedLocked(int pid, int sig, int& err) {
    err = 0;
    if (!verified_signals) {
        return PSR_UNVERIFIABLE;
    }
    // the end has been collected: by the object, or it was found reaped through the process descriptor
    if (reaped) {
        return PSR_ENDED;
    }
    assert(pid > 0);
#if defined(__linux__) && defined(SYS_pidfd_send_signal)
    if (signal_fd != -1) {
        // the descriptor refers to the process itself: once it has been reaped, the signal fails with ESRCH
        if (!pidfdSendSignal(signal_fd, sig)) {
            return PSR_SENT;
        }
        err = errno;
        if (err == ESRCH) {
            // the process has been reaped: by its parent, or, for a child started by this object, elsewhere (the
            // object collects its end only under the lock, which is held)
            setReaped();
            return PSR_ENDED;
        }
        if (err == ENOSYS) {
            // pidfd_send_signal() is not available although pidfd_open() is (ex: valgrind): a child started by this
            // object is signaled by its PID from now on, and a process attached by its PID can no longer be verified
            ::close(signal_fd);
            signal_fd = -1;
            if (from_pid) {
                verified_signals = false;
                return PSR_UNVERIFIABLE;
            }
            err = 0;
        } else if (err == EPERM && !from_pid) {
            // a seccomp filter may refuse the call: a child started by this object is signaled by its PID, and
            // kill() reports EPERM if the signal is not permitted
            err = 0;
        } else if (err == EPERM && !::kill(pid, 0)) {
            // a seccomp filter refuses the call (kill() may signal the PID, so the caller may signal the process):
            // a process attached by its PID can no longer be verified, and no signal is sent by its PID
            ::close(signal_fd);
            signal_fd = -1;
            verified_signals = false;
            err = 0;
            return PSR_UNVERIFIABLE;
        } else {
            return PSR_ERROR;
        }
    }
#endif
    // a process attached by its PID is verified only through a process descriptor
    if (from_pid) {
        verified_signals = false;
        return PSR_UNVERIFIABLE;
    }
    // a child started by this object (detached or not) signaled by its PID: without its start time, a child reaped
    // elsewhere cannot be told from a process that has reused its PID
    if (!child_start_known) {
        verified_signals = false;
        return PSR_UNVERIFIABLE;
    }
    // the object collects its end only under the lock, which is held, so its PID is still its own (as a zombie, it
    // keeps it), unless the child has been reaped elsewhere, which is found here before the signal: the PID is no
    // longer a child of this process (ECHILD), or it belongs to another child of this process, which started later
    // (see checkChildPidLocked() for the limits of the check)
    int crc = checkChildPidLocked(pid);
    if (crc < 0) {
        err = errno;
        return PSR_ERROR;
    }
    if (!crc) {
        return verified_signals ? PSR_ENDED : PSR_UNVERIFIABLE;
    }
    if (!::kill(pid, sig)) {
        return PSR_SENT;
    }
    err = errno;
    if (err != ESRCH) {
        return PSR_ERROR;
    }
    // the child has ended, but kill() finds no process to signal: on macOS, it is exiting and not a zombie yet; it
    // is collected here if it can be without waiting, and else by the I/O thread, running() or wait()
    int rc = reapLocked(pid);
    if (rc < 0) {
        err = errno;
        return PSR_ERROR;
    }
    err = 0;
    return verified_signals ? PSR_ENDED : PSR_UNVERIFIABLE;
}

int ProcessPriv::sendVerifiedSignal(int sig, ExceptionSink* xsink, const char* err_name) {
    if (!processCheck(xsink)) {
        return PSR_ERROR;
    }

#ifdef HAVE_KILL
    int pid = 0;
    int rc;
    int err = 0;
    try {
        AutoLocker lock(mtx_process_status);
        int dpid = detached_pid.load(std::memory_order_acquire);
        pid = dpid ? dpid : (child_pid ? child_pid : m_process->id());
        // CRITICAL: a non-positive PID has special meanings to kill()
        if (pid <= 0) {
            rc = PSR_ERROR;
            err = EINVAL;
        } else {
            rc = signalVerifiedLocked(pid, sig, err);
        }
    } catch (const std::exception& ex) {
        xsink->raiseException(err_name, "cannot send signal %d to PID %d: %s", sig, pid, ex.what());
        return PSR_ERROR;
    }
    if (rc == PSR_ERROR) {
        if (pid <= 0) {
            xsink->raiseException(err_name, "cannot send signal %d: the process has no valid PID (got %d)", sig, pid);
        } else if (err == EPERM) {
            xsink->raiseException(err_name, "insufficient permissions to send signal %d to PID %d", sig, pid);
        } else {
            xsink->raiseErrnoException(err_name, err, "cannot send signal %d to PID %d", sig, pid);
        }
    }
    return rc;
#else
    xsink->raiseException("PROCESS-SIGNAL-UNSUPPORTED-ERROR", "sending signals is not supported on this platform");
    return PSR_ERROR;
#endif
}

bool ProcessPriv::hasVerifiedSignals(ExceptionSink* xsink) {
    if (!processCheck(xsink)) {
        return false;
    }
#ifdef HAVE_KILL
    try {
        AutoLocker lock(mtx_process_status);
        return verified_signals;
    } catch (const std::exception& ex) {
        xsink->raiseException("PROCESS-SIGNAL-ERROR", "cannot check the process: %s", ex.what());
        return false;
    }
#else
    return false;
#endif
}

QoreStringNode* ProcessPriv::readStderr(size_t n, ExceptionSink* xsink) {
    if (!processReadStderrCheck(xsink)) {
        return nullptr;
    }

    // check size to read
    if (n <= 0)
        return nullptr;

    return readText(m_err_buf, "readStderr", n, 0, xsink);
}

QoreStringNode* ProcessPriv::readStderrTimeout(size_t n, int64 millis, ExceptionSink* xsink) {
    if (!processReadStderrCheck(xsink)) {
        return nullptr;
    }

    // check size to read
    if (n <= 0)
        return nullptr;

    return readText(m_err_buf, "readStderr", n, millis, xsink);
}

QoreStringNode* ProcessPriv::readStdout(size_t n, ExceptionSink* xsink) {
    if (!processReadStdoutCheck(xsink)) {
        return nullptr;
    }

    // check size to read
    if (n <= 0)
        return nullptr;

    return readText(m_out_buf, "readStdout", n, 0, xsink);
}

QoreStringNode* ProcessPriv::readStdoutTimeout(size_t n, int64 millis, ExceptionSink* xsink) {
    if (!processReadStdoutCheck(xsink)) {
        return nullptr;
    }

    // check size to read
    if (n <= 0)
        return nullptr;

    return readText(m_out_buf, "readStdout", n, millis, xsink);
}

BinaryNode* ProcessPriv::readStderrBinary(size_t n, ExceptionSink* xsink) {
    if (!processReadStderrCheck(xsink)) {
        return nullptr;
    }

    // check size to read
    if (n <= 0)
        return nullptr;

    try {
        SimpleRefHolder<BinaryNode> bin(new BinaryNode);
        size_t read = m_err_buf.read(*bin, n);
        if (read)
            return bin.release();
    } catch (const std::exception& ex) {
        xsink->raiseException("PROCESS-READ-ERROR", "%s", ex.what());
    }

    return nullptr;
}

BinaryNode* ProcessPriv::readStderrBinaryTimeout(size_t n, int64 millis, ExceptionSink* xsink) {
    if (!processReadStderrCheck(xsink)) {
        return nullptr;
    }

    // check size to read
    if (n <= 0)
        return nullptr;

    try {
        SimpleRefHolder<BinaryNode> bin(new BinaryNode);
        size_t read = m_err_buf.readTimeout(*bin, n, millis);
        if (read)
            return bin.release();
    } catch (const std::exception& ex) {
        xsink->raiseException("PROCESS-READ-ERROR", "%s", ex.what());
    }

    return nullptr;
}

BinaryNode* ProcessPriv::readStdoutBinary(size_t n, ExceptionSink* xsink) {
    if (!processReadStdoutCheck(xsink)) {
        return nullptr;
    }

    // check size to read
    if (n <= 0)
        return nullptr;

    try {
        SimpleRefHolder<BinaryNode> bin(new BinaryNode);
        size_t read = m_out_buf.read(*bin, n);
        if (read)
            return bin.release();
    } catch (const std::exception& ex) {
        xsink->raiseException("PROCESS-READ-ERROR", "%s", ex.what());
    }

    return nullptr;
}

BinaryNode* ProcessPriv::readStdoutBinaryTimeout(size_t n, int64 millis, ExceptionSink* xsink) {
    if (!processReadStdoutCheck(xsink)) {
        return nullptr;
    }

    // check size to read
    if (n <= 0)
        return nullptr;

    try {
        SimpleRefHolder<BinaryNode> bin(new BinaryNode);
        size_t read = m_out_buf.readTimeout(*bin, n, millis);
        if (read)
            return bin.release();
    } catch (const std::exception& ex) {
        xsink->raiseException("PROCESS-READ-ERROR", "%s", ex.what());
    }

    return nullptr;
}

void ProcessPriv::write(const char* val, size_t n, ExceptionSink* xsink) {
    if (!processWriteStdinCheck(xsink)) {
        return;
    }

    if (!val || !n)
        return;

    AutoLocker al(m_async_write_lck);
    if (m_async_write_stopped) {
        return;
    }

    // write data to internal buffer
    m_in_buf.write(val, n);

    // check if there is async_write operation running
    if (m_async_write_running) {
        return;
    }

    // if there is not, start a new one if data is still pending in m_in_buf
    if (!prepareStdinBuffer()) {
        return;
    }
    boost::asio::async_write(m_in_pipe, m_in_asiobuf, m_on_stdin_complete);
    ++m_async_write_running;
}

void ProcessPriv::closeStdin(bool has_timeout, int64 timeout_ms, ExceptionSink* xsink) {
    if (!processWriteStdinCheck(xsink)) {
        return;
    }

    std::chrono::steady_clock::time_point deadline{};
    const bool bounded = has_timeout && computeSteadyDeadline(timeout_ms, deadline);

    // wait (interruptibly) for any pending async writes to complete
    {
        AutoLocker al(m_async_write_lck);
        while (m_async_write_running > 0 && !m_async_write_stopped) {
            if (isOnAsioThread()) {
                xsink->raiseException("PROCESS-CLOSESTDIN-ERROR",
                    "cannot call Process::closeStdin() from the process's own I/O thread while an async write is "
                    "pending");
                return;
            }
            if (!bounded) {
                if (m_async_write_cond.waitWithInterrupt(m_async_write_lck, xsink) == QORE_COND_RESULT_INTERRUPTED) {
                    return;
                }
            } else {
                auto now = std::chrono::steady_clock::now();
                if (now >= deadline) {
                    xsink->raiseException("PROCESS-CLOSESTDIN-TIMEOUT",
                        "timed out after " QLLD " ms waiting for pending stdin writes to complete", timeout_ms);
                    return;
                }
                int64 remaining_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                    deadline - now + std::chrono::microseconds(999)).count();
                int rc = m_async_write_cond.waitWithInterrupt(m_async_write_lck, remaining_ms, xsink);
                if (rc == QORE_COND_RESULT_INTERRUPTED) {
                    return;
                }
                if (rc == QORE_COND_RESULT_TIMEOUT && m_async_write_running > 0 && !m_async_write_stopped) {
                    xsink->raiseException("PROCESS-CLOSESTDIN-TIMEOUT",
                        "timed out after " QLLD " ms waiting for pending stdin writes to complete", timeout_ms);
                    return;
                }
            }
        }
    }

    // close the stdin pipe
    boost::system::error_code ec;
    m_in_pipe.close(ec);
    if (ec) {
        xsink->raiseException("PROCESS-CLOSESTDIN-ERROR", "failed to close stdin pipe: %s", ec.message().c_str());
    }
}

QoreObject* ProcessPriv::getStdoutStream(ExceptionSink* xsink) {
    if (!processCheck(xsink)) {
        return nullptr;
    }
    int fd = -1;
    {
        std::lock_guard<std::mutex> lock(m_stream_mtx);
        if (!m_out_stream_enabled) {
            xsink->raiseException("PROCESS-STREAM-ERROR",
                "stdout streaming was not enabled; pass 'stdout_stream': True or 'stream': True to Process::constructor()");
            return nullptr;
        }
        if (m_out_stream_fd < 0) {
            xsink->raiseException("PROCESS-STREAM-ERROR", "stdout stream has already been retrieved");
            return nullptr;
        }
        fd = m_out_stream_fd;
        m_out_stream_fd = -1;
    }
    return new QoreObject(QC_PROCESSINPUTSTREAM, getProgram(), new ProcessInputStream(fd));
}

QoreObject* ProcessPriv::getStderrStream(ExceptionSink* xsink) {
    if (!processCheck(xsink)) {
        return nullptr;
    }
    int fd = -1;
    {
        std::lock_guard<std::mutex> lock(m_stream_mtx);
        if (!m_err_stream_enabled) {
            xsink->raiseException("PROCESS-STREAM-ERROR",
                "stderr streaming was not enabled; pass 'stderr_stream': True or 'stream': True to Process::constructor()");
            return nullptr;
        }
        if (m_err_stream_fd < 0) {
            xsink->raiseException("PROCESS-STREAM-ERROR", "stderr stream has already been retrieved");
            return nullptr;
        }
        fd = m_err_stream_fd;
        m_err_stream_fd = -1;
    }
    return new QoreObject(QC_PROCESSINPUTSTREAM, getProgram(), new ProcessInputStream(fd));
}

QoreObject* ProcessPriv::getStdinStream(ExceptionSink* xsink) {
    if (!processCheck(xsink)) {
        return nullptr;
    }
    int fd = -1;
    {
        std::lock_guard<std::mutex> lock(m_stream_mtx);
        if (!m_in_stream_enabled) {
            xsink->raiseException("PROCESS-STREAM-ERROR",
                "stdin streaming was not enabled; pass 'stdin_stream': True or 'stream': True to Process::constructor()");
            return nullptr;
        }
        if (m_in_stream_fd < 0) {
            xsink->raiseException("PROCESS-STREAM-ERROR", "stdin stream has already been retrieved");
            return nullptr;
        }
        fd = m_in_stream_fd;
        m_in_stream_fd = -1;
    }
    return new QoreObject(QC_PROCESSOUTPUTSTREAM, getProgram(), new ProcessOutputStream(fd));
}

#ifdef __linux__
#include <cstring>
#include <inttypes.h>
#include <sys/user.h>

constexpr size_t BUFSIZE = 4096;
constexpr int TIMEOUT_MS = 1000; // 1 second timeout for reading

QoreHashNode* ProcessPriv::getMemorySummaryInfoLinux(int pid, ExceptionSink* xsink) {
    // open memory map for file
    QoreFile f(QCS_USASCII);

    {
        QoreStringMaker str("/proc/%d/statm", pid);
        if (f.open(str.c_str())) {
            xsink->raiseErrnoException("PROCESS-GETMEMORYINFO-ERROR", errno, "could not read process status for "
                "PID %d", pid);
            return nullptr;
        }
    }

    int64 vsz = 0;
    int64 rss = 0;

    QoreString l;
    if (!f.readLine(l)) {
        // format: vsz rss shared text lib data dt
        // find space after vsz
        qore_offset_t pos = l.find(' ');
        assert(pos != -1);
        // find space after rss
        qore_offset_t pos1 = l.find(' ', pos + 1);
        l.terminate(pos1);
        rss = strtoll(l.c_str() + pos + 1, nullptr, 10) * page_size;
        l.terminate(pos);
        vsz = l.toBigInt() * page_size;
    }

    ReferenceHolder<QoreHashNode> rv(new QoreHashNode(hashdeclMemorySummaryInfo, xsink), xsink);

    rv->setKeyValue("vsz", vsz, xsink);
    rv->setKeyValue("rss", rss, xsink);

    {
        // see if this kernel support /proc/PID/smaps_rollup
        QoreStringMaker str("/proc/%d/smaps_rollup", pid);
        if (f.open(str.c_str())) {
            // if not, try to read /proc/PID/smaps
            return getMemorySummaryInfoLinuxSmaps(xsink, pid, f, rv);
        }
    }

    SimpleRefHolder<QoreStringNode> str(new QoreStringNode(QCS_USASCII));
    char buf[BUFSIZE];

    while (true) {
        size_t len = f.read(buf, BUFSIZE, TIMEOUT_MS, xsink);
        if (*xsink) {
            return nullptr;
        }
        if (!len) {
            break;
        }
        str->concat(buf, len);
    }

    if (!str->size()) {
        xsink->raiseException("PROCESS-GETMEMORYINFO-ERROR", "Could not read memory map for PID %d", pid);
        return nullptr;
    }

    ssize_t pos = str->find("Pss:");
    if (pos == -1) {
        xsink->raiseException("PROCESS-GETMEMORYINFO-ERROR", "Could not find PSS in memory map for PID %d", pid);
        return nullptr;
    }
    // get PSS value
    pos += 2; // skip "PSS:"
    char c;
    do {
        ++pos;
        c = (**str)[pos];
        if (!c) {
            xsink->raiseException("PROCESS-GETMEMORYINFO-ERROR", "PSS value missing in memory map for PID %d", pid);
            return nullptr;
        }
    } while (!isdigit(c));

    // read in PSS value
    int64 pss = strtoll(str->c_str() + pos, nullptr, 10) * 1024; // convert to bytes

    rv->setKeyValue("priv", pss, xsink);

    return rv.release();
}

QoreHashNode* ProcessPriv::getMemorySummaryInfoLinuxSmaps(ExceptionSink* xsink, int pid, QoreFile& f,
        ReferenceHolder<QoreHashNode>& rv) {
    {
        QoreStringMaker str("/proc/%d/smaps", pid);
        if (f.open(str.c_str())) {
            xsink->raiseErrnoException("PROCESS-GETMEMORYINFO-ERROR", errno, "could not read virtual shared memory "
                "map '%s' for PID %d", str.c_str(), pid);
            return nullptr;
        }
    }

    int64 priv_size = 0;
    bool need_line = true;

    // FIXME: reading smaps line by line will result in an inconsistnt result; the entire smap needs to be read into
    // a single buffer in one read, but the kernel buffer is not big enough to allow this in many cases, so this
    // version if inherently unreliable in any case
    while (true) {
        QoreString l;
        if (need_line && f.readLine(l)) {
            break;
        }

        // smaps map line format: 0=start-end 1=perms 2=offset 3=device 4=inode 5=pathname
        // ex: 01f1c000-01f3d000 rw-p 00000000 00:00 0                                  [heap]

        // find memory range separator
        qore_offset_t pos = l.find('-');
        assert(pos != -1);

        // find end of memory range
        qore_offset_t pos1 = l.find(' ', pos + 1);
        assert(pos1 != -1);

        int64 segment_size = 0;

        size_t start;
        {
            QoreString num(&l, pos);
            start = strtoll(num.c_str(), nullptr, 16);
        }

        size_t end;
        {
            QoreString num(l.c_str() + pos + 1, pos1 - pos - 1);
            end = strtoll(num.c_str(), nullptr, 16);
        }

        // get end of offset
        pos = l.find(' ', pos1 + 6);
        assert(pos != -1);

        // get end of device
        pos = l.find(' ', pos + 1);
        assert(pos != -1);

        // get end of inode
        pos1 = l.find(' ', ++pos);

        segment_size = (end - start);

        // read in segment attributes
        size_t pss = 0;
        bool eof = false;
        while (true) {
            if (f.readLine(l)) {
                eof = true;
                break;
            }

            if (islower(l[0])) {
                need_line = false;
                break;
            }

            if (segment_size && l.equalPartial("Pss:")) {
                QoreString num(l.c_str() + 4);
                pss = strtoll(num.c_str(), nullptr, 10);
                priv_size += pss * 1024;
                //printd(5, "smaps: segment referenced size: %lld '%s'\n", priv_size, num.c_str());
                continue;
            }

            if (l.equalPartial("VmFlags:")) {
                break;
            }
        }
        if (eof) {
            break;
        }
    }

    rv->setKeyValue("priv", priv_size, xsink);

    return rv.release();
}
#endif

#if defined(__APPLE__) && defined(__MACH__)
#include <libproc.h>

#include <mach/mach_init.h>
#include <mach/mach_host.h>
#include <mach/host_priv.h>
#include <mach/mach_error.h>
#include <mach/mach_traps.h>
#include <mach/mach_vm.h>
#include <mach/mach_port.h>
#include <mach/vm_region.h>
#include <mach/vm_page_size.h>
#include <mach/task.h>
#include <mach/task_info.h>

QoreHashNode* ProcessPriv::getMemorySummaryInfoDarwin(int pid, ExceptionSink* xsink) {
    // we use proc_taskinfo() to get VSZ and RSS, but only PRIV is interesting for us
    struct proc_taskinfo taskinfo;

    errno = 0;
    int rc = proc_pidinfo(pid, PROC_PIDTASKINFO, 0, &taskinfo, sizeof(taskinfo));
    if (rc <= 0) {
        // a zombie, which proc_pidinfo() refuses, has no memory, as on Linux (qoretechnologies/qore#8976)
        if (errno == ESRCH && darwin_is_zombie(pid)) {
            ReferenceHolder<QoreHashNode> rv(new QoreHashNode(hashdeclMemorySummaryInfo, xsink), xsink);
            rv->setKeyValue("vsz", (int64)0, xsink);
            rv->setKeyValue("rss", (int64)0, xsink);
            rv->setKeyValue("priv", (int64)0, xsink);
            return rv.release();
        }
        xsink->raiseException("PROCESS-GETMEMORYINFO-ERROR", "proc_pidinfo() returned %d", rc);
        return nullptr;
    }

    //printd(5, "proc_pidinfo() rc %d vsz: " QLLD " rss: " QLLD "\n", rc, taskinfo.pti_virtual_size,
    //    taskinfo.pti_resident_size);

    ReferenceHolder<QoreHashNode> rv(new QoreHashNode(hashdeclMemorySummaryInfo, xsink), xsink);

    rv->setKeyValue("vsz", taskinfo.pti_virtual_size, xsink);
    rv->setKeyValue("rss", taskinfo.pti_resident_size, xsink);

    // NOTE: task_for_pid() requires special permissions to get a task port for any task except
    // the current PID; root can do it, or the process can have a special entitlement that allows
    // any task to be acquired.  The entitlement required for this is: com.apple.system-task-ports
    // (ex: codesign -d --entitlements - /usr/bin/vmmap)
    mach_port_t task;
    // do not free the port allocated here
    kern_return_t kr = task_for_pid(mach_task_self(), pid, &task);
    if (kr != KERN_SUCCESS) {
        xsink->raiseException("PROCESS-GETMEMORYINFO-ERROR", "task_for_pid() returned %d: %s", (int)kr,
            mach_error_string(kr));
        return nullptr;
    }

    size_t priv_size = 0;
    mach_vm_address_t addr = 0;

    while (true) {
        // this approach of determining private memory per process is taken from the Darwin top sources:
        // https://opensource.apple.com/source/top/top-111.1.1/
        vm_region_top_info_data_t info;
        mach_msg_type_number_t count = VM_REGION_TOP_INFO_COUNT;
        mach_vm_size_t vmsize = 0;
        memory_object_name_t object_name;

        kr = mach_vm_region(task, &addr, &vmsize, VM_REGION_TOP_INFO,
            (vm_region_info_t)&info, &count, &object_name);
        if (kr == KERN_INVALID_ADDRESS)
            break;
        if (kr != KERN_SUCCESS) {
            xsink->raiseException("PROCESS-GETMEMORYINFO-ERROR", "mach_vm_region() returned %d: %s", (int)kr,
                mach_error_string(kr));
            return nullptr;
        }
        //printd(0, "addr: %p size: %ld share_mode: %d\n", addr, vmsize, info.share_mode);
        // should not happen
        if (!vmsize) {
            xsink->raiseException("PROCESS-GETMEMORYINFO-ERROR", "mach_vm_region() returned vmsize 0");
            return nullptr;
        }

        if (info.share_mode == SM_COW && info.ref_count == 1) {
            // Treat single reference SM_COW as SM_PRIVATE
            info.share_mode = SM_PRIVATE;
        }

        switch (info.share_mode) {
            case SM_LARGE_PAGE:
                // Treat SM_LARGE_PAGE the same as SM_PRIVATE
                // since they are not shareable and are wired.
            case SM_PRIVATE:
                priv_size += vmsize;
                break;

            // Darwin's top has a more complicated method of processing SM_COW
            // but we are not interested in kernel processes etc
            case SM_COW:
                priv_size += info.private_pages_resident * vm_kernel_page_size;
                break;
        }

        addr = addr + vmsize;
        if (!addr)
            break;
    }

    rv->setKeyValue("priv", priv_size, xsink);

    return rv.release();
}

#endif

#ifdef __sun__
#include <libproc.h>
#include <procfs.h>
QoreHashNode* ProcessPriv::getMemorySummaryInfoSolaris(int pid, ExceptionSink* xsink) {
    psinfo_t psp;
    prmap_t prp;
    size_t vsz, rss;
    size_t priv_size = 0;
    ssize_t read_ret;
    int prmap_fd;

    if (proc_get_psinfo(pid, &psp) == -1) {
        xsink->raiseException("PROCESS-GETMEMORYINFO-ERROR", "proc_get_psinfo could not read process status for "
            "PID %d", pid);
        return nullptr;
    }

    QoreStringMaker prmap_path("/proc/%d/map", pid);
    if (check_sandbox_read(prmap_path.c_str(), xsink)) {
        return nullptr;
    }
    prmap_fd = open(prmap_path.c_str(), O_RDONLY);
    if (prmap_fd == -1) {
        xsink->raiseErrnoException("PROCESS-GETMEMORYINFO-ERROR", errno, "could not open virtual shared memory "
            "map '%s' for PID %d", prmap_path.c_str(), pid);
        return nullptr;
    }

    while ((read_ret = read(prmap_fd, &prp, sizeof(prp))) == sizeof(prp)) {
        if ((prp.pr_mflags & MA_SHARED) == 0) {
            priv_size += prp.pr_size;
        }
    }

    switch (read_ret) {
        case 0:
            break;
        case -1:
            xsink->raiseErrnoException("PROCESS-GETMEMORYINFO-ERROR", errno, "could not read virtual shared memory "
                "map '%s' for PID %d", prmap_path.c_str(), pid);
            close(prmap_fd);
            return nullptr;
            break;
        default:
            xsink->raiseException("PROCESS-GETMEMORYINFO-ERROR", "failed to read a prmap structure from '%s' for "
                "PID %d, only read %d bytes\n", prmap_path.c_str(), pid, read_ret);
            close(prmap_fd);
            return nullptr;
    }

    close(prmap_fd);

    vsz = psp.pr_size * 1024;
    rss = psp.pr_rssize * 1024;

    ReferenceHolder<QoreHashNode> rv(new QoreHashNode(hashdeclMemorySummaryInfo, xsink), xsink);

    rv->setKeyValue("vsz", vsz, xsink);
    rv->setKeyValue("rss", rss, xsink);
    rv->setKeyValue("priv", priv_size, xsink);

    return rv.release();
}
#endif

QoreHashNode* ProcessPriv::getMemorySummaryInfo(int pid, ExceptionSink* xsink) {
#ifdef __linux__
    return getMemorySummaryInfoLinux(pid, xsink);
#elif defined(__APPLE__) && defined(__MACH__)
    return getMemorySummaryInfoDarwin(pid, xsink);
#elif defined(__sun__)
    return getMemorySummaryInfoSolaris(pid, xsink);
#else
    xsink->raiseException("PROCESS-GETMEMORYINFO-UNSUPPORTED-ERROR", "this call is not supported on this platform");
    return nullptr;
#endif
}

#if defined(__linux__)
#include <cstdio>

//! Returns true if the process is a child of this one that has ended, or if no process has the PID any more
/** Used where /proc/<pid>/stat cannot be read; the end of the child is not collected here
*/
static bool is_ended_child(int pid) {
    siginfo_t info;
    memset(&info, 0, sizeof(info));
    int rc;
    while ((rc = waitid(P_PID, static_cast<id_t>(pid), &info, WEXITED | WNOHANG | WNOWAIT)) == -1
        && errno == EINTR) {
    }
    if (rc) {
        // not a child, or another thread has collected its end since the caller found the PID
        return !pid_exists(pid);
    }
    return info.si_pid == pid;
}

//! Check if a process has exited by reading /proc/<pid>/stat
/** @return true for a zombie, dead task, or PID that disappeared during inspection;
    false if its state cannot be established (if /proc is unavailable or may not be read, only the state of a child of
    this process is known)
*/
static bool hasExited(int pid) {
    char path[32];
    snprintf(path, sizeof(path), "/proc/%d/stat", pid);

    // a process that a sandbox does not allow to be inspected is not reported as a zombie unless it is a child of this
    // process, whose end this process is told without the file
    if (!sandbox_allows_read(path)) {
        return is_ended_child(pid);
    }
    FILE* f = fopen(path, "r");
    if (!f) {
        if ((errno == ENOENT || errno == ESRCH) && kill(pid, 0) == -1 && errno == ESRCH) {
            // Another waiter can claim the zombie before unhashing its PID.
            // Recheck the PID: a missing /proc mount alone does not prove exit.
            return true;
        }
        return is_ended_child(pid);
    }

    char buf[512];
    errno = 0;
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    int read_error = errno;
    fclose(f);

    if (!n) {
        if (read_error == ENOENT || read_error == ESRCH) {
            return kill(pid, 0) == -1 && errno == ESRCH;
        }
        return false;
    }
    buf[n] = '\0';

    // Parse /proc/PID/stat: "pid (comm) state ..."
    // comm can contain spaces and parentheses, so find the LAST ')'
    const char* end_paren = strrchr(buf, ')');
    if (!end_paren || end_paren[1] != ' ') {
        return false;
    }

    // State character is right after ") "
    return end_paren[2] == 'Z' || end_paren[2] == 'X';
}

#elif defined(__APPLE__) && defined(__MACH__)
#include <sys/sysctl.h>

//! Check if a process is a zombie via sysctl (macOS/Darwin)
static bool hasExited(int pid) {
    return darwin_is_zombie(pid);
}

#elif defined(__FreeBSD__) || defined(__DragonFly__)
#include <sys/sysctl.h>
#include <sys/user.h>

//! Check if a process is a zombie via sysctl (FreeBSD/DragonFlyBSD)
static bool hasExited(int pid) {
    struct kinfo_proc kp;
    size_t len = sizeof(kp);
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, pid};
    if (sysctl(mib, 4, &kp, &len, nullptr, 0) == -1 || len == 0) {
        return false;
    }
    return kp.ki_stat == SZOMB;
}

#elif defined(__NetBSD__)
#include <sys/sysctl.h>

//! Check if a process is a zombie via sysctl (NetBSD)
static bool hasExited(int pid) {
    struct kinfo_proc2 kp;
    size_t len = sizeof(kp);
    int mib[6] = {CTL_KERN, KERN_PROC2, KERN_PROC_PID, pid, (int)sizeof(kp), 1};
    if (sysctl(mib, 6, &kp, &len, nullptr, 0) == -1 || len == 0) {
        return false;
    }
    return kp.p_stat == SZOMB;
}

#elif defined(__OpenBSD__)
#include <sys/sysctl.h>

//! Check if a process is a zombie via sysctl (OpenBSD)
static bool hasExited(int pid) {
    struct kinfo_proc kp;
    size_t len = sizeof(kp);
    int mib[6] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, pid, (int)sizeof(kp), 1};
    if (sysctl(mib, 6, &kp, &len, nullptr, 0) == -1 || len == 0) {
        return false;
    }
    return kp.p_stat == SZOMB;
}
#endif

bool ProcessPriv::checkAttachedPidLocked(int pid, ExceptionSink* xsink) {
    bool rc = checkPid(pid, xsink);
    if (!rc && !*xsink && killed_not_child) {
        // the process killed by terminate(), which is not a child of this process, has ended: this is recorded, so
        // that a process that takes its PID later is not taken for it
        killed_ended = true;
        if (signal_fd == -1) {
            // without a process descriptor, it is not signaled by its PID any more
            setReaped();
        }
    }
    return rc;
}

bool ProcessPriv::checkPid(int pid, ExceptionSink* xsink) {
#ifdef HAVE_KILL
    // CRITICAL: Validate PID before calling kill()
    // pid <= 0 has special meanings to kill() and must be rejected
    if (pid <= 0) {
        xsink->raiseException("PROCESS-CHECKPID-ERROR",
            "cannot check invalid PID: PID must be positive (got %d)", pid);
        return false;
    }
    // a process of another user, which kill() may not signal (EPERM), runs too
    if (!pid_exists(pid)) {
        return false;
    }
#if defined(__linux__) || (defined(__APPLE__) && defined(__MACH__)) || defined(__FreeBSD__) \
    || defined(__DragonFly__) || defined(__NetBSD__) || defined(__OpenBSD__)
    // kill(pid, 0) returns success for zombie processes because the PID still exists
    // in the process table; check the process state for zombie status
    if (hasExited(pid)) {
        return false;
    }
#endif
    return true;
#else
    xsink->raiseException("PROCESS-CHECKPID-UNSUPPORTED-ERROR", "this call is not supported on this platform");
    return false;
#endif
}

#ifdef HAVE_KILL
#include <unistd.h>
#include <sys/wait.h>

// 250ms poll interval when waiting for a process to terminate
#define WAIT_POLL_US 250000
#endif

void ProcessPriv::terminate(int pid, ExceptionSink* xsink) {
#ifdef HAVE_KILL
    // CRITICAL: Validate PID before calling kill()
    // If pid <= 0, kill() has special meanings:
    //   pid = -1: kill ALL processes we can signal (CATASTROPHIC!)
    //   pid = 0: kill all processes in our process group
    //   pid < -1: kill all processes in process group |pid|
    if (pid <= 0) {
        xsink->raiseException("PROCESS-TERMINATE-ERROR",
            "cannot terminate invalid process: PID must be positive (got %d); "
            "non-positive PIDs have special meanings to kill()", pid);
        return;
    }
    // ESRCH: no live process has the PID, or, on macOS, a process that is exiting but is not a zombie yet (kill()
    // finds the process with proc_find(), which skips exiting processes); such a child of this process is collected
    // by the wait below, and the PID is reported as invalid only if it is not one of a child
    // (qoretechnologies/qore#7969)
    bool not_found = false;
    if (kill(pid, SIGKILL)) {
        switch (errno) {
            case EPERM:
                xsink->raiseException("PROCESS-TERMINATE-ERROR", "insufficient permissions to terminate PID %d", pid);
                break;
            case ESRCH:
                not_found = true;
                break;
            default:
                xsink->raiseErrnoException("PROCESS-INVALID-PID", errno, "no process with PID %d can be found", pid);
                break;
        }
    }
    // now we call waitpid in case the program killed was a child process
    // in case not, errors are ignored here
    int status;
    int res;
    while ((res = ::waitpid(pid, &status, 0)) == -1 && errno == EINTR) {
    }
    if (not_found && res != pid) {
        xsink->raiseErrnoException("PROCESS-INVALID-PID", ESRCH, "no process with PID %d can be found", pid);
    }
#else
    xsink->raiseException("PROCESS-TERMINATE-UNSUPPORTED-ERROR", "this call is not supported on this platform");
#endif
}

void ProcessPriv::waitForTermination(int pid, ExceptionSink* xsink) {
#ifdef HAVE_KILL
    // CRITICAL: Validate PID before calling kill()
    // pid <= 0 has special meanings to kill() and must be rejected
    if (pid <= 0) {
        xsink->raiseException("PROCESS-WAITFORTERMINATION-ERROR",
            "cannot wait for invalid PID: PID must be positive (got %d)", pid);
        return;
    }
    while (true) {
        // check for interrupt during poll wait
        if (qore_check_cancel(xsink, "Process::waitForTermination")) {
            return;
        }
        // a process of another user, which kill() may not signal (EPERM), has not terminated
        if (!pid_exists(pid)) {
            break;
        }
#if defined(__linux__) || (defined(__APPLE__) && defined(__MACH__)) || defined(__FreeBSD__) \
    || defined(__DragonFly__) || defined(__NetBSD__) || defined(__OpenBSD__)
        // kill(pid, 0) returns success for zombie processes; check process state
        if (hasExited(pid)) {
            break;
        }
#endif
        usleep(WAIT_POLL_US);
    }
#else
    xsink->raiseException("PROCESS-WAITFORTERMINATION-UNSUPPORTED-ERROR", "this call is not supported on this "
        "platform");
#endif
}

#if defined(__linux__)
#include <sys/stat.h>

int64 ProcessPriv::getDescriptorCount(ExceptionSink* xsink, int pid) {
    // NOTE from https://docs.kernel.org/filesystems/proc.html
    // "The number of open files for the process is stored in ‘size’ member of stat() output for /proc/<pid>/fd for
    // fast access"
    QoreStringMaker dir("/proc/%d/fd", pid);
    if (check_sandbox_read(dir.c_str(), xsink)) {
        return -1;
    }
    struct stat statbuf;
    int rc = stat(dir.c_str(), &statbuf);
    if (rc < 0) {
        xsink->raiseErrnoException("PROCESS-GETDESCRIPTORCOUNT-ERROR", errno, "could not read file descriptor count "
            "for PID %d", pid);
        return -1;
    }
    return statbuf.st_size;
}
#endif

#if defined(__APPLE__) && defined(__MACH__)
#include <libproc.h>

int64 ProcessPriv::getDescriptorCount(ExceptionSink* xsink, int pid) {
    int count;
    while (true) {
        errno = 0;
        int bufsize = proc_pidinfo(pid, PROC_PIDLISTFDS, 0, nullptr, 0);
        if (bufsize <= 0) {
            int err = errno;
            // a zombie, which proc_pidinfo() refuses, has no descriptors, as on Linux (qoretechnologies/qore#8976)
            if (err == ESRCH && darwin_is_zombie(pid)) {
                return 0;
            }
            xsink->raiseErrnoException("PROCESS-GETDESCRIPTORCOUNT-ERROR", err, "could not read file descriptor "
                "count for PID %d", pid);
            return -1;
        }
        // we have the max allocated size, now we need to find the actual number of descriptors by making a real call
        void* buf = malloc(bufsize);
        if (!buf) {
            xsink->raiseException("PROCESS-GETDESCRIPTORCOUNT-ERROR", "could not allocate memory for file descriptor "
                "buffer for PID %d", pid);
            return -1;
        }
        ON_BLOCK_EXIT(free, buf);
        errno = 0;
        count = proc_pidinfo(pid, PROC_PIDLISTFDS, 0, buf, bufsize);
        if (count <= 0) {
            int err = errno;
            // the process has ended meanwhile
            if (err == ESRCH && darwin_is_zombie(pid)) {
                return 0;
            }
            xsink->raiseErrnoException("PROCESS-GETDESCRIPTORCOUNT-ERROR", err, "could not read file descriptor "
                "count for PID %d", pid);
            return -1;
        }
        if (count > bufsize) {
            printd(0, "ProcessPriv::getDescriptorCount() count %d > bufsize %d for PID %d; retrying\n", count,
                bufsize, pid);
            continue;
        }
        break;
    }

    return count / sizeof(proc_fdinfo);
}
#endif

#if !defined(__linux__) && (!defined(__APPLE__) || !defined(__MACH__))
int64 ProcessPriv::getDescriptorCount(ExceptionSink* xsink, int pid) {
    xsink->raiseException("PROCESS-GETDESCRIPTORCOUNT-UNSUPPORTED-ERROR", "this call is not supported on this "
        "platform");
    return -1;
}
#endif

#include <sys/resource.h>

static QoreHashNode* rusageToHash(const struct rusage& ru, ExceptionSink* xsink) {
    ReferenceHolder<QoreHashNode> rv(new QoreHashNode(hashdeclResourceUsageInfo, xsink), xsink);

    // Convert timeval to float seconds
    double user_time = ru.ru_utime.tv_sec + (ru.ru_utime.tv_usec / 1000000.0);
    double system_time = ru.ru_stime.tv_sec + (ru.ru_stime.tv_usec / 1000000.0);

    rv->setKeyValue("user_time", user_time, xsink);
    rv->setKeyValue("system_time", system_time, xsink);

    // On Linux, ru_maxrss is in kilobytes; on macOS it's in bytes
#if defined(__APPLE__) && defined(__MACH__)
    rv->setKeyValue("max_rss", (int64)ru.ru_maxrss, xsink);
#else
    rv->setKeyValue("max_rss", (int64)ru.ru_maxrss * 1024, xsink);
#endif

    rv->setKeyValue("shared_size", (int64)ru.ru_ixrss, xsink);
    rv->setKeyValue("unshared_data_size", (int64)ru.ru_idrss, xsink);
    rv->setKeyValue("unshared_stack_size", (int64)ru.ru_isrss, xsink);
    rv->setKeyValue("minor_faults", (int64)ru.ru_minflt, xsink);
    rv->setKeyValue("major_faults", (int64)ru.ru_majflt, xsink);
    rv->setKeyValue("swaps", (int64)ru.ru_nswap, xsink);
    rv->setKeyValue("block_input", (int64)ru.ru_inblock, xsink);
    rv->setKeyValue("block_output", (int64)ru.ru_oublock, xsink);
    rv->setKeyValue("messages_sent", (int64)ru.ru_msgsnd, xsink);
    rv->setKeyValue("messages_received", (int64)ru.ru_msgrcv, xsink);
    rv->setKeyValue("signals_received", (int64)ru.ru_nsignals, xsink);
    rv->setKeyValue("voluntary_context_switches", (int64)ru.ru_nvcsw, xsink);
    rv->setKeyValue("involuntary_context_switches", (int64)ru.ru_nivcsw, xsink);

    return rv.release();
}

QoreHashNode* ProcessPriv::getResourceUsage(ExceptionSink* xsink) {
    if (!processCheck(xsink)) {
        return nullptr;
    }

    // For child processes, use RUSAGE_CHILDREN
    struct rusage ru;
    if (getrusage(RUSAGE_CHILDREN, &ru) == -1) {
        xsink->raiseErrnoException("PROCESS-GETRESOURCEUSAGE-ERROR", errno, "getrusage() failed");
        return nullptr;
    }

    return rusageToHash(ru, xsink);
}

QoreHashNode* ProcessPriv::getResourceUsage(int pid, ExceptionSink* xsink) {
    // For a specific PID, we can only get resource usage if:
    // 1. It's the current process (use RUSAGE_SELF)
    // 2. It's our child (use RUSAGE_CHILDREN)
    // 3. On Linux, we can read /proc/PID/stat

    if (pid == getpid()) {
        struct rusage ru;
        if (getrusage(RUSAGE_SELF, &ru) == -1) {
            xsink->raiseErrnoException("PROCESS-GETRESOURCEUSAGE-ERROR", errno, "getrusage() failed");
            return nullptr;
        }
        return rusageToHash(ru, xsink);
    }

#ifdef __linux__
    // On Linux, we can read from /proc/PID/stat
    QoreStringMaker path("/proc/%d/stat", pid);
    QoreFile f;
    if (f.open(path.c_str())) {
        xsink->raiseException("PROCESS-GETRESOURCEUSAGE-ERROR", "cannot open %s: %s", path.c_str(), strerror(errno));
        return nullptr;
    }

    QoreStringNodeHolder content(f.read(-1, -1, xsink));
    if (*xsink) {
        return nullptr;
    }

    // Parse /proc/PID/stat - fields are space-separated
    // We need: utime (14), stime (15), rss (24), minflt (10), majflt (12)
    // Field numbering starts at 1
    const char* p = content->c_str();

    // Skip past the command name (in parentheses) since it may contain spaces
    const char* start = strchr(p, '(');
    const char* end = strrchr(p, ')');
    if (!start || !end) {
        xsink->raiseException("PROCESS-GETRESOURCEUSAGE-ERROR", "cannot parse /proc/%d/stat", pid);
        return nullptr;
    }
    p = end + 2;  // Skip ") "

    // Parse remaining fields (starting at field 3)
    int64 utime = 0, stime = 0, minflt = 0, majflt = 0, rss = 0;
    int field = 3;
    while (*p) {
        // Skip whitespace
        while (*p == ' ') p++;
        if (!*p) break;

        // Read field value
        char* endptr;
        long long val = strtoll(p, &endptr, 10);

        switch (field) {
            case 10: minflt = val; break;  // minflt
            case 12: majflt = val; break;  // majflt
            case 14: utime = val; break;   // utime (clock ticks)
            case 15: stime = val; break;   // stime (clock ticks)
            case 24: rss = val; break;     // rss (pages)
        }

        // Move to next field
        p = endptr;
        field++;
        if (field > 24) break;
    }

    // Convert clock ticks to seconds
    long ticks_per_sec = sysconf(_SC_CLK_TCK);
    long page_size = sysconf(_SC_PAGESIZE);

    ReferenceHolder<QoreHashNode> rv(new QoreHashNode(hashdeclResourceUsageInfo, xsink), xsink);
    rv->setKeyValue("user_time", (double)utime / ticks_per_sec, xsink);
    rv->setKeyValue("system_time", (double)stime / ticks_per_sec, xsink);
    rv->setKeyValue("max_rss", rss * static_cast<int64>(page_size), xsink);
    rv->setKeyValue("shared_size", (int64)0, xsink);
    rv->setKeyValue("unshared_data_size", (int64)0, xsink);
    rv->setKeyValue("unshared_stack_size", (int64)0, xsink);
    rv->setKeyValue("minor_faults", minflt, xsink);
    rv->setKeyValue("major_faults", majflt, xsink);
    rv->setKeyValue("swaps", (int64)0, xsink);
    rv->setKeyValue("block_input", (int64)0, xsink);
    rv->setKeyValue("block_output", (int64)0, xsink);
    rv->setKeyValue("messages_sent", (int64)0, xsink);
    rv->setKeyValue("messages_received", (int64)0, xsink);
    rv->setKeyValue("signals_received", (int64)0, xsink);
    rv->setKeyValue("voluntary_context_switches", (int64)0, xsink);
    rv->setKeyValue("involuntary_context_switches", (int64)0, xsink);

    return rv.release();
#else
    xsink->raiseException("PROCESS-GETRESOURCEUSAGE-UNSUPPORTED-ERROR",
        "getting resource usage for arbitrary PIDs is only supported on Linux");
    return nullptr;
#endif
}

QoreListNode* ProcessPriv::getChildPids(ExceptionSink* xsink) {
    if (!processCheck(xsink)) {
        return nullptr;
    }

    int dpid = detached_pid.load(std::memory_order_acquire);
    int pid = dpid ? dpid : m_process->id();
    return getChildPids(pid, xsink);
}

#ifdef __linux__
//! Adds the children of every thread of a process to a list (qoretechnologies/qore#8985)
/** The kernel lists a child in the \c children file of the thread that started it (/proc/PID/task/TID/children), so
    the file of the main thread alone leaves out the children that other threads started.  A child whose thread ends
    while the files are read is given to another thread of the process, and could be read twice: it is added once.

    @return 1 if the children were read, 0 if no \c children file can be read (a kernel without
    CONFIG_PROC_CHILDREN, or the process has ended): the caller then scans the stat files of all processes; -1 if an exception was
    raised
*/
static int linux_read_task_children(int pid, QoreListNode* rv, ExceptionSink* xsink) {
    QoreStringMaker task_path("/proc/%d/task", pid);
    if (check_sandbox_read(task_path.c_str(), xsink)) {
        return -1;
    }
    DIR* task_dir = opendir(task_path.c_str());
    if (!task_dir) {
        return 0;
    }
    ON_BLOCK_EXIT([task_dir] () {
        closedir(task_dir);
    });
    std::unordered_set<long> seen;
    bool read = false;
    struct dirent* entry;
    while ((entry = readdir(task_dir)) != nullptr) {
        char* endptr;
        long tid = strtol(entry->d_name, &endptr, 10);
        if (*endptr != '\0' || tid <= 0) {
            continue;
        }
        QoreStringMaker children_path("/proc/%d/task/%ld/children", pid, tid);
        QoreFile f;
        if (f.open(children_path.c_str())) {
            // the thread has ended, or the kernel has no children files
            continue;
        }
        QoreStringNodeHolder content(f.read(-1, -1, xsink));
        if (*xsink) {
            return -1;
        }
        read = true;
        if (!content || !content->size()) {
            continue;
        }
        const char* p = content->c_str();
        while (*p) {
            while (*p == ' ' || *p == '\t' || *p == '\n') {
                ++p;
            }
            if (!*p) {
                break;
            }
            long child = strtol(p, &endptr, 10);
            if (endptr == p) {
                break;
            }
            if (seen.insert(child).second) {
                rv->push(child, xsink);
            }
            p = endptr;
        }
    }
    return read ? 1 : 0;
}
#endif

QoreListNode* ProcessPriv::getChildPids(int pid, ExceptionSink* xsink) {
    // Safety check: never allow getting children of PID 1 (init) or invalid PIDs
    // This prevents accidentally killing system processes
    if (pid <= 1) {
        xsink->raiseException("PROCESS-GETCHILDPIDS-ERROR",
            "refusing to get children of PID %d (must be > 1)", pid);
        return nullptr;
    }

#ifdef __linux__
    // On Linux, read the children of every thread of the process (/proc/PID/task/TID/children, kernel 3.5+), or parse
    // all /proc/*/stat files looking for the parent PID
    ReferenceHolder<QoreListNode> rv(new QoreListNode(bigIntTypeInfo), xsink);

    int task_rc = linux_read_task_children(pid, *rv, xsink);
    if (task_rc < 0) {
        return nullptr;
    }
    if (!task_rc) {
        // Fallback: scan all /proc/*/stat files
        if (check_sandbox_read("/proc", xsink)) {
            return nullptr;
        }
        DIR* procdir = opendir("/proc");
        if (!procdir) {
            xsink->raiseErrnoException("PROCESS-GETCHILDPIDS-ERROR", errno, "cannot open /proc");
            return nullptr;
        }

        struct dirent* entry;
        unsigned count = 0;
        while ((entry = readdir(procdir)) != nullptr) {
            // there is one entry for each process in the system
            if (!(++count % 100) && qore_check_cancel(xsink, "Process::getChildPids")) {
                closedir(procdir);
                return nullptr;
            }
            // Check if entry is a number (PID)
            char* endptr;
            long entryPid = strtol(entry->d_name, &endptr, 10);
            if (*endptr != '\0' || entryPid <= 0) {
                continue;
            }

            // Read /proc/PID/stat
            QoreStringMaker statPath("/proc/%ld/stat", entryPid);
            QoreFile statFile;
            if (statFile.open(statPath.c_str()) != 0) {
                continue;
            }

            QoreStringNodeHolder statContent(statFile.read(-1, -1, xsink));
            if (*xsink) {
                xsink->clear();  // Ignore errors reading individual stat files
                continue;
            }

            // Safety check for null or empty content
            if (!statContent || !statContent->size()) {
                continue;
            }

            // Parse stat file to get PPID (field 4)
            const char* p = statContent->c_str();
            const char* end = strrchr(p, ')');
            if (!end) continue;
            p = end + 2;  // Skip ") "

            // Skip state (field 3)
            while (*p == ' ') p++;
            while (*p && *p != ' ') p++;
            while (*p == ' ') p++;

            // Read PPID (field 4)
            long ppid = strtol(p, &endptr, 10);
            if (ppid == pid) {
                rv->push(entryPid, xsink);
            }
        }
        closedir(procdir);
    }

    return rv.release();
#elif defined(__APPLE__) && defined(__MACH__)
    // On macOS, use libproc to get child PIDs
    ReferenceHolder<QoreListNode> rv(new QoreListNode(bigIntTypeInfo), xsink);

    // Get list of all PIDs
    int numPids = proc_listpids(PROC_ALL_PIDS, 0, nullptr, 0);
    if (numPids <= 0) {
        return rv.release();  // Return empty list
    }

    std::vector<pid_t> pids(numPids);
    numPids = proc_listpids(PROC_ALL_PIDS, 0, pids.data(), numPids * sizeof(pid_t));
    numPids /= sizeof(pid_t);

    for (int i = 0; i < numPids; i++) {
        struct proc_bsdinfo info;
        errno = 0;
        int size = proc_pidinfo(pids[i], PROC_PIDTBSDINFO, 0, &info, sizeof(info));
        if (size == sizeof(info)) {
            if (static_cast<pid_t>(info.pbi_ppid) == pid) {
                rv->push((int64)pids[i], xsink);
            }
            continue;
        }
        // proc_pidinfo() refuses a zombie and an exiting process with ESRCH, and a process of another user with
        // EPERM; a child that has ended and has not been reaped, and a child of another user, are listed, as on Linux
        // (qoretechnologies/qore#8976, qoretechnologies/qore#8980)
        struct kinfo_proc kp;
        if (darwin_bsdinfo_refused(errno) && darwin_read_kinfo(pids[i], kp) > 0 && kp.kp_eproc.e_ppid == pid) {
            rv->push((int64)pids[i], xsink);
        }
    }

    return rv.release();
#else
    xsink->raiseException("PROCESS-GETCHILDPIDS-UNSUPPORTED-ERROR",
        "getting child PIDs is not supported on this platform");
    return nullptr;
#endif
}

#if defined(__linux__) || (defined(__APPLE__) && defined(__MACH__))
#define HAVE_PROCESS_TREE_SCAN 1

//! A process of the tree that terminateTree() ends, with the parent it was found under
struct process_tree_member {
    pid_t pid;
    pid_t ppid;
    //! a descriptor for the process (a pidfd on Linux), or -1
    int fd;
    //! the start time of the process when it was found (not set for the process itself, the first member)
    process_tree_start start;
    //! true if the process is not waited for: it was continued instead of killed, as its parent changed, or it may
    //! not be signaled (see process_tree_end())
    bool continued;
    //! true if the process may not be signaled: its SIGSTOP failed with EPERM when it was found, and it runs
    //! (qoretechnologies/qore#8983)
    bool refused;
};

//! Reads the parent of every process in the system
/** @param parents set to a map of the PIDs of all processes to their parents

    @return 0 for OK, -1 if an exception was raised
*/
static int process_tree_read_parents(std::unordered_map<pid_t, pid_t>& parents, ExceptionSink* xsink) {
    parents.clear();
#ifdef __linux__
    if (check_sandbox_read("/proc", xsink)) {
        return -1;
    }
    DIR* procdir = opendir("/proc");
    if (!procdir) {
        xsink->raiseErrnoException("PROCESS-TERMINATE-ERROR", errno, "cannot open /proc");
        return -1;
    }
    ON_BLOCK_EXIT(closedir, procdir);
    struct dirent* entry;
    unsigned count = 0;
    while ((entry = readdir(procdir)) != nullptr) {
        // there is one entry for each process in the system
        if (!(++count % 100) && qore_check_cancel(xsink, "Process::terminateTree")) {
            return -1;
        }
        char* endptr;
        long pid = strtol(entry->d_name, &endptr, 10);
        if (*endptr || pid <= 0) {
            continue;
        }
        char path[32];
        snprintf(path, sizeof(path), "/proc/%ld/stat", pid);
        int fd = ::open(path, O_RDONLY | O_CLOEXEC);
        if (fd == -1) {
            // the process ended
            continue;
        }
        char buf[512];
        ssize_t n = ::read(fd, buf, sizeof(buf) - 1);
        ::close(fd);
        if (n <= 0) {
            continue;
        }
        buf[n] = '\0';
        // the command name can contain any character; the fields after it follow the last ')'
        const char* p = strrchr(buf, ')');
        if (!p) {
            continue;
        }
        // ") <state> <ppid>"
        ++p;
        while (*p == ' ') {
            ++p;
        }
        while (*p && *p != ' ') {
            ++p;
        }
        long ppid = strtol(p, &endptr, 10);
        if (endptr == p) {
            continue;
        }
        parents[static_cast<pid_t>(pid)] = static_cast<pid_t>(ppid);
    }
#else
    int size = proc_listpids(PROC_ALL_PIDS, 0, nullptr, 0);
    if (size <= 0) {
        xsink->raiseErrnoException("PROCESS-TERMINATE-ERROR", errno, "cannot list the processes of the system");
        return -1;
    }
    // room for processes started meanwhile
    std::vector<pid_t> pids(size / sizeof(pid_t) + 64);
    size = proc_listpids(PROC_ALL_PIDS, 0, pids.data(), static_cast<int>(pids.size() * sizeof(pid_t)));
    if (size <= 0) {
        xsink->raiseErrnoException("PROCESS-TERMINATE-ERROR", errno, "cannot list the processes of the system");
        return -1;
    }
    int num = size / static_cast<int>(sizeof(pid_t));
    for (int i = 0; i < num; ++i) {
        if (!(i % 100) && qore_check_cancel(xsink, "Process::terminateTree")) {
            return -1;
        }
        if (pids[i] <= 0) {
            continue;
        }
        struct proc_bsdinfo info;
        errno = 0;
        if (proc_pidinfo(pids[i], PROC_PIDTBSDINFO, 0, &info, sizeof(info)) == sizeof(info)) {
            parents[pids[i]] = static_cast<pid_t>(info.pbi_ppid);
        } else {
            // proc_pidinfo() fails with ESRCH for a zombie and an exiting process, which sysctl() still reports
            // (qoretechnologies/qore#8976); a process of another user (EPERM) is left out, as before, unlike on
            // Linux: the watch of its end with the kqueue (see process_tree_exit_watch) has not been checked for it
            struct kinfo_proc kp;
            if (errno == ESRCH && darwin_read_kinfo(pids[i], kp) > 0) {
                parents[pids[i]] = kp.kp_eproc.e_ppid;
            }
        }
    }
#endif
    return 0;
}

//! Reads the parent and the start time of a process, and its state if @p state is not null
/** @param state if not null, set to the state of the process: on Linux, the letter of /proc/<pid>/stat (\c Z for a
    zombie, \c X for a process being reaped); on macOS, \c Z for a zombie, else \c R
    @param threads if not null, set to the number of threads of the process that have not been released (on Linux,
    a zombie main thread stays counted until the other threads have exited); 1 on macOS
*/
static process_tree_read process_tree_read_proc(pid_t pid, pid_t& ppid, process_tree_start& start,
        char* state, long long* threads) {
#ifdef __linux__
    char path[32];
    snprintf(path, sizeof(path), "/proc/%d/stat", static_cast<int>(pid));
    int fd = ::open(path, O_RDONLY | O_CLOEXEC);
    if (fd == -1) {
        return errno == ENOENT || errno == ESRCH ? PTR_GONE : PTR_ERROR;
    }
    char buf[512];
    ssize_t n = ::read(fd, buf, sizeof(buf) - 1);
    int err = errno;
    ::close(fd);
    if (n <= 0) {
        // the file of a process that has been reaped since it was opened reads as empty or fails with ESRCH
        if (!n || err == ESRCH) {
            return PTR_GONE;
        }
        errno = err;
        return PTR_ERROR;
    }
    buf[n] = '\0';
    // the command name can contain any character; the fields after it follow the last ')': the state (field 3), the
    // parent (field 4), ... the start time (field 22)
    const char* p = strrchr(buf, ')');
    if (!p) {
        errno = EINVAL;
        return PTR_ERROR;
    }
    ++p;
    long long fields[20];
    for (unsigned i = 0; i < 20; ++i) {
        while (*p == ' ') {
            ++p;
        }
        if (!*p) {
            errno = EINVAL;
            return PTR_ERROR;
        }
        if (!i) {
            // the state is a letter
            if (state) {
                *state = *p;
            }
            fields[i] = 0;
            while (*p && *p != ' ') {
                ++p;
            }
            continue;
        }
        // some fields are negative (ex: the process group of the controlling terminal)
        char* endptr;
        fields[i] = strtoll(p, &endptr, 10);
        if (endptr == p) {
            errno = EINVAL;
            return PTR_ERROR;
        }
        p = endptr;
    }
    ppid = static_cast<pid_t>(fields[1]);
    // field 20
    if (threads) {
        *threads = fields[17];
    }
    start = {static_cast<uint64_t>(fields[19]), 0};
    return PTR_FOUND;
#else
    // sysctl() also finds a process that is exiting, which proc_pidinfo() skips
    struct kinfo_proc kp;
    size_t len = sizeof(kp);
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, static_cast<int>(pid)};
    if (sysctl(mib, 4, &kp, &len, nullptr, 0) == -1) {
        return PTR_ERROR;
    }
    if (!len) {
        return PTR_GONE;
    }
    ppid = static_cast<pid_t>(kp.kp_eproc.e_ppid);
    start = {static_cast<uint64_t>(kp.kp_proc.p_starttime.tv_sec),
        static_cast<uint64_t>(kp.kp_proc.p_starttime.tv_usec)};
    if (state) {
        *state = kp.kp_proc.p_stat == SZOMB ? 'Z' : 'R';
    }
    if (threads) {
        *threads = 1;
    }
    return PTR_FOUND;
#endif
}

//! Sends a signal to a member of the tree (not the first), through its process descriptor if it has one
/** Without a process descriptor, the PID is checked against the start time of the member, so that a process that
    has reused the PID of a member that ended is not signaled; if the process cannot be read, SIGCONT is sent all the
    same, so that the member is not left stopped.

    @return true if the member may not be signaled (kill() failed with EPERM, after pidfd_send_signal() did, if the
    member has a process descriptor)
*/
static bool process_tree_signal(const process_tree_member& m, int sig) {
#if defined(__linux__) && defined(SYS_pidfd_send_signal)
    // ENOSYS: pidfd_send_signal() is not available although pidfd_open() is (ex: valgrind); EPERM: a seccomp filter
    // refuses it (see ProcessPriv::signalLocked()), or the member may not be signaled; the process is then signaled
    // by its PID
    if (m.fd != -1 && (!::syscall(SYS_pidfd_send_signal, m.fd, sig, nullptr, 0)
        || (errno != ENOSYS && errno != EPERM))) {
        return false;
    }
#endif
    pid_t ppid;
    process_tree_start start;
    process_tree_read rd = process_tree_read_proc(m.pid, ppid, start);
    if ((rd == PTR_FOUND && start == m.start) || (rd == PTR_ERROR && sig == SIGCONT)) {
        return ::kill(m.pid, sig) && errno == EPERM;
    }
    return false;
}

//! Returns true if a member that may not be signaled, and so runs, is still the process that was found
/** Such a member can end and be reaped, and its PID be reused, while the tree is collected (ex: under a parent that
    may not be signaled either, or that ignores SIGCHLD); a process that was found under its PID is its child only if
    it is still the member after the child has been read (qoretechnologies/qore#8983).  On Linux, the process
    descriptor of the member is readable once it has ended; without one, the start time is read again.  If the
    descriptor cannot be polled or the process cannot be read, false is returned: the child is then not collected
    under the member.
*/
static bool process_tree_same(const process_tree_member& m) {
#if defined(__linux__)
    if (m.fd != -1) {
        struct pollfd pfd = {m.fd, POLLIN, 0};
        int rc;
        while ((rc = ::poll(&pfd, 1, 0)) < 0 && errno == EINTR) {
        }
        return !rc;
    }
#endif
    pid_t ppid;
    process_tree_start start;
    return process_tree_read_proc(m.pid, ppid, start) == PTR_FOUND && start == m.start;
}

//! Ends a stopped member of the tree (not the first; qoretechnologies/qore#7987)
/** The member is killed if its parent is a member of the tree: the parent it was found under, or another member that
    adopted it when that parent ended (a subreaper on Linux, ex: the process itself).  If its parent has changed to a
    process outside the tree (the parent ended after the member was stopped), the member is no longer part of the
    tree, and it is continued instead, so that it is not left stopped; its own descendants, which are ended before it,
    are still killed.  A process that has reused the PID of a member that ended was not stopped here, and is neither
    killed nor continued: a process descriptor refers to the member only, and without one, the PID is checked against
    the start time of the member.  Without a process descriptor, a member whose state cannot be read is continued, as
    it cannot be told from another process.  A member that may not be signaled (EPERM; ex: the root child of
    \c sudo, a process of another user) was neither stopped nor is it killed: it is not waited for, as it does not end
    (qoretechnologies/qore#8983).

    @param m the member
    @param members the PIDs of all the members of the tree

    @return true if the member was continued or may not be signaled, false if it was killed or has ended
*/
static bool process_tree_end(const process_tree_member& m, const std::unordered_set<pid_t>& members) {
    if (m.refused) {
        // the member may not be signaled: it was not stopped, and it is not signaled again (its PID may have been
        // reused since, as it runs) nor waited for (qoretechnologies/qore#8983)
        return true;
    }
    pid_t ppid;
    process_tree_start start;
    process_tree_read rd = process_tree_read_proc(m.pid, ppid, start);
    // the parent read by the PID is the member's only if the start time is the member's too
    bool found = rd == PTR_FOUND && start == m.start;
    bool cont = found && ppid != m.ppid && !members.count(ppid);
#if defined(__linux__) && defined(SYS_pidfd_send_signal)
    if (m.fd != -1) {
        if (!::syscall(SYS_pidfd_send_signal, m.fd, cont ? SIGCONT : SIGKILL, nullptr, 0)) {
            return cont;
        }
        if (errno != ENOSYS && errno != EPERM) {
            // the member has ended
            return false;
        }
        // the process is signaled by its PID (see process_tree_signal())
    }
#endif
    if (rd == PTR_ERROR) {
        ::kill(m.pid, SIGCONT);
        return true;
    }
    if (!found) {
        // the member has ended, and its PID may have been reused
        return false;
    }
    if (::kill(m.pid, cont ? SIGCONT : SIGKILL) && errno == EPERM) {
        // the member may not be signaled (ex: its credentials changed after it was stopped): it has not been killed
        // (qoretechnologies/qore#8983)
        return true;
    }
    return cont;
}

//! Adds the processes whose parent is a member of the tree to it, stopped; returns the number of members added
/** A process is stopped as soon as it is found, so that the tree can neither grow nor lose a process while it is
    collected: a stopped process cannot start processes or end.  Before it is stopped, the process is checked against
    the parent it was found under, and its start time is read.  On Linux, the process is opened with pidfd_open()
    before that and stopped through the descriptor, so that a PID that was reused for an unrelated process after the
    scan is never signaled.

    A member is added to the tree before it is stopped, so that it is continued if an exception is thrown afterwards
    (see ProcessPriv::terminateTree()); a member is always added after its parent.

    A member that may not be signaled (its SIGSTOP fails with EPERM) is not stopped and keeps running: its children
    are still collected, but a child that it starts after a pass of the scan is found only by a later pass, if there is
    one, and one that it starts after the last pass is not ended (qoretechnologies/qore#8983).

    @return the number of members added, or -1 if an exception was raised
*/
static int process_tree_add_children(std::vector<process_tree_member>& tree, ExceptionSink* xsink) {
    std::unordered_map<pid_t, pid_t> parents;
    if (process_tree_read_parents(parents, xsink)) {
        return -1;
    }
    std::unordered_set<pid_t> members;
    for (const process_tree_member& m : tree) {
        members.insert(m.pid);
    }
    int added = 0;
    // members added in this pass are searched in the same pass, so a whole branch is found at once
    for (size_t i = 0; i < tree.size(); ++i) {
        pid_t parent = tree[i].pid;
        for (const auto& entry : parents) {
            if (entry.second != parent || entry.first <= 1 || members.count(entry.first)) {
                continue;
            }
            process_tree_member m = {entry.first, parent, -1, {0, 0}, false, false};
#if defined(__linux__) && defined(SYS_pidfd_open)
            m.fd = static_cast<int>(::syscall(SYS_pidfd_open, m.pid, 0));
            if (m.fd == -1 && errno == ESRCH) {
                // the process ended
                continue;
            }
#endif
            // the process (and the descriptor) is the one found only if it still has the parent it was found under:
            // the parent is stopped, so the process cannot have been reaped and its PID reused meanwhile; a parent
            // that may not be signaled runs, so the PID read is its child's only if the parent is still the member
            // after the process has been read, and a descriptor, opened before the read, refers to that child only if
            // it has not ended since (see process_tree_same()); a child that is skipped so is found by a later pass,
            // if there is one (see above) and it is a child of the member
            pid_t ppid;
            if (process_tree_read_proc(m.pid, ppid, m.start) != PTR_FOUND || ppid != m.ppid
                || (tree[i].refused && (!process_tree_same(tree[i]) || (m.fd != -1 && !process_tree_same(m))))) {
                if (m.fd != -1) {
                    ::close(m.fd);
                }
                continue;
            }
            try {
                tree.push_back(m);
            } catch (...) {
                if (m.fd != -1) {
                    ::close(m.fd);
                }
                throw;
            }
            // from here, the descriptor is closed with the tree
            members.insert(m.pid);
            tree.back().refused = process_tree_signal(tree.back(), SIGSTOP);
            ++added;
        }
    }
    return added;
}

#if defined(__APPLE__) && defined(__MACH__) && defined(_QORE_HAS_CANCELLABLE_POLL)
#define HAVE_PROCESS_TREE_KQUEUE 1

namespace {
//! A descendant whose end cannot be watched with the kqueue (see process_tree_exit_watch::watch())
struct process_tree_unwatched {
    pid_t pid;
    //! the start time of the process, which tells it from a process that has reused its PID
    struct timeval start;
};

//! What is known of a process from sysctl(KERN_PROC_PID)
enum process_tree_state {
    //! no process has the PID, or a zombie or another process has it: the process has ended
    PTS_ENDED,
    //! the process runs, or it is exiting and is not a zombie yet
    PTS_RUNNING,
    //! the state cannot be read (errno is set)
    PTS_ERROR,
};

//! Reads the state of a process found under the given parent, and sets @p start to its start time
/** The process is a stopped member of the tree that has not been killed: if another process has the PID, the
    process has ended (and has been reaped), as the new process cannot have the parent, which is stopped.  The
    parent is read with sysctl() too, as proc_pidinfo() does not find an exiting process.
*/
static process_tree_state process_tree_read_state(pid_t pid, pid_t ppid, struct timeval& start) {
    struct kinfo_proc kp;
    size_t len = sizeof(kp);
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, static_cast<int>(pid)};
    // kill() cannot tell an exiting process from an ended one (it fails with ESRCH for both; see
    // ProcessPriv::terminate(int)), so an error is not answered with it
    if (sysctl(mib, 4, &kp, &len, nullptr, 0) == -1) {
        return PTS_ERROR;
    }
    if (!len || kp.kp_proc.p_stat == SZOMB || kp.kp_eproc.e_ppid != ppid) {
        return PTS_ENDED;
    }
    start = kp.kp_proc.p_starttime;
    return PTS_RUNNING;
}

//! Reads the state of a process whose start time is known; a process with another start time has reused the PID
static process_tree_state process_tree_read_state(pid_t pid, const struct timeval& start) {
    struct kinfo_proc kp;
    size_t len = sizeof(kp);
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, static_cast<int>(pid)};
    if (sysctl(mib, 4, &kp, &len, nullptr, 0) == -1) {
        return PTS_ERROR;
    }
    if (!len || kp.kp_proc.p_stat == SZOMB || kp.kp_proc.p_starttime.tv_sec != start.tv_sec
        || kp.kp_proc.p_starttime.tv_usec != start.tv_usec) {
        return PTS_ENDED;
    }
    return PTS_RUNNING;
}
}
#endif

//! The first and the last interval in ms at which a descendant whose end no event reports is checked again
constexpr int PROCESS_TREE_RECHECK_FIRST_MS = 1;
constexpr int PROCESS_TREE_RECHECK_MAX_MS = 10;

#if defined(__linux__) && defined(_QORE_HAS_CANCELLABLE_POLL)
//! Returns true if a member of the tree that was killed has not ended yet
/** A member that has ended is gone, a zombie or being reaped with no other thread left (the main thread of a process
    is a zombie while its other threads exit, as a process descriptor becomes readable only once they have), or its
    PID belongs to another process (its start time differs).  A member whose state cannot be read is taken as ended,
    as its end cannot be seen: it was read when it was found, so this happens only if the system runs out of
    resources meanwhile (ex: descriptors), and retrying could then wait for ever.
*/
static bool process_tree_exiting(const process_tree_member& m) {
    pid_t ppid;
    process_tree_start start;
    char state = '?';
    long long threads = 0;
    if (process_tree_read_proc(m.pid, ppid, start, &state, &threads) != PTR_FOUND || !(start == m.start)) {
        return false;
    }
    return (state != 'Z' && state != 'X') || threads > 1;
}
#endif

//! Waits for the end of the descendants that terminateTree() kills (qoretechnologies/qore#7981)
/** On Linux, the end of each descendant is reported by its process descriptor (see process_tree_add_children()).
    A descendant without one (pidfd_open() failed: ex: no descriptor is free, a seccomp filter refuses it, or the
    kernel is older than Linux 5.3) is checked again at short intervals until it has ended, as no event reports the
    end of a process that is not a child without a descriptor (qoretechnologies/qore#7987).

    On macOS, the end of each descendant is reported by a kqueue (EVFILT_PROC, NOTE_EXIT), with which it is
    registered by watch() while it is stopped, before it is killed: XNU's proc_find(), with which the registration
    finds the process, skips a process that is exiting, so a registration made after the process has been killed
    fails with ESRCH while the process still exists and is not a zombie yet (kill(pid, 0) succeeds and sysctl shows
    it running).  ESRCH is therefore no proof that the process has ended, and a process that cannot be registered
    (one that was exiting already when it was found, which SIGSTOP cannot stop) is waited for as well.
*/
class process_tree_exit_watch {
public:
    process_tree_exit_watch() = default;
    process_tree_exit_watch(const process_tree_exit_watch&) = delete;
    process_tree_exit_watch& operator=(const process_tree_exit_watch&) = delete;

    ~process_tree_exit_watch() {
#ifdef HAVE_PROCESS_TREE_KQUEUE
        if (kq != -1) {
            ::close(kq);
        }
#endif
    }

    //! Starts watching the descendants in the tree (all members but the first); they must be stopped and not killed
    /** @return 0 for OK, -1 if an exception was raised
    */
    int watch(const std::vector<process_tree_member>& tree, ExceptionSink* xsink) {
#ifdef HAVE_PROCESS_TREE_KQUEUE
        // no allocation is made after these ones, so that no descendant is left out of the wait
        try {
            registered.reserve(tree.size());
            unwatched.reserve(tree.size());
        } catch (const std::exception& ex) {
            xsink->raiseException("PROCESS-TERMINATE-ERROR", "Cannot terminate process: %s", ex.what());
            return -1;
        }
        if (tree.size() < 2) {
            return 0;
        }
        kq = kqueue();
        if (kq == -1) {
            xsink->raiseErrnoException("PROCESS-TERMINATE-ERROR", errno, "cannot create a kqueue to wait for the "
                "end of the descendants of the process");
            return -1;
        }
        ::fcntl(kq, F_SETFD, FD_CLOEXEC);
        for (size_t i = 1; i < tree.size(); ++i) {
            const process_tree_member& m = tree[i];
            // a member that may not be signaled is not waited for (see process_tree_end())
            if (m.refused) {
                continue;
            }
            struct kevent kev;
            EV_SET(&kev, m.pid, EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0, nullptr);
            int rc;
            while ((rc = kevent(kq, &kev, 1, nullptr, 0, nullptr)) == -1 && errno == EINTR) {
            }
            if (!rc) {
                registered.push_back(m.pid);
                continue;
            }
            if (errno != ESRCH) {
                xsink->raiseErrnoException("PROCESS-TERMINATE-ERROR", errno, "cannot watch the end of PID %d",
                    static_cast<int>(m.pid));
                return -1;
            }
            // ESRCH: the process has ended, or it is exiting (it was exiting when it was found, as SIGSTOP does not
            // stop an exiting process); the kernel offers no event for the end of an exiting process that is not a
            // child of this process (it is not a child: waitpid() cannot wait for it, and macOS has no process
            // descriptors), so its state is checked again in wait() until it has ended
            process_tree_unwatched u = {m.pid, {0, 0}};
            process_tree_state state = process_tree_read_state(m.pid, m.ppid, u.start);
            if (state == PTS_ERROR) {
                xsink->raiseErrnoException("PROCESS-TERMINATE-ERROR", errno, "cannot read the state of PID %d",
                    static_cast<int>(m.pid));
                return -1;
            }
            if (state == PTS_RUNNING) {
                unwatched.push_back(u);
            }
        }
#else
        (void)tree;
        (void)xsink;
#endif
        return 0;
    }

    //! Waits until the descendants in the tree (all members but the first) that were killed have ended
    /** The members that were continued instead, or that may not be signaled (see process_tree_end()), are not waited
        for.

        @return 0 for OK, -1 if the wait was cancelled or an exception was raised
    */
    int wait(const std::vector<process_tree_member>& tree, ExceptionSink* xsink) {
#if defined(__linux__) && defined(_QORE_HAS_CANCELLABLE_POLL)
        for (size_t i = 1; i < tree.size(); ++i) {
            const process_tree_member& m = tree[i];
            if (m.fd == -1 || m.continued) {
                continue;
            }
            // a process descriptor becomes readable when the process ends; a cancellation ends the wait at once
            struct pollfd pfd = {m.fd, POLLIN, 0};
            while (true) {
                int rc = qore_cancellable_poll(&pfd, 1, -1, xsink, "Process::terminateTree");
                if (rc == QORE_POLL_CANCELLED) {
                    return -1;
                }
                if (rc < 0 && errno == EINTR) {
                    continue;
                }
                break;
            }
        }
        // the descendants without a process descriptor are checked again at intervals that grow from
        // PROCESS_TREE_RECHECK_FIRST_MS to PROCESS_TREE_RECHECK_MAX_MS, as on macOS for the ones that cannot be
        // registered (see below); a killed process ends within the time that the kernel takes to tear it down, and a
        // cancellation ends the wait at once
        int interval_ms = PROCESS_TREE_RECHECK_FIRST_MS;
        size_t next = 1;
        while (true) {
            for (; next < tree.size(); ++next) {
                const process_tree_member& m = tree[next];
                if (m.fd == -1 && !m.continued && process_tree_exiting(m)) {
                    break;
                }
            }
            if (next == tree.size()) {
                break;
            }
            int rc = qore_cancellable_poll(nullptr, 0, interval_ms, xsink, "Process::terminateTree");
            if (rc == QORE_POLL_CANCELLED) {
                return -1;
            }
            if (rc < 0) {
                xsink->raiseErrnoException("PROCESS-TERMINATE-ERROR", errno, "cannot wait for the end of the "
                    "descendants of the process");
                return -1;
            }
            interval_ms = std::min(interval_ms * 2, PROCESS_TREE_RECHECK_MAX_MS);
        }
#elif defined(HAVE_PROCESS_TREE_KQUEUE)
        for (size_t i = 1; i < tree.size(); ++i) {
            if (tree[i].continued) {
                forget(tree[i].pid);
            }
        }
        // the descendants that could not be registered are checked again at short intervals, which grow from
        // PROCESS_TREE_RECHECK_FIRST_MS to PROCESS_TREE_RECHECK_MAX_MS with each interval that passes without an
        // event: no event reports their end (see watch()), and an exiting process ends within the time that the
        // kernel takes to tear it down; the wait for them is not limited otherwise, as the wait for the end of the
        // registered ones is not, and a cancellation ends it at once
        int interval_ms = PROCESS_TREE_RECHECK_FIRST_MS;
        while (!registered.empty() || !unwatched.empty()) {
            for (size_t i = 0; i < unwatched.size();) {
                process_tree_state state = process_tree_read_state(unwatched[i].pid, unwatched[i].start);
                if (state == PTS_ERROR) {
                    xsink->raiseErrnoException("PROCESS-TERMINATE-ERROR", errno, "cannot read the state of PID %d",
                        static_cast<int>(unwatched[i].pid));
                    return -1;
                }
                if (state == PTS_ENDED) {
                    unwatched[i] = unwatched.back();
                    unwatched.pop_back();
                } else {
                    ++i;
                }
            }
            if (registered.empty() && unwatched.empty()) {
                break;
            }
            int timeout_ms = unwatched.empty() ? -1 : interval_ms;
            struct pollfd pfd = {kq, POLLIN, 0};
            int rc = qore_cancellable_poll(&pfd, 1, timeout_ms, xsink, "Process::terminateTree");
            if (rc == QORE_POLL_CANCELLED) {
                return -1;
            }
            if (rc < 0) {
                if (errno == EINTR) {
                    continue;
                }
                xsink->raiseErrnoException("PROCESS-TERMINATE-ERROR", errno, "cannot wait for the end of the "
                    "descendants of the process");
                return -1;
            }
            if (!rc) {
                interval_ms = std::min(interval_ms * 2, PROCESS_TREE_RECHECK_MAX_MS);
                continue;
            }
            struct kevent ev;
            struct timespec zero = {0, 0};
            int n = kevent(kq, nullptr, 0, &ev, 1, &zero);
            if (n > 0) {
                // an event for a process that is no longer waited for (see forget()) is ignored
                remove(registered, static_cast<pid_t>(ev.ident));
            }
        }
#else
        (void)tree;
        (void)xsink;
#endif
        return 0;
    }

private:
#ifdef HAVE_PROCESS_TREE_KQUEUE
    //! Removes a PID from a list; returns true if it was found
    static bool remove(std::vector<pid_t>& pids, pid_t pid) {
        for (size_t i = 0; i < pids.size(); ++i) {
            if (pids[i] == pid) {
                pids[i] = pids.back();
                pids.pop_back();
                return true;
            }
        }
        return false;
    }

    //! Stops watching a descendant that was continued instead of killed
    void forget(pid_t pid) {
        for (size_t i = 0; i < unwatched.size(); ++i) {
            if (unwatched[i].pid == pid) {
                unwatched[i] = unwatched.back();
                unwatched.pop_back();
                return;
            }
        }
        if (remove(registered, pid)) {
            // if the registration cannot be deleted, the event that it reports is ignored
            struct kevent kev;
            EV_SET(&kev, pid, EVFILT_PROC, EV_DELETE, 0, 0, nullptr);
            while (kevent(kq, &kev, 1, nullptr, 0, nullptr) == -1 && errno == EINTR) {
            }
        }
    }

    //! the kqueue with which the end of the descendants is watched, or -1 if there are none
    int kq = -1;
    //! the descendants registered with the kqueue whose end has not been reported yet
    std::vector<pid_t> registered;
    //! the descendants that run and could not be registered
    std::vector<process_tree_unwatched> unwatched;
#endif
};
#endif

void ProcessPriv::killGroupLocked(int pid) {
    assert(!from_pid);
    if (!reaped && checkChildPidLocked(pid) > 0 && getpgid(pid) == pid && pid != getpgrp()) {
        ::kill(-pid, SIGKILL);
    }
}

bool ProcessPriv::terminateTree(ExceptionSink* xsink) {
    if (!processCheck(xsink)) {
        return false;
    }

    int pid = id(xsink);
    if (*xsink) {
        return false;
    }
    // pid <= 1 has special meanings to kill() and must never be signaled
    if (pid <= 1) {
        xsink->raiseException("PROCESS-TERMINATE-ERROR", "cannot terminate invalid process (pid=%d)", pid);
        return false;
    }

    // a process that has been reaped has already ended; neither it nor the processes found under its PID, which may
    // have been reused, are signaled
    try {
        AutoLocker lock(mtx_process_status);
        if (reaped) {
            return true;
        }
    } catch (const std::exception& ex) {
        xsink->raiseException("PROCESS-TERMINATE-ERROR", "Cannot terminate process: %s", ex.what());
        return false;
    }

#ifdef HAVE_PROCESS_TREE_SCAN
    // the process is stopped first, so that it starts no more processes while its descendants are collected; each
    // descendant is stopped when it is found, and the tree is scanned again until no new descendant is found
    std::vector<process_tree_member> tree;
    // if the process cannot be stopped, it has ended (and its PID may have been reused), or it may not be signaled
    // (terminate() then fails below): its descendants are not collected under its PID
    bool stopped = false;
    // until the descendants have been ended, the stopped processes are continued when this function returns, also
    // when an exception is raised or thrown, so that none is left stopped
    bool resume = true;
    ON_BLOCK_EXIT([this, pid, &tree, &stopped, &resume] () {
        if (resume) {
            for (size_t i = 1; i < tree.size(); ++i) {
                // a member that may not be signaled was not stopped, and its PID may have been reused
                if (!tree[i].refused) {
                    process_tree_signal(tree[i], SIGCONT);
                }
            }
            if (stopped) {
                signalChild(pid, SIGCONT);
            }
        }
        for (const process_tree_member& m : tree) {
            if (m.fd != -1) {
                ::close(m.fd);
            }
        }
    });
    process_tree_exit_watch exit_watch;
    // the PIDs of the members of the tree
    std::unordered_set<pid_t> members;
    try {
        tree.push_back({static_cast<pid_t>(pid), 0, -1, {0, 0}, false, false});
        stopped = !signalChild(pid, SIGSTOP);
        while (stopped) {
            int added = process_tree_add_children(tree, xsink);
            if (added < 0) {
                return false;
            }
            if (!added) {
                break;
            }
        }
        // the end of the descendants is watched while they are stopped, before they are killed: on macOS, a process
        // that has been killed may no longer be registered for its end while it exits (see process_tree_exit_watch)
        if (exit_watch.watch(tree, xsink)) {
            return false;
        }
        for (const process_tree_member& m : tree) {
            members.insert(m.pid);
        }
    } catch (const std::exception& ex) {
        xsink->raiseException("PROCESS-TERMINATE-ERROR", "Cannot terminate process: %s", ex.what());
        return false;
    }
    // the descendants are killed, or continued if their parent has changed (see process_tree_end()); they are ended
    // from the last to the first, so that each is ended before its parent (which was added to the tree before it):
    // a member whose parent had been killed already could have been given another parent when it is reached
    for (size_t i = tree.size() - 1; i > 0; --i) {
        tree[i].continued = process_tree_end(tree[i], members);
    }
    resume = false;
#endif

    // the process started here is its own process group leader (see the on_exec_setup handler); the members of the
    // group that are no longer descendants (ex: a process whose parent ended) are killed with it
    // while the process has not been reaped, its PID, which is the ID of the group, is not reused: the object
    // collects its end only under the lock, which is held here, and a child reaped elsewhere is found here (see
    // checkChildPidLocked())
    if (!from_pid) {
        try {
            AutoLocker lock(mtx_process_status);
            killGroupLocked(pid);
        } catch (const std::exception& ex) {
            xsink->raiseException("PROCESS-TERMINATE-ERROR", "Cannot terminate process: %s", ex.what());
            return false;
        }
    }

    // the process itself is terminated as with terminate(); unlike terminate(), this method returns once its end has
    // been collected, as it did before, except for a process attached by its PID that is not a child of this process,
    // which has no end status to collect: it is not waited for (see waitKilledEnd())
    if (!terminate(xsink) || !waitKilledEnd(xsink)) {
        return false;
    }

#ifdef HAVE_PROCESS_TREE_SCAN
    // returns when the descendants have ended
    if (exit_watch.wait(tree, xsink)) {
        return false;
    }
#endif
    return true;
}

namespace {
//! process information read from the kernel (see ProcessPriv::readProcInfo())
struct ProcInfoRec {
    int ppid = 0;
    int pgid = 0;
    int uid = -1;
    std::string name;
    char state = '?';
    int64 start = 0;
};
}

//! reads a process's information; on error raises "<err>-ERROR" or "<err>-UNSUPPORTED-ERROR" and returns false
static bool read_proc_info(int pid, ProcInfoRec& rec, const char* err, ExceptionSink* xsink) {
    QoreStringMaker err_name("%s-ERROR", err);
    if (pid <= 0) {
        xsink->raiseException(err_name.c_str(), "PID must be positive (got %d)", pid);
        return false;
    }
#if defined(__linux__)
    QoreStringMaker path("/proc/%d/stat", pid);
    if (check_sandbox_read(path.c_str(), xsink)) {
        return false;
    }
    // the file is opened in the directory of the process, whose owner is the effective user of the process: the
    // owner of the file is root for a zombie, which has no memory (qoretechnologies/qore#8976), and for a process
    // that is not dumpable; the directory refers to the process that the file is read from
    QoreStringMaker dir("/proc/%d", pid);
    if (check_sandbox_read(dir.c_str(), xsink)) {
        return false;
    }
    int dfd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd == -1) {
        xsink->raiseErrnoException(err_name.c_str(), errno, "cannot open %s", dir.c_str());
        return false;
    }
    int fd = ::openat(dfd, "stat", O_RDONLY | O_CLOEXEC);
    FILE* f = fd == -1 ? nullptr : fdopen(fd, "r");
    if (!f) {
        int err = errno;
        if (fd != -1) {
            ::close(fd);
        }
        ::close(dfd);
        xsink->raiseErrnoException(err_name.c_str(), err, "cannot read %s", path.c_str());
        return false;
    }
    struct stat st;
    int stat_rc = fstat(dfd, &st);
    ::close(dfd);
    // the command name can contain any characters; the line is read whole
    std::string buf;
    char chunk[1024];
    size_t n;
    while ((n = fread(chunk, 1, sizeof(chunk), f)) > 0) {
        buf.append(chunk, n);
    }
    int read_error = ferror(f) ? errno : 0;
    fclose(f);
    if (read_error) {
        xsink->raiseErrnoException(err_name.c_str(), read_error, "cannot read %s", path.c_str());
        return false;
    }
    // "pid (comm) state ppid pgrp ...": comm may contain ')' and spaces, so it ends at the last ')'
    size_t open = buf.find('(');
    size_t close = buf.rfind(')');
    if (open == std::string::npos || close == std::string::npos || close < open) {
        xsink->raiseException(err_name.c_str(), "unexpected format of %s", path.c_str());
        return false;
    }
    rec.name = buf.substr(open + 1, close - open - 1);
    // fields 3 (state) to 22 (starttime) follow, separated by single spaces
    std::vector<std::string> fields;
    size_t pos = close + 1;
    while (fields.size() < 20 && pos < buf.size() && buf[pos] == ' ') {
        size_t next = buf.find(' ', pos + 1);
        fields.push_back(buf.substr(pos + 1, next == std::string::npos ? std::string::npos : next - pos - 1));
        if (next == std::string::npos) {
            break;
        }
        pos = next;
    }
    if (fields.size() < 20 || fields[0].empty()) {
        xsink->raiseException(err_name.c_str(), "unexpected format of %s", path.c_str());
        return false;
    }
    char* end = nullptr;
    errno = 0;
    unsigned long long start = strtoull(fields[19].c_str(), &end, 10);
    if (end == fields[19].c_str() || *end || errno) {
        xsink->raiseException(err_name.c_str(), "unexpected format of %s", path.c_str());
        return false;
    }
    rec.state = fields[0][0];
    rec.ppid = atoi(fields[1].c_str());
    rec.pgid = atoi(fields[2].c_str());
    rec.uid = stat_rc ? -1 : (int)st.st_uid;
    rec.start = (int64)start;
    return true;
#elif defined(__APPLE__) && defined(__MACH__)
    auto state_letter = [](unsigned status) -> char {
        switch (status) {
            case SIDL: return 'I';
            case SRUN: return 'R';
            case SSLEEP: return 'S';
            case SSTOP: return 'T';
            case SZOMB: return 'Z';
            default: return '?';
        }
    };
    struct proc_bsdinfo info;
    errno = 0;
    int rc = proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &info, sizeof(info));
    if (rc != (int)sizeof(info)) {
        int err = errno ? errno : ESRCH;
        // proc_pidinfo() refuses a zombie, and a process that is exiting and is not a zombie yet, with ESRCH, and a
        // process of another user with EPERM; sysctl() reports them, so that they are reported as on Linux
        // (qoretechnologies/qore#8976, qoretechnologies/qore#8980)
        struct kinfo_proc kp;
        if (darwin_bsdinfo_refused(err) && darwin_read_kinfo(pid, kp) > 0) {
            rec.ppid = (int)kp.kp_eproc.e_ppid;
            rec.pgid = (int)kp.kp_eproc.e_pgid;
            // the effective user ID, as pbi_uid
            rec.uid = (int)kp.kp_eproc.e_ucred.cr_uid;
            // only the short name (at most MAXCOMLEN bytes) is known
            rec.name = std::string(kp.kp_proc.p_comm, strnlen(kp.kp_proc.p_comm, sizeof(kp.kp_proc.p_comm)));
            rec.state = state_letter((unsigned char)kp.kp_proc.p_stat);
            rec.start = (int64)kp.kp_proc.p_starttime.tv_sec * 1000000 + (int64)kp.kp_proc.p_starttime.tv_usec;
            return true;
        }
        xsink->raiseErrnoException(err_name.c_str(), err, "cannot get information on PID %d", pid);
        return false;
    }
    rec.ppid = (int)info.pbi_ppid;
    rec.pgid = (int)info.pbi_pgid;
    rec.uid = (int)info.pbi_uid;
    // pbi_name holds the longer name when the kernel recorded one
    rec.name = info.pbi_name[0] ? std::string(info.pbi_name, strnlen(info.pbi_name, sizeof(info.pbi_name)))
        : std::string(info.pbi_comm, strnlen(info.pbi_comm, sizeof(info.pbi_comm)));
    rec.state = state_letter(info.pbi_status);
    rec.start = (int64)info.pbi_start_tvsec * 1000000 + (int64)info.pbi_start_tvusec;
    return true;
#else
    QoreStringMaker unsupported("%s-UNSUPPORTED-ERROR", err);
    xsink->raiseException(unsupported.c_str(), "this call is not supported on this platform");
    return false;
#endif
}

int64 ProcessPriv::getStartTime(int pid, ExceptionSink* xsink) {
    ProcInfoRec rec;
    return read_proc_info(pid, rec, "PROCESS-GETSTARTTIME", xsink) ? rec.start : 0;
}

int64 ProcessPriv::getParentPid(int pid, ExceptionSink* xsink) {
    ProcInfoRec rec;
    return read_proc_info(pid, rec, "PROCESS-GETINFO", xsink) ? rec.ppid : 0;
}

QoreStringNode* ProcessPriv::getName(int pid, ExceptionSink* xsink) {
    ProcInfoRec rec;
    if (!read_proc_info(pid, rec, "PROCESS-GETINFO", xsink)) {
        return nullptr;
    }
    return new QoreStringNode(rec.name.c_str());
}

QoreHashNode* ProcessPriv::getInfo(int pid, ExceptionSink* xsink) {
    ProcInfoRec rec;
    if (!read_proc_info(pid, rec, "PROCESS-GETINFO", xsink)) {
        return nullptr;
    }
    ReferenceHolder<QoreHashNode> rv(new QoreHashNode(hashdeclProcessInfo, xsink), xsink);
    rv->setKeyValue("pid", pid, xsink);
    rv->setKeyValue("ppid", rec.ppid, xsink);
    rv->setKeyValue("pgid", rec.pgid, xsink);
    if (rec.uid >= 0) {
        rv->setKeyValue("uid", rec.uid, xsink);
    }
    rv->setKeyValue("name", new QoreStringNode(rec.name.c_str()), xsink);
    rv->setKeyValue("state", new QoreStringNode(rec.state), xsink);
    rv->setKeyValue("start_time", rec.start, xsink);
    return rv.release();
}

QoreStringNode* ProcessPriv::getCommandLine(int pid, ExceptionSink* xsink) {
    if (pid <= 0) {
        xsink->raiseException("PROCESS-GETCOMMANDLINE-ERROR", "PID must be positive (got %d)", pid);
        return nullptr;
    }

    // Retry on empty result: when a process is launched via a shebang script (e.g. #!/usr/bin/env qore),
    // the kernel performs two exec() calls.  The CLOEXEC pipe (boost::process startup sync) closes on the
    // first exec, but /proc/PID/cmdline is transiently empty during the second exec.  The empty window
    // lasts for the kernel's execve() processing time (typically <1ms, but potentially longer under heavy
    // load or with cold caches).  We use a wall-clock-bounded retry with exponential backoff to handle
    // this reliably regardless of CPU speed or system load.
    constexpr int64_t timeout_us = 5'000'000;  // 5 second total timeout
    constexpr int yield_attempts = 10;          // initial fast sched_yield attempts
    constexpr int64_t initial_sleep_us = 1000;  // 1ms initial sleep after yields
    constexpr int64_t max_sleep_us = 100'000;   // 100ms max sleep interval

    auto start = std::chrono::steady_clock::now();
    int attempt = 0;

#ifdef __linux__
    // Boost reads /proc/PID/cmdline on Linux
    {
        QoreStringMaker path("/proc/%d/cmdline", pid);
        if (check_sandbox_read(path.c_str(), xsink)) {
            return nullptr;
        }
    }
#endif
    while (true) {
        boost::system::error_code ec;
        auto sh = boost::process::v2::ext::cmd(pid, ec);
        if (ec) {
            if (ec.value() == ENOTSUP) {
                xsink->raiseException("PROCESS-GETCOMMANDLINE-UNSUPPORTED-ERROR",
                    "getCommandLine() is not supported on this platform");
            } else {
                xsink->raiseException("PROCESS-GETCOMMANDLINE-ERROR",
                    "cannot get command line for PID %d: %s", pid, ec.message().c_str());
            }
            return nullptr;
        }

        if (!sh.empty()) {
            SimpleRefHolder<QoreStringNode> rv(new QoreStringNode(sh.argv()[0]));
            for (int i = 1; i < sh.argc(); ++i) {
                rv->concat(' ');
                rv->concat(sh.argv()[i]);
            }
            return rv.release();
        }

        // Empty result - check timeout
        auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - start).count();
        if (elapsed >= timeout_us) {
            xsink->raiseException("PROCESS-GETCOMMANDLINE-ERROR",
                "empty command line for PID %d (timed out after %g seconds)", pid,
                static_cast<double>(elapsed) / 1'000'000.0);
            return nullptr;
        }

        // Check if the process still exists before retrying; a process of another user does
        // (qoretechnologies/qore#7182)
        if (!pid_exists(pid)) {
            xsink->raiseException("PROCESS-GETCOMMANDLINE-ERROR",
                "cannot get command line for PID %d: process no longer exists", pid);
            return nullptr;
        }

        if (attempt < yield_attempts) {
            // Fast path: sched_yield() for the common case where exec completes in microseconds
            sched_yield();
        } else {
            // Exponential backoff: 1ms, 2ms, 4ms, ..., capped at 100ms
            int shift = std::min(attempt - yield_attempts, 20);  // cap shift to prevent UB
            int64_t sleep_us = std::min(initial_sleep_us << shift, max_sleep_us);
            int64_t remaining_us = timeout_us - elapsed;
            sleep_us = std::min(sleep_us, remaining_us);
            time_t sec = static_cast<time_t>(sleep_us / 1'000'000);
            long nsec = static_cast<long>((sleep_us % 1'000'000) * 1000);
            struct timespec ts = {sec, nsec};
            nanosleep(&ts, nullptr);
        }
        ++attempt;
    }
}

#if defined(__linux__)
QoreListNode* ProcessPriv::getPidsForPort(int port, ExceptionSink* xsink) {
    if (port <= 0 || port > 65535) {
        xsink->raiseException("PROCESS-GETPIDSFORPORT-ERROR",
            "port must be between 1 and 65535 (got %d)", port);
        return nullptr;
    }

    // checked first: an empty list means that no process has the port
    if (check_sandbox_read("/proc", xsink)) {
        return nullptr;
    }

    char hex_port[16];
    snprintf(hex_port, sizeof(hex_port), "%04X", port);

    // Collect socket inodes for LISTEN sockets on this port from /proc/net/tcp and tcp6
    std::unordered_map<std::string, bool> target_inodes;

    const char* tcp_files[] = {"/proc/net/tcp", "/proc/net/tcp6"};
    for (const char* tcp_file : tcp_files) {
        QoreFile f;
        if (f.open(tcp_file)) {
            continue;
        }

        QoreStringNodeHolder content(f.read(-1, -1, xsink));
        if (*xsink) {
            xsink->clear();
            continue;
        }
        if (!content || !content->size()) {
            continue;
        }

        // Parse each line
        const char* p = content->c_str();
        while (*p) {
            // Find end of line
            const char* eol = strchr(p, '\n');
            if (!eol) {
                eol = p + strlen(p);
            }

            // Skip header line
            const char* line = p;
            p = (*eol) ? eol + 1 : eol;

            // Skip leading whitespace
            while (line < eol && (*line == ' ' || *line == '\t')) {
                ++line;
            }
            // Skip header
            if (line < eol && (*line == 's' || *line == 'S')) {
                continue;
            }

            // Parse fields: we need field[1] (local_address), field[3] (state), field[9] (inode)
            // Fields are whitespace-separated
            const char* fields[12];
            int nfields = 0;
            const char* fp = line;
            while (fp < eol && nfields < 12) {
                // Skip whitespace
                while (fp < eol && (*fp == ' ' || *fp == '\t')) {
                    ++fp;
                }
                if (fp >= eol) {
                    break;
                }
                fields[nfields++] = fp;
                // Skip non-whitespace
                while (fp < eol && *fp != ' ' && *fp != '\t') {
                    ++fp;
                }
            }

            if (nfields < 10) {
                continue;
            }

            // Check state == "0A" (LISTEN)
            if (fields[3][0] != '0' || (fields[3][1] != 'A' && fields[3][1] != 'a')) {
                continue;
            }

            // Check local_address ends with :HEXPORT
            // local_address format: HEXIP:HEXPORT
            const char* colon = nullptr;
            {
                const char* fp2 = fields[1];
                while (fp2 < fields[2] && *fp2 != ' ' && *fp2 != '\t') {
                    if (*fp2 == ':') {
                        colon = fp2;
                    }
                    ++fp2;
                }
            }
            if (!colon) {
                continue;
            }
            // Compare hex port (case-insensitive)
            if (strncasecmp(colon + 1, hex_port, 4) != 0) {
                continue;
            }

            // Get inode (field 9)
            std::string inode(fields[9]);
            // Trim to just the field
            {
                size_t end = inode.find_first_of(" \t\n");
                if (end != std::string::npos) {
                    inode.erase(end);
                }
            }
            if (inode != "0") {
                target_inodes[inode] = true;
            }
        }
    }

    ReferenceHolder<QoreListNode> rv(new QoreListNode(bigIntTypeInfo), xsink);

    if (target_inodes.empty()) {
        return rv.release();
    }

    // Scan /proc/<pid>/fd to find PIDs with matching socket inodes
    DIR* procdir = opendir("/proc");
    if (!procdir) {
        xsink->raiseErrnoException("PROCESS-GETPIDSFORPORT-ERROR", errno, "cannot open /proc");
        return nullptr;
    }
    unsigned count = 0;

    std::unordered_map<int, bool> found_pids;
    struct dirent* entry;
    while ((entry = readdir(procdir)) != nullptr) {
        // Check if entry is a PID directory
        char* endptr;
        long pid_val = strtol(entry->d_name, &endptr, 10);
        if (*endptr != '\0' || pid_val <= 0) {
            continue;
        }

        // there is one entry for each process in the system
        if (!(++count % 100) && qore_check_cancel(xsink, "Process::getPidsForPort")) {
            closedir(procdir);
            return nullptr;
        }

        QoreStringMaker fd_path("/proc/%ld/fd", pid_val);
        // a sandbox can hide the descriptors of a process without failing the scan
        if (!sandbox_allows_read(fd_path.c_str())) {
            continue;
        }
        DIR* fddir = opendir(fd_path.c_str());
        if (!fddir) {
            continue;
        }

        struct dirent* fd_entry;
        bool found = false;
        while ((fd_entry = readdir(fddir)) != nullptr) {
            // a process can have many descriptors
            if (!(++count % 100) && qore_check_cancel(xsink, "Process::getPidsForPort")) {
                closedir(fddir);
                closedir(procdir);
                return nullptr;
            }
            QoreStringMaker link_path("%s/%s", fd_path.c_str(), fd_entry->d_name);
            char target[256];
            ssize_t len = readlink(link_path.c_str(), target, sizeof(target) - 1);
            if (len <= 0) {
                continue;
            }
            target[len] = '\0';

            // Check for "socket:[INODE]"
            if (strncmp(target, "socket:[", 8) != 0) {
                continue;
            }
            // Extract inode number
            char* inode_start = target + 8;
            char* inode_end = strchr(inode_start, ']');
            if (!inode_end) {
                continue;
            }
            std::string inode(inode_start, inode_end - inode_start);
            if (target_inodes.count(inode)) {
                found = true;
                break;
            }
        }
        closedir(fddir);

        if (found) {
            found_pids[(int)pid_val] = true;
        }
    }
    closedir(procdir);

    for (const auto& kv : found_pids) {
        rv->push((int64)kv.first, xsink);
    }

    return rv.release();
}
#elif defined(__APPLE__) && defined(__MACH__)
#include <sys/socket.h>
#include <sys/un.h>
#include <arpa/inet.h>
#include <sys/proc_info.h>

QoreListNode* ProcessPriv::getPidsForPort(int port, ExceptionSink* xsink) {
    if (port <= 0 || port > 65535) {
        xsink->raiseException("PROCESS-GETPIDSFORPORT-ERROR",
            "port must be between 1 and 65535 (got %d)", port);
        return nullptr;
    }

    ReferenceHolder<QoreListNode> rv(new QoreListNode(bigIntTypeInfo), xsink);

    // Get list of all PIDs
    int numPids = proc_listpids(PROC_ALL_PIDS, 0, nullptr, 0);
    if (numPids <= 0) {
        return rv.release();
    }

    std::vector<pid_t> pids(numPids);
    numPids = proc_listpids(PROC_ALL_PIDS, 0, pids.data(), numPids * sizeof(pid_t));
    numPids /= sizeof(pid_t);

    std::unordered_map<int, bool> found_pids;

    for (int i = 0; i < numPids; i++) {
        if (pids[i] == 0) {
            continue;
        }

        // Get file descriptor list for this PID
        int bufsize = proc_pidinfo(pids[i], PROC_PIDLISTFDS, 0, nullptr, 0);
        if (bufsize <= 0) {
            continue;
        }

        std::vector<char> buf(bufsize);
        int actual = proc_pidinfo(pids[i], PROC_PIDLISTFDS, 0, buf.data(), bufsize);
        if (actual <= 0) {
            continue;
        }

        int numFds = actual / sizeof(struct proc_fdinfo);
        struct proc_fdinfo* fdinfo = reinterpret_cast<struct proc_fdinfo*>(buf.data());

        for (int j = 0; j < numFds; j++) {
            if (fdinfo[j].proc_fdtype != PROX_FDTYPE_SOCKET) {
                continue;
            }

            struct socket_fdinfo si;
            int siSize = proc_pidfdinfo(pids[i], fdinfo[j].proc_fd,
                PROC_PIDFDSOCKETINFO, &si, sizeof(si));
            if (siSize != sizeof(si)) {
                continue;
            }

            // Check for TCP socket in LISTEN state on the target port
            if ((si.psi.soi_family == AF_INET || si.psi.soi_family == AF_INET6)
                && si.psi.soi_kind == SOCKINFO_TCP
                && si.psi.soi_proto.pri_tcp.tcpsi_state == TSI_S_LISTEN
                && ntohs(si.psi.soi_proto.pri_tcp.tcpsi_ini.insi_lport) == port) {
                if (!found_pids.count(pids[i])) {
                    found_pids[pids[i]] = true;
                }
                break;
            }
        }
    }

    for (const auto& kv : found_pids) {
        rv->push((int64)kv.first, xsink);
    }

    return rv.release();
}
#elif defined(__FreeBSD__) || defined(__DragonFly__)
#include <sys/types.h>
#include <sys/sysctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/user.h>
#include <netinet/in.h>
#include <arpa/inet.h>

QoreListNode* ProcessPriv::getPidsForPort(int port, ExceptionSink* xsink) {
    if (port <= 0 || port > 65535) {
        xsink->raiseException("PROCESS-GETPIDSFORPORT-ERROR",
            "port must be between 1 and 65535 (got %d)", port);
        return nullptr;
    }

    ReferenceHolder<QoreListNode> rv(new QoreListNode(bigIntTypeInfo), xsink);

    // Get list of all processes
    int mib_procs[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
    size_t procs_len = 0;
    if (sysctl(mib_procs, 3, nullptr, &procs_len, nullptr, 0) < 0) {
        return rv.release();
    }

    std::vector<char> procs_buf(procs_len);
    if (sysctl(mib_procs, 3, procs_buf.data(), &procs_len, nullptr, 0) < 0) {
        return rv.release();
    }

    int num_procs = procs_len / sizeof(struct kinfo_proc);
    struct kinfo_proc* procs = reinterpret_cast<struct kinfo_proc*>(procs_buf.data());

    std::unordered_map<int, bool> found_pids;

    for (int i = 0; i < num_procs; i++) {
        pid_t pid = procs[i].ki_pid;
        if (pid <= 0) {
            continue;
        }

        // Get file descriptors for this PID
        int mib_fd[4] = {CTL_KERN, KERN_PROC, KERN_PROC_FILEDESC, pid};
        size_t fd_len = 0;
        if (sysctl(mib_fd, 4, nullptr, &fd_len, nullptr, 0) < 0) {
            continue;
        }

        std::vector<char> fd_buf(fd_len);
        if (sysctl(mib_fd, 4, fd_buf.data(), &fd_len, nullptr, 0) < 0) {
            continue;
        }

        // Iterate over kinfo_file entries (variable-length)
        char* p = fd_buf.data();
        char* end = p + fd_len;
        while (p < end) {
            struct kinfo_file* kf = reinterpret_cast<struct kinfo_file*>(p);
            if (kf->kf_structsize == 0) {
                break;
            }

            if (kf->kf_type == KF_TYPE_SOCKET
                && (kf->kf_sock_domain == AF_INET || kf->kf_sock_domain == AF_INET6)
                && kf->kf_sock_type == SOCK_STREAM) {
                // Check for LISTEN state
                // On FreeBSD, kf_sock_protocol == IPPROTO_TCP and kf_un.kf_sock.kf_sock_sendq == 0
                // for listening sockets; check local port via kf_sa_local
                struct sockaddr* sa = reinterpret_cast<struct sockaddr*>(&kf->kf_sa_local);
                int local_port = 0;
                if (sa->sa_family == AF_INET) {
                    local_port = ntohs(reinterpret_cast<struct sockaddr_in*>(sa)->sin_port);
                } else if (sa->sa_family == AF_INET6) {
                    local_port = ntohs(reinterpret_cast<struct sockaddr_in6*>(sa)->sin6_port);
                }

                if (local_port == port) {
                    // Verify this is a listening socket by checking the peer port is 0
                    struct sockaddr* peer = reinterpret_cast<struct sockaddr*>(&kf->kf_sa_peer);
                    int peer_port = -1;
                    if (peer->sa_family == AF_INET) {
                        peer_port = ntohs(reinterpret_cast<struct sockaddr_in*>(peer)->sin_port);
                    } else if (peer->sa_family == AF_INET6) {
                        peer_port = ntohs(reinterpret_cast<struct sockaddr_in6*>(peer)->sin6_port);
                    }

                    if (peer_port == 0 && !found_pids.count(pid)) {
                        found_pids[pid] = true;
                    }
                }
            }

            p += kf->kf_structsize;
        }
    }

    for (const auto& kv : found_pids) {
        rv->push((int64)kv.first, xsink);
    }

    return rv.release();
}
#else
QoreListNode* ProcessPriv::getPidsForPort(int port, ExceptionSink* xsink) {
    xsink->raiseException("PROCESS-GETPIDSFORPORT-UNSUPPORTED-ERROR",
        "getPidsForPort() is not supported on this platform");
    return nullptr;
}
#endif

#if defined(__linux__)
QoreListNode* ProcessPriv::getPidsForUnixSocket(const char* path, ExceptionSink* xsink) {
    if (!path || !*path) {
        xsink->raiseException("PROCESS-GETPIDSFORUNIXSOCKET-ERROR", "socket path must not be empty");
        return nullptr;
    }

    // checked first: an empty list means that no process has the socket
    if (check_sandbox_read("/proc", xsink)) {
        return nullptr;
    }

    // Parse /proc/net/unix to find inode(s) for the target socket path
    std::unordered_map<std::string, bool> target_inodes;

    {
        QoreFile f;
        if (f.open("/proc/net/unix")) {
            // If we can't open /proc/net/unix, return empty list
            return new QoreListNode(bigIntTypeInfo);
        }

        QoreStringNodeHolder content(f.read(-1, -1, xsink));
        if (*xsink) {
            return nullptr;
        }
        if (!content || !content->size()) {
            return new QoreListNode(bigIntTypeInfo);
        }

        // Format: Num RefCount Protocol Flags Type St Inode Path
        const char* p = content->c_str();
        while (*p) {
            const char* eol = strchr(p, '\n');
            if (!eol) {
                eol = p + strlen(p);
            }

            const char* line = p;
            p = (*eol) ? eol + 1 : eol;

            // Skip leading whitespace
            while (line < eol && (*line == ' ' || *line == '\t')) {
                ++line;
            }
            // Skip header line
            if (line < eol && (*line == 'N' || *line == 'n')) {
                continue;
            }

            // Parse fields: we need field[6] (inode) and field[7] (path)
            const char* fields[8] = {};
            int nfields = 0;
            const char* fp = line;
            while (fp < eol && nfields < 8) {
                while (fp < eol && (*fp == ' ' || *fp == '\t')) {
                    ++fp;
                }
                if (fp >= eol) {
                    break;
                }
                fields[nfields++] = fp;
                while (fp < eol && *fp != ' ' && *fp != '\t') {
                    ++fp;
                }
            }

            // Need at least 8 fields (with path)
            if (nfields < 8) {
                continue;
            }

            // Extract path field (field[7] to end of line)
            std::string sock_path(fields[7], eol - fields[7]);
            // Trim trailing whitespace
            while (!sock_path.empty() && (sock_path.back() == ' ' || sock_path.back() == '\t'
                    || sock_path.back() == '\n')) {
                sock_path.pop_back();
            }

            if (sock_path == path) {
                // Extract inode (field[6])
                std::string inode(fields[6]);
                size_t end = inode.find_first_of(" \t\n");
                if (end != std::string::npos) {
                    inode.erase(end);
                }
                if (inode != "0") {
                    target_inodes[inode] = true;
                }
            }
        }
    }

    ReferenceHolder<QoreListNode> rv(new QoreListNode(bigIntTypeInfo), xsink);

    if (target_inodes.empty()) {
        return rv.release();
    }

    // Scan /proc/<pid>/fd to find PIDs with matching socket inodes
    DIR* procdir = opendir("/proc");
    if (!procdir) {
        xsink->raiseErrnoException("PROCESS-GETPIDSFORUNIXSOCKET-ERROR", errno, "cannot open /proc");
        return nullptr;
    }
    unsigned count = 0;

    std::unordered_map<int, bool> found_pids;
    struct dirent* entry;
    while ((entry = readdir(procdir)) != nullptr) {
        char* endptr;
        long pid_val = strtol(entry->d_name, &endptr, 10);
        if (*endptr != '\0' || pid_val <= 0) {
            continue;
        }

        // there is one entry for each process in the system
        if (!(++count % 100) && qore_check_cancel(xsink, "Process::getPidsForUnixSocket")) {
            closedir(procdir);
            return nullptr;
        }

        QoreStringMaker fd_path("/proc/%ld/fd", pid_val);
        // a sandbox can hide the descriptors of a process without failing the scan
        if (!sandbox_allows_read(fd_path.c_str())) {
            continue;
        }
        DIR* fddir = opendir(fd_path.c_str());
        if (!fddir) {
            continue;
        }

        struct dirent* fd_entry;
        bool found = false;
        while ((fd_entry = readdir(fddir)) != nullptr) {
            // a process can have many descriptors
            if (!(++count % 100) && qore_check_cancel(xsink, "Process::getPidsForUnixSocket")) {
                closedir(fddir);
                closedir(procdir);
                return nullptr;
            }
            QoreStringMaker link_path("%s/%s", fd_path.c_str(), fd_entry->d_name);
            char target[256];
            ssize_t len = readlink(link_path.c_str(), target, sizeof(target) - 1);
            if (len <= 0) {
                continue;
            }
            target[len] = '\0';

            // Check for "socket:[INODE]"
            if (strncmp(target, "socket:[", 8) != 0) {
                continue;
            }
            char* inode_start = target + 8;
            char* inode_end = strchr(inode_start, ']');
            if (!inode_end) {
                continue;
            }
            std::string inode(inode_start, inode_end - inode_start);
            if (target_inodes.count(inode)) {
                found = true;
                break;
            }
        }
        closedir(fddir);

        if (found) {
            found_pids[(int)pid_val] = true;
        }
    }
    closedir(procdir);

    for (const auto& kv : found_pids) {
        rv->push((int64)kv.first, xsink);
    }

    return rv.release();
}
#elif defined(__APPLE__) && defined(__MACH__)
QoreListNode* ProcessPriv::getPidsForUnixSocket(const char* path, ExceptionSink* xsink) {
    if (!path || !*path) {
        xsink->raiseException("PROCESS-GETPIDSFORUNIXSOCKET-ERROR", "socket path must not be empty");
        return nullptr;
    }

    ReferenceHolder<QoreListNode> rv(new QoreListNode(bigIntTypeInfo), xsink);

    // Get list of all PIDs
    int numPids = proc_listpids(PROC_ALL_PIDS, 0, nullptr, 0);
    if (numPids <= 0) {
        return rv.release();
    }

    std::vector<pid_t> pids(numPids);
    numPids = proc_listpids(PROC_ALL_PIDS, 0, pids.data(), numPids * sizeof(pid_t));
    numPids /= sizeof(pid_t);

    std::unordered_map<int, bool> found_pids;

    for (int i = 0; i < numPids; i++) {
        if (pids[i] == 0) {
            continue;
        }

        // Get file descriptor list for this PID
        int bufsize = proc_pidinfo(pids[i], PROC_PIDLISTFDS, 0, nullptr, 0);
        if (bufsize <= 0) {
            continue;
        }

        std::vector<char> buf(bufsize);
        int actual = proc_pidinfo(pids[i], PROC_PIDLISTFDS, 0, buf.data(), bufsize);
        if (actual <= 0) {
            continue;
        }

        int numFds = actual / sizeof(struct proc_fdinfo);
        struct proc_fdinfo* fdinfo = reinterpret_cast<struct proc_fdinfo*>(buf.data());

        for (int j = 0; j < numFds; j++) {
            if (fdinfo[j].proc_fdtype != PROX_FDTYPE_SOCKET) {
                continue;
            }

            struct socket_fdinfo si;
            int siSize = proc_pidfdinfo(pids[i], fdinfo[j].proc_fd,
                PROC_PIDFDSOCKETINFO, &si, sizeof(si));
            if (siSize != sizeof(si)) {
                continue;
            }

            // Check for Unix domain socket matching the target path
            if (si.psi.soi_family == AF_UNIX && si.psi.soi_kind == SOCKINFO_UN) {
                const char* sock_path = si.psi.soi_proto.pri_un.unsi_addr.ua_sun.sun_path;
                if (sock_path[0] != '\0' && strcmp(sock_path, path) == 0) {
                    if (!found_pids.count(pids[i])) {
                        found_pids[pids[i]] = true;
                    }
                    break;
                }
            }
        }
    }

    for (const auto& kv : found_pids) {
        rv->push((int64)kv.first, xsink);
    }

    return rv.release();
}
#elif defined(__FreeBSD__) || defined(__DragonFly__)
QoreListNode* ProcessPriv::getPidsForUnixSocket(const char* path, ExceptionSink* xsink) {
    if (!path || !*path) {
        xsink->raiseException("PROCESS-GETPIDSFORUNIXSOCKET-ERROR", "socket path must not be empty");
        return nullptr;
    }

    ReferenceHolder<QoreListNode> rv(new QoreListNode(bigIntTypeInfo), xsink);

    // Get list of all processes
    int mib_procs[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
    size_t procs_len = 0;
    if (sysctl(mib_procs, 3, nullptr, &procs_len, nullptr, 0) < 0) {
        return rv.release();
    }

    std::vector<char> procs_buf(procs_len);
    if (sysctl(mib_procs, 3, procs_buf.data(), &procs_len, nullptr, 0) < 0) {
        return rv.release();
    }

    int num_procs = procs_len / sizeof(struct kinfo_proc);
    struct kinfo_proc* procs = reinterpret_cast<struct kinfo_proc*>(procs_buf.data());

    std::unordered_map<int, bool> found_pids;

    for (int i = 0; i < num_procs; i++) {
        pid_t pid = procs[i].ki_pid;
        if (pid <= 0) {
            continue;
        }

        // Get file descriptors for this PID
        int mib_fd[4] = {CTL_KERN, KERN_PROC, KERN_PROC_FILEDESC, pid};
        size_t fd_len = 0;
        if (sysctl(mib_fd, 4, nullptr, &fd_len, nullptr, 0) < 0) {
            continue;
        }

        std::vector<char> fd_buf(fd_len);
        if (sysctl(mib_fd, 4, fd_buf.data(), &fd_len, nullptr, 0) < 0) {
            continue;
        }

        char* p = fd_buf.data();
        char* end = p + fd_len;
        while (p < end) {
            struct kinfo_file* kf = reinterpret_cast<struct kinfo_file*>(p);
            if (kf->kf_structsize == 0) {
                break;
            }

            if (kf->kf_type == KF_TYPE_SOCKET
                && kf->kf_sock_domain == AF_UNIX) {
                // Check socket path via kf_path
                if (kf->kf_path[0] != '\0' && strcmp(kf->kf_path, path) == 0) {
                    if (!found_pids.count(pid)) {
                        found_pids[pid] = true;
                    }
                    break;
                }
            }

            p += kf->kf_structsize;
        }
    }

    for (const auto& kv : found_pids) {
        rv->push((int64)kv.first, xsink);
    }

    return rv.release();
}
#else
QoreListNode* ProcessPriv::getPidsForUnixSocket(const char* path, ExceptionSink* xsink) {
    xsink->raiseException("PROCESS-GETPIDSFORUNIXSOCKET-UNSUPPORTED-ERROR",
        "getPidsForUnixSocket() is not supported on this platform");
    return nullptr;
}
#endif

void ProcessPriv::endRunProcesses(ExceptionSink* xsink) {
    try {
        AutoLocker lock(mtx_process_status);
        // the processes that a shell started for the command (such as those of a pipeline) are in the process group of
        // the child
        killGroupLocked(m_process->id());
    } catch (const std::exception& ex) {
        xsink->raiseException("PROCESS-TERMINATE-ERROR", "Cannot terminate process: %s", ex.what());
    }
    // finds a child that has already ended, or ends one that is not the leader of a process group
    terminate(xsink);
}

void ProcessPriv::endRun(ExceptionSink* xsink) {
    // the errors here do not replace the one that ended the call: they follow it
    ExceptionSink end_xsink;
    // there is no child if the start failed before it
    if (m_process) {
        endRunProcesses(&end_xsink);
    }
    // the I/O thread does not wait for the end of the child, or for a process that keeps the output open
    m_asio_ctx.stop();
    // the streams given are assigned to the calling thread again, and the errors of the background threads are raised
    finalizeStreams(&end_xsink);
    xsink->assimilate(end_xsink);
}

QoreHashNode* ProcessPriv::run(const char* command, const QoreListNode* arguments,
        const QoreHashNode* opts, int64 timeout_ms, ExceptionSink* xsink) {
    // Create process
    ReferenceHolder<ProcessPriv> proc(new ProcessPriv(command, arguments, opts, xsink), xsink);
    ReferenceHolder<QoreHashNode> rv(xsink);
    if (!*xsink) {
        rv = proc->getRunResult(timeout_ms, xsink);
    }
    if (*xsink) {
        // the start failed, or the child can still be running (ex: after an interrupted wait): no other code has the
        // object, so the child is ended
        proc->endRun(xsink);
        return nullptr;
    }
    return rv.release();
}

QoreHashNode* ProcessPriv::getRunResult(int64 timeout_ms, ExceptionSink* xsink) {
    // Wait for completion
    bool finished;
    if (timeout_ms > 0) {
        finished = wait(timeout_ms, xsink);
    } else {
        finished = wait(xsink);
    }

    if (*xsink) {
        return nullptr;
    }

    // Collect stdout
    SimpleRefHolder<QoreStringNode> stdout_str(new QoreStringNode);
    while (true) {
        QoreStringNode* chunk = readStdout(4096, xsink);
        if (*xsink) {
            return nullptr;
        }
        if (!chunk) {
            break;
        }
        stdout_str->concat(chunk->c_str(), chunk->size());
        chunk->deref();
    }

    // Collect stderr
    SimpleRefHolder<QoreStringNode> stderr_str(new QoreStringNode);
    while (true) {
        QoreStringNode* chunk = readStderr(4096, xsink);
        if (*xsink) {
            return nullptr;
        }
        if (!chunk) {
            break;
        }
        stderr_str->concat(chunk->c_str(), chunk->size());
        chunk->deref();
    }

    // Build result hash
    ReferenceHolder<QoreHashNode> rv(new QoreHashNode(hashdeclProcessResult, xsink), xsink);
    rv->setKeyValue("stdout", stdout_str.release(), xsink);
    rv->setKeyValue("stderr", stderr_str.release(), xsink);
    rv->setKeyValue("exit_code", exitCode(xsink), xsink);
    rv->setKeyValue("ok", finished, xsink);

    // If process didn't finish (timeout), terminate it and the other processes of its process group, which can hold its
    // output open
    if (!finished) {
        endRunProcesses(xsink);
        if (*xsink) {
            return nullptr;
        }
        // Ensure background I/O is drained before destruction; otherwise the async thread can outlive buffers and
        // segfault during teardown.
        wait(xsink);
        if (*xsink) {
            return nullptr;
        }
    }

    return rv.release();
}

QoreStringNode* ProcessPriv::getExecutablePath(int pid, ExceptionSink* xsink) {
#ifdef __linux__
    // Boost reads the /proc/PID/exe link on Linux
    {
        QoreStringMaker link("/proc/%d/exe", pid);
        if (check_sandbox_read(link.c_str(), xsink)) {
            return nullptr;
        }
    }
#endif
    // Boost reports ENOTSUP on platforms where ext::exe is not implemented
    boost::system::error_code ec;
    auto exe = boost::process::v2::ext::exe(pid, ec);
    if (ec) {
        if (ec.value() == ENOTSUP) {
            xsink->raiseException("PROCESS-GETEXECUTABLEPATH-UNSUPPORTED-ERROR",
                "getExecutablePath() is not supported on this platform");
        } else {
            xsink->raiseException("PROCESS-GETEXECUTABLEPATH-ERROR", "cannot get the executable path for PID %d: %s",
                pid, ec.message().c_str());
        }
        return nullptr;
    }
    return new QoreStringNode(exe.string());
}

#include <dlfcn.h>
#if defined(__GLIBC__)
#include <malloc.h>
#elif defined(__APPLE__) && defined(__MACH__)
#include <malloc/malloc.h>
#endif

bool ProcessPriv::releaseFreeMemory() {
#ifndef _WIN32
    // jemalloc exports mallctl() when it is the allocator of the process: when it is linked into libqore on musl,
    // preloaded, or the system allocator (FreeBSD); it is looked up at runtime, since it is not known at build time
    typedef int (*mallctl_t)(const char* name, void* oldp, size_t* oldlenp, void* newp, size_t newlen);
    static mallctl_t mallctl_func = reinterpret_cast<mallctl_t>(dlsym(RTLD_DEFAULT, "mallctl"));
    if (mallctl_func) {
        // the bytes of resident pages mapped by the allocator, from freshly refreshed statistics; false if jemalloc
        // was built without statistics
        auto resident = [](mallctl_t mallctl, size_t& bytes) -> bool {
            uint64_t epoch = 1;
            size_t len = sizeof(epoch);
            if (mallctl("epoch", &epoch, &len, &epoch, len)) {
                return false;
            }
            len = sizeof(bytes);
            return !mallctl("stats.resident", &bytes, &len, nullptr, 0);
        };
        size_t before = 0;
        bool have_stats = resident(mallctl_func, before);
        // 4096 is MALLCTL_ARENAS_ALL: purge the unused pages of every arena
        if (mallctl_func("arena.4096.purge", nullptr, nullptr, nullptr, 0)) {
            return false;
        }
        size_t after = 0;
        if (have_stats && resident(mallctl_func, after)) {
            return after < before;
        }
        // without statistics, the purge cannot tell how much it released
        return true;
    }
#endif
#if defined(__GLIBC__)
    // returns 1 if memory was returned to the system
    return malloc_trim(0) == 1;
#elif defined(__APPLE__) && defined(__MACH__)
    // returns the number of bytes released; the system allocator returns freed memory to the system on its own
    // schedule, so there can be nothing left to release
    return malloc_zone_pressure_relief(nullptr, 0) > 0;
#else
    return false;
#endif
}

QoreHashNode* ProcessPriv::getSystemMemoryInfo(ExceptionSink* xsink) {
#if defined(__linux__)
    return getSystemMemoryInfoLinux(xsink);
#elif defined(__APPLE__) && defined(__MACH__)
    return getSystemMemoryInfoDarwin(xsink);
#else
    // an implementation is required for each platform
    xsink->raiseException("PROCESS-GETSYSTEMMEMORYINFO-UNSUPPORTED-ERROR",
        "getSystemMemoryInfo() is not supported on this platform");
    return nullptr;
#endif
}

#if defined(__linux__)
#include <fstream>
#include <sstream>
#include <string>

//! Reads a numeric byte value from a cgroup file
/** @return the value, or -1 if there is none (ex: "max" or no file) or if a sandbox denies access (an exception
    is raised)
*/
static int64 read_cgroup_bytes(const std::string& path, ExceptionSink* xsink) {
    if (check_sandbox_read(path.c_str(), xsink)) {
        return -1;
    }
    std::ifstream f(path);
    std::string line;
    if (!f || !std::getline(f, line) || line.empty() || !isdigit(line[0])) {
        return -1;
    }
    return strtoll(line.c_str(), nullptr, 10);
}

//! Reads a value in bytes from the memory.stat file of a cgroup
/** @return the value, or -1 if there is none (ex: no file) or if a sandbox denies access (an exception is raised)
*/
static int64 read_cgroup_stat(const std::string& path, const char* key, ExceptionSink* xsink) {
    if (check_sandbox_read(path.c_str(), xsink)) {
        return -1;
    }
    std::ifstream f(path);
    std::string name;
    int64 value;
    while (f >> name >> value) {
        if (name == key) {
            return value;
        }
    }
    return -1;
}

//! Updates the limit and remaining memory with the memory controller of the given cgroup directory
/** The usage of a cgroup includes the file cache, which the kernel frees when the limit is reached, so the inactive
    file cache does not count as used (qoretechnologies/module-process#93).  Shared memory and tmpfs files do: they
    are in "file" (v1: "cache"), but can only be swapped, so these values must not be used here.  The active file cache
    and reclaimable kernel memory deliberately count as used too: the result is a value on the safe side.

    @return 0 for success, -1 if a sandbox denies access (an exception is raised)
*/
static int check_cgroup(const std::string& dir, const char* limit_file, const char* usage_file,
        const char* inactive_key, int64& limit, int64& remaining, ExceptionSink* xsink) {
    int64 l = read_cgroup_bytes(dir + limit_file, xsink);
    if (*xsink) {
        return -1;
    }
    // cgroup v1 reports no limit as a value close to the maximum 64-bit value
    if (l <= 0 || l >= (1LL << 60)) {
        return 0;
    }
    if (limit == -1 || l < limit) {
        limit = l;
    }
    int64 usage = read_cgroup_bytes(dir + usage_file, xsink);
    if (*xsink) {
        return -1;
    }
    if (usage > 0) {
        int64 inactive = read_cgroup_stat(dir + "/memory.stat", inactive_key, xsink);
        if (*xsink) {
            return -1;
        }
        if (inactive > 0) {
            // the two values are not read at the same time
            usage = usage > inactive ? usage - inactive : 0;
        }
    }
    int64 r = (usage >= 0 && usage < l) ? l - usage : 0;
    if (remaining == -1 || r < remaining) {
        remaining = r;
    }
    return 0;
}

QoreHashNode* ProcessPriv::getSystemMemoryInfoLinux(ExceptionSink* xsink) {
    if (check_sandbox_read("/proc/meminfo", xsink) || check_sandbox_read("/proc/self/cgroup", xsink)) {
        return nullptr;
    }
    std::ifstream meminfo("/proc/meminfo");
    if (!meminfo) {
        xsink->raiseErrnoException("PROCESS-GETSYSTEMMEMORYINFO-ERROR", errno, "cannot read /proc/meminfo");
        return nullptr;
    }
    int64 total = -1, available = -1, free_mem = 0, buffers = 0, cached = 0;
    std::string line;
    while (std::getline(meminfo, line)) {
        std::istringstream in(line);
        std::string key;
        int64 kb;
        if (!(in >> key >> kb)) {
            continue;
        }
        if (key == "MemTotal:") {
            total = kb * 1024;
        } else if (key == "MemAvailable:") {
            available = kb * 1024;
        } else if (key == "MemFree:") {
            free_mem = kb * 1024;
        } else if (key == "Buffers:") {
            buffers = kb * 1024;
        } else if (key == "Cached:") {
            cached = kb * 1024;
        }
    }
    if (total < 0) {
        xsink->raiseException("PROCESS-GETSYSTEMMEMORYINFO-ERROR", "MemTotal is missing in /proc/meminfo");
        return nullptr;
    }
    // kernels before 3.14 do not report MemAvailable
    if (available < 0) {
        available = free_mem + buffers + cached;
    }

    // apply the memory limits of the control groups of this process and their ancestors
    int64 limit = -1, remaining = -1;
    std::ifstream cgroup("/proc/self/cgroup");
    while (cgroup && std::getline(cgroup, line)) {
        // format: hierarchy-ID:controller-list:cgroup-path
        size_t p1 = line.find(':');
        size_t p2 = p1 == std::string::npos ? p1 : line.find(':', p1 + 1);
        if (p2 == std::string::npos) {
            continue;
        }
        std::string controllers = line.substr(p1 + 1, p2 - p1 - 1);
        std::string path = line.substr(p2 + 1);
        const char* root;
        const char* limit_file;
        const char* usage_file;
        // the inactive file cache of the cgroup and its descendants in memory.stat, as their usage is counted too
        const char* inactive_key;
        if (controllers.empty()) {
            // cgroup v2
            root = "/sys/fs/cgroup";
            limit_file = "/memory.max";
            usage_file = "/memory.current";
            inactive_key = "inactive_file";
        } else if (("," + controllers + ",").find(",memory,") != std::string::npos) {
            // cgroup v1
            root = "/sys/fs/cgroup/memory";
            limit_file = "/memory.limit_in_bytes";
            usage_file = "/memory.usage_in_bytes";
            inactive_key = "total_inactive_file";
        } else {
            continue;
        }
        // in a container, the cgroup root is usually the container's own cgroup, so it is checked in any case
        if (check_cgroup(root, limit_file, usage_file, inactive_key, limit, remaining, xsink)) {
            return nullptr;
        }
        while (path.size() > 1) {
            if (check_cgroup(root + path, limit_file, usage_file, inactive_key, limit, remaining, xsink)) {
                return nullptr;
            }
            path.erase(path.rfind('/'));
        }
    }
    if (remaining != -1 && remaining < available) {
        available = remaining;
    }

    ReferenceHolder<QoreHashNode> rv(new QoreHashNode(hashdeclSystemMemoryInfo, xsink), xsink);
    rv->setKeyValue("total", total, xsink);
    rv->setKeyValue("available", available, xsink);
    if (limit != -1) {
        rv->setKeyValue("limit", limit, xsink);
    }
    return rv.release();
}
#endif

#if defined(__APPLE__) && defined(__MACH__)
#include <sys/sysctl.h>

QoreHashNode* ProcessPriv::getSystemMemoryInfoDarwin(ExceptionSink* xsink) {
    uint64_t total = 0;
    size_t len = sizeof(total);
    if (sysctlbyname("hw.memsize", &total, &len, nullptr, 0)) {
        xsink->raiseErrnoException("PROCESS-GETSYSTEMMEMORYINFO-ERROR", errno, "sysctl(hw.memsize) failed");
        return nullptr;
    }

    vm_statistics64_data_t vmstat;
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    kern_return_t kr = host_statistics64(mach_host_self(), HOST_VM_INFO64, (host_info64_t)&vmstat, &count);
    if (kr != KERN_SUCCESS) {
        xsink->raiseException("PROCESS-GETSYSTEMMEMORYINFO-ERROR", "host_statistics64() returned %d: %s", (int)kr,
            mach_error_string(kr));
        return nullptr;
    }
    // free and inactive pages can be allocated without swapping
    int64 available = ((int64)vmstat.free_count + (int64)vmstat.inactive_count) * (int64)vm_kernel_page_size;

    // apply the memory limit of this process (the jetsam limit), which is enforced on the physical footprint;
    // limit_bytes_remaining is only reported by kernels supporting TASK_VM_INFO revision 4 and is 0 if there is
    // no limit
    int64 limit = -1;
    task_vm_info_data_t vminfo;
    count = TASK_VM_INFO_COUNT;
    kr = task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&vminfo), &count);
    if (kr != KERN_SUCCESS) {
        xsink->raiseException("PROCESS-GETSYSTEMMEMORYINFO-ERROR", "task_info() returned %d: %s", static_cast<int>(kr),
            mach_error_string(kr));
        return nullptr;
    }
    if (count >= TASK_VM_INFO_REV4_COUNT && vminfo.limit_bytes_remaining > 0) {
        int64 remaining = static_cast<int64>(vminfo.limit_bytes_remaining);
        limit = static_cast<int64>(vminfo.phys_footprint) + remaining;
        if (remaining < available) {
            available = remaining;
        }
    }

    ReferenceHolder<QoreHashNode> rv(new QoreHashNode(hashdeclSystemMemoryInfo, xsink), xsink);
    rv->setKeyValue("total", (int64)total, xsink);
    rv->setKeyValue("available", available, xsink);
    if (limit != -1) {
        rv->setKeyValue("limit", limit, xsink);
    }
    return rv.release();
}
#endif
