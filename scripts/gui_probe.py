#!/usr/bin/env python3
"""
gui_probe.py - drive a graphical AuroraOS session and capture the screen.

Boots QEMU with a linear framebuffer (-vga std), logs in over the serial
console, starts a GUI program, injects keystrokes through QMP send-key (the
PS/2 keyboard the compositor actually reads) and takes QMP screendumps.

Usage:
    python3 scripts/gui_probe.py --iso os.iso --log session.log \
        --cmd "edit" --shoot shot1.ppm --wait 4 \
        --type "hello world" --shoot2 shot2.ppm \
        --qemu-arg=-m --qemu-arg=512M ...

Prints a small report (window log lines, pixel diff between the two shots)
so a caller can assert on it.
"""

import argparse
import json
import os
import re
import select
import socket
import subprocess
import sys
import time


class Serial:
    def __init__(self, path, log_path):
        self.sock = None
        for _ in range(200):
            try:
                self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                self.sock.connect(path)
                break
            except OSError:
                self.sock = None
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

    def send_slow(self, text, per_char=0.004):
        for ch in text:
            self.sock.sendall(ch.encode())
            time.sleep(per_char)


class Qmp:
    """
    Minimal QMP client.

    A connection made in the first milliseconds after QEMU starts can be
    accepted into the listen backlog before the monitor is attached, and then
    no greeting is ever delivered (observed: connect() succeeds, readline()
    blocks forever).  Retrying the *whole* handshake is the reliable cure.
    """

    def __init__(self, path, deadline_s=120.0):
        self.sock = None
        self.f = None
        deadline = time.time() + deadline_s
        last = None
        while time.time() < deadline:
            s = None
            try:
                s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                s.settimeout(15.0)
                s.connect(path)
                f = s.makefile("rwb")
                line = f.readline()
                if not line:
                    raise RuntimeError("no QMP greeting")
                self.sock, self.f = s, f
                print("QMP: greeting received")
                self.cmd({"execute": "qmp_capabilities"})
                print("QMP: capabilities negotiated")
                return
            except Exception as exc:              # noqa: BLE001
                last = exc
                try:
                    if s is not None:
                        s.close()
                except OSError:
                    pass
                self.sock = None
                self.f = None
                time.sleep(0.5)
        raise RuntimeError("cannot reach QMP: %s" % last)

    def _read(self):
        while True:
            line = self.f.readline()
            if not line:
                raise RuntimeError("QMP closed")
            msg = json.loads(line)
            if "return" in msg or "error" in msg:
                return msg

    def cmd(self, obj):
        self.f.write((json.dumps(obj) + "\n").encode())
        self.f.flush()
        return self._read()

    def key(self, name):
        return self.cmd({"execute": "send-key",
                         "arguments": {"keys": [{"type": "qcode", "data": name}]}})

    def type_text(self, text):
        table = {" ": "spc", ".": "dot", ",": "comma", "-": "minus",
                 "_": "shift-minus", "\n": "ret", "!": "shift-1"}
        for ch in text:
            if ch == "\n":
                self.key("ret")
            elif ch in table:
                self.key(table[ch])
            elif ch.isupper():
                self.key("shift-" + ch.lower())
            else:
                self.key(ch)
            time.sleep(0.05)

    def shoot(self, path):
        return self.cmd({"execute": "screendump", "arguments": {"filename": path}})


