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

#ifndef PROCESSPRIV_H
#define PROCESSPRIV_H

// std
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <unistd.h>
#include <vector>
#include <unordered_map>

// boost
// A child process is started with fork() and runs only async-signal-safe code until it executes the command: the
// launcher must not notify the io_context of the fork, since the child's notification creates the reactor again
// (descriptors, locks, allocation, and possible exceptions that would unwind the child's copy of the program); the
// child never uses the context, and the parent's notifications do nothing for the services that the context has when
// the child is started (the process handle and its signal set are created afterwards)
#define BOOST_PROCESS_V2_DISABLE_NOTIFY_FORK 1
#include <boost/asio.hpp>
#include <boost/process.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/system/error_code.hpp>

// qore
#include <qore/Qore.h>
#include <qore/QoreSandboxManager.h>
#include "ProcessStreams.h"
#include <qore/OutputStream.h>
#include <qore/InputStream.h>

#include <sys/resource.h>

// Resource limit settings (forward declaration, defined in processpriv.cpp)
struct resource_limits;

DLLLOCAL extern qore_classid_t CID_PROCESS;
DLLLOCAL extern QoreClass* QC_PROCESS;

namespace bp = boost::process::v2;

typedef std::unordered_map<bp::environment::key, bp::environment::value> env_t;

//! The exceptions raised on the background I/O thread, rethrown in a thread that waits for the process
/** An exception is counted as active on the thread that raises it until it is handled there.  The exceptions of this
    sink are raised on the I/O thread and handled in another thread, so they are not counted on any thread: the I/O
    thread raises them in a sink of its own and hands them over with take().  Raising them here directly would leave
    them counted on the I/O thread, which ends with active exceptions (an assertion in debug builds of the library),
    while the thread that handles them would release a count that it never had.
*/
class BackgroundExceptionSink : public ExceptionSink {
public:
    DLLLOCAL BackgroundExceptionSink() {
        markExternallyManaged();
    }

    //! Takes the exceptions raised in the given sink on the current thread, which then no longer counts them.
    /** Serialized by its own lock so the asio I/O thread and the opts.stdin feeder thread can safely record
        exceptions concurrently without racing on the sink.
    */
    DLLLOCAL void take(ExceptionSink& xs) {
        if (xs) {
            xs.markExternallyManaged();
            AutoLocker al(lck);
            assimilate(xs);
        }
    }

    //! Moves any recorded exceptions into the target sink under the lock.
    DLLLOCAL void drainInto(ExceptionSink* xsink) {
        AutoLocker al(lck);
        if (ExceptionSink::operator bool()) {
            xsink->assimilate(*this);
        }
    }

private:
    QoreThreadLock lck;
};

//! The number of children created with fork() in the line of processes that leads to the current process
/** Incremented in each child created with fork(); a ProcessPriv object made in an earlier generation was made in a
    parent of the current process, where its background I/O thread runs and whose child it represents
*/
DLLLOCAL extern std::atomic<unsigned> process_fork_generation;

//! The result of ProcessPriv::sendVerifiedSignal() and ProcessPriv::terminateVerified()
/** The values are those of the members of the ProcessSignalResult enum, in the order given there
*/
enum ProcessSignalResultCode : int {
    //! an exception was raised
    PSR_ERROR = -1,
    //! the signal was delivered to the process that the object refers to
    PSR_SENT = 0,
    //! the process has ended; no signal was sent
    PSR_ENDED = 1,
    //! the object cannot tell that the PID still belongs to the process; no signal was sent
    PSR_UNVERIFIABLE = 2,
};

//! Registers the fork handlers of ProcessPriv and of the Boost.Asio state it uses; returns -1 if there is no memory
DLLLOCAL int process_priv_register_fork_handlers();

//! Removes the fork handlers registered with process_priv_register_fork_handlers()
DLLLOCAL void process_priv_unregister_fork_handlers();

//! Test-only hold point ("ready_fifo:go_fifo"): writes one byte (non-blocking) to ready_fifo and blocks until it has
//! read one byte from go_fifo
DLLLOCAL void process_test_hold_point(const std::string& spec);

class ProcessPriv : public AbstractPrivateData {
public:
    DLLLOCAL ProcessPriv(pid_t pid, ExceptionSink* xsink);

    //! Starts a process
    /** If an exception is raised, the background threads can be running, the streams given can still be assigned to
        them, and the child can be running: the caller calls finalizeStreams() without the lock that serializes the
        starts, since the threads can run Qore code that waits for it, and then releases the object, which ends the
        child.
    */
    DLLLOCAL ProcessPriv(const char* command, const QoreListNode* arguments, const QoreHashNode* opts, ExceptionSink* xsink);

    //! Checks that a command or argument string contains no embedded NUL byte
    DLLLOCAL static bool checkNoNul(const QoreString& str, const char* err, const char* what, ExceptionSink* xsink);

    //! Joins the background I/O and stdin-feeder threads and rethrows any pending background exceptions
    DLLLOCAL void finalizeStreams(ExceptionSink* xsink);

    //! Returns the cached QORE_PROCESS_TEST_DEFER_FAIL setting (read once at construction, for tests only)
    DLLLOCAL const std::string& getTestDeferFail() const {
        return test_defer_fail;
    }

    //! Returns the cached QORE_PROCESS_TEST_REAPER_ATTACH_FIFO setting ("ready_fifo:go_fifo", for tests only)
    DLLLOCAL const std::string& getTestReaperAttachFifo() const {
        return test_reaper_attach_fifo;
    }

    //! Returns the cached QORE_PROCESS_TEST_REAPER_SHRINK_FIFO setting (for tests only)
    DLLLOCAL const std::string& getTestReaperShrinkFifo() const {
        return test_reaper_shrink_fifo;
    }

    //! Deletes the process object; a reaped child is released first, so that the object does not signal its PID
    DLLLOCAL void releaseProcess();

    //! Returns true if the object was made in a parent of the current process, which was created with fork()
    /** Such an object cannot be used: its background I/O thread does not exist in the current process, and its child
        process is a child of the parent.  It cannot be deleted either, since deleting it would wait for that thread
        and stop the parent's child; it is abandoned in the child process.
    */
    DLLLOCAL bool inheritedByFork() const {
        return fork_generation != process_fork_generation.load(std::memory_order_relaxed);
    }

    DLLLOCAL int exitCode(ExceptionSink* xsink);

    //! Returns the number of the signal that ended the process, or -1 if no signal ended it or its end is not known
    DLLLOCAL int termSignal(ExceptionSink* xsink);

    DLLLOCAL int id(ExceptionSink* xsink);

    DLLLOCAL bool valid(ExceptionSink* xsink);

    DLLLOCAL bool running(ExceptionSink* xsink);

    DLLLOCAL bool wait(ExceptionSink* xsink);

    DLLLOCAL bool wait(int64 t, ExceptionSink* xsink);

    DLLLOCAL bool detach(ExceptionSink* xsink);

    //! Sends SIGKILL to the process and returns; the end is collected by running() and wait()
    DLLLOCAL bool terminate(ExceptionSink* xsink);

    //! Send a signal to the child process.
    DLLLOCAL bool sendSignal(int sig, ExceptionSink* xsink);

    //! Sends a signal only if it can only reach the process that the object refers to
    /** @param sig the signal
        @param err_name the exception raised if the signal cannot be sent to a process that still runs

        @return a ProcessSignalResultCode
    */
    DLLLOCAL int sendVerifiedSignal(int sig, ExceptionSink* xsink, const char* err_name = "PROCESS-SIGNAL-ERROR");

    //! Sends SIGKILL as with sendVerifiedSignal() and returns; the end is collected by running() and wait()
    DLLLOCAL int terminateVerified(ExceptionSink* xsink) {
        return sendVerifiedSignal(SIGKILL, xsink, "PROCESS-TERMINATE-ERROR");
    }

    //! Returns true if sendVerifiedSignal() can guarantee the identity of the process
    DLLLOCAL bool hasVerifiedSignals(ExceptionSink* xsink);

    //! Read up to \c n bytes from process's stderr.
    DLLLOCAL QoreStringNode* readStderr(size_t n, ExceptionSink* xsink);

    //! Read up to \c n bytes from process's stderr. Wait up to \c millis milliseconds if there is no data.
    DLLLOCAL QoreStringNode* readStderrTimeout(size_t n, int64 millis, ExceptionSink* xsink);

    //! Read up to \c n bytes from process's stdout.
    DLLLOCAL QoreStringNode* readStdout(size_t n, ExceptionSink* xsink);

    //! Read up to \c n bytes from process's stdout. Wait up to \c millis milliseconds if there is no data.
    DLLLOCAL QoreStringNode* readStdoutTimeout(size_t n, int64 millis, ExceptionSink* xsink);

    //! Read up to \c n bytes from process's stderr.
    DLLLOCAL BinaryNode* readStderrBinary(size_t n, ExceptionSink* xsink);

