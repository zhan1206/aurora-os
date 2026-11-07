#!/usr/bin/env python3
"""S1 acceptance: PS/2 mouse drives the AuroraOS GUI compositor.

Real, end-to-end evidence for the 1.0 backlog item S1 ("GUI mouse wiring"):

  1. boot the UEFI/GOP image under OVMF/QEMU with a QMP socket and a serial
     pty, log in as guest and run the kernel shell's `gui` command (the
     compositor creates two windows);
  2. take QMP `screendump` frames and locate the 12x19 compositor cursor
     bitmap in the raw PPM (the renderer's own outline+white pixels are
     simulated exactly, so a match proves the framebuffer really contains
     the cursor at that position);
  3. send QMP `input-send-event` relative mouse motion for the default PS/2
     mouse and prove two screendumps show the cursor at two distinct
     positions, offset by exactly the requested delta;
  4. click inside the second window, prove the serial log shows
     `drm: focus changed to "Second Window"` and the title-bar pixels change
     from the inactive to the active colour;
  5. click the first window's title bar, prove a second focus change and that
     it was RAISED: the overlap pixel that showed the second window's client
     colour now shows the first window's client colour;
  6. grep the two `[PASS] drm-input:` self-test lines and the boot banner.

The script prints one `RESULT: PASS (...)` / `RESULT: FAIL (...)` line and
exits 0 only on PASS.

Usage (normally invoked by scripts/verify_s1_gui_mouse.sh):
    python3 scripts/verify_s1_gui_mouse.py --work-dir DIR \
        --esp IMG --ovmf-code FD --ovmf-vars FD --accel tcg \
        --serial-log PATH --shots DIR [--boot-timeout SECS]
"""

import argparse
import json
import os
import pty
import re
import select
import shutil
import signal
import socket
import subprocess
import sys
import time

# ================================================================
# ANSI stripping (same approach as scripts/interactive_shell_test.py)
# ================================================================
ANSI_RE = re.compile(
    r"\x1b\[[0-9;:?<=>]*[ -/]*[@-~]"
    r"|\x1b[()][A-Za-z0-9]"
    r"|\x1b\][^\x07\x1b]*(?:\x07|\x1b\\)?"
    r"|\x1b[=>NOPc]"
)


def strip_ansi(data):
    data = ANSI_RE.sub("", data)
    data = data.replace("\r\n", "\n").replace("\r", "\n")
    return "".join(ch for ch in data if ch in ("\n", "\t") or ord(ch) >= 32)


# ================================================================
# PPM decoding and cursor-bitmap detection
# ================================================================
def read_ppm(path):
    with open(path, "rb") as fh:
        data = fh.read()
    if not data.startswith(b"P6"):
        raise ValueError("not a P6 PPM file")
    fields, pos = [], 2
    while len(fields) < 3:
        while pos < len(data) and data[pos:pos + 1].isspace():
            pos += 1
        if data[pos:pos + 1] == b"#":
            while pos < len(data) and data[pos:pos + 1] != b"\n":
                pos += 1
            continue
        start = pos
        while pos < len(data) and not data[pos:pos + 1].isspace():
            pos += 1
        fields.append(int(data[start:pos]))
    pos += 1
    width, height, maxval = fields
    if maxval != 255:
        raise ValueError("only 8-bit PPM files are supported")
    pixels = data[pos:pos + width * height * 3]
    if len(pixels) != width * height * 3:
        raise ValueError("truncated PPM pixel data")
    return width, height, pixels


# The compositor's cursor bitmap, copied from kernel/drm.c (19 rows x 12 bits).
CURSOR_BITMAP = [
    (0x80, 0x00), (0xC0, 0x00), (0xE0, 0x00), (0xF0, 0x00),
    (0xF8, 0x00), (0xFC, 0x00), (0xFE, 0x00), (0xFF, 0x00),
    (0xFF, 0x80), (0xF8, 0x00), (0xDC, 0x00), (0xCE, 0x00),
    (0x87, 0x00), (0x03, 0x80), (0x01, 0xC0), (0x00, 0xE0),
    (0x00, 0x70), (0x00, 0x38), (0x00, 0x1C),
]
CURSOR_W, CURSOR_H = 12, 19


