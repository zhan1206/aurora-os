#!/usr/bin/env python3
"""
serial_shell_driver.py — boot AuroraOS under QEMU over a pty serial line,
log in to the kernel shell, run a list of commands, and write a cleaned
transcript that a verification script can grep for acceptance evidence.

Why a pty: the guest 16550 RX FIFO is only 16 bytes deep and the shell's
line editor reads it byte by byte, so piping a whole command at once is
lossy.  A pty also makes the guest see a real terminal, exactly like a user
sitting at the serial console.

This harness is self-written for the AuroraOS 1.0 backlog verification
scripts (S6/S7/S9).  It uses python3's standard `pty`/`select` modules only.

Usage:
    python3 scripts/serial_shell_driver.py --log out.log \
        --cmd "cat /proc/efi" --cmd "date" \
        -- -m 256M -no-reboot -accel tcg,thread=multi -cpu max \
           -smp 1 -cdrom os.iso

Everything after `--` is passed to QEMU verbatim; the driver itself adds
`-display none -serial stdio -monitor none` (it needs the pty on stdio).

Transcript format: the cleaned serial text with markers
    ===== [SCRIPT] SENT: <command> =====
before every command, so evidence can be attributed.  ANSI escapes, CR and
other control characters are stripped; the whole session is also printed to
stdout at the end.

Exit status: 0 = login prompt seen and every command got a shell prompt
             3 = no login prompt (boot failed)
             4 = session hit the total wall-clock budget
"""

import argparse
import os
import pty
import re
import select
import signal
import subprocess
import sys
import time

# CSI sequences, charset selection, OSC strings, single-char escapes.
ANSI_RE = re.compile(
    r"\x1b\[[0-9;:?<=>]*[ -/]*[@-~]"
    r"|\x1b[()][A-Za-z0-9]"
    r"|\x1b\][^\x07\x1b]*(?:\x07|\x1b\\)?"
    r"|\x1b[=>NOPc]"
)

PROMPT_RE = r"guest@aurora:[^\r\n]*\$"
LOGIN_RE = r"Username:"


def strip_ansi(data):
    """Printable text with ANSI escapes and control characters removed."""
    data = ANSI_RE.sub("", data)
    data = data.replace("\r\n", "\n").replace("\r", "\n")
    out = []
    for ch in data:
        if ch in ("\n", "\t") or ord(ch) >= 32:
            out.append(ch)
    return "".join(out)


class SerialSession:
    def __init__(self, qemu_argv, log_path):
        self.qemu_argv = qemu_argv
        self.log_path = log_path
        self.pos = 0
        self.text = ""
        self.raw = bytearray()
        self.warnings = []

        self.log_fh = open(log_path, "w", encoding="utf-8", newline="\n")

        master, slave = pty.openpty()
        self.proc = subprocess.Popen(
            qemu_argv,
            stdin=slave,
            stdout=slave,
            stderr=slave,
            start_new_session=True,
            close_fds=True,
        )
        os.close(slave)
        self.master = master

    def _pump(self, timeout):
        """Read whatever the guest sent during up to `timeout` seconds."""
        try:
            r, _, _ = select.select([self.master], [], [], timeout)
        except (OSError, ValueError):
            return
        if not r:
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
            self.log_fh.write(text)
            self.log_fh.flush()

    def wait_for(self, pattern, timeout, label):
        """Wait until `pattern` appears in output produced after the last mark."""
        rx = re.compile(pattern)
        deadline = time.time() + timeout
        while time.time() < deadline:
            self._pump(min(0.5, max(0.01, deadline - time.time())))
            if rx.search(self.text[self.pos:]):
                return True
            if self.proc.poll() is not None:
                self.warnings.append("qemu exited while waiting for %s" % label)
                return False
        self.warnings.append("timeout waiting for %s" % label)
        return False

    def mark(self):
        self.pos = len(self.text)

    def send(self, line, per_char=0.02):
        """Send one line one byte at a time, terminated with CR."""
        for ch in line + "\r":
            try:
                os.write(self.master, ch.encode("utf-8"))
            except OSError:
                self.warnings.append("write failed while sending %r" % line)
                return
            time.sleep(per_char)

    def banner(self, message):
        self.text += message
        self.log_fh.write(message)
        self.log_fh.flush()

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
            self.log_fh.close()
        except OSError:
            pass


def main():
    ap = argparse.ArgumentParser(add_help=True)
    ap.add_argument("--log", default="/tmp/aurora_serial_shell.log",
                    help="cleaned transcript path")
    ap.add_argument("--user", default="guest", help="login name (default guest)")
    ap.add_argument("--cmd", dest="cmds", action="append", default=[],
                    help="command to run after login; repeatable")
    ap.add_argument("--boot-timeout", type=float, default=480.0,
                    help="seconds to wait for the login prompt (default 240)")
    ap.add_argument("--cmd-timeout", type=float, default=45.0,
                    help="seconds to wait for the prompt after each command")
    ap.add_argument("--total-timeout", type=float, default=1200.0,
                    help="hard wall-clock budget for the whole session")
    ap.add_argument("--qemu", default="qemu-system-x86_64", help="QEMU binary")
    ap.add_argument("qemu_args", nargs=argparse.REMAINDER,
                    help="QEMU arguments after `--`")
    args = ap.parse_args()

    qemu_extra = [a for a in args.qemu_args if a != "--"]
    qemu_argv = [args.qemu, "-display", "none", "-serial", "stdio",
                 "-monitor", "none"] + qemu_extra

    print("QEMU: " + " ".join(qemu_argv))
    print("log : " + args.log)

    started = time.time()
    sess = SerialSession(qemu_argv, args.log)
    rc = 0
    try:
        if not sess.wait_for(LOGIN_RE, args.boot_timeout, "login prompt"):
            print("FAIL: no login prompt (see %s)" % args.log)
            rc = 3
        else:
            sess.mark()
            sess.banner("\n\n===== [SCRIPT] logging in as %s =====\n" % args.user)
            sess.send(args.user)
            if not sess.wait_for(PROMPT_RE, 120.0, "shell prompt"):
                print("WARN: no shell prompt after login (continuing)")
                sess.banner("\n===== [SCRIPT] (no shell prompt) =====\n")

            for cmd in args.cmds:
                if time.time() - started > args.total_timeout:
                    sess.banner("\n===== [SCRIPT] total timeout reached =====\n")
                    rc = 4
                    break
                sess.mark()
                sess.banner("\n===== [SCRIPT] SENT: %s =====\n" % cmd)
                sess.send(cmd)
                if not sess.wait_for(PROMPT_RE, args.cmd_timeout,
                                     "prompt after '%s'" % cmd):
                    sess.banner("\n===== [SCRIPT] (no prompt after '%s') =====\n"
                                % cmd)
                    rc = 5

            sess.mark()
            sess.banner("\n===== [SCRIPT] session complete =====\n")
    finally:
        sess.close()

    print("\n========== cleaned transcript ==========")
    sys.stdout.write(sess.text)
    print("\n========================================")
    if sess.warnings:
        print("WARNINGS:")
        for w in sess.warnings:
            print("  - " + w)
    return rc


if __name__ == "__main__":
    sys.exit(main())
