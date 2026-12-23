"""
NeolyxOS - a store server for tests that can misbehave.

HTTPS (TLS 1.3 only) on 127.0.0.1, which a QEMU guest reaches as 10.0.2.2.
Serves files from a dictionary or a folder, with byte ranges. For a path a
list of faults can be set; each request uses up one:

  ("cut", N)      closes the connection after N bytes of the body
  ("whole",)      ignores the range and sends the whole file (200)
  ("whole-cut", N)
  ("flip", N)     byte N of the file is wrong
  ("status", N)   an error page
  ("slow", N)     about N bytes a second

`log` keeps (path, first byte asked for or None, status, body bytes sent).
Test certificates only, from tests/userland/tlstest/gen_pki.sh.

Copyright (c) 2025-2026 KetiveeAI
"""

import os
import re
import socket
import ssl
import threading
import time


class StoreServer:
    def __init__(self, pki, files=None, folder=None, port=0):
        self.files, self.folder = dict(files or {}), folder
        self.faults, self.log, self.lock = {}, [], threading.Lock()
        self.ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        self.ctx.minimum_version = ssl.TLSVersion.TLSv1_3
        self.ctx.load_cert_chain(os.path.join(pki, "chain.pem"), os.path.join(pki, "server.key"))
        self.ctx.set_alpn_protocols(["http/1.1"])
        self.sock = socket.create_server(("127.0.0.1", port))
        self.port = self.sock.getsockname()[1]
        threading.Thread(target=self._accept, daemon=True).start()

    def close(self):
        try:
            self.sock.shutdown(socket.SHUT_RDWR)     # ends accept() in the thread too
        except OSError:
            pass
        self.sock.close()

    def requests(self, path):
        with self.lock:
            return [entry for entry in self.log if entry[0] == path]

    def _accept(self):
        while True:
            try:
                raw, _ = self.sock.accept()
            except OSError:
                return
            threading.Thread(target=self._serve, args=(raw,), daemon=True).start()

    def _read(self, path):
        if path in self.files:
            return self.files[path]
        if self.folder and re.fullmatch(r"(/[A-Za-z0-9._-]+)+", path) and ".." not in path:
            try:
                with open(self.folder + path, "rb") as f:
                    return f.read()
            except OSError:
                return None
        return None

    def _serve(self, raw):
        entry = None
        try:
            raw.settimeout(60)
            with self.ctx.wrap_socket(raw, server_side=True) as s:
                head = b""
                while b"\r\n\r\n" not in head and len(head) < 16384:
                    part = s.recv(4096)
                    if not part:
                        return
                    head += part
                path = head.split(b" ", 2)[1].decode("latin1")
                m = re.search(rb"\r\nRange: bytes=(\d+)-\r\n", head, re.I)
                start = int(m.group(1)) if m else None
                with self.lock:
                    todo = self.faults.get(path) or []
                    fault = todo.pop(0) if todo else ("",)
                    entry = [path, start, 0, 0]
                    self.log.append(entry)
                body = self._read(path)
                status = 200
                if fault[0] == "status" or body is None:
                    status, body, start = (fault[1] if fault[0] == "status" else 404), b"no\n", None
                elif fault[0].startswith("whole"):
                    start = None
                elif start is not None and start >= len(body):
                    status, body, start = 416, b"", None
                extra = b""
                if start is not None:
                    status = 206
                    extra = b"Content-Range: bytes %d-%d/%d\r\n" % (start, len(body) - 1, len(body))
                if fault[0] == "flip":
                    body = bytearray(body)
                    body[fault[1]] ^= 1
                data = memoryview(bytes(body))[start or 0:]
                entry[2] = status
                s.sendall(b"HTTP/1.1 %d X\r\nContent-Length: %d\r\n%sConnection: close\r\n\r\n" % (status, len(data), extra))
                if fault[0] in ("cut", "whole-cut"):
                    data = data[:fault[1]]
                step = max(1, fault[1] // 20) if fault[0] == "slow" else 65536
                for at in range(0, len(data), step):
                    s.sendall(data[at:at + step])
                    entry[3] += len(data[at:at + step])
                    if fault[0] == "slow":
                        time.sleep(0.05)
                if fault[0] in ("cut", "whole-cut"):
                    s.shutdown(socket.SHUT_RDWR)
                    return
                s.unwrap()
        except (OSError, ValueError, IndexError):
            pass
        finally:
            try:
                raw.close()
            except OSError:
                pass