    //! Read up to \c n bytes from process's stderr. Wait up to \c millis milliseconds if there is no data.
    DLLLOCAL BinaryNode* readStderrBinaryTimeout(size_t n, int64 millis, ExceptionSink* xsink);

    //! Read up to \c n bytes from process's stdout.
    DLLLOCAL BinaryNode* readStdoutBinary(size_t n, ExceptionSink* xsink);

    //! Read up to \c n bytes from process's stdout. Wait up to \c millis milliseconds if there is no data.
    DLLLOCAL BinaryNode* readStdoutBinaryTimeout(size_t n, int64 millis, ExceptionSink* xsink);

    //! Write to child process's stdin.
    DLLLOCAL void write(const char* val, size_t n, ExceptionSink* xsink);

    //! Close stdin pipe to signal EOF to child process.
    DLLLOCAL void closeStdin(ExceptionSink* xsink) {
        closeStdin(false, 0, xsink);
    }

    //! Close stdin pipe to signal EOF to child process, with an optional timeout for pending writes.
    DLLLOCAL void closeStdin(bool has_timeout, int64 timeout_ms, ExceptionSink* xsink);

    //! Return an InputStream reading directly from child process's stdout pipe.
    DLLLOCAL QoreObject* getStdoutStream(ExceptionSink* xsink);

    //! Return an InputStream reading directly from child process's stderr pipe.
    DLLLOCAL QoreObject* getStderrStream(ExceptionSink* xsink);

    //! Return an OutputStream writing directly to child process's stdin pipe.
    DLLLOCAL QoreObject* getStdinStream(ExceptionSink* xsink);

    DLLLOCAL static boost::filesystem::path optsPath(const char* command, const QoreHashNode* opts, ExceptionSink* xsink);

    //! Returns the current environment as a hash, read under the environment lock
    DLLLOCAL static QoreHashNode* getEnvironment(ExceptionSink* xsink);

    DLLLOCAL static QoreHashNode* getMemorySummaryInfo(int pid, ExceptionSink* xsink);

    DLLLOCAL static bool checkPid(int pid, ExceptionSink* xsink);

    DLLLOCAL static void terminate(int pid, ExceptionSink* xsink);

    DLLLOCAL static void waitForTermination(int pid, ExceptionSink* xsink);

    DLLLOCAL static int64 getDescriptorCount(ExceptionSink* xsink, int pid);

    //! Run a command and return stdout, stderr, and exit code
    DLLLOCAL static QoreHashNode* run(const char* command, const QoreListNode* arguments,
        const QoreHashNode* opts, int64 timeout_ms, ExceptionSink* xsink);

    //! Get resource usage for the process
    DLLLOCAL QoreHashNode* getResourceUsage(ExceptionSink* xsink);

    //! Get resource usage for a specific PID (static)
    DLLLOCAL static QoreHashNode* getResourceUsage(int pid, ExceptionSink* xsink);

    //! Get child PIDs of the process
    DLLLOCAL QoreListNode* getChildPids(ExceptionSink* xsink);

    //! Get child PIDs for a specific PID (static)
    DLLLOCAL static QoreListNode* getChildPids(int pid, ExceptionSink* xsink);

    //! Get command line for a specific PID (static)
    DLLLOCAL static QoreStringNode* getCommandLine(int pid, ExceptionSink* xsink);

    //! returns the start time of a process in clock ticks since boot (Linux) or microseconds (macOS)
    DLLLOCAL static int64 getStartTime(int pid, ExceptionSink* xsink);

    //! returns the parent PID of a process
    DLLLOCAL static int64 getParentPid(int pid, ExceptionSink* xsink);

    //! returns the name of a process as the kernel records it
    DLLLOCAL static QoreStringNode* getName(int pid, ExceptionSink* xsink);

    //! returns a ProcessInfo hash for a process
    DLLLOCAL static QoreHashNode* getInfo(int pid, ExceptionSink* xsink);

    //! Get the path to the executable of a specific PID (static)
    DLLLOCAL static QoreStringNode* getExecutablePath(int pid, ExceptionSink* xsink);

    //! Get system memory information (static)
    DLLLOCAL static QoreHashNode* getSystemMemoryInfo(ExceptionSink* xsink);

    //! Returns free memory held by the allocator of the current process to the operating system (static)
    DLLLOCAL static bool releaseFreeMemory();

    //! Get PIDs listening on a TCP port (static)
    DLLLOCAL static QoreListNode* getPidsForPort(int port, ExceptionSink* xsink);

    //! Get PIDs using a Unix domain socket (static)
    DLLLOCAL static QoreListNode* getPidsForUnixSocket(const char* path, ExceptionSink* xsink);

    //! Terminate the process and all its children
    DLLLOCAL bool terminateTree(ExceptionSink* xsink);

    //! Returns true if the current thread is this Process's own I/O thread or stdin feeder thread.
    DLLLOCAL bool isOnBackgroundThread() const {
        int tid = q_gettid();
        return tid > 0
            && (m_asio_qtid.load(std::memory_order_acquire) == tid
                || m_stdin_feeder_qtid.load(std::memory_order_acquire) == tid);
    }

    //! Returns true if the current thread is this Process's own I/O thread.
    DLLLOCAL bool isOnAsioThread() const {
        int tid = q_gettid();
        return tid > 0 && m_asio_qtid.load(std::memory_order_acquire) == tid;
    }

    //! Signals the background threads to stop before handing destruction to the deferred reaper thread (qore#8900 fu2)
    DLLLOCAL void stopBackgroundThreadsForDefer() {
        stopStdinFeeder();
        m_asio_ctx.stop();
    }

protected:
    DLLLOCAL virtual ~ProcessPriv();

private:
    DLLLOCAL ResolvedCallReferenceNode* optsExecutor(const char* name, const QoreHashNode* opts, ExceptionSink* xsink);

    DLLLOCAL env_t optsEnv(const QoreHashNode* opts, ExceptionSink* xsink);
    DLLLOCAL std::string optsCwd(const QoreHashNode* opts, ExceptionSink* xsink);

    //! Processes the \c stdin option
    /** @return a duplicate of the descriptor of the File object given, which the caller closes, or -1 if no File
        object was given (an InputStream is set on the input buffer) or an exception was raised
    */
    DLLLOCAL int optsStdin(const QoreHashNode* opts, ExceptionSink* xsink);

    //! Processes the \c stdout or \c stderr option
    /** @return a duplicate of the descriptor of the File object given, which the caller closes, or -1 if no File
        object was given (an OutputStream is set on the output buffer) or an exception was raised
    */
    DLLLOCAL int optsStdout(const char* keyName, const QoreHashNode* opts, ExceptionSink* xsink);

    DLLLOCAL bool processCheck(ExceptionSink* xsink);

    DLLLOCAL bool processReadStdoutCheck(ExceptionSink* xsink);

    DLLLOCAL bool processReadStderrCheck(ExceptionSink* xsink);

    DLLLOCAL bool processWriteStdinCheck(ExceptionSink* xsink);

    //! Process exe arguments passed through constructor.
    DLLLOCAL bool processArgs(const QoreListNode* arguments, std::vector<std::string>& out, ExceptionSink* xsink);

    //! Prepare stdin ASIO buffer for use in async_write operation; returns the number of bytes extracted.
    DLLLOCAL size_t prepareStdinBuffer();

    DLLLOCAL void prepareClosures();

    //! Waits for the process started by run() and returns the result of run()
    /** If an exception is raised, the child can still be running, and the streams given can still be in use
    */
    DLLLOCAL QoreHashNode* getRunResult(int64 timeout_ms, ExceptionSink* xsink);

    DLLLOCAL void launchChild(ExceptionSink* xsink,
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
            bool killOnParentExit);

    DLLLOCAL void stopStdinFeeder();

    class OutputBuffer;

    //! Reads text for Process::readStdout() and Process::readStderr() (\a meth)
    DLLLOCAL QoreStringNode* readText(OutputBuffer& buf, const char* meth, size_t n, int64 millis,
            ExceptionSink* xsink);

    DLLLOCAL void getExitCode(ExceptionSink* xsink);

#if defined(__APPLE__) && defined(__MACH__)
    DLLLOCAL static QoreHashNode* getMemorySummaryInfoDarwin(int pid, ExceptionSink* xsink);
    DLLLOCAL static QoreHashNode* getSystemMemoryInfoDarwin(ExceptionSink* xsink);
#endif

#ifdef __linux__
    DLLLOCAL static QoreHashNode* getMemorySummaryInfoLinux(int pid, ExceptionSink* xsink);
    DLLLOCAL static QoreHashNode* getSystemMemoryInfoLinux(ExceptionSink* xsink);
    DLLLOCAL static QoreHashNode* getMemorySummaryInfoLinuxSmaps(ExceptionSink* xsink, int pid, QoreFile& f,
        ReferenceHolder<QoreHashNode>& rv);
#endif

#ifdef __sun__
    DLLLOCAL static QoreHashNode* getMemorySummaryInfoSolaris(int pid, ExceptionSink* xsink);
#endif