def ppm_stats(path):
    """Return (width, height, distinct colours sampled, non_black_pixels)."""
    with open(path, "rb") as f:
        data = f.read()
    if not data.startswith(b"P6"):
        return (0, 0, 0, 0)
    # header: P6 <w> <h> <max>\n
    parts = []
    i = 2
    while len(parts) < 3:
        while i < len(data) and data[i:i + 1].isspace():
            i += 1
        if data[i:i + 1] == b"#":
            while i < len(data) and data[i:i + 1] != b"\n":
                i += 1
            continue
        j = i
        while j < len(data) and not data[j:j + 1].isspace():
            j += 1
        parts.append(int(data[i:j]))
        i = j
    w, h, _maxv = parts
    i += 1
    pix = data[i:]
    colours = set()
    nonblack = 0
    step = max(1, (w * h) // 20000)
    for k in range(0, min(len(pix) // 3, w * h), step):
        r, g, b = pix[3 * k], pix[3 * k + 1], pix[3 * k + 2]
        colours.add((r >> 3, g >> 3, b >> 3))
        if r + g + b > 30:
            nonblack += 1
    return (w, h, len(colours), nonblack)


def ppm_diff(a, b):
    with open(a, "rb") as f:
        da = f.read()
    with open(b, "rb") as f:
        db = f.read()
    n = min(len(da), len(db))
    if n == 0:
        return 0
    diff = sum(1 for i in range(0, n, 3) if da[i:i + 3] != db[i:i + 3])
    return diff


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--log", required=True)
    ap.add_argument("--cmd", default="edit")
    ap.add_argument("--wait", type=float, default=4.0)
    ap.add_argument("--shoot", default="")
    ap.add_argument("--shoot2", default="")
    ap.add_argument("--type", default="")
    ap.add_argument("--boot-timeout", type=float, default=900.0)
    ap.add_argument("--qemu-arg", action="append", default=[])
    ap.add_argument("--serial-sock", default="/tmp/aurora_gui_serial.sock")
    ap.add_argument("--qmp-sock", default="/tmp/aurora_gui_qmp.sock")
    args = ap.parse_args()

    for p in (args.serial_sock, args.qmp_sock):
        if os.path.exists(p):
            os.unlink(p)

    cmd = ["qemu-system-x86_64", "-display", "none",
           "-serial", "unix:%s,server,nowait" % args.serial_sock,
           "-qmp", "unix:%s,server,nowait" % args.qmp_sock] + args.qemu_arg
    print("QEMU:", " ".join(cmd))
    qemu_err = open(args.log + ".qemu-stderr", "wb")
    proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=qemu_err)
    rc = 0
    try:
        # QMP first: a plain request/response handshake done before the guest
        # starts producing serial output keeps the two channels independent.
        print("QMP: connecting...")
        qmp = Qmp(args.qmp_sock)

        ser = Serial(args.serial_sock, args.log)
        if not ser.wait_for("Username:", args.boot_timeout):
            print("FAIL: no login prompt")
            return 3
        ser.send_slow("guest\n")
        if not ser.wait_for("guest@aurora", 60):
            print("FAIL: no shell prompt")
            return 3

        ser.buf = ""
        print("SER: sending command:", args.cmd)
        ser.send_slow(args.cmd + "\n")
        time.sleep(args.wait)
        ser.pump(1.0)

        if args.shoot:
            print("QMP: screendump", args.shoot)
            qmp.shoot(args.shoot)
            time.sleep(1.0)

        if args.type:
            qmp.type_text(args.type)
            time.sleep(1.5)
            ser.pump(1.0)

        if args.shoot2:
            qmp.shoot(args.shoot2)
            time.sleep(1.0)

        txt = open(args.log, encoding="utf-8", errors="replace").read()
        txt = re.sub(r"\x1b\[[0-9;?]*[A-Za-z]", "", txt)
        win = [l for l in txt.splitlines() if "gui:" in l]
        print("--- gui log lines ---")
        for l in win[:10]:
            print("   ", l.strip())

        for shot in (args.shoot, args.shoot2):
            if shot and os.path.exists(shot):
                w, h, c, nb = ppm_stats(shot)
                print("SHOT %s: %dx%d colours=%d nonblack=%d" % (shot, w, h, c, nb))
        if args.shoot and args.shoot2 and os.path.exists(args.shoot) \
                and os.path.exists(args.shoot2):
            print("DIFF pixels:", ppm_diff(args.shoot, args.shoot2))
    except Exception as exc:                       # noqa: BLE001
        print("FAIL: %s" % exc)
        rc = 1
    finally:
        try:
            proc.terminate()
            proc.wait(timeout=5)
        except Exception:
            proc.kill()
        try:
            qemu_err.close()
        except Exception:
            pass
    print("RESULT:", "OK" if rc == 0 else "FAIL")
    return rc


if __name__ == "__main__":
    sys.exit(main())
