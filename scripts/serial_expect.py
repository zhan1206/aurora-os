#!/usr/bin/env python3
"""
shell_expect.py - drive the AuroraOS serial console from the host.

The guest 16550 RX FIFO is 16 bytes deep and the kernel shell reads it one
byte at a time, so a whole command cannot be written at once.  This helper
starts QEMU with a unix-socket serial port, waits for the login prompt,
logs in as `guest`, then sends each command character by character with a
small delay and records everything the guest prints.

Usage:
    python3 build/tmp/shell_expect.py --log out.log \
        --qemu-arg -m --qemu-arg 512M ... \
        --cmd "ls /mnt/usb" --cmd "cat /mnt/usb/HELLO.TXT"

Options:
    --timeout N      seconds for boot (default 420)
    --cmd-timeout N  seconds per command (default 30)
    --user NAME      login name (default guest)
"""

import argparse
import os
import select
import socket
import subprocess
import sys
import time


class Console:
    def __init__(self, proc, sock, log_path):
        self.proc = proc
        self.sock = sock
        self.log = open(log_path, "w", encoding="utf-8", errors="replace")
        self.buf = ""

    def pump(self, deadline):
        """Read whatever is available until the deadline; return new text."""
        out = []
        while time.time() < deadline:
            r, _, _ = select.select([self.sock], [], [], 0.1)
            if not r:
                continue
            try:
                chunk = self.sock.recv(4096)
            except OSError:
                break
            if not chunk:
                break
            text = chunk.decode("utf-8", "replace")
            out.append(text)
            self.log.write(text)
            self.log.flush()
        return "".join(out)

    def wait_for(self, needle, timeout, label):
        deadline = time.time() + timeout
        while time.time() < deadline:
            text = self.pump(min(time.time() + 0.5, deadline))
            self.buf += text
            if needle in self.buf:
                return True
            if self.proc.poll() is not None:
                print("FAIL: qemu exited while waiting for %s" % label,
                      file=sys.stderr)
                return False
        print("FAIL: timeout waiting for %s" % label, file=sys.stderr)
        return False

    def send_slow(self, text, per_char=0.004):
        for ch in text:
            self.sock.sendall(ch.encode())
            time.sleep(per_char)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--log", required=True)
    ap.add_argument("--cmd", action="append", default=[])
    ap.add_argument("--timeout", type=float, default=420.0)
    ap.add_argument("--cmd-timeout", type=float, default=30.0)
    ap.add_argument("--user", default="guest")
    ap.add_argument("--qemu-arg", action="append", default=[])
    ap.add_argument("--sock", default="/tmp/aurora_serial.sock")
    args = ap.parse_args()

    if os.path.exists(args.sock):
        os.unlink(args.sock)

    cmd = ["qemu-system-x86_64", "-display", "none", "-monitor", "none",
           "-serial", "unix:%s,server,nowait" % args.sock] + args.qemu_arg
    print("QEMU:", " ".join(cmd))
    proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL,
                            stderr=subprocess.PIPE)

    sock = None
    for _ in range(100):
        try:
            sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            sock.connect(args.sock)
            break
        except OSError:
            sock = None
            if proc.poll() is not None:
                err = proc.stderr.read().decode("utf-8", "replace")
                print("FAIL: qemu exited: %s" % err.strip(), file=sys.stderr)
                return 2
            time.sleep(0.1)
    if sock is None:
        print("FAIL: cannot connect to the serial socket", file=sys.stderr)
        proc.kill()
        return 2

    con = Console(proc, sock, args.log)
    rc = 0
    try:
        if not con.wait_for("Username:", args.timeout, "login prompt"):
            rc = 3
        else:
            con.send_slow(args.user + "\n")
            if not con.wait_for("guest@aurora", 60, "shell prompt"):
                rc = 3
            for c in args.cmd:
                con.buf = ""
                con.send_slow(c + "\n")
                con.wait_for("guest@aurora", args.cmd_timeout,
                             "prompt after: %s" % c)
                con.send_slow("", 0)
    finally:
        try:
            sock.close()
        except OSError:
            pass
        try:
            proc.terminate()
            proc.wait(timeout=5)
        except Exception:
            proc.kill()
        con.log.close()
    print("RESULT:", "OK" if rc == 0 else "FAIL(%d)" % rc)
    return rc


if __name__ == "__main__":
    sys.exit(main())