def cursor_paint_map():
    """Replay drm_compositor_render()'s cursor loop: (dx,dy) -> 'W' or 'B'.

    The C renderer paints a 1-pixel black outline around every set bitmap
    pixel, then the white pixel itself, in row-major order; later writes win.
    Simulating that exactly gives a per-position signature that can be
    compared against the screenshot pixel-by-pixel.
    """
    painted = {}
    for row in range(CURSOR_H):
        for col in range(CURSOR_W):
            byte_idx = col // 8
            bit_idx = 7 - (col % 8)
            if CURSOR_BITMAP[row][byte_idx] & (1 << bit_idx):
                for dy in (-1, 0, 1):
                    for dx in (-1, 0, 1):
                        if dx == 0 and dy == 0:
                            continue
                        painted[(col + dx, row + dy)] = "B"
                painted[(col, row)] = "W"
    return painted


CURSOR_MAP = cursor_paint_map()
CURSOR_WHITE_OFFSETS = [k for k, v in CURSOR_MAP.items() if v == "W"]


class Frame:
    def __init__(self, path):
        self.path = path
        self.width, self.height, self.rgb = read_ppm(path)
        self._whites = None

    def pixel(self, x, y):
        off = (y * self.width + x) * 3
        return self.rgb[off], self.rgb[off + 1], self.rgb[off + 2]

    def whites(self):
        if self._whites is None:
            self._whites = []
            rgb = self.rgb
            for y in range(self.height):
                base = y * self.width * 3
                for x in range(self.width):
                    off = base + x * 3
                    if (rgb[off] == 255 and rgb[off + 1] == 255
                            and rgb[off + 2] == 255):
                        self._whites.append((x, y))
        return self._whites

    def find_cursor(self):
        """Return (x, y) of the cursor's top-left corner, or None."""
        width, height = self.width, self.height
        rgb = self.rgb

        def matches(ox, oy):
            if ox < 0 or oy < 0:
                return False
            if ox + CURSOR_W > width or oy + CURSOR_H > height:
                return False
            for (dx, dy), kind in CURSOR_MAP.items():
                off = ((oy + dy) * width + ox + dx) * 3
                r, g, b = rgb[off], rgb[off + 1], rgb[off + 2]
                if kind == "W":
                    if not (r == 255 and g == 255 and b == 255):
                        return False
                elif not (r == 0 and g == 0 and b == 0):
                    return False
            return True

        # Every white template pixel must coincide with an image white pixel;
        # iterate the (small) set of image white pixels and try each template
        # white pixel as the anchor.  Exact signature comparison rejects
        # console text/other white pixels.
        for (px, py) in self.whites():
            for (wx, wy) in CURSOR_WHITE_OFFSETS:
                ox, oy = px - wx, py - wy
                if matches(ox, oy):
                    return ox, oy
        return None


# ================================================================
# QMP client
# ================================================================
class QMPError(RuntimeError):
    pass


class QMP:
    def __init__(self, path, timeout=20.0):
        deadline = time.time() + timeout
        sock = None
        while time.time() < deadline:
            if os.path.exists(path):
                try:
                    sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                    sock.settimeout(10)
                    sock.connect(path)
                    break
                except OSError:
                    sock = None
            time.sleep(0.1)
        if sock is None:
            raise QMPError("QMP socket %s never appeared" % path)
        self.sock = sock
        self.stream = sock.makefile("rwb")
        greeting = self.stream.readline()
        if not greeting:
            raise QMPError("no QMP greeting")
        self.command({"execute": "qmp_capabilities"})

    def command(self, obj):
        self.stream.write((json.dumps(obj) + "\n").encode())
        self.stream.flush()
        while True:
            line = self.stream.readline()
            if not line:
                raise QMPError("QMP connection closed")
            msg = json.loads(line)
            if "return" in msg or "error" in msg:
                return msg

    def screendump(self, path):
        if os.path.exists(path):
            os.unlink(path)
        reply = self.command({"execute": "screendump",
                              "arguments": {"filename": path}})
        if "error" in reply:
            raise QMPError("screendump: %s" % reply["error"])
        # The reply is sent before QEMU has finished flushing the file.
        deadline = time.time() + 5.0
        while time.time() < deadline:
            if os.path.exists(path) and os.path.getsize(path) > 16:
                try:
                    return Frame(path)
                except (OSError, ValueError, IndexError):
                    pass
            time.sleep(0.05)
        raise QMPError("screendump file %s not usable" % path)

    def move_rel(self, dx, dy):
        reply = self.command({
            "execute": "input-send-event",
            "arguments": {"events": [
                {"type": "rel", "data": {"axis": "x", "value": int(dx)}},
                {"type": "rel", "data": {"axis": "y", "value": int(dy)}},
            ]},
        })
        if "error" in reply:
            raise QMPError("input-send-event rel: %s" % reply["error"])

    def button(self, button, down):
        reply = self.command({
            "execute": "input-send-event",
            "arguments": {"events": [
                {"type": "btn",
                 "data": {"button": button, "down": bool(down)}},
            ]},
        })
        if "error" in reply:
            raise QMPError("input-send-event btn: %s" % reply["error"])

    def close(self):
        try:
            self.stream.close()
            self.sock.close()
        except OSError:
            pass


