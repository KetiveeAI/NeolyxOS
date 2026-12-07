#!/usr/bin/env python3
"""tlstest - local TLS 1.3 test server on the host.

QEMU user networking shows the host as 10.0.2.2 inside the VM, so
tlstest reaches this server at 10.0.2.2:8443.

Usage: tls_server.py PKIDIR [--port 8443] [--bind 127.0.0.1]
PKIDIR is the folder gen_pki.sh wrote (chain.pem, server.key); the
Makefile puts it in tests/userland/tlstest/build/pki.

Every request gets "HTTP/1.1 200 OK" with a short body, then the server
sends close_notify and closes. TLS 1.3 only, ALPN http/1.1. A few paths
answer differently, for the nxhttp checks in tlstest:
  /chunked    the body in chunked transfer coding
  /redirect   302 to /
  /down       302 to http://10.0.2.2:8080/ (nxhttp must refuse it)
  /cut        a body delimited by the end of the connection, and TCP
              closed without close_notify (nxhttp must call it truncated)
"""
import argparse
import os
import socket
import ssl
import sys
import threading

BODY = b"hello from the NeolyxOS tlstest server\n"


def handle(conn: ssl.SSLSocket, addr) -> None:
    try:
        conn.settimeout(15)
        data = b""
        while b"\r\n\r\n" not in data and len(data) < 16384:
            chunk = conn.recv(4096)
            if not chunk:
                return
            data += chunk
        line = data.split(b"\r\n", 1)[0].decode("latin-1", "replace")
        parts = line.split(" ")
        path = parts[1] if len(parts) == 3 else "/"
        print(f"tls_server: {addr[0]} {line!r} alpn={conn.selected_alpn_protocol()} "
              f"{conn.version()} {conn.cipher()[0]}", flush=True)
        if path == "/cut":
            conn.sendall(b"HTTP/1.1 200 OK\r\nConnection: close\r\n\r\npartial body")
            return  # close without close_notify
        if path == "/chunked":
            resp = (b"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n"
                    + b"".join(b"%x\r\n%s\r\n" % (len(p), p) for p in (BODY[:10], BODY[10:]))
                    + b"0\r\n\r\n")
        elif path in ("/redirect", "/down"):
            loc = b"/" if path == "/redirect" else b"http://10.0.2.2:8080/"
            resp = b"HTTP/1.1 302 Found\r\nLocation: " + loc + b"\r\nContent-Length: 0\r\n\r\n"
        else:
            resp = (b"HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: "
                    + str(len(BODY)).encode() + b"\r\nConnection: close\r\n\r\n" + BODY)
        conn.sendall(resp)
        conn.unwrap()
    except (OSError, ssl.SSLError) as e:
        print(f"tls_server: {addr[0]}: {e}", flush=True)
    finally:
        try:
            conn.close()
        except OSError:
            pass


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("pkidir")
    ap.add_argument("--port", type=int, default=8443)
    ap.add_argument("--bind", default="127.0.0.1")
    args = ap.parse_args()

    chain = os.path.join(args.pkidir, "chain.pem")
    key = os.path.join(args.pkidir, "server.key")
    for p in (chain, key):
        if not os.path.isfile(p):
            print(f"tls_server: {p} missing (run make in tests/userland/tlstest)", file=sys.stderr)
            return 1

    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.minimum_version = ssl.TLSVersion.TLSv1_3
    ctx.load_cert_chain(chain, key)
    ctx.set_alpn_protocols(["http/1.1"])

    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind((args.bind, args.port))
    srv.listen(16)
    print(f"tls_server: listening on {args.bind}:{args.port}", flush=True)
    while True:
        raw, addr = srv.accept()
        try:
            conn = ctx.wrap_socket(raw, server_side=True)
        except (OSError, ssl.SSLError) as e:
            print(f"tls_server: handshake with {addr[0]} failed: {e}", flush=True)
            raw.close()
            continue
        threading.Thread(target=handle, args=(conn, addr), daemon=True).start()


if __name__ == "__main__":
    sys.exit(main())
