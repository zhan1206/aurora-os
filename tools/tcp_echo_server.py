#!/usr/bin/env python3
"""
tcp_echo_server.py - host-side TCP echo peer for the M1 acceptance test.

The guest reaches it through QEMU's user-mode network at 10.0.2.2:<port>
(QEMU forwards that address to the host's loopback).  A real remote peer is
used instead of the guest's own loopback because M1 is about *socket*
readiness in epoll, and the in-guest loopback TCP path is a separate
subsystem with its own limitations (documented in LIMITS).

Usage: tcp_echo_server.py [port] [--once]
"""
import socket
import sys
import threading

port = int(sys.argv[1]) if len(sys.argv) > 1 else 5555
once = "--once" in sys.argv

srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
srv.bind(("127.0.0.1", port))
srv.listen(16)
print("echo: listening on 127.0.0.1:%d" % port, flush=True)


def serve(c):
    try:
        while True:
            data = c.recv(4096)
            if not data:
                break
            c.sendall(data)
    except OSError:
        pass
    finally:
        try:
            c.close()
        except OSError:
            pass


served = 0
while True:
    conn, _ = srv.accept()
    served += 1
    threading.Thread(target=serve, args=(conn,), daemon=True).start()
    if once and served >= 3:
        break