# ================================================================
# Serial session (pty; same pattern as scripts/interactive_shell_test.py)
# ================================================================
class SerialSession:
    def __init__(self, argv, log_path):
        self.log_path = log_path
        self.pos = 0
        self.text = ""
        self.raw = bytearray()
        self.warnings = []
        self._log_fh = open(log_path, "w", encoding="utf-8", newline="\n")
        master, slave = pty.openpty()
        self.proc = subprocess.Popen(
            argv,
            stdin=slave,
            stdout=slave,
            stderr=slave,
            start_new_session=True,
            close_fds=True,
        )
        os.close(slave)
        self.master = master

    def pump(self, timeout):
        ready, _, _ = select.select([self.master], [], [], timeout)
        if not ready:
            return
        try:
            chunk = os.read(self.master, 65536)
        except OSError:
            return
        if not chunk:
            return
        self.raw.extend(chunk)
        text = strip_ansi(chunk.decode("utf-8", "replace"))
        if text:
            self.text += text
            self._log_fh.write(text)
            self._log_fh.flush()

    def wait_for(self, patterns, timeout, label):
        if isinstance(patterns, str):
            patterns = [patterns]
        compiled = [re.compile(p) for p in patterns]
        deadline = time.time() + timeout
        while time.time() < deadline:
            self.pump(min(0.5, max(0.01, deadline - time.time())))
            new = self.text[self.pos:]
            for rx in compiled:
                match = rx.search(new)
                if match:
                    self.pos = self.pos + match.end()
                    return match
            if self.proc.poll() is not None:
                self.warnings.append("qemu exited while waiting for %s" % label)
                return None
        self.warnings.append("timeout waiting for %s" % label)
        return None

    def mark(self):
        self.pos = len(self.text)

    def send_line(self, line, per_char=0.02):
        for ch in line + "\r":
            try:
                os.write(self.master, ch.encode("utf-8"))
            except OSError:
                self.warnings.append("write failed while sending %r" % line)
                return
            time.sleep(per_char)

    def close(self):
        try:
            if self.proc.poll() is None:
                os.killpg(os.getpgid(self.proc.pid), signal.SIGTERM)
                try:
                    self.proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    os.killpg(os.getpgid(self.proc.pid), signal.SIGKILL)
                    self.proc.wait(timeout=5)
        except (ProcessLookupError, OSError):
            pass
        try:
            self._log_fh.close()
        except OSError:
            pass


# ================================================================
# Verification
# ================================================================
class Checker:
    def __init__(self):
        self.failures = 0
        self.checks = 0

    def check(self, name, ok, detail=""):
        self.checks += 1
        if not ok:
            self.failures += 1
        line = "[%s] %s" % ("PASS" if ok else "FAIL", name)
        if detail:
            line += " (%s)" % detail
        print(line)
        sys.stdout.flush()
        return ok


