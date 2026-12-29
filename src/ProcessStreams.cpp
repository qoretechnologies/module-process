/* -*- mode: c++; indent-tabs-mode: nil -*- */
/*
    Qore Programming Language process Module

    Copyright (C) 2026 Qore Technologies, s.r.o.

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

#include "ProcessStreams.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstring>

#include <poll.h>
#include <unistd.h>

#ifndef PIPE_BUF
#define PIPE_BUF 512
#endif

static constexpr int PROCESS_WAIT_CANCELLED = -2;
static constexpr size_t PROCESS_MAX_IO_CHUNK = static_cast<size_t>(INT_MAX);

int qore_process_poll_now(int fd, short events, short& revents) {
    revents = 0;
    struct pollfd pfd = {fd, events, 0};
    int rc;
    while ((rc = ::poll(&pfd, 1, 0)) < 0 && errno == EINTR) {
    }
    if (rc < 0) {
        return -1;
    }
    revents = pfd.revents;
    return rc ? 1 : 0;
}

int qore_process_wait_fd(int fd, short events, int64 timeout_ms, short& revents, ExceptionSink* xsink,
        const char* op) {
    revents = 0;
#ifdef _QORE_HAS_CANCELLABLE_POLL
    struct pollfd pfd = {fd, events, 0};
    if (timeout_ms < 0) {
        int rc = qore_cancellable_poll(&pfd, 1, -1, xsink, op);
        if (rc == QORE_POLL_CANCELLED) {
            return PROCESS_WAIT_CANCELLED;
        }
        if (rc < 0) {
            return -1;
        }
        revents = pfd.revents;
        return rc ? 1 : 0;
    }
    int64 remaining = timeout_ms;
    while (true) {
        int slice = remaining > INT_MAX ? INT_MAX : static_cast<int>(remaining);
        pfd.revents = 0;
        int rc = qore_cancellable_poll(&pfd, 1, slice, xsink, op);
        if (rc == QORE_POLL_CANCELLED) {
            return PROCESS_WAIT_CANCELLED;
        }
        if (rc < 0) {
            return -1;
        }
        if (rc > 0) {
            revents = pfd.revents;
            return 1;
        }
        remaining -= slice;
        if (remaining <= 0) {
            return 0;
        }
    }
#else
    // Fallback for older libqore without qore_cancellable_poll() (per interruptible-io-module-guide):
    // poll in QORE_IO_POLL_INTERVAL_MS slices and check qore_check_cancel() between slices.
    using clock = std::chrono::steady_clock;
    auto deadline = timeout_ms >= 0
        ? clock::now() + std::chrono::milliseconds(timeout_ms)
        : clock::time_point::max();
    while (true) {
        if (qore_check_cancel(xsink, op)) {
            return PROCESS_WAIT_CANCELLED;
        }
        int slice = QORE_IO_POLL_INTERVAL_MS;
        if (timeout_ms >= 0) {
            auto now = clock::now();
            if (now >= deadline) {
                slice = 0;
            } else {
                auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
                if (rem < slice) {
                    slice = static_cast<int>(rem);
                }
            }
        }
        struct pollfd pfd = {fd, events, 0};
        int rc = ::poll(&pfd, 1, slice);
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (rc > 0) {
            revents = pfd.revents;
            return 1;
        }
        if (timeout_ms >= 0 && clock::now() >= deadline) {
            return 0;
        }
    }
#endif
}

ProcessInputStream::ProcessInputStream(int fd) : fd(fd) {
}

ProcessInputStream::~ProcessInputStream() {
    if (fd >= 0) {
        ::close(fd);
        fd = -1;
    }
}

int64 ProcessInputStream::readPeeked(void* ptr, int64 limit) {
    assert(peeked >= 0 && limit > 0);
    unsigned char* p = static_cast<unsigned char*>(ptr);
    p[0] = static_cast<unsigned char>(peeked);
    peeked = -1;
    if (limit == 1 || eof || fd < 0) {
        return 1;
    }
    short revents = 0;
    int ready = qore_process_poll_now(fd, POLLIN, revents);
    if (ready <= 0 || (revents & POLLNVAL)) {
        return 1;
    }
    size_t rest = std::min<size_t>(static_cast<size_t>(limit - 1), PROCESS_MAX_IO_CHUNK);
    ssize_t rc;
    while ((rc = ::read(fd, p + 1, rest)) < 0 && errno == EINTR) {
    }
    if (rc == 0) {
        eof = true;
        return 1;
    }
    if (rc < 0) {
        // Any error after the peeked byte is reported by the next read
        return 1;
    }
    return 1 + rc;
}

int64 ProcessInputStream::read(void* ptr, int64 limit, ExceptionSink* xsink) {
    ProcessStreamCall call(in_use, getName(), xsink);
    if (!call) {
        return -1;
    }
    return readIntern(ptr, limit, xsink);
}

int64 ProcessInputStream::readIntern(void* ptr, int64 limit, ExceptionSink* xsink) {
    if (limit <= 0) {
        xsink->raiseException("INPUT-STREAM-ERROR", "ProcessInputStream::read() called with non-positive limit " QLLD,
            limit);
        return -1;
    }
    if (peeked >= 0) {
        return readPeeked(ptr, limit);
    }
    if (eof || fd < 0) {
        return 0;
    }

    size_t to_read = std::min<size_t>(static_cast<size_t>(limit), PROCESS_MAX_IO_CHUNK);
    while (true) {
        short revents = 0;
        int rc = qore_process_wait_fd(fd, POLLIN, -1, revents, xsink, "ProcessInputStream::read");
        if (rc == PROCESS_WAIT_CANCELLED) {
            return -1;
        }
        if (rc < 0) {
            xsink->raiseErrnoException("INPUT-STREAM-ERROR", errno,
                "error waiting to read from process stream");
            return -1;
        }
        if (revents & POLLNVAL) {
            xsink->raiseException("INPUT-STREAM-ERROR",
                "invalid file descriptor while reading from process stream");
            return -1;
        }
        // POLLIN, POLLHUP, or POLLERR: always call read() so buffered kernel pipe bytes drain before EOF
        ssize_t n;
        while ((n = ::read(fd, ptr, to_read)) < 0 && errno == EINTR) {
            if (qore_check_cancel(xsink, "ProcessInputStream::read")) {
                return -1;
            }
        }
        if (n > 0) {
            return n;
        }
        if (n == 0) {
            eof = true;
            return 0;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            continue;
        }
        xsink->raiseErrnoException("INPUT-STREAM-ERROR", errno, "error reading from process stream");
        return -1;
    }
}

int64 ProcessInputStream::peek(ExceptionSink* xsink) {
    ProcessStreamCall call(in_use, getName(), xsink);
    if (!call) {
        return -2;
    }
    if (peeked >= 0) {
        return peeked;
    }
    if (eof || fd < 0) {
        return -1;
    }
    unsigned char c = 0;
    int64 rc = readIntern(&c, 1, xsink);
    if (*xsink) {
        return -2;
    }
    if (rc == 0) {
        return -1;
    }
    peeked = c;
    return peeked;
}

int64 ProcessInputStream::readNonBlock(void* ptr, int64 limit, ExceptionSink* xsink) {
    ProcessStreamCall call(in_use, getName(), xsink);
    if (!call) {
        return -1;
    }
    return readNonBlockIntern(ptr, limit, xsink);
}

int64 ProcessInputStream::readNonBlockIntern(void* ptr, int64 limit, ExceptionSink* xsink) {
    if (limit <= 0) {
        xsink->raiseException("INPUT-STREAM-ERROR",
            "ProcessInputStream::readNonBlock() called with non-positive limit " QLLD, limit);
        return -1;
    }
    if (peeked >= 0) {
        return readPeeked(ptr, limit);
    }
    if (eof || fd < 0) {
        return 0;
    }

    short revents = 0;
    int ready = qore_process_poll_now(fd, POLLIN, revents);
    if (ready < 0) {
        xsink->raiseErrnoException("INPUT-STREAM-ERROR", errno, "poll() failed on process stream");
        return -1;
    }
    if (ready == 0) {
        return 0;
    }
    if (revents & POLLNVAL) {
        xsink->raiseException("INPUT-STREAM-ERROR",
            "invalid file descriptor while reading from process stream");
        return -1;
    }
    size_t to_read = std::min<size_t>(static_cast<size_t>(limit), PROCESS_MAX_IO_CHUNK);
    ssize_t n;
    while ((n = ::read(fd, ptr, to_read)) < 0 && errno == EINTR) {
    }
    if (n == 0) {
        eof = true;
        return 0;
    }
    if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return 0;
        }
        xsink->raiseErrnoException("INPUT-STREAM-ERROR", errno, "error reading from process stream");
        return -1;
    }
    return n;
}

int64 ProcessInputStream::readWithTimeout(void* ptr, int64 limit, int64 timeout_ms, ExceptionSink* xsink) {
    ProcessStreamCall call(in_use, getName(), xsink);
    if (!call) {
        return -1;
    }
    if (limit <= 0) {
        xsink->raiseException("INPUT-STREAM-ERROR",
            "ProcessInputStream::readWithTimeout() called with non-positive limit " QLLD, limit);
        return -1;
    }
    if (peeked >= 0) {
        return readPeeked(ptr, limit);
    }
    if (eof || fd < 0) {
        return 0;
    }
    if (timeout_ms < 0) {
        return readIntern(ptr, limit, xsink);
    }
    if (timeout_ms == 0) {
        return readNonBlockIntern(ptr, limit, xsink);
    }
    short revents = 0;
    int rc = qore_process_wait_fd(fd, POLLIN, timeout_ms, revents, xsink, "ProcessInputStream::readWithTimeout");
    if (rc == PROCESS_WAIT_CANCELLED) {
        return -1;
    }
    if (rc < 0) {
        xsink->raiseErrnoException("INPUT-STREAM-ERROR", errno, "poll() failed on process stream");
        return -1;
    }
    if (rc == 0) {
        return 0;
    }
    if (revents & POLLNVAL) {
        xsink->raiseException("INPUT-STREAM-ERROR",
            "invalid file descriptor while reading from process stream");
        return -1;
    }
    return readNonBlockIntern(ptr, limit, xsink);
}

ProcessOutputStream::ProcessOutputStream(int fd) : fd(fd) {
}

ProcessOutputStream::~ProcessOutputStream() {
    if (fd >= 0) {
        ::close(fd);
        fd = -1;
    }
}

void ProcessOutputStream::raiseClosedReader(ExceptionSink* xsink) const {
    xsink->raiseException("OUTPUT-STREAM-ERROR", "the stream's reading end has closed: %s", strerror(EPIPE));
}

void ProcessOutputStream::close(ExceptionSink* xsink) {
    ProcessStreamCall call(in_use, getName(), xsink);
    if (!call) {
        return;
    }
    if (closed) {
        xsink->raiseException("OUTPUT-STREAM-CLOSED-ERROR", "cannot close already closed ProcessOutputStream");
        return;
    }
    closed = true;
    if (fd >= 0) {
        int close_fd = fd;
        fd = -1;
        if (::close(close_fd) < 0) {
            xsink->raiseErrnoException("OUTPUT-STREAM-ERROR", errno, "error closing process stdin stream");
        }
    }
}

void ProcessOutputStream::write(const void* ptr, int64 count, ExceptionSink* xsink) {
    ProcessStreamCall call(in_use, getName(), xsink);
    if (!call) {
        return;
    }
    writeIntern(ptr, count, xsink);
}

void ProcessOutputStream::writeIntern(const void* ptr, int64 count, ExceptionSink* xsink) {
    if (closed || fd < 0) {
        xsink->raiseException("OUTPUT-STREAM-CLOSED-ERROR", "cannot write to closed ProcessOutputStream");
        return;
    }
    if (count <= 0) {
        return;
    }
    const char* p = static_cast<const char*>(ptr);
    int64 written = 0;
    while (written < count) {
        short revents = 0;
        int rc = qore_process_wait_fd(fd, POLLOUT, -1, revents, xsink, "ProcessOutputStream::write");
        if (rc == PROCESS_WAIT_CANCELLED) {
            return;
        }
        if (rc < 0) {
            xsink->raiseErrnoException("OUTPUT-STREAM-ERROR", errno,
                "error waiting to write to process stdin stream");
            return;
        }
        if (revents & (POLLERR | POLLHUP | POLLNVAL)) {
            xsink->raiseErrnoException("OUTPUT-STREAM-ERROR", EPIPE,
                "error writing to process stdin stream");
            return;
        }
        // Write at most PIPE_BUF per readiness event so ::write() never blocks on a pipe
        // and every wait between chunks goes through qore_cancellable_poll().
        size_t chunk = std::min<size_t>(static_cast<size_t>(count - written), static_cast<size_t>(PIPE_BUF));
        ssize_t w;
        while ((w = ::write(fd, p + written, chunk)) < 0 && errno == EINTR) {
            if (qore_check_cancel(xsink, "ProcessOutputStream::write")) {
                return;
            }
        }
        if (w < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                continue;
            }
            xsink->raiseErrnoException("OUTPUT-STREAM-ERROR", errno, "error writing to process stdin stream");
            return;
        }
        written += w;
    }
}

int64 ProcessOutputStream::writeNonBlock(const void* ptr, int64 count, ExceptionSink* xsink) {
    ProcessStreamCall call(in_use, getName(), xsink);
    if (!call) {
        return -1;
    }
    return writeNonBlockIntern(ptr, count, xsink);
}

int64 ProcessOutputStream::writeNonBlockIntern(const void* ptr, int64 count, ExceptionSink* xsink) {
    if (closed || fd < 0) {
        xsink->raiseException("OUTPUT-STREAM-CLOSED-ERROR", "cannot write to closed ProcessOutputStream");
        return -1;
    }
    if (count <= 0) {
        return 0;
    }
    const char* p = static_cast<const char*>(ptr);
    int64 written = 0;
    unsigned loops = 0;
    while (written < count) {
        if (!(++loops % 100) && qore_check_cancel(nullptr, "ProcessOutputStream::writeNonBlock")) {
            break;
        }
        short revents = 0;
        int ready = qore_process_poll_now(fd, POLLOUT, revents);
        if (ready < 0) {
            if (!written) {
                xsink->raiseErrnoException("OUTPUT-STREAM-ERROR", errno,
                    "poll() failed on process stdin stream");
                return -1;
            }
            break;
        }
        if (ready == 0) {
            break;
        }
        if (revents & POLLNVAL) {
            if (!written) {
                xsink->raiseException("OUTPUT-STREAM-ERROR", "poll() returned invalid descriptor");
                return -1;
            }
            break;
        }
        if (revents & (POLLERR | POLLHUP)) {
            if (!written) {
                raiseClosedReader(xsink);
                return -1;
            }
            break;
        }
        size_t chunk = std::min<size_t>(static_cast<size_t>(count - written), static_cast<size_t>(PIPE_BUF));
        ssize_t w;
        while ((w = ::write(fd, p + written, chunk)) < 0 && errno == EINTR) {
        }
        if (w < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            }
            if (!written) {
                if (errno == EPIPE) {
                    raiseClosedReader(xsink);
                } else {
                    xsink->raiseErrnoException("OUTPUT-STREAM-ERROR", errno,
                        "error writing to process stdin stream");
                }
                return -1;
            }
            break;
        }
        written += w;
        if (static_cast<size_t>(w) < chunk) {
            break;
        }
    }
    return written;
}

int64 ProcessOutputStream::writeWithTimeout(const void* ptr, int64 count, int64 timeout_ms, ExceptionSink* xsink) {
    ProcessStreamCall call(in_use, getName(), xsink);
    if (!call) {
        return -1;
    }
    if (closed || fd < 0) {
        xsink->raiseException("OUTPUT-STREAM-CLOSED-ERROR", "cannot write to closed ProcessOutputStream");
        return -1;
    }
    if (timeout_ms < 0) {
        writeIntern(ptr, count, xsink);
        return *xsink ? -1 : count;
    }
    if (count <= 0) {
        return 0;
    }
    if (timeout_ms == 0) {
        return writeNonBlockIntern(ptr, count, xsink);
    }
    short revents = 0;
    int rc = qore_process_wait_fd(fd, POLLOUT, timeout_ms, revents, xsink, "ProcessOutputStream::writeWithTimeout");
    if (rc == PROCESS_WAIT_CANCELLED) {
        return -1;
    }
    if (rc < 0) {
        xsink->raiseErrnoException("OUTPUT-STREAM-ERROR", errno, "poll() failed");
        return -1;
    }
    if (rc == 0) {
        return 0;
    }
    if (revents & POLLNVAL) {
        xsink->raiseException("OUTPUT-STREAM-ERROR", "poll() returned invalid descriptor");
        return -1;
    }
    if (revents & (POLLERR | POLLHUP)) {
        raiseClosedReader(xsink);
        return -1;
    }
    return writeNonBlockIntern(ptr, count, xsink);
}
