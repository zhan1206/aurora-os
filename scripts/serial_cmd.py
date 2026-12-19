#!/usr/bin/env python3
"""
serial_cmd.py - boot the guest and drive its shell over the serial console.

Used by the L7 power-loss harness (and handy on its own): it logs in, runs a
list of commands, and leaves the full serial transcript in --log.

    python3 scripts/serial_cmd.py --log build/x.log \
        --qemu-arg=-cdrom --qemu-arg=os.iso --run "fsck /dev/sd0" --after 8

Exit codes: 0 if the shell prompt came back after the last command, 1 otherwise.
"""

import argparse
import os
import select
import socket
import subprocess
import sys
import time


class Serial:
    def __init__(self, path, log_path, timeout=900.0):
        self.sock = None
        deadline = time.time() + timeout
        while time.time() < deadline:
            try:
                s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                s.connect(path)
                self.sock = s
                break
            except OSError:
                time.sleep(0.1)
        if self.sock is None:
            raise RuntimeError("cannot connect to the serial socket")
        self.log = open(log_path, "w", encoding="utf-8", errors="replace")
        self.buf = ""

    def pump(self, seconds):
        deadline = time.time() + seconds
        out = []
        while time.time() < deadline:
            r, _, _ = select.select([self.sock], [], [], 0.05)
            if not r:
                continue
            try:
                chunk = self.sock.recv(8192)
            except OSError:
                break
            if not chunk:
                break
            text = chunk.decode("utf-8", "replace")
            out.append(text)
            self.log.write(text)
            self.log.flush()
        return "".join(out)

    def wait_for(self, needle, timeout):
        deadline = time.time() + timeout
        while time.time() < deadline:
            self.buf += self.pump(0.3)
            if needle in self.buf:
                return True
        return False

    def send_slow(self, text, per_char=0.003):
        for ch in text:
            self.sock.sendall(ch.encode())
            time.sleep(per_char)

    def close(self):
        try:
            self.log.close()
        except Exception:                                # noqa: BLE001
            pass


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--log", required=True)
    ap.add_argument("--sock", default="/tmp/aurora_serial_cmd.sock")
    ap.add_argument("--run", action="append", default=[])
    ap.add_argument("--after", type=float, default=6.0,
                    help="seconds to wait after each command")
    ap.add_argument("--kill-after", type=float, default=0.0,
                    help="SIGKILL QEMU this many seconds after the last command "
                         "(a real power cut, no flush, no shutdown)")
    ap.add_argument("--boot-timeout", type=float, default=600.0)
    ap.add_argument("--user", default="guest")
    ap.add_argument("--password", default="aurora",
                    help="root password when --user root (default aurora)")
    ap.add_argument("--qemu-arg", action="append", default=[])
    args = ap.parse_args()

    if os.path.exists(args.sock):
        os.unlink(args.sock)
    cmd = ["qemu-system-x86_64", "-display", "none",
           "-serial", "unix:%s,server,nowait" % args.sock] + args.qemu_arg
    print("QEMU:", " ".join(cmd))
    proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL,
                            stderr=subprocess.DEVNULL)
    rc = 1
    try:
        ser = Serial(args.sock, args.log, timeout=60)
        if not ser.wait_for("Username:", args.boot_timeout):
            print("FAIL: no login prompt")
            return 3
        ser.send_slow(args.user + "\n")
        if args.user == "root":
            # FIXED (v4.13.0): AUDIT-P1-4
            if not ser.wait_for("Password:", 30):
                print("FAIL: no password prompt")
                return 3
            ser.send_slow(args.password + "\n")
        if not ser.wait_for(args.user + "@aurora", 90):
            print("FAIL: no shell prompt")
            return 3

        for command in args.run:
            ser.buf = ""
            print("RUN:", command)
            ser.send_slow(command + "\n")
            time.sleep(args.after)
            ser.pump(1.0)

        if args.kill_after > 0:
            print("POWER CUT in %.1fs (SIGKILL, no flush)" % args.kill_after)
            time.sleep(args.kill_after)
            proc.kill()
            proc.wait(timeout=5)
            print("POWER CUT delivered")
        rc = 0
    finally:
        try:
            proc.terminate()
            proc.wait(timeout=5)
        except Exception:                                # noqa: BLE001
            proc.kill()
    print("RESULT:", "OK" if rc == 0 else "FAIL")
    return rc


if __name__ == "__main__":
    sys.exit(main())
