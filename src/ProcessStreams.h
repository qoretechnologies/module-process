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

#ifndef _QORE_PROCESS_STREAMS_H
#define _QORE_PROCESS_STREAMS_H

#include <qore/Qore.h>
#include <qore/InputStream.h>
#include <qore/OutputStream.h>
#include "ProcessStreamCall.h"

DLLLOCAL extern QoreClass* QC_PROCESSINPUTSTREAM;
DLLLOCAL extern QoreClass* QC_PROCESSOUTPUTSTREAM;

DLLLOCAL QoreClass* initProcessInputStreamClass(QoreNamespace& ns);
DLLLOCAL QoreClass* initProcessOutputStreamClass(QoreNamespace& ns);

//! Waits for events on a single pipe descriptor with deterministic cancellation
/** Uses qore_cancellable_poll() on Qore 3.0+ (_QORE_HAS_CANCELLABLE_POLL) so thread cancellation and
    SandboxManager::requestInterrupt() end the wait immediately without periodic polling. On older libqore,
    falls back to QORE_IO_POLL_INTERVAL_MS polling slices with qore_check_cancel() as prescribed by
    interruptible-io-module-guide.

    @return 1 if ready (revents set), 0 on timeout, -1 on poll error (errno set, no exception raised),
            or -2 if cancelled/interrupted (exception already raised in xsink)
*/
DLLLOCAL int qore_process_wait_fd(int fd, short events, int64 timeout_ms, short& revents, ExceptionSink* xsink,
    const char* op);

//! Non-blocking single-descriptor poll (timeout 0), retrying EINTR
DLLLOCAL int qore_process_poll_now(int fd, short events, short& revents);

//! Private data for Qore::Process::ProcessInputStream
/** Owns the OS pipe read descriptor directly so it has independent lifetime from ProcessPriv and provides
    kernel pipe backpressure without unbounded in-memory queuing.
*/
class ProcessInputStream : public InputStream {
public:
    DLLLOCAL explicit ProcessInputStream(int fd);
    DLLLOCAL ~ProcessInputStream() override;

    ProcessInputStream(const ProcessInputStream&) = delete;
    ProcessInputStream& operator=(const ProcessInputStream&) = delete;

    DLLLOCAL const char* getName() override {
        return "ProcessInputStream";
    }

    DLLLOCAL int64 read(void* ptr, int64 limit, ExceptionSink* xsink) override;
    DLLLOCAL int64 peek(ExceptionSink* xsink) override;

    DLLLOCAL bool supportsNonBlockingIo() const override {
        return true;
    }

    DLLLOCAL bool isIoThreadSafe() const override {
        return true;
    }

    DLLLOCAL int getPollableDescriptor() const override {
        return fd;
    }

    DLLLOCAL int64 readNonBlock(void* ptr, int64 limit, ExceptionSink* xsink) override;
    DLLLOCAL int64 readWithTimeout(void* ptr, int64 limit, int64 timeout_ms, ExceptionSink* xsink) override;

private:
    int fd = -1;
    int peeked = -1;
    bool eof = false;
    std::atomic<bool> in_use{false};

    //! Consumes the buffered peek byte and appends any immediately available bytes without blocking
    DLLLOCAL int64 readPeeked(void* ptr, int64 limit);
    //! The work of read(), for a call that has marked the stream as in use
    DLLLOCAL int64 readIntern(void* ptr, int64 limit, ExceptionSink* xsink);
    //! The work of readNonBlock(), for a call that has marked the stream as in use
    DLLLOCAL int64 readNonBlockIntern(void* ptr, int64 limit, ExceptionSink* xsink);
};

//! Private data for Qore::Process::ProcessOutputStream
/** Owns the OS pipe write descriptor directly so it has independent lifetime from ProcessPriv.
    Closing the stream closes the pipe write end immediately to signal EOF to the child process.
*/
class ProcessOutputStream : public OutputStream {
public:
    DLLLOCAL explicit ProcessOutputStream(int fd);
    DLLLOCAL ~ProcessOutputStream() override;

    ProcessOutputStream(const ProcessOutputStream&) = delete;
    ProcessOutputStream& operator=(const ProcessOutputStream&) = delete;

    DLLLOCAL const char* getName() override {
        return "ProcessOutputStream";
    }

    DLLLOCAL bool isClosed() override {
        return closed;
    }

    DLLLOCAL void close(ExceptionSink* xsink) override;
    DLLLOCAL void write(const void* ptr, int64 count, ExceptionSink* xsink) override;

    DLLLOCAL bool supportsNonBlockingIo() const override {
        return true;
    }

    DLLLOCAL bool isIoThreadSafe() const override {
        return true;
    }

    DLLLOCAL int getPollableDescriptor() const override {
        return closed ? -1 : fd.load();
    }

    DLLLOCAL int64 writeNonBlock(const void* ptr, int64 count, ExceptionSink* xsink) override;
    DLLLOCAL int64 writeWithTimeout(const void* ptr, int64 count, int64 timeout_ms, ExceptionSink* xsink) override;

private:
    // atomic, as isClosed() and getPollableDescriptor() do not mark the stream as in use
    std::atomic<int> fd{-1};
    std::atomic<bool> closed{false};
    std::atomic<bool> in_use{false};

    //! The work of write(), for a call that has marked the stream as in use
    DLLLOCAL void writeIntern(const void* ptr, int64 count, ExceptionSink* xsink);
    //! The work of writeNonBlock(), for a call that has marked the stream as in use
    DLLLOCAL int64 writeNonBlockIntern(const void* ptr, int64 count, ExceptionSink* xsink);

    DLLLOCAL void raiseClosedReader(ExceptionSink* xsink) const;
};

#endif // _QORE_PROCESS_STREAMS_H
