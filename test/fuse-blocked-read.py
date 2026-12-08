#!/usr/bin/env python3
# Copyright (C) 2026 Qore Technologies, s.r.o.
"""A FUSE file system that never answers a read, for tests of processes that cannot end (Linux only).

usage: fuse-blocked-read.py <mount point>

It mounts itself with fusermount3 (or fusermount), which needs no root where /dev/fuse can be opened, and serves a
regular file under any name (each name is a file of its own: a reader of a file whose read is held makes the next
reader of the same file wait for the page that the first one reads, without a read of its own), opened with direct
I/O so that each read is sent to it.  A process that reads the file waits in the
kernel until the read is answered; once it has been killed, it waits uninterruptibly (D state), as the request has
been read here (see request_wait_answer() in fs/fuse/dev.c).  The read is never answered.

Lines printed on stdout:
- "mounted": the file system is mounted
- "read <pid>": a read of process <pid> has been received and is held
- "error <message>": the file system cannot be mounted (the script then exits with status 2)

A line on stdin, or the end of stdin, aborts the connection: every held request fails, so the readers end; the file
system is then unmounted (lazily) and the script exits.
"""

import os
import select
import socket
import struct
import subprocess
import sys

FUSE_LOOKUP = 1
FUSE_FORGET = 2
FUSE_GETATTR = 3
FUSE_OPEN = 14
FUSE_READ = 15
FUSE_RELEASE = 18
FUSE_FLUSH = 25
FUSE_INIT = 26
FUSE_INTERRUPT = 36
FUSE_DESTROY = 38
FUSE_BATCH_FORGET = 42

FOPEN_DIRECT_IO = 1

IN_HEADER = struct.Struct("<IIQQIIIHH")
OUT_HEADER = struct.Struct("<IiQ")


def attr(ino, mode, size):
    # struct fuse_attr: ino, size, blocks, atime, mtime, ctime, atimensec, mtimensec, ctimensec, mode, nlink, uid, gid,
    # rdev, blksize, flags
    return struct.pack("<QQQQQQIIIIIIIIII", ino, size, 0, 0, 0, 0, 0, 0, 0, mode, 1, os.getuid(), os.getgid(), 0,
                       4096, 0)


def mount(mnt):
    parent, child = socket.socketpair(socket.AF_UNIX, socket.SOCK_STREAM)
    env = dict(os.environ)
    env["_FUSE_COMMFD"] = str(child.fileno())
    for prog in ("fusermount3", "fusermount"):
        try:
            proc = subprocess.run([prog, "-o", "fsname=qoretest,subtype=qoretest", "--", mnt], env=env,
                                  pass_fds=(child.fileno(),), stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        except FileNotFoundError:
            continue
        if proc.returncode:
            child.close()
            parent.close()
            raise OSError("%s failed: %s" % (prog, proc.stderr.decode(errors="replace").strip()))
        child.close()
        msg, fds, flags, addr = socket.recv_fds(parent, 1, 1)
        parent.close()
        if not fds:
            raise OSError("%s sent no descriptor" % prog)
        return prog, fds[0]
    raise OSError("no fusermount3 or fusermount")


def main():
    mnt = sys.argv[1]
    try:
        prog, fd = mount(mnt)
    except OSError as e:
        print("error %s" % e, flush=True)
        return 2
    print("mounted", flush=True)
    held = []
    # the inode number of each file name; 1 is the root directory
    inodes = {}
    try:
        while True:
            r, w, x = select.select([fd, sys.stdin], [], [])
            if sys.stdin in r:
                break
            try:
                buf = os.read(fd, 1 << 20)
            except OSError:
                break
            length, opcode, unique, nodeid, uid, gid, pid, extlen, pad = IN_HEADER.unpack_from(buf)
            body = buf[IN_HEADER.size:length]
            out = None
            if opcode == FUSE_INIT:
                major, minor, max_readahead = struct.unpack_from("<III", body)
                # struct fuse_init_out (64 bytes)
                out = struct.pack("<IIIIHHIIHHII", 7, min(minor, 31), max_readahead, 0, 0, 0, 4096, 1, 0, 0, 0,
                                  0) + b"\0" * 24
            elif opcode == FUSE_GETATTR:
                if nodeid == 1:
                    a = attr(1, 0o40755, 0)
                else:
                    a = attr(nodeid, 0o100644, 4096)
                out = struct.pack("<QII", 0, 0, 0) + a
            elif opcode == FUSE_LOOKUP:
                name = body.split(b"\0", 1)[0]
                if nodeid == 1 and name:
                    ino = inodes.setdefault(name, len(inodes) + 2)
                    out = struct.pack("<QQQQII", ino, 0, 0, 0, 0, 0) + attr(ino, 0o100644, 4096)
                else:
                    out = -2
            elif opcode == FUSE_OPEN:
                out = struct.pack("<QII", 0, FOPEN_DIRECT_IO, 0)
            elif opcode == FUSE_READ:
                # held: never answered
                held.append(unique)
                print("read %d" % pid, flush=True)
                continue
            elif opcode in (FUSE_FLUSH, FUSE_RELEASE):
                out = b""
            elif opcode in (FUSE_FORGET, FUSE_BATCH_FORGET, FUSE_INTERRUPT):
                # no reply
                continue
            elif opcode == FUSE_DESTROY:
                out = b""
            else:
                out = -38
            if isinstance(out, int):
                os.write(fd, OUT_HEADER.pack(OUT_HEADER.size, out, unique))
            else:
                os.write(fd, OUT_HEADER.pack(OUT_HEADER.size + len(out), 0, unique) + out)
    finally:
        # closing the device aborts the connection: the held requests fail with ECONNABORTED
        os.close(fd)
        subprocess.run([prog, "-u", "-z", mnt], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return 0


if __name__ == "__main__":
    sys.exit(main())
