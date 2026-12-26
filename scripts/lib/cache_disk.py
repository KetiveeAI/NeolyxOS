"""
NeolyxOS - a disk with a volatile write cache, for the power-cut tests.

An NBD server that QEMU uses as its disk. It writes down, in order, every
write and every flush of the machine, and how long the serial log was when each
arrived. The kernel waits for each disk command, so whatever that part of the
serial log says is saved, had been flushed before the command.

states() then gives what a power cut can leave on such a drive: everything
written before the last flush, and any part of what came after it, block by
block. It can also leave one flush out, as if the kernel had forgotten it: a
test must notice that.

Copyright (c) 2026 KetiveeAI
"""

import os
import shutil
import socket
import struct
import subprocess
import tempfile
import threading

FLUSH = -1
OPT_REPLY = 0x3E889045565A9
READ, WRITE, DISC, DO_FLUSH = 0, 1, 2, 3


class CacheDisk:
    """Serves @image on a socket; the file is changed as the machine writes"""

    def __init__(self, image, serial, record):
        """The data goes to the file @record, not to memory: it is a lot"""
        self.log = []           # (offset or FLUSH, length, place in @record, length of the serial log)
        self.error = None
        self.ended = False      # the machine is about to be killed
        self.record = open(record, "wb")
        self.recorded = 0
        self.serial = serial
        self.size = os.path.getsize(image)
        self.f = os.open(image, os.O_RDWR)
        # A socket path must be shorter than 108 bytes, which TMPDIR may not allow
        self.dir = tempfile.mkdtemp(prefix="nxnbd-", dir="/tmp")
        path = os.path.join(self.dir, "disk.sock")
        self.url = "nbd:unix:" + path
        self.listener = socket.socket(socket.AF_UNIX)
        self.listener.bind(path)
        self.listener.listen(1)
        self.listener.settimeout(0.5)       # looks at self.ended; the machine may wait for its turn to start
        self.thread = threading.Thread(target=self._run, daemon=True)
        self.thread.start()

    def close(self):
        """After the machine has ended, or when it did not start"""
        self.ended = True
        self.thread.join(10)
        if self.thread.is_alive():
            self.error = self.error or "the disk server did not end"
        self.listener.close()
        os.close(self.f)
        self.record.close()
        shutil.rmtree(self.dir, ignore_errors=True)

    def _run(self):
        try:
            while not self.ended:
                try:
                    self.c, _ = self.listener.accept()
                    break
                except TimeoutError:
                    pass
            else:
                return
            self.c.settimeout(None)
            with self.c:
                if self._negotiate():
                    self._serve()
        except (ConnectionError, EOFError):
            if not self.ended:
                self.error = "the machine left its disk before it was killed"
        except Exception as e:
            self.error = "disk server: %r" % e

    def _get(self, n):
        data = bytearray()
        while len(data) < n:
            part = self.c.recv(n - len(data))
            if not part:
                raise EOFError
            data += part
        return bytes(data)

    def _negotiate(self):
        flags = 1 | 4           # has flags, takes flushes; no FUA, so QEMU sends a flush for it
        self.c.sendall(b"NBDMAGICIHAVEOPT" + struct.pack(">H", 3))
        no_zeroes = struct.unpack(">I", self._get(4))[0] & 2
        while True:
            magic, option, length = struct.unpack(">8sII", self._get(16))
            if magic != b"IHAVEOPT":
                raise ValueError("bad option")
            self._get(length)

            def reply(kind, data=b""):
                self.c.sendall(struct.pack(">QIII", OPT_REPLY, option, kind, len(data)) + data)
            if option == 1:                                     # EXPORT_NAME
                self.c.sendall(struct.pack(">QH", self.size, flags) + (b"" if no_zeroes else bytes(124)))
                return True
            if option == 7:                                     # GO
                reply(3, struct.pack(">HQH", 0, self.size, flags))
                reply(1)
                return True
            if option == 2:                                     # ABORT
                reply(1)
                return False
            reply(0x80000001)                                   # not supported

    def _serve(self):
        while True:
            magic, _, kind, handle, offset, length = struct.unpack(">IHHQQI", self._get(28))
            if magic != 0x25609513:
                raise ValueError("bad request")
            data, error = b"", 0
            if kind == WRITE:
                put = self._get(length)
                self.log.append((offset, length, self.recorded, os.path.getsize(self.serial)))
                self.record.write(put)
                self.recorded += length
                if self.recorded > 4 << 30:
                    raise OSError("more than 4 GB written")
                if os.pwrite(self.f, put, offset) != length:
                    raise OSError("short write")
            elif kind == READ:
                data = os.pread(self.f, length, offset)
                if len(data) != length:
                    raise OSError("short read")
            elif kind == DO_FLUSH:
                self.log.append((FLUSH, 0, 0, os.path.getsize(self.serial)))
            elif kind == DISC:
                return
            else:
                error = 22
            self.c.sendall(struct.pack(">IIQ", 0x67446698, error, handle) + data)


def copy(source, target):
    subprocess.run(["cp", "--sparse=always", source, target], check=True)


def cache_at(log, k, block, missing=None):
    """What the drive had only in its cache when command @k came:
    (first command after the last flush, [(offset, length, place)] by block).
    @missing: the index of a flush the kernel is taken to have left out."""
    safe = k
    while safe and (log[safe - 1][0] != FLUSH or safe - 1 == missing):
        safe -= 1
    return safe, [(offset + i, min(block, length - i), place + i)
                  for offset, length, place, _ in log[safe:k] if offset != FLUSH for i in range(0, length, block)]


def states(first, log, record, cuts, work, block):
    """For each cut (command, blocks kept as a bit mask, flush left out or
    None): puts on work/state.img what is on the disk after it, and yields
    (cut, path). @first is the disk before the first command."""
    base, state = os.path.join(work, "base.img"), os.path.join(work, "state.img")
    copy(first, base)
    done = 0                    # base holds log[:done]
    todo = sorted((cache_at(log, k, block, missing) + ((k, kept, missing),) for k, kept, missing in cuts), key=lambda x: x[0])
    with open(base, "r+b", buffering=0) as b, open(record, "rb", buffering=0) as r:
        def put(f, offset, length, place):
            data = os.pread(r.fileno(), length, place)
            if len(data) != length or os.pwrite(f.fileno(), data, offset) != length:
                raise OSError("cannot build the disk")
        for safe, cached, cut in todo:
            for offset, length, place, _ in log[done:safe]:
                if offset != FLUSH:
                    put(b, offset, length, place)
            done = max(done, safe)
            copy(base, state)
            with open(state, "r+b", buffering=0) as s:
                for i, x in enumerate(cached):
                    if cut[1] >> i & 1:
                        put(s, *x)
            yield cut, state
