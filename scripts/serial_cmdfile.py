#!/usr/bin/env python3
"""serial_cmdfile.py — run a FILE of shell commands in the AuroraOS guest.

Companion to scripts/serial_cmd.py (which takes inline --run commands and is
used by the power-loss harness).  This variant reads one command per line from
a file, waits for a per-command sentinel, and flushes the transcript to disk
after every chunk, so an interactive regression run can be driven and
inspected while it is still going.

Self-written, stdlib only (socket/select/subprocess) — no pexpect/expect.

    python3 scripts/serial_cmdfile.py --cmds FILE --log OUT \
        [--qemu-extra "-drive file=build/disk.img,format=raw,if=virtio"] \
        [--boot-timeout 180] [--cmd-timeout 30] [--smp 1] [--iso os.iso]

The guest logs in as the passwordless "guest" account.  A QEMU socket chardev
is used because the file backend is write-only for the guest (no command could
be typed into it).
"""
import argparse
import os
import re
import select
import shlex
import socket
import subprocess
import sys
import time

ANSI = re.compile(rb"\x1b\[[0-9;?]*[ -/]*[@-~]|\x1b[()][A-Za-z0-9]|\x1b[=>]|\r")


def strip_ansi(data: bytes) -> str:
    return ANSI.sub(b"", data).decode("utf-8", "replace")


class Guest:
    def __init__(self, sock_path, proc, log_path):
        self.sock_path = sock_path
        self.proc = proc
        self.log_path = log_path
        self.buf = b""
        self.sock = None
        self._logf = open(log_path, "w", encoding="utf-8", errors="replace")

    def emit(self, text):
        if not text:
            return
        self._logf.write(text)
        self._logf.flush()
        sys.stdout.write(text)
        sys.stdout.flush()

    def close_log(self):
        try:
            self._logf.close()
        except OSError:
            pass

    def connect(self, timeout=30.0):
        deadline = time.time() + timeout
        while time.time() < deadline:
            try:
                s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                s.connect(self.sock_path)
                s.setblocking(False)
                self.sock = s
                return True
            except OSError:
                if self.proc.poll() is not None:
                    return False
                time.sleep(0.1)
        return False

    def pump(self, quiet_secs=0.35):
        last = time.time()
        while True:
            r, _, _ = select.select([self.sock], [], [], 0.1)
            if r:
                try:
                    chunk = self.sock.recv(65536)
                except BlockingIOError:
                    continue
                if not chunk:
                    return          # peer closed (guest powered off)
                self.buf += chunk
                last = time.time()
            elif time.time() - last > quiet_secs:
                return

    def wait_for(self, pattern, timeout):
        deadline = time.time() + timeout
        rx = re.compile(pattern.encode())
        while time.time() < deadline:
            if rx.search(self.buf):
                return True
            if self.proc.poll() is not None:
                return False
            try:
                r, _, _ = select.select([self.sock], [], [], 0.2)
            except (OSError, ValueError):
                return False
            if r:
                try:
                    chunk = self.sock.recv(65536)
                except BlockingIOError:
                    continue
                if chunk:
                    self.buf += chunk
        return False

    def send(self, text):
        self.sock.sendall(text.encode())

    def drain_text(self):
        t = strip_ansi(self.buf)
        self.buf = b""
        return t


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--cmds", required=True)
    ap.add_argument("--log", required=True)
    ap.add_argument("--qemu-extra", default="")
    ap.add_argument("--boot-timeout", type=float, default=180.0)
    ap.add_argument("--cmd-timeout", type=float, default=30.0)
    ap.add_argument("--mem", default="512M")
    ap.add_argument("--smp", default="1")
    ap.add_argument("--iso", default="os.iso")
    ap.add_argument("--qemu", default="qemu-system-x86_64")
    args = ap.parse_args()

    sock_path = "/tmp/aurora_ser_%d.sock" % os.getpid()
    if os.path.exists(sock_path):
        os.unlink(sock_path)

    if os.access("/dev/kvm", os.W_OK):
        accel = ["-accel", "kvm", "-cpu", "host"]
    else:
        accel = ["-accel", "tcg", "-cpu", "max"]
    cmd = [args.qemu, "-m", args.mem, "-smp", args.smp,
           "-display", "none", "-no-reboot"] + accel + ["-cdrom", args.iso]
    if args.qemu_extra.strip():
        cmd += shlex.split(args.qemu_extra)
    cmd += ["-chardev", "socket,id=ser,path=%s,server=on,wait=off" % sock_path,
            "-serial", "chardev:ser"]

    print("QEMU:", " ".join(cmd), flush=True)
    proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT)
    g = Guest(sock_path, proc, args.log)
    rc = 0
    try:
        if not g.connect():
            g.emit("FATAL: serial socket never appeared\n")
            return 3
        if not g.wait_for(r"Username:", args.boot_timeout):
            g.emit(g.drain_text())
            g.emit("FATAL: no login prompt within %.0fs\n" % args.boot_timeout)
            return 4

        g.send("guest\n")
        if not g.wait_for(r"\$ ", 120):
            g.emit(g.drain_text())
            g.emit("FATAL: no shell prompt after login\n")
            return 5
        g.pump(quiet_secs=0.4)
        g.emit(g.drain_text())

        cmds = []
        with open(args.cmds, "r", encoding="utf-8") as f:
            for line in f:
                line = line.rstrip("\n")
                if not line.strip() or line.lstrip().startswith("#"):
                    continue
                cmds.append(line)

        for i, c in enumerate(cmds):
            marker = "__AURORA_DONE_%d__" % i
            g.emit("\n### CMD: %s\n" % c)
            g.send(c + "\n")
            g.pump(quiet_secs=0.2)
            g.send("echo %s\n" % marker)   # completion sentinel
            ok = g.wait_for(marker, args.cmd_timeout)
            g.pump(quiet_secs=0.3)
            g.emit(g.drain_text())
            if not ok:
                g.emit("\n### TIMEOUT waiting for %s\n" % marker)
                rc = 6
                break

        g.send("poweroff\n")
        g.pump(quiet_secs=0.8)
        g.emit(g.drain_text())
    except Exception as exc:                      # noqa: BLE001 - keep the log
        g.emit("\n### DRIVER EXCEPTION: %r\n" % (exc,))
        rc = 7
    finally:
        time.sleep(0.2)
        proc.terminate()
        try:
            proc.wait(timeout=8)
        except subprocess.TimeoutExpired:
            proc.kill()
        if os.path.exists(sock_path):
            os.unlink(sock_path)
        g.close_log()

    return rc


if __name__ == "__main__":
    sys.exit(main())