def wait_cursor_at(qmp, shots_dir, tag, target, timeout=8.0):
    """Poll screendumps until the cursor is found; return (frame, pos)."""
    deadline = time.time() + timeout
    path = os.path.join(shots_dir, "s1_%s.ppm" % tag)
    last = None
    while time.time() < deadline:
        frame = qmp.screendump(path)
        pos = frame.find_cursor()
        if pos is not None:
            last = (frame, pos)
            if target is None or pos == target:
                return last
        time.sleep(0.25)
    return last


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--work-dir", required=True,
                    help="unique work dir (QMP socket, OVMF vars copy)")
    ap.add_argument("--esp", required=True, help="ESP image with BOOTX64.EFI+kernel")
    ap.add_argument("--ovmf-code", required=True, help="OVMF CODE firmware fd")
    ap.add_argument("--ovmf-vars", required=True, help="OVMF VARS template fd")
    ap.add_argument("--accel", default="tcg",
                    help="QEMU accelerator spec (tcg | kvm)")
    ap.add_argument("--serial-log", default="scripts/logs/s1_gui_mouse_serial.log")
    ap.add_argument("--shots", default="scripts/logs/s1_gui_mouse")
    ap.add_argument("--boot-timeout", type=float, default=300.0)
    ap.add_argument("--cpu", default="max")
    args = ap.parse_args()

    os.makedirs(os.path.dirname(args.serial_log) or ".", exist_ok=True)
    os.makedirs(args.shots, exist_ok=True)

    accel_args = ["-accel", "kvm" if args.accel == "kvm" else
                  (args.accel if "," in args.accel else args.accel + ",thread=multi")]
    qmp_path = os.path.join(args.work_dir, "qmp.sock")
    vars_copy = os.path.join(args.work_dir, "ovmf_vars.fd")
    shutil.copyfile(args.ovmf_vars, vars_copy)
    if os.path.exists(qmp_path):
        os.unlink(qmp_path)

    qemu_argv = [
        "qemu-system-x86_64",
        "-m", "256M",
        "-smp", "1",
        "-no-reboot",
        "-display", "none",
        "-vga", "std",
    ] + accel_args + [
        "-cpu", args.cpu,
        "-drive", "if=pflash,format=raw,readonly=on,file=%s" % args.ovmf_code,
        "-drive", "if=pflash,format=raw,file=%s" % vars_copy,
        "-drive", "format=raw,file=%s" % args.esp,
        "-serial", "stdio",
        "-monitor", "none",
        "-qmp", "unix:%s,server=on,wait=off" % qmp_path,
    ]

    checker = Checker()
    session = None
    qmp = None
    try:
        print("[INFO] QEMU: %s" % " ".join(qemu_argv))
        session = SerialSession(qemu_argv, args.serial_log)

        # -- 1. boot + login ------------------------------------------------
        if not session.wait_for(r"Username:", args.boot_timeout, "login prompt"):
            checker.check("boot: kernel login prompt over serial", False,
                          "no 'Username:' within %.0fs" % args.boot_timeout)
            print("RESULT: FAIL (no login prompt)")
            return 1
        checker.check("boot: kernel login prompt over serial", True)

        session.mark()
        session.send_line("guest")
        if not session.wait_for(r"guest@aurora:[^\r\n]*\$", 60.0, "shell prompt"):
            checker.check("boot: guest login reaches the shell prompt", False)
            print("RESULT: FAIL (no shell prompt after login)")
            return 1
        checker.check("boot: guest login reaches the shell prompt", True)

        # -- 2. launch the two-window GUI ----------------------------------
        session.mark()
        session.send_line("gui")
        if not session.wait_for(r"gui: compositor active \(2 windows\)",
                                30.0, "gui banner"):
            checker.check("gui: compositor command reports two windows", False)
            print("RESULT: FAIL (gui command failed)")
            return 1
        checker.check("gui: compositor command reports two windows",
                      "2 windows" in session.text)
        checker.check("gui: window \"AuroraOS GUI\" created",
                      'drm: window "AuroraOS GUI" created' in session.text)
        checker.check("gui: window \"Second Window\" created",
                      'drm: window "Second Window" created' in session.text)
        # Wait for the prompt to come back (the command is synchronous).
        session.wait_for(r"guest@aurora:[^\r\n]*\$", 15.0, "prompt after gui")
        session.pump(0.3)

        # -- 3. QMP mouse: first motion repaints the GUI --------------------
        # The console prints the gui banner AFTER the compositor's render, so
        # one mouse event is what makes the idle loop repaint a clean GUI (and
        # re-draw the cursor).  The compositor's initial cursor position is the
        # screen centre; this first relative move therefore lands at centre+10.
        qmp = QMP(qmp_path)
        frame0 = qmp.screendump(os.path.join(args.shots, "s1_0_screen.ppm"))
        center = (frame0.width // 2, frame0.height // 2)
        first_move = (10, 10)
        expected1 = (center[0] + first_move[0], center[1] + first_move[1])
        qmp.move_rel(*first_move)
        got = wait_cursor_at(qmp, args.shots, "1_first_move", expected1)
        if got is None:
            checker.check("screen: compositor cursor bitmap found", False,
                          "no 12x19 cursor signature in screendump")
            print("RESULT: FAIL (cursor bitmap not detected)")
            return 1
        frame1, pos1 = got
        checker.check("screen: compositor cursor bitmap found", True,
                      "at (%d,%d), screen %dx%d" %
                      (pos1[0], pos1[1], frame1.width, frame1.height))
        checker.check("screen: cursor starts at the compositor screen centre "
                      "and follows the first move", pos1 == expected1,
                      "cursor=%s expected=%s centre=%s" %
                      (pos1, expected1, center))

        # -- 4. QMP relative mouse motion ----------------------------------
        delta = (200, 140)
        qmp.move_rel(*delta)
        got = wait_cursor_at(qmp, args.shots, "2_moved",
                             (pos1[0] + delta[0], pos1[1] + delta[1]))
        if got is None:
            checker.check("mouse: cursor follows QMP relative motion", False,
                          "cursor bitmap lost after the move")
            print("RESULT: FAIL (cursor lost after motion)")
            return 1
        frame2, pos2 = got
        actual = (pos2[0] - pos1[0], pos2[1] - pos1[1])
        checker.check("screen: two screendumps show the cursor at distinct "
                      "positions", pos2 != pos1,
                      "before=%s after=%s" % (pos1, pos2))
        checker.check("mouse: cursor follows QMP relative motion exactly",
                      actual == delta,
                      "requested delta=%s observed delta=%s" % (delta, actual))

        # -- 5. click the second window: focus + active title colour --------
        # Layout from kernel/shell.c: window A "AuroraOS GUI" frame (60,60)
        # 424x326; window B "Second Window" frame (360,200) 404x286, B on top.
        target_b = (500, 210)          # B title bar, not covered by A
        target_a = (100, 70)           # A title bar, not covered by B
        overlap = (400, 350)           # inside BOTH client areas
        active_rgb = (0xFA, 0xB4, 0x89)     # GUI_COLOR_TITLE_ACTIVE
        inactive_rgb = (0x5A, 0x57, 0x45)   # GUI_COLOR_TITLE_INACTIVE
        a_client_rgb = (0x2A, 0x4A, 0x6A)   # A client fill
        b_client_rgb = (0x7A, 0x4A, 0x2A)   # B client fill

        def move_to(point):
            cur = current_pos[0]
            qmp.move_rel(point[0] - cur[0], point[1] - cur[1])
            deadline = time.time() + 8.0
            last = None
            while time.time() < deadline:
                frame = qmp.screendump(os.path.join(args.shots,
                                                    "s1_move_%d_%d.ppm"
                                                    % point))
                pos = frame.find_cursor()
                if pos is not None:
                    last = (frame, pos)
                    if pos == point:
                        return last
                time.sleep(0.2)
            return last

        current_pos = [pos2]

        got = move_to(target_b)
        ok = got is not None and got[1] == target_b
        checker.check("mouse: cursor reaches the second window's title bar",
                      ok, "target=%s got=%s" % (target_b, got[1] if got else None))
        if not ok:
            print("RESULT: FAIL (could not position the cursor for the click)")
            return 1
        frame_before, current_pos[0] = got
        # B is under A's focus before the click: its title bar is inactive.
        checker.check("screen: second window title bar starts inactive",
                      frame_before.pixel(700, 210) == inactive_rgb,
                      "rgb=%s expected=%s" %
                      (frame_before.pixel(700, 210), inactive_rgb))
        checker.check("screen: first window title bar starts active",
                      frame_before.pixel(300, 70) == active_rgb,
                      "rgb=%s expected=%s" %
                      (frame_before.pixel(300, 70), active_rgb))

        session.mark()
        qmp.button("left", True)
        time.sleep(0.08)
        qmp.button("left", False)
        focus_b = session.wait_for(
            r'drm: focus changed to "Second Window"', 8.0,
            "focus log for Second Window")
        checker.check("click: second window receives focus "
                      "(serial focus-change log)", focus_b is not None)
        time.sleep(0.6)
        frame_b, _ = wait_cursor_at(qmp, args.shots, "3_click_b", target_b)
        checker.check("screen: second window title bar becomes active",
                      frame_b.pixel(700, 210) == active_rgb,
                      "rgb=%s expected=%s" %
                      (frame_b.pixel(700, 210), active_rgb))
        checker.check("screen: first window title bar becomes inactive",
                      frame_b.pixel(300, 70) == inactive_rgb,
                      "rgb=%s expected=%s" %
                      (frame_b.pixel(300, 70), inactive_rgb))

        # -- 6. click the first window: focus + raise -----------------------
        got = move_to(target_a)
        ok = got is not None and got[1] == target_a
        checker.check("mouse: cursor reaches the first window's title bar",
                      ok, "target=%s got=%s" % (target_a, got[1] if got else None))
        if not ok:
            print("RESULT: FAIL (could not position the cursor for the raise)")
            return 1
        frame_below, current_pos[0] = got
        # Before the raise B (topmost) owns the overlap pixel.
        before_overlap = frame_below.pixel(*overlap)
        checker.check("screen: overlap pixel shows the top (second) window",
                      before_overlap == b_client_rgb,
                      "rgb=%s expected=%s" %
                      (before_overlap, b_client_rgb))

        session.mark()
        qmp.button("left", True)
        time.sleep(0.08)
        qmp.button("left", False)
        focus_a = session.wait_for(
            r'drm: focus changed to "AuroraOS GUI"', 8.0,
            "focus log for AuroraOS GUI")
        checker.check("click: first window receives focus "
                      "(serial focus-change log)", focus_a is not None)
        time.sleep(0.6)
        frame_a, _ = wait_cursor_at(qmp, args.shots, "4_click_a", target_a)
        after_overlap = frame_a.pixel(*overlap)
        checker.check("raise: click brought the first window to the top "
                      "(overlap pixel now shows its client colour)",
                      after_overlap == a_client_rgb,
                      "rgb=%s expected=%s" %
                      (after_overlap, a_client_rgb))
        checker.check("screen: first window title bar becomes active",
                      frame_a.pixel(300, 70) == active_rgb,
                      "rgb=%s expected=%s" %
                      (frame_a.pixel(300, 70), active_rgb))

        # -- 7. self-test hook lines + boot verdict -------------------------
        text = session.text
        drm_pass = re.findall(r"\[PASS\] drm-input: [^\r\n]+", text)
        checker.check("selftest: drm_input_selftest() recorded 2 PASS lines",
                      len(drm_pass) == 2,
                      "; ".join(drm_pass) if drm_pass else "none found")
        verdict = re.search(
            r"All Tests Passed \((\d+) executed, (\d+) recorded, 0 failed\)",
            text)
        checker.check("selftest: boot verdict 'All Tests Passed' complete",
                      verdict is not None and
                      int(verdict.group(1)) == int(verdict.group(2)) and
                      int(verdict.group(1)) >= 242,
                      verdict.group(0) if verdict else "verdict missing")

        # -- 8. result ------------------------------------------------------
        print("[INFO] screendumps: %s" % args.shots)
        print("[INFO] serial log: %s" % args.serial_log)
        if session.warnings:
            for warning in session.warnings:
                print("[WARN] serial: %s" % warning)
        if checker.failures == 0:
            print("RESULT: PASS (%d checks: cursor follows QMP mouse input, "
                  "click focuses and raises both windows, 2 drm-input selftests "
                  "PASS)" % checker.checks)
            return 0
        print("RESULT: FAIL (%d of %d checks failed)"
              % (checker.failures, checker.checks))
        return 1
    finally:
        if qmp is not None:
            qmp.close()
        if session is not None:
            session.close()


if __name__ == "__main__":
    try:
        sys.exit(main())
    except Exception as exc:  # noqa: BLE001 - verdict must always be printed
        print("RESULT: FAIL (unexpected error: %s: %s)"
              % (type(exc).__name__, exc))
        raise