    //! Computes a steady_clock deadline for \a timeout_ms without overflowing steady_clock::rep.
    /** Returns false when \a timeout_ms is negative or would overflow steady_clock::time_point::max()
        (caller treats the wait as unbounded).
    */
    DLLLOCAL static bool computeSteadyDeadline(int64 timeout_ms, std::chrono::steady_clock::time_point& deadline) {
        if (timeout_ms < 0) {
            return false;
        }
        auto now = std::chrono::steady_clock::now();
        auto max_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::time_point::max() - now).count();
        if (timeout_ms >= max_ms) {
            return false;
        }
        deadline = now + std::chrono::milliseconds(timeout_ms);
        return true;
    }

    //! Block-based byte queue with O(1) amortized append/consume, releasing each block as soon as it is drained.
    class ChunkedByteQueue final {
    public:
        static constexpr size_t BlockSize = 64 * 1024;

        DLLLOCAL bool empty() const {
            return m_size == 0;
        }

        DLLLOCAL size_t size() const {
            return m_size;
        }

        //! Clears all queued blocks and releases their memory.
        DLLLOCAL void clear() {
            std::deque<std::vector<char>>().swap(m_blocks);
            m_head_offset = 0;
            m_size = 0;
        }

        //! Appends \a n bytes from \a src into 64 KiB blocks. Exception-safe: m_size always matches queued bytes.
        DLLLOCAL void append(const char* src, size_t n) {
            if (!src || !n) {
                return;
            }
            if (!m_blocks.empty()) {
                std::vector<char>& back = m_blocks.back();
                size_t room = back.size() < BlockSize ? BlockSize - back.size() : 0;
                if (n <= room) {
                    back.insert(back.end(), src, src + n);
                    m_size += n;
                    return;
                }
            }
            size_t tail_room = (!m_blocks.empty() && m_blocks.back().size() < BlockSize)
                ? (BlockSize - m_blocks.back().size())
                : 0;
            size_t first_copy = std::min(n, tail_room);
            size_t rem = n - first_copy;
            std::vector<std::vector<char>> extra;
            extra.reserve((rem + BlockSize - 1) / BlockSize);
            const char* p = src + first_copy;
            while (rem > 0) {
                size_t chunk = std::min(rem, BlockSize);
                std::vector<char> blk;
                blk.reserve(chunk);
                blk.insert(blk.end(), p, p + chunk);
                extra.push_back(std::move(blk));
                p += chunk;
                rem -= chunk;
            }
            if (first_copy > 0) {
                std::vector<char>& back = m_blocks.back();
                back.insert(back.end(), src, src + first_copy);
                m_size += first_copy;
            }
            for (auto& blk : extra) {
                size_t sz = blk.size();
                m_blocks.push_back(std::move(blk));
                m_size += sz;
            }
        }

        //! Copies up to \a n bytes to \a dest and removes them, freeing each exhausted block immediately.
        DLLLOCAL size_t read(char* dest, size_t n) {
            n = std::min(n, m_size);
            if (!n) {
                return 0;
            }
            consume(n, [&dest](const char* data, size_t len) {
                std::memcpy(dest, data, len);
                dest += len;
            });
            return n;
        }

        //! Appends up to \a n bytes to \a dest and removes them, freeing each exhausted block immediately.
        DLLLOCAL size_t read(QoreString* dest, size_t n) {
            n = std::min(n, m_size);
            if (!n) {
                return 0;
            }
            dest->reserve(dest->size() + n);
            consume(n, [dest](const char* data, size_t len) {
                dest->concat(data, len);
            });
            return n;
        }

        //! Appends up to \a n bytes to \a dest and removes them, freeing each exhausted block immediately.
        DLLLOCAL size_t read(BinaryNode* dest, size_t n) {
            n = std::min(n, m_size);
            if (!n) {
                return 0;
            }
            consume(n, [dest](const char* data, size_t len) {
                dest->append(data, len);
            });
            return n;
        }

        //! Returns the size of the data that view() gives without a copy
        DLLLOCAL size_t frontSize() const {
            return m_blocks.empty() ? 0 : m_blocks.front().size() - m_head_offset;
        }

        //! Returns the first \a n bytes, which stay in the queue; there must be as many
        /** @param n the number of bytes
            @param copy gets the bytes if they are not in one block

            @return the bytes, valid until the queue or \a copy is changed
        */
        DLLLOCAL const char* view(size_t n, std::vector<char>& copy) const {
            assert(n <= m_size);
            if (n <= frontSize()) {
                return m_blocks.empty() ? "" : m_blocks.front().data() + m_head_offset;
            }
            copy.clear();
            copy.reserve(n);
            size_t offset = m_head_offset;
            for (const std::vector<char>& block : m_blocks) {
                size_t len = std::min(n - copy.size(), block.size() - offset);
                copy.insert(copy.end(), block.data() + offset, block.data() + offset + len);
                offset = 0;
                if (copy.size() == n) {
                    break;
                }
            }
            return copy.data();
        }

        //! Removes the first \a n bytes, freeing each exhausted block immediately; there must be as many
        DLLLOCAL void remove(size_t n) {
            assert(n <= m_size);
            consume(n, [](const char*, size_t) {});
        }

        //! Extracts up to \a n bytes into \a dest, moving the front block without copying when possible.
        DLLLOCAL size_t extract(std::vector<char>& dest, size_t n) {
            n = std::min(n, m_size);
            if (!n) {
                dest.clear();
                return 0;
            }
            if (m_head_offset == 0 && m_blocks.front().size() <= n) {
                std::vector<char> blk = std::move(m_blocks.front());
                m_blocks.pop_front();
                size_t got = blk.size();
                m_size -= got;
                if (m_blocks.empty()) {
                    assert(m_size == 0);
                    std::deque<std::vector<char>>().swap(m_blocks);
                }
                dest.swap(blk);
                return got;
            }
            dest.resize(n);
            size_t copied = read(dest.data(), n);
            assert(copied == n);
            return copied;
        }

    private:
        template <typename Sink>
        DLLLOCAL void consume(size_t n, Sink&& sink) {
            size_t rem = n;
            while (rem > 0) {
                assert(!m_blocks.empty());
                std::vector<char>& front = m_blocks.front();
                size_t avail = front.size() - m_head_offset;
                size_t take = std::min(rem, avail);
                sink(front.data() + m_head_offset, take);
                m_head_offset += take;
                m_size -= take;
                rem -= take;
                if (m_head_offset == front.size()) {
                    m_blocks.pop_front();
                    m_head_offset = 0;
                }
            }
            if (m_blocks.empty()) {
                assert(m_size == 0);
                std::deque<std::vector<char>>().swap(m_blocks);
            }
        }

        std::deque<std::vector<char>> m_blocks;
        size_t m_head_offset = 0;
        size_t m_size = 0;
    };

    //! Thread-safe input buffer. Used for writing to child process's stdin.
    class InputBuffer final {
    public:
        DLLLOCAL InputBuffer(BackgroundExceptionSink* xsink) : bg_xsink(xsink), stream(bg_xsink)  {
        }

        DLLLOCAL InputBuffer(InputBuffer&& a) = delete;
        DLLLOCAL InputBuffer(const InputBuffer& a) = delete;
        DLLLOCAL InputBuffer& operator=(InputBuffer&& other) = delete;
        DLLLOCAL InputBuffer& operator=(const InputBuffer& other) = delete;
        DLLLOCAL ~InputBuffer() {
            if (stream_obj) {
                ExceptionSink xs;
                stream_obj->deref(&xs);
            }
        }

        //! Returns true if the buffer has an input stream
        DLLLOCAL bool hasStream() const {
            return (bool)stream;
        }

        //! Sets the stream and retains a reference to its QoreObject (for Qore-language InputStream subclasses)
        DLLLOCAL void setStream(InputStream* stream, QoreObject* obj) {
            assert(stream);
            assert(!this->stream);
            assert(!stream_obj);
            this->stream = stream;
            obj->ref();
            stream_obj = obj;
        }

        //! Returns the object of the stream for dereferencing outside locks, or nullptr
        DLLLOCAL QoreObject* takeStreamObject() {
            QoreObject* rv = stream_obj;
            stream_obj = nullptr;
            return rv;
        }

        DLLLOCAL InputStream* finalize(ExceptionSink* xsink) {
            if (!stream) {
                return nullptr;
            }
            stream->reassignThread(xsink);
            return stream.release();
        }

        //! Assigns the input stream to the stdin feeder thread; called on that thread
        DLLLOCAL void reassignThread() {
            if (stream && (stream->getThreadId() != q_gettid())) {
                ExceptionSink xs;
                stream->reassignThread(&xs);
                if (xs) {
                    stream.release()->deref(&xs);
                }
                bg_xsink->take(xs);
            }
        }

        //! Releases the input stream from the stdin feeder thread; called on that thread
        DLLLOCAL void unassignThread() {
            if (stream && (stream->getThreadId() == q_gettid())) {
                ExceptionSink xs;
                stream->unassignThread(&xs);
                bg_xsink->take(xs);
            }
        }

        //! Returns the raw InputStream pointer (only called by the feeder thread that owns the stream)
        DLLLOCAL InputStream* getStreamPtr() {
            return *stream;
        }

        //! Reads a chunk from the attached InputStream on the feeder thread
        DLLLOCAL int64 readStream(void* dest, size_t n, ExceptionSink* xsink) {
            if (!stream) {
                return 0;
            }
            return stream->read(dest, static_cast<int64>(n), xsink);
        }

        //! Write data into the input buffer.
        DLLLOCAL void write(const char* src, size_t n) {
            // cannot be called if an input stream has been set already
            assert(!stream);

            if (!src || !n)
                return;

            std::lock_guard<std::mutex> lock(m_mtx);
            m_buf.append(src, n);
        }

        //! Extract data from the input buffer.
        DLLLOCAL size_t extract(std::vector<char>& dest, size_t n) {
            // cannot be called if an input stream has been set already;
            // opts.stdin InputStreams are drained by the dedicated stdin feeder thread
            assert(!stream);

            if (!n)
                return 0;

            std::lock_guard<std::mutex> lock(m_mtx);
            return m_buf.extract(dest, n);
        }

        //! Discards all pending unsent bytes and releases their memory.
        DLLLOCAL void clear() {
            std::lock_guard<std::mutex> lock(m_mtx);
            m_buf.clear();
        }

    private:
        std::mutex m_mtx;
        ChunkedByteQueue m_buf;

        BackgroundExceptionSink* bg_xsink;
        PrivateDataRefHolder<InputStream> stream;
        QoreObject* stream_obj = nullptr;
    };

    //! What text that is not valid in its encoding gives; the values of the \c encoding_errors option
    enum class InvalidText : unsigned char {
        Raise,      //!< an INVALID-ENCODING exception
        Latin1,     //!< the string is tagged ISO-8859-1
        Keep,       //!< the string is tagged with the encoding of the output
        Replace,    //!< a replacement character for each maximal invalid part
    };

    //! The result of a read of text
    enum class TextRead : unsigned char {
        None,       //!< there is no complete character
        Text,       //!< text was read
        Invalid,    //!< bytes that are not valid in the encoding were removed
    };

    //! Thread-safe output buffer. Used for storing data from child process's stdout and stderr.
    class OutputBuffer final {
    public:
        DLLLOCAL OutputBuffer(BackgroundExceptionSink* xsink) : bg_xsink(xsink), stream(bg_xsink) {
        }

        DLLLOCAL OutputBuffer(OutputBuffer&& a) = delete;
        DLLLOCAL OutputBuffer(const OutputBuffer& a) = delete;
        DLLLOCAL OutputBuffer& operator=(OutputBuffer&& other) = delete;
        DLLLOCAL OutputBuffer& operator=(const OutputBuffer& other) = delete;
        DLLLOCAL ~OutputBuffer() {
            m_timeout_sync.notify_all();
            if (stream_obj) {
                ExceptionSink xs;
                stream_obj->deref(&xs);
            }
        }

        //! Returns true if the buffer has an input stream
        DLLLOCAL bool hasStream() const {
            return (bool)stream;
        }

        //! Sets the stream, which must be the private data of the given object
        /** The object is kept until the stream is released with finalize() and takeStreamObject(): a stream
            implemented in Qore runs the methods of its object when it is written to, so the object must exist even
            if the caller keeps no reference to it
        */
        DLLLOCAL void setStream(OutputStream* stream, QoreObject* obj) {
            assert(stream);
            assert(!this->stream);
            assert(!stream_obj);
            this->stream = stream;
            obj->ref();
            stream_obj = obj;
        }

        //! Returns the object of the stream, which the caller dereferences, or nullptr if there is none
        DLLLOCAL QoreObject* takeStreamObject() {
            QoreObject* rv = stream_obj;
            stream_obj = nullptr;
            return rv;
        }

        DLLLOCAL OutputStream* finalize(ExceptionSink* xsink) {
            if (!stream) {
                return nullptr;
            }
            stream->reassignThread(xsink);
            return stream.release();
        }

        //! Assigns the stream to the background I/O thread; called on that thread
        DLLLOCAL void reassignThread() {
            if (stream && (stream->getThreadId() != q_gettid())) {
                ExceptionSink xs;
                stream->reassignThread(&xs);
                if (xs) {
                    // the stream cannot be used on this thread
                    stream.release()->deref(&xs);
                }
                bg_xsink->take(xs);
            }
        }

        //! Releases the stream from the background I/O thread; called on that thread
        DLLLOCAL void unassignThread() {
            if (stream && (stream->getThreadId() == q_gettid())) {
                ExceptionSink xs;
                stream->unassignThread(&xs);
                bg_xsink->take(xs);
            }
        }

        //! Read from the buffer and return instantly if there is no data. Does not add null character at the end.
        DLLLOCAL size_t read(char* dest, size_t n) {
            // cannot be called if an output stream has been set already
            assert(!stream);

            if (!dest || !n)
                return 0;

            //std::lock_guard<std::mutex> lock(m_mutex);
            std::unique_lock<std::mutex> lock(m_mtx);

            // return immediately if there is no data
            if (m_buf.size() == 0)
                return 0;

            return doRead(dest, n);
        }

        //! Reads text from the buffer
        /** Only complete characters are returned: a character of which only the first bytes have arrived stays in the
            buffer until the rest arrives, so that a read of the other output stream, a read in another thread, or a
            binary read cannot get or lose its bytes.

            Text that is not valid in the encoding is handled as the text readers of Qore do: with \c Raise, the valid
            text before it is returned first, and then the invalid bytes are removed from the buffer and reported once,
            so that the output after them is read next.  When the output has ended, the first bytes of a character are
            not valid, either.  With \c Replace, the text is always valid and does not depend on how the output
            arrives; see takeReplacedText().

            @param dest the string to append the text to; tagged ISO-8859-1 for text that is not valid with \c Latin1
            @param enc the encoding of the text
            @param n the maximum number of bytes to read; a single character is returned in any case
            @param millis the time to wait for text in milliseconds; 0 or negative: do not wait
            @param mode what text that is not valid in the encoding gives

            @return what was read
        */
        DLLLOCAL TextRead readText(QoreString& dest, const QoreEncoding* enc, size_t n, int64 millis,
                InvalidText mode) {
            // cannot be called if an output stream has been set already
            assert(!stream);

            if (!n) {
                return TextRead::None;
            }

            std::chrono::steady_clock::time_point until;
            bool bounded = computeSteadyDeadline(millis, until);
            std::unique_lock<std::mutex> lock(m_mtx);
            while (true) {
                TextRead rv = takeText(dest, enc, n, mode);
                if (rv != TextRead::None || m_ended || millis <= 0) {
                    return rv;
                }
                // wait until more data arrives, the output ends, or the timeout expires
                const uint64_t seen = m_appends;
                auto changed = [this, seen] { return m_appends != seen || m_ended; };
                if (!bounded) {
                    m_timeout_sync.wait(lock, changed);
                } else if (!m_timeout_sync.wait_until(lock, until, changed)) {
                    return TextRead::None;
                }
            }
        }

        //! Read from the buffer to a Qore string and return instantly if there is no data.
        DLLLOCAL size_t read(BinaryNode* dest, size_t n) {
            // cannot be called if an output stream has been set already
            assert(!stream);

            if (!dest || !n)
                return 0;

            //std::lock_guard<std::mutex> lock(m_mutex);
            std::unique_lock<std::mutex> lock(m_mtx);

            // return immediately if there is no data
            if (m_buf.size() == 0)
                return 0;

            return doRead(dest, n);
        }

        //! Read from the buffer and return if there is no data after timeout period. Does not add null character at the end.
        DLLLOCAL size_t readTimeout(char* dest, size_t n, int64 millis) {
            // cannot be called if an output stream has been set already
            assert(!stream);

            if (!dest || !n)
                return 0;

            std::chrono::steady_clock::time_point until;
            bool bounded = computeSteadyDeadline(millis, until);
            std::unique_lock<std::mutex> lock(m_mtx);

            // wait if there is no data, until data arrives, the output ends, or the timeout expires
            if (m_buf.size() == 0) {
                if (bounded) {
                    m_timeout_sync.wait_until(lock, until, [this]{ return m_buf.size() > 0 || m_ended; });
                } else {
                    m_timeout_sync.wait(lock, [this]{ return m_buf.size() > 0 || m_ended; });
                }

                // return if there is still no data: the timeout expired, or the output has ended
                if (m_buf.size() == 0)
                    return 0;
            }

            return doRead(dest, n);
        }

        //! Read from the buffer and return if there is no data after timeout period.
        DLLLOCAL size_t readTimeout(BinaryNode* dest, size_t n, int64 millis) {
            // cannot be called if an output stream has been set already
            assert(!stream);

            if (!dest || !n)
                return 0;

            std::chrono::steady_clock::time_point until;
            bool bounded = computeSteadyDeadline(millis, until);
            std::unique_lock<std::mutex> lock(m_mtx);

            // wait if there is no data, until data arrives, the output ends, or the timeout expires
            if (m_buf.size() == 0) {
                if (bounded) {
                    m_timeout_sync.wait_until(lock, until, [this]{ return m_buf.size() > 0 || m_ended; });
                } else {
                    m_timeout_sync.wait(lock, [this]{ return m_buf.size() > 0 || m_ended; });
                }

                // return if there is still no data: the timeout expired, or the output has ended
                if (m_buf.size() == 0)
                    return 0;
            }

            return doRead(dest, n);
        }

        //! Marks the end of the output: no more data will be appended, and readers waiting for data return
        /** Called when the output stream reaches its end or is no longer read (ex: the child exited), and for output
            that is never read into the buffer (redirected to a file, or a process that was not started here)
        */
        DLLLOCAL void setEnded() {
            {
                std::lock_guard<std::mutex> lock(m_mtx);
                m_ended = true;
            }
            m_timeout_sync.notify_all();
        }

        //! Append data to the buffer.
        DLLLOCAL void append(const char* src, size_t n) {
            if (!src || !n)
                return;

            if (stream) {
                ExceptionSink xs;
                stream->write(src, n, &xs);
                bg_xsink->take(xs);
            } else {
                std::lock_guard<std::mutex> lock(m_mtx);
                m_buf.append(src, n);
                ++m_appends;
            }

            // notify outside of the lock
            m_timeout_sync.notify_all();
        }

    private:
        std::mutex m_mtx;
        std::condition_variable m_timeout_sync;
        ChunkedByteQueue m_buf;
        //! The number of times that data was appended, so that a reader sees new data whatever other readers took
        uint64_t m_appends = 0;
        //! True when no more data will be appended
        bool m_ended = false;

        BackgroundExceptionSink* bg_xsink;
        PrivateDataRefHolder<OutputStream> stream;
        //! The object of the stream (referenced), or nullptr
        QoreObject* stream_obj = nullptr;

        //! Read data from buffer in to the destination. Expects that mutex is locked.
        DLLLOCAL size_t doRead(char* dest, size_t n) {
            return m_buf.read(dest, n);
        }

        //! The start of the buffer in one piece, which grows while text is read from it
        /** Text is checked in one piece, and the buffer has blocks.  The view starts with the data that needs no copy
            and grows by doubling, so that the cost of a read depends on what it takes and not on what is in the buffer
        */
        class TextView {
        public:
            //! More than the bytes of any character: with as many bytes, a character can be told from an invalid one
            static constexpr size_t LookAhead = 16;

            DLLLOCAL TextView(const ChunkedByteQueue& buf) : m_buf(buf) {
                set(std::max(m_buf.frontSize(), LookAhead));
            }

            DLLLOCAL const char* data() const {
                return m_data;
            }

            DLLLOCAL size_t size() const {
                return m_size;
            }

            //! Ensures that the character at \a pos can be checked: it is in the view, or the buffer has no more data
            DLLLOCAL void need(size_t pos) {
                assert(pos <= m_size);
                if (m_size - pos < LookAhead && m_size < m_buf.size()) {
                    // twice the size, or all the data that there is
                    set(m_size > m_buf.size() / 2 ? m_buf.size() : std::max(m_size * 2, pos + LookAhead));
                }
            }

        private:
            const ChunkedByteQueue& m_buf;
            std::vector<char> m_copy;
            const char* m_data;
            size_t m_size;

            DLLLOCAL void set(size_t size) {
                m_size = std::min(size, m_buf.size());
                m_data = m_buf.view(m_size, m_copy);
            }
        };

        //! Moves text from the buffer to the string; expects that the mutex is locked; see readText()
        DLLLOCAL TextRead takeText(QoreString& dest, const QoreEncoding* enc, size_t n, InvalidText mode) {
            if (m_buf.empty()) {
                return TextRead::None;
            }
            if (mode == InvalidText::Replace && (enc->isMultiByte() || enc == QCS_USASCII)) {
                return takeReplacedText(dest, enc, n);
            }
            // the most text to return, except for a single character
            const size_t max = std::min(n, m_buf.size());
            // text in an encoding that is not a multi-byte encoding is not checked
            if (!enc->isMultiByte()) {
                m_buf.read(&dest, max);
                return TextRead::Text;
            }
            // the size of the code unit that is taken for an invalid character
            const size_t unit = std::max(enc->getMinCharWidth(), 1u);
            TextView view(m_buf);
            // the end of the text to return
            size_t end = 0;
            bool valid = true;
            while (end < max) {
                view.need(end);
                const size_t limit = std::min(max, view.size());
                qore_offset_t offset = q_get_invalid_text_offset(enc, view.data() + end, limit - end);
                if (offset < 0) {
                    end = limit;
                    continue;
                }
                end += offset;
                view.need(end);
                // the length of the character with all the data that has arrived; negative if more is needed
                qore_offset_t len = enc->getCharLen(view.data() + end, view.size() - end);
                if (len > 0) {
                    if (limit < max && end + len <= max) {
                        // the character was only cut by the end of the view
                        end += len;
                        continue;
                    }
                    // the character is cut by the limit
                    if (!end) {
                        end = len;
                    }
                    break;
                }
                if (len < 0 && !m_ended) {
                    // the rest of the character has not arrived yet
                    break;
                }
                if (mode == InvalidText::Raise) {
                    if (end) {
                        // the valid text is returned first
                        break;
                    }
                    // one error for all invalid bytes in the limit that follow each other
                    size_t skip = 0;
                    do {
                        skip += std::min(unit, view.size() - skip);
                        if (skip >= max) {
                            break;
                        }
                        view.need(skip);
                        len = enc->getCharLen(view.data() + skip, view.size() - skip);
                    } while (!len || (len < 0 && m_ended));
                    m_buf.remove(skip);
                    return TextRead::Invalid;
                }
                valid = false;
                end += std::min(unit, view.size() - end);
            }
            if (!end) {
                return TextRead::None;
            }
            m_buf.read(&dest, end);
            if (!valid && mode == InvalidText::Latin1) {
                dest.setEncoding(QCS_ISO_8859_1);
            }
            return TextRead::Text;
        }

        //! Returns the encoding with the byte order of the text in the buffer
        /** In an encoding without a byte order, a byte order mark at the start gives it, otherwise it is big-endian, as
            when %Qore converts or checks such text
        */
        DLLLOCAL static const QoreEncoding* getByteOrderEncoding(const QoreEncoding* enc, const TextView& view) {
            if (enc == QCS_UTF16) {
                return view.size() >= 2 && !memcmp(view.data(), "\xff\xfe", 2) ? QCS_UTF16LE : QCS_UTF16BE;
            }
            if (!strcasecmp(enc->getCode(), "UTF-32")) {
                return QEM.findCreate(view.size() >= 4 && !memcmp(view.data(), "\xff\xfe\0\0", 4)
                    ? "UTF-32LE" : "UTF-32BE");
            }
            return enc;
        }

        //! Moves text from the buffer to the string with each invalid part replaced; expects that the mutex is locked
        /** An invalid part is the longest start of a character that the bytes after it do not complete, or else one code
            unit (the "maximal subpart" of the Unicode Standard); each one gives one U+FFFD, or a question mark in an
            encoding without U+FFFD.  The result has at most \a n bytes, except for a single character.
        */
        DLLLOCAL TextRead takeReplacedText(QoreString& dest, const QoreEncoding* enc, size_t n) {
            TextView view(m_buf);
            const QoreEncoding* text_enc = getByteOrderEncoding(enc, view);
            const size_t unit = std::max(text_enc->getMinCharWidth(), 1u);
            // US-ASCII is not a multi-byte encoding, so it has no character function
            auto get_char_len = [text_enc](const char* c, size_t len) -> qore_offset_t {
                return text_enc == QCS_USASCII
                    ? (static_cast<unsigned char>(*c) < 0x80 ? 1 : 0)
                    : text_enc->getCharLen(c, len);
            };
            // the replacement; made when it is needed
            QoreString replacement(text_enc);
            // the bytes read, the start of the valid text that has not been added to the result, and the result's size
            size_t pos = 0, start = 0, total = 0;
            while (true) {
                view.need(pos);
                if (pos == view.size()) {
                    break;
                }
                // only whole code units are checked, so that the result does not depend on how a code unit arrives
                const size_t rest = view.size() - pos;
                const size_t units = rest - rest % unit;
                qore_offset_t len = units ? get_char_len(view.data() + pos, units) : -1;
                if (len > 0) {
                    if (total && total + len > n) {
                        break;
                    }
                    pos += len;
                    total += len;
                    continue;
                }
                if (len < 0 && !m_ended) {
                    // the rest of the character has not arrived yet
                    break;
                }
                size_t part = rest;
                if (!len) {
                    part = unit;
                    while (part < units && get_char_len(view.data() + pos, part + unit) < 0) {
                        part += unit;
                    }
                }
                if (replacement.empty()) {
                    ExceptionSink xs;
                    if (replacement.concatUnicode(0xfffd, &xs)) {
                        xs.clear();
                        replacement.clear();
                        replacement.concatUnicode('?', &xs);
                        xs.clear();
                    }
                }
                if (total && total + replacement.size() > n) {
                    break;
                }
                dest.concat(view.data() + start, pos - start);
                dest.concat(replacement.c_str(), replacement.size());
                total += replacement.size();
                pos += part;
                start = pos;
            }
            if (!pos) {
                return TextRead::None;
            }
            dest.concat(view.data() + start, pos - start);
            m_buf.remove(pos);
            return TextRead::Text;
        }

        //! Read data from buffer in to the destination Qore string. Expects that mutex is locked.
        DLLLOCAL size_t doRead(BinaryNode* dest, size_t n) {
            return m_buf.read(dest, n);
        }
    };

    //! Child process.
    bp::process* m_process = nullptr;

    //! Async context required for async IO.
    boost::asio::io_context m_asio_ctx;

    //! The sandbox of the code that started the process, which governs the background I/O thread
    /** The thread is not started with q_start_thread(), so it does not inherit the sandbox of the code that starts
        it; the output streams given run Qore code on it (ex: a Qore-language OutputStream subclass).  Declared
        before @ref m_asio_ctx_run_future, so it is destroyed after the thread has been joined.
    */
    std::unique_ptr<QoreSandboxCapture> m_sandbox;

    //! Set if the background I/O thread failed after its start and could not raise the exception, as it was not
    //! registered with Qore; written by this thread, and read under @ref m_finalize_mtx after it has been joined
    bool m_io_failed = false;
    //! The description of this error
    std::string m_io_error;

    //! Async context future required for running the context in new thread.
    std::future<void> m_asio_ctx_run_future;

    //! Dedicated feeder thread future when opts.stdin is an InputStream (declared after m_sandbox).
    std::future<void> m_stdin_feeder_future;

    //! Wakeup pipe, stop flag, and registered Qore TID for the opts.stdin feeder thread.
    std::atomic<bool> m_stdin_stop{false};
    int m_stdin_stop_pipe[2] = {-1, -1};
    std::mutex m_stdin_feeder_mtx{};
    int m_stdin_feeder_tid = -1;

    //! Pipe used for writing to child process's stdin.
    boost::asio::writable_pipe m_in_pipe;

    //! Pipe used for reading child process's stdout.
    boost::asio::readable_pipe m_out_pipe;

    //! Pipe used for reading child process's stderr.
    boost::asio::readable_pipe m_err_pipe;

    //! Becomes readable when a child started by this object ends, without collecting its end; used by the I/O thread
    /** A process descriptor (pidfd) on Linux, a kqueue with an \c EVFILT_PROC / \c NOTE_EXIT event on macOS; not open
        where neither can be opened, when the end of the child is polled with @ref m_end_timer.  The I/O thread then
        collects the end under mtx_process_status (see onEndWatch()).  Used only in the I/O thread once it runs.
    */
    boost::asio::posix::stream_descriptor m_end_watch;

    //! Polls for the end of a child started by this object where @ref m_end_watch cannot be used; I/O thread only
    boost::asio::steady_timer m_end_timer;

    //! Mutex serializing finalizeStreams() future joins across concurrent wait() callers (qore#8900)
    std::mutex m_finalize_mtx{};

    //! Registered Qore TIDs of this Process's background I/O and stdin feeder threads (qore#8900 fu1)
    /** Checked lock-free before acquiring @ref m_finalize_mtx or waiting on process status so user
        stream callbacks on either thread cannot self-join and deadlock.
    */
    std::atomic<int> m_asio_qtid{-1};
    std::atomic<int> m_stdin_feeder_qtid{-1};

    //! Lock and interruptible condition covering @ref m_async_write_running and @ref m_async_write_stopped.
    QoreThreadLock m_async_write_lck;
    QoreCondition m_async_write_cond;
    bool m_async_write_stopped = false;

    //! Used for signifying that async_write operation is running.
    /**
        Needed because we cannot allow multiple async_write operations to run at the same time.
        More info about this here: https://www.boost.org/doc/libs/1_67_0/doc/html/boost_asio/reference/async_write/overload5.html
     */
    int m_async_write_running = 0;

    //! Mutex for bg_xsink
    QoreThreadLock bg_lck;

    //! The exceptions raised on the background I/O thread
    BackgroundExceptionSink bg_xsink;

    //! Buffer containg data that should be written to child process's stdin.
    InputBuffer m_in_buf;

    OutputBuffer m_out_buf; //!< Buffer containg data read from child process's stdout.
    OutputBuffer m_err_buf; //!< Buffer containg data read from child process's stderr.

    //! Vector containing data currently being written to child process's stdin.
    std::vector<char> m_in_vec{};

    //! Vector where data read from child process's stdout is written before being copied to @ref m_out_buf.
    std::vector<char> m_out_vec{};

    //! Vector where data read from child process's stderr is written before being copied to @ref m_err_buf.
    std::vector<char> m_err_vec{};

    boost::asio::const_buffer m_in_asiobuf;    //!< Buffer wrapping the stdin vector.
    boost::asio::mutable_buffer m_out_asiobuf; //!< Buffer wrapping the stdout vector.
    boost::asio::mutable_buffer m_err_asiobuf; //!< Buffer wrapping the stderr vector.

    //! Closure called after stdin async_write operation is completed.
    std::function<void(const boost::system::error_code& ec, size_t n)> m_on_stdin_complete;

    //! Closure called after stdout async_read operation is completed.
    std::function<void(const boost::system::error_code& ec, size_t n)> m_on_stdout_complete;

    //! Closure called after stderr async_read operation is completed.
    std::function<void(const boost::system::error_code& ec, size_t n)> m_on_stderr_complete;

    //! Encoding for output strings
    const QoreEncoding* enc = QCS_DEFAULT;

    //! What output that is not valid in the encoding gives in a string read
    InvalidText encoding_errors = InvalidText::Raise;

    //! Counter for stream assignments
    QoreCounter stream_cnt;

    // mutex for process status
    QoreThreadLock mtx_process_status;
    // cond var for exit_code and running_flag
    QoreCondition cond_process_status;
    // threads waiting on the process status
    unsigned int process_status_waiting = 0;

    //! Exit code for program; lock: mtx_process_status, cond: cond_process_status
    /** The exit status of a process that exited, the number of the signal that ended a process ended by a signal, or
        -1 while the end of the process is not known
    */
    int exit_code = -1;

    //! The number of the signal that ended the process; lock: mtx_process_status
    /** -1 while the end of the process is not known, or if it exited without a signal; set with exit_code
    */
    int term_signal = -1;

    //! The error that kept the end status of a child started by this object from being collected; lock:
    //! mtx_process_status
    boost::system::error_code end_error;

    //! The PID of a child started by this object, saved when it is started; 0 for a process attached by its PID
    int child_pid = 0;

    //! The start time of a child started by this object, read when it is started (see checkChildPidLocked())
    /** On Linux, the start time in clock ticks after the boot (/proc/<pid>/stat); on macOS, the seconds of
        \c p_starttime (sysctl(KERN_PROC_PID))
    */
    uint64_t child_start_sec = 0;
    //! On macOS, the microseconds of the start time of the child; 0 on Linux
    uint64_t child_start_usec = 0;
    //! True if the start time of a child started by this object could be read when it was started
    bool child_start_known = false;

    //! Checks that the PID of a child started by this object still belongs to it; mtx_process_status must be held
    /** Called before the PID is signaled or waited for (with a wait that collects the end) for a child started by this
        object that has not been found reaped: the object collects its end only under the lock, but anything else in
        this process can reap the child (ex: the static Process::terminate(int), or \c waitpid(-1)), and its PID can
        then be taken by another child of this process, whose end status a \c waitpid() for the PID would collect,
        and which a \c kill() would signal.

        With a process descriptor (@ref signal_fd), the descriptor tells whether the child has been reaped (a signal
        0 through it fails with \c ESRCH).  Without one (macOS, Linux before 5.3), the child is checked with
        \c waitid() (\c WNOWAIT, \c ECHILD if it is not a child any more), and then its start time is compared
        with the one read when it was started (@ref child_start_sec): a zombie keeps its start time until it is
        reaped, and a process that has reused the PID has started later.  On Linux, the start time has the resolution
        of a clock tick (typically 10 ms): a process that reuses the PID within the tick in which the child started
        cannot be told from it.  A child that has been reaped between the check and the signal or wait that follows
        it (by a thread that reaps it without the lock), and whose PID has been reused in that time, cannot be told
        from it either.

        A child found reaped elsewhere is marked so (setReapedElsewhere(), or setReaped() when the process descriptor
        tells it), and its PID is never signaled or waited for again.  Without a start time read when the child was
        started, and without a process descriptor, the PID is not checked (1 is returned); sendVerifiedSignal() then
        reports PSR_UNVERIFIABLE.

        @return 1 if the PID still belongs to the child (or it cannot be checked, see above), 0 if the child has been
        found reaped elsewhere now (it is marked so), or -1 with \c errno set if it cannot be checked (ex: its start
        time cannot be read, or /proc hides the process): no signal is sent then, but its end is still collected by
        its PID (see reapLocked()), as the PID most likely still belongs to the child, whose end would otherwise
        never be collected
    */
    DLLLOCAL int checkChildPidLocked(int pid);

    //! Reads the start time of a child started by this object when it is started (see @ref child_start_sec)
    DLLLOCAL void readChildStart(int pid);

    //! Tells whether a child started by this object has ended without its end status being collected
    /** mtx_process_status must be held

        @param err set to the error that kept the end status from being collected

        @return true if the end status was lost
    */
    DLLLOCAL bool endStatusLost(boost::system::error_code& err) const;

    //! Raises PROCESS-STATUS-ERROR for the error that kept the end status from being collected; called without the
    //! lock
    DLLLOCAL void raiseEndStatusLost(const boost::system::error_code& err, ExceptionSink* xsink) const;

    //! True once the end of the process has been collected (it has been reaped), by any path; lock: mtx_process_status
    /** Also set when the process is known to have been collected elsewhere (a wait fails with \c ECHILD for a child
        started by this object), or, for a process attached by its PID that is not a child, when it has been killed
        with terminate().  Once it is set, the process is never signaled: its PID may have been reused.
    */
    bool reaped = false;

    //! True while sendVerifiedSignal() can tell that the PID belongs to the process; lock: mtx_process_status
    /** Set for a child started by this object, whose end is collected only under mtx_process_status: a signal sent
        under the lock before the end was collected reaches the child, or its zombie, which keeps its PID; set only if
        the child has a process descriptor (@ref signal_fd) or its start time could be read when it was started, with
        which a child reaped elsewhere is told from a process that has reused its PID (see checkChildPidLocked()).
        Cleared when the child is found reaped elsewhere without a process descriptor.  For a process attached by its
        PID, set only if a process descriptor could be opened and used for it.
    */
    bool verified_signals = false;

    //! True if the process descriptors of the object are not opened; read from an environment variable
    //! (QORE_PROCESS_TEST_NO_PIDFD) when the object is made, so that tests can check the paths used without them
    bool test_no_pidfd = false;

    //! True if pidfd_send_signal() is to fail with EPERM, as under a seccomp filter that refuses it; read from an
    //! environment variable (QORE_PROCESS_TEST_PIDFD_EPERM) when the object is made, for tests only
    bool test_pidfd_eperm = false;

    //! True if pidfd_send_signal() is to fail with EPERM once a process has been attached (the value "late" of
    //! QORE_PROCESS_TEST_PIDFD_EPERM), for tests only
    bool test_pidfd_eperm_late = false;

    //! True after terminate() sent SIGKILL to a process attached by its PID that is not a child of this process,
    //! whose end status cannot be collected: exitCode() and termSignal() report SIGKILL; lock: mtx_process_status
    bool killed_not_child = false;

    //! True once the end of a process for which @ref killed_not_child is set has been seen (by running() or wait()):
    //! it is not checked by its PID any more, which may have been reused; lock: mtx_process_status
    bool killed_ended = false;

    //! Checks a process attached by its PID that is not a child of this process with checkPid(), and records the end of
    //! one killed by terminate() (see @ref killed_ended); mtx_process_status must be held
    DLLLOCAL bool checkAttachedPidLocked(int pid, ExceptionSink* xsink);

    //! The path of a FIFO that the I/O thread opens for reading and reads until its end once the child has ended and
    //! before it collects the end; read from an environment variable (QORE_PROCESS_TEST_REAP_LATCH), for tests only
    std::string test_reap_latch;

    //! The path of a FIFO to which wait()/wait(timeout) writes one byte (non-blocking) right after acquiring
    //! mtx_process_status and incrementing process_status_waiting, before entering cond_process_status.wait/wait_for;
    //! read from QORE_PROCESS_TEST_WAIT_ENTER_FIFO, for tests only
    std::string test_wait_enter_fifo;

    //! The path of a FIFO to which finalizeStreams() writes one byte (non-blocking) right before joining the
    //! background threads; read from QORE_PROCESS_TEST_FINALIZE_ENTER_FIFO, for tests only
    std::string test_finalize_enter_fifo;

    //! Fault-injection mode ("alloc", "thread", or "register") for the deferred destruction path;
    //! read once at construction from QORE_PROCESS_TEST_DEFER_FAIL, for tests only
    std::string test_defer_fail;

    //! Optional "ready_fifo:go_fifo" hold point before reaper Program attach;
    //! read once at construction from QORE_PROCESS_TEST_REAPER_ATTACH_FIFO, for tests only
    std::string test_reaper_attach_fifo;
    //! read once at construction from QORE_PROCESS_TEST_REAPER_SHRINK_FIFO, for tests only
    std::string test_reaper_shrink_fifo;

    //! Optional "io:ready_fifo:go_fifo" or "stdin:ready_fifo:go_fifo" hold point before the thread signals its start;
    //! read once at construction from QORE_PROCESS_TEST_START_HOLD, for tests only
    std::string test_start_hold;

    //! Test hook: holds the calling thread at @ref test_start_hold if it is set for the given thread ("io", "stdin")
    DLLLOCAL void testStartHold(const char* thread) const;

    //! The place where @ref testStartFail() throws; read once at construction from QORE_PROCESS_TEST_START_FAIL, for
    //! tests only
    std::string test_start_fail;

    //! Test hook: throws a C++ exception if @ref test_start_fail has the given place
    /** @param place "io" or "stdin" for the thread; with "-early", before it is registered with Qore, and with "-late",
        after it has signaled its start
    */
    DLLLOCAL void testStartFail(const char* place) const;

    //! Joins a background thread; an error that left it is raised with those of the background threads
    DLLLOCAL void joinThread(std::future<void>& thread);

    //! Reads the test settings above from the environment
    DLLLOCAL void readTestSettings();

    //! Test hook: writes one byte non-blockingly to test_wait_enter_fifo if configured
    DLLLOCAL void notifyTestWaitEnter() const;

    //! Test hook: writes one byte non-blockingly to test_finalize_enter_fifo if configured
    DLLLOCAL void notifyTestFinalizeEnter() const;

    //! Sends a signal through a process descriptor (pidfd_send_signal()); returns 0, or -1 with errno set (ENOSYS on
    //! platforms without it)
    DLLLOCAL int pidfdSendSignal(int fd, int sig) const;

    //! Opens a process descriptor for the given process, or returns -1 if it cannot be opened, or on platforms
    //! without them
    DLLLOCAL int openPidFd(int pid) const;

    //! A process descriptor (pidfd) of the process, through which it is signaled; lock: mtx_process_status
    /** Opened on Linux when the process is started (before anything can reap it) or attached by its PID, and closed
        when it is reaped; a signal sent through it can only reach that process, even if its PID has been reused.  -1
        on other platforms, where the process is signaled by its PID while it has not been reaped.
    */
    int signal_fd = -1;

    //! Opens @ref signal_fd for the given process if the platform supports it
    DLLLOCAL void openSignalFd(int pid);

    //! Marks the process as reaped and closes @ref signal_fd; mtx_process_status must be held
    DLLLOCAL void setReaped();

    //! Marks the process as reaped, taking mtx_process_status
    DLLLOCAL void markReaped();

    //! Marks the process as reaped elsewhere (ECHILD for a child started by this object); mtx_process_status must
    //! be held
    /** The object can no longer tell that the PID belongs to the process, so @ref verified_signals is cleared
    */
    DLLLOCAL void setReapedElsewhere();

    //! Collects the end of a child of this process if it has ended, without blocking; mtx_process_status must be held
    /** @return 1 if the end has been collected now or before, or the child was found reaped elsewhere, 0 if it has
        not ended, or -1 with \c errno set for an error
    */
    DLLLOCAL int reapLocked(int pid);

    //! Waits until a child of this process ends and collects it under mtx_process_status
    /** For a process attached by its PID, the end is waited for without the lock and without collecting it
        (\c waitid() with \c WNOWAIT); it is collected with reapLocked().  For a child started by this object, whose
        PID may be taken by another child once it has been reaped elsewhere, the wait is not made by its PID: its
        process descriptor is polled, or without one, the child is checked at intervals with reapLocked(), which
        checks that the PID is still its own (see checkChildPidLocked()).  Called only when the I/O thread does not
        watch the child.

        @return true if the end has been collected, or the child was found reaped elsewhere; false if an exception
        was raised
    */
    DLLLOCAL bool reapBlocking(int pid, ExceptionSink* xsink);

    //! Sends a signal as described for sendVerifiedSignal(); mtx_process_status must be held
    /** @param err set to the error if PSR_ERROR is returned

        @return a ProcessSignalResultCode
    */
    DLLLOCAL int signalVerifiedLocked(int pid, int sig, int& err);

    //! Kills the process group of a child started by this object if the child is its leader
    /** While the child has not been reaped, its PID, which is the ID of the group, is not reused; must be called with
        mtx_process_status held

        @param pid the PID of the child
    */
    DLLLOCAL void killGroupLocked(int pid);

    //! Kills the child of run() and the other processes of its process group; does not wait for their end
    DLLLOCAL void endRunProcesses(ExceptionSink* xsink);

    //! Ends the child of run() with the processes of its process group and stops the background I/O after an error
    /** @param xsink has the exception that ended run(); those of the background I/O are added to it
    */
    DLLLOCAL void endRun(ExceptionSink* xsink);

    //! Waits until the end of the process killed by terminate() has been collected, as terminate() did before it
    //! stopped waiting; used by terminateTree()
    DLLLOCAL bool waitKilledEnd(ExceptionSink* xsink);

    //! Sends a signal to the process unless it has been reaped; mtx_process_status must be held
    /** @param via_fd if not null, set to true if the result came from the process descriptor (pidfd_send_signal()),
        false if it came from kill() or no signal was sent

        @return 0 if the signal was sent, 1 if the process has been reaped (no signal is sent), or -1 with \c errno set
        if the signal could not be sent

        ESRCH means that the process has been reaped only when it comes from the process descriptor: kill() fails
        with ESRCH for a process that has ended but has not been reaped yet on some platforms (macOS, while the
        process exits), so a child for which kill() fails with ESRCH is collected with a wait, and only ECHILD from
        that wait marks it reaped.  For a process attached by its PID that is not a child of this process, that wait
        fails with ECHILD at once.
    */
    DLLLOCAL int signalLocked(int pid, int sig, bool* via_fd);

    //! Sends a signal to the process unless it has been reaped, as with signalLocked(), taking mtx_process_status
    DLLLOCAL int signalChild(int pid, int sig);

    //! Sets exit_code and term_signal from a wait status (as given by waitpid()); mtx_process_status must be held
    /** The process is marked as reaped
    */
    DLLLOCAL void setEndStatus(int status);

    //! Sets exit_code and term_signal from the status that the process object collected, if it has collected one
    /** mtx_process_status must be held.  The process object (bp::process) collects the end only in running(), under
        the lock, for a process that no I/O thread waits for; every other collection of the end of a child started by
        this object is made with reapLocked(), also under the lock.
    */
    DLLLOCAL void setCollectedEndStatus();

    //! Running flag; lock: mtx_process_status, cond: cond_process_status
    bool running_flag = false;

    //! True while the background I/O thread runs the asio context, in which the end of the child is watched
    /** While it is set, the I/O thread watches the end of the child (onEndWatch()), collects it under the lock and
        reports it; other threads that need the end wait for the report (waitForEndReport()).  Any thread may collect
        the end of a child that has ended under the lock (reapLocked()), and the I/O thread then only reports it.
        lock: mtx_process_status, cond: cond_process_status
    */
    bool io_running = false;

    //! Starts watching the end of the child in the I/O thread; called before the I/O thread is started
    DLLLOCAL void startEndWatch();

    //! Checks the end of the child at the next interval of @ref m_end_timer; I/O thread only
    DLLLOCAL void armEndTimer();

    //! Called in the I/O thread when @ref m_end_watch or @ref m_end_timer completes
    /** If the child has ended, its end is collected under mtx_process_status and reported with reportEndLocked();
        otherwise the end is checked again later.

        @param ec the error of the wait
        @param from_watch true if @ref m_end_watch completed, false for @ref m_end_timer
    */
    DLLLOCAL void onEndWatch(const boost::system::error_code& ec, bool from_watch);

    //! Cancels the watch of the end of the child; I/O thread only (posted by detach())
    DLLLOCAL void cancelEndWatch();

    //! The I/O thread no longer watches the end of the child: it has been collected, or the child has been detached;
    //! mtx_process_status must be held
    DLLLOCAL void reportEndLocked();

    //! Test hook: waits until the FIFO in @ref test_reap_latch has been opened for writing and closed, once the child
    //! has ended; I/O thread only
    /** The wait has no bound, by design: the test decides when the I/O thread goes on, and the I/O thread does
        nothing else (it reads no output) meanwhile; it is used only with the test setting.

        @return false if the child has not ended yet: the latch is not used, and the end of the child must not be
        collected before the next check, as the child may end meanwhile
    */
    DLLLOCAL bool holdReapLatch();

    //! Waits until the I/O thread has reported the end of the child, or no longer runs the asio context
    /** @param lock holds mtx_process_status

        @return true if the child must still be reaped by the caller: the I/O thread no longer runs and has not
        reported its end
    */
    DLLLOCAL bool waitForEndReport(std::unique_lock<QoreThreadLock>& lock);

    //! The result of a wait for the end of the process that can be cancelled
    enum class EndReport : unsigned char {
        Done,           //!< the end has been reported, or will not be, as the I/O thread has stopped
        Timeout,        //!< the time has passed
        Interrupted,    //!< the wait was cancelled or interrupted; an exception has been raised
    };

    //! Waits until the I/O thread has reported the end of the process or has stopped, as long as the thread may wait
    /** A cancellation of the calling thread, an interrupt of its program and the limits of a sandbox end the wait at
        once, for the waits that calling code asks for; the waits for a process that has been ended use the other
        variant.

        @param lock the lock of mtx_process_status, held; released while waiting
        @param ms the maximum time in milliseconds; a negative value waits without a limit
        @param xsink for the exception if the wait is interrupted
    */
    DLLLOCAL EndReport waitForEndReport(std::unique_lock<QoreThreadLock>& lock, int64 ms, ExceptionSink* xsink);

    //! Called by the I/O thread when it no longer runs the asio context
    DLLLOCAL void setIoEnded();

    //! Mutex guarding transfer of direct stream descriptors in get*Stream().
    std::mutex m_stream_mtx{};
    //! Construction-time direct streaming flags and unretrieved OS pipe fds.
    bool m_out_stream_enabled = false;
    bool m_err_stream_enabled = false;
    bool m_in_stream_enabled = false;
    bool m_stdin_redirected = false;
    bool m_stdin_stream_opt = false;
    int m_out_stream_fd = -1;
    int m_err_stream_fd = -1;
    int m_in_stream_fd = -1;

    //! The PID of a detached process; 0 if the process has not been detached
    std::atomic<int> detached_pid{0};

    //! True if the object was created from a PID; the background handler does not report the end of such a process
    bool from_pid = false;

    //! The value of process_fork_generation in the process that made the object
    const unsigned fork_generation = process_fork_generation.load(std::memory_order_relaxed);

    //! A descriptor that becomes readable when a process whose end the background handler does not report ends
    /** A Linux pidfd or macOS kqueue with a libqore that provides qore_cancellable_poll(), or -1 without a watch.
        Opened on attachment by PID, on detach (Linux), or at the first wait outside the I/O thread (macOS).
        Once published it remains open until destruction, even when a waiter times out or is cancelled.
    */
    int end_fd = -1;
    //! the write end of the pipe of the kill_on_parent_exit option on macOS (see launchChild()), or -1
    int parent_exit_fd = -1;

    //! Opens @ref end_fd for the given process if the platform supports it
    DLLLOCAL void openEndFd(int pid);

    //! Waits until a process whose end the background handler does not report ends, or the timeout expires
    /** The background handler reports only the end of a process started by this object and not detached.  The end of
        a detached process, or of one this object was created from by its PID, is waited for on @ref end_fd, and a
        cancellation of the calling thread ends the wait at once; without @ref end_fd, the process is polled.

        @param ms the timeout in milliseconds; a negative value waits until the process ends

        @return true if the process ended; false if the timeout expired, or if an exception was raised
    */
    DLLLOCAL bool waitForEnd(int64 ms, ExceptionSink* xsink);

    //! Polls until the process ends or the timeout expires; used without a watch or after an early notification
    /** @param ms the timeout in milliseconds; a negative value polls until the process ends

        @return true if the process ended; false if the timeout expired, or if an exception was raised
    */
    DLLLOCAL bool pollForEnd(int64 ms, ExceptionSink* xsink);
};

#endif
