#!/usr/bin/env python3
"""
interactive_shell_test.py — drive the AuroraOS login shell over a serial
console and capture real runtime evidence.

What it does:
  1. boots QEMU with the serial port wired to a pseudo-terminal
     (pty) so the guest sees a real terminal:  -display none
     -serial stdio -monitor none  (no -nographic, which would put the
     QEMU monitor on the same stdio stream);
  2. waits for the "Username:" prompt, logs in as guest;
  3. sends each test command character-by-character (the guest polls a
     16-byte 16550 RX FIFO, so a bulk write can drop bytes), waiting for
     the shell prompt to come back after every command;
  4. tees the whole session to scripts/logs/interactive.log (ANSI
     escapes stripped, one command per marked block) plus the untouched
     byte stream to scripts/logs/interactive_raw.log.  A run-unique copy
     scripts/logs/interactive_<timestamp>.log is written at the same time,
     because several people share this harness and a later run truncates
     the primary log;
  5. kills QEMU and prints the cleaned session.

No third-party modules are required (python3 `pty` + `select` only).

Typical use (inside WSL, after `make iso`):

    python3 scripts/interactive_shell_test.py

or with an explicit command list:

    python3 scripts/interactive_shell_test.py \
        --cmd "uname" --cmd "ps" --cmd "exec hello"
"""

import argparse
import os
import pty
import socket
import re
import select
import signal
import subprocess
import sys
import time

DEFAULT_CMDS = [
    "uname",
    "uname -a",
    "ps",
    "exec hello",
    "ps",
    "hello",
    "exec /hello",
    "cat /proc/self/cmdline",
    "ls /",
    "pwd",
]

ANSI_RE = re.compile(
    r"\x1b\[[0-9;:?<=>]*[ -/]*[@-~]"   # CSI ... final byte
    r"|\x1b[()][A-Za-z0-9]"          # charset selection
    r"|\x1b\][^\x07\x1b]*(?:\x07|\x1b\\)?"  # OSC
    r"|\x1b[=>NOPc]"                 # single-char escapes
)


def strip_ansi(data):
    """Return printable text with ANSI escapes / CR / other controls removed."""
    data = ANSI_RE.sub("", data)
    data = data.replace("\r\n", "\n").replace("\r", "\n")
    out = []
    for ch in data:
        if ch in ("\n", "\t") or ord(ch) >= 32:
            out.append(ch)
    return "".join(out)


class SerialSession:
    def __init__(self, argv, log_path, raw_path):
        self.argv = argv
        self.log_path = log_path
        self.raw_path = raw_path
        self.pos = 0            # how much of self.text we already matched
        self.text = ""          # cleaned session text
        self.raw = bytearray()
        self.warnings = []

        # Primary log (the agreed evidence path) plus a run-unique snapshot:
        # several people share this harness, and a later run truncates the
        # primary log, so keep a copy that earlier evidence cannot lose.
        stamp = time.strftime("%Y%m%d-%H%M%S")
        self.snap_path = os.path.join(
            os.path.dirname(log_path) or ".",
            "interactive_%s.log" % stamp,
        )
        self.log_fh = open(log_path, "w", encoding="utf-8", newline="\n")
        self.snap_fh = open(self.snap_path, "w", encoding="utf-8", newline="\n")
        self.raw_fh = open(raw_path, "wb")

        # ------------------------------------------------------------
        # Serial transport: TCP socket, not a pty.
        #
        # The pty path (QEMU -serial stdio) blocks the guest as soon as the
        # reader falls behind: the kernel's framebuffer console emits far
        # more ANSI than the old text console, the pty buffer fills, and the
        # guest's console write never returns -- the boot then stalls before
        # the login banner (observed as a panic-looking register dump with
        # 0 bytes of progress).  A TCP chardev has a real window and never
        # applies back-pressure of that kind.
        #
        # We listen first and let QEMU connect (server=off on its side), so
        # the port is chosen by us and cannot collide.
        listener = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        listener.bind(("127.0.0.1", 0))
        listener.listen(1)
        port = listener.getsockname()[1]

        chardev = ("socket,id=ser0,host=127.0.0.1,port=%d,server=off,nodelay=on"
                   % port)
        fixed = []
        i = 0
        while i < len(argv):
            if argv[i] == "-serial" and i + 1 < len(argv) and argv[i + 1] == "stdio":
                fixed += ["-serial", "chardev:ser0"]
                i += 2
                continue
            fixed.append(argv[i])
            i += 1
        fixed += ["-chardev", chardev]

        self.proc = subprocess.Popen(
            fixed,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            start_new_session=True,
            close_fds=True,
        )
        listener.settimeout(60.0)
        try:
            self.master, _ = listener.accept()
        except socket.timeout:
            self.master = None
            raise RuntimeError("QEMU never connected to the serial socket")
        finally:
            listener.close()
        self.master.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)

    # ---------------------------------------------------------------- I/O
    def _pump(self, timeout):
        """Read whatever is available for up to `timeout` seconds."""
        r, _, _ = select.select([self.master], [], [], timeout)
        if not r:
            return
        try:
            chunk = self.master.recv(65536)
        except OSError:
            return
        if not chunk:
            return
        self.raw.extend(chunk)
        self.raw_fh.write(chunk)
        self.raw_fh.flush()
        text = strip_ansi(chunk.decode("utf-8", "replace"))
        if text:
            self.text += text
            self.log_fh.write(text)
            self.log_fh.flush()
            self.snap_fh.write(text)
            self.snap_fh.flush()

    def wait_for(self, patterns, timeout, label):
        """Wait until one of `patterns` (regex) appears in NEW output.

        FIXED (S4/S5, 1.0 backlog): the match position is consumed.  The
        old version never advanced self.pos, so the next wait could match
        the PREVIOUS command's prompt (still inside the unchecked window)
        and send the next command while the guest was still executing the
        previous one -- the first character was then eaten and the shell
        saw e.g. "od list" instead of "mod list".  Advancing past every
        match makes sequential echo -> prompt waits reliable.
        """
        if isinstance(patterns, str):
            patterns = [patterns]
        compiled = [re.compile(p) for p in patterns]
        deadline = time.time() + timeout
        while time.time() < deadline:
            self._pump(min(0.5, max(0.01, deadline - time.time())))
            new = self.text[self.pos:]
            for rx in compiled:
                m = rx.search(new)
                if m:
                    self.pos += m.end()
                    return True
            if self.proc.poll() is not None:
                self.warnings.append("qemu exited while waiting for %s" % label)
                return False
        self.warnings.append("timeout waiting for %s" % label)
        return False

    def mark(self):
        self.pos = len(self.text)

    def send(self, line, per_char=0.02):
        """Send one line, one byte at a time, terminated with CR."""
        payload = line + "\r"
        for ch in payload:
            try:
                self.master.sendall(ch.encode("utf-8"))
            except OSError:
                self.warnings.append("write failed while sending %r" % line)
                return
            time.sleep(per_char)

    def banner(self, message):
        self.log_fh.write(message)
        self.log_fh.flush()
        self.snap_fh.write(message)
        self.snap_fh.flush()
        self.text += message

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
            if self.master is not None:
                self.master.close()
        except OSError:
            pass
        for fh in (self.log_fh, self.snap_fh, self.raw_fh):
            try:
                fh.close()
            except OSError:
                pass


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--iso", default="os.iso", help="ISO image (default os.iso)")
    ap.add_argument("--smp", default="1", help="QEMU -smp value (default 1)")
    ap.add_argument("--mem", default="256M", help="QEMU -m value (default 256M)")
    ap.add_argument("--user", default="guest", help="login name (default guest)")
    ap.add_argument("--password", default="aurora",
                    help="root password when --user root (default aurora)")
    ap.add_argument("--cmd", dest="cmds", action="append", default=None,
                    help="command to run; repeatable (default: the R-03 set)")
    ap.add_argument("--boot-timeout", type=float, default=360.0,
                    help="seconds to wait for the login prompt (default 180)")
    ap.add_argument("--cmd-timeout", type=float, default=60.0,
                    help="seconds to wait for the prompt after each command")
    ap.add_argument("--total-timeout", type=float, default=840.0,
                    help="hard wall-clock budget for the whole session")
    ap.add_argument("--qemu", default="qemu-system-x86_64", help="QEMU binary")
    ap.add_argument("--log", default="scripts/logs/interactive.log")
    ap.add_argument("--raw-log", default="scripts/logs/interactive_raw.log")
    # Extra block device, e.g. the S5 ext2 root disk:
    #   --drive file=build/disk.img,format=raw,if=virtio
    ap.add_argument("--drive", dest="drives", action="append", default=[],
                    help="extra QEMU -drive spec, repeatable "
                         "(e.g. file=build/disk.img,format=raw,if=virtio)")
    # CPU model.  "max" exposes SMEP/SMAP/NX etc., which the default QEMU
    # CPU model hides; SMAP bugs only reproduce with SMAP actually enabled.
    ap.add_argument("--cpu", default="max", help="QEMU -cpu value (default max)")
    # Accelerator; TCG is the audit reference environment (KVM is faster
    # but timing-sensitive races may differ).
    ap.add_argument("--accel", default="tcg,thread=multi",
                    help="QEMU accelerator (default 'tcg,thread=multi')")
    # M7: pass through device options that have no dedicated flag (e.g. an
    # NVMe controller: --qemu-arg -device --qemu-arg nvme,serial=x,drive=nvm0).
    ap.add_argument("--qemu-arg", dest="qemu_args", action="append", default=[],
                    help="extra raw QEMU argument, repeatable")
    args = ap.parse_args()

    cmds = args.cmds if args.cmds else DEFAULT_CMDS

    if not os.path.isfile(args.iso):
        print("ERROR: %s not found — run `make iso` first" % args.iso, file=sys.stderr)
        return 2
    for d in (os.path.dirname(args.log), os.path.dirname(args.raw_log)):
        if d:
            os.makedirs(d, exist_ok=True)

    qemu_argv = [
        args.qemu,
        "-m", args.mem,
        "-no-reboot",
        "-display", "none",
        "-accel", args.accel,
        "-cpu", args.cpu,
        "-smp", args.smp,
        "-cdrom", args.iso,
        "-serial", "stdio",
        "-monitor", "none",
    ]
    for drive in args.drives:
        qemu_argv += ["-drive", drive]
    qemu_argv += args.qemu_args
    print("QEMU: " + " ".join(qemu_argv))
    print("log : %s" % args.log)

    started = time.time()
    sess = SerialSession(qemu_argv, args.log, args.raw_log)
    rc = 0
    try:
        if not sess.wait_for(r"Username:", args.boot_timeout, "login prompt"):
            print("FAIL: no login prompt (see %s)" % args.log)
            return 3

        sess.mark()
        sess.banner("\n\n===== [SCRIPT] logging in as %s =====\n" % args.user)
        sess.send(args.user)
        if args.user == "root":
            # FIXED (v4.13.0): AUDIT-P1-4 — root is password protected and
            # owns the privileged shell commands (mod/fsck/blktest/...).
            if not sess.wait_for(r"Password:", 30.0, "password prompt"):
                print("FAIL: no password prompt")
                return 3
            sess.send(args.password)

        # "Welcome, ..." is printed before the login box has finished and
        # before the shell prompt exists.  Wait for the REAL first prompt
        # (and let the shell finish printing its banner) before sending any
        # command, otherwise the first characters land while the guest is
        # not yet reading the console FIFO.
        if not sess.wait_for(r"(guest|root)@aurora|Welcome,", 60.0, "shell prompt"):
            print("WARN: no shell prompt after login (continuing anyway)")
        prompt = r"(guest|root)@aurora:[^\r\n]*\$"
        if sess.wait_for(prompt, 60.0, "initial shell prompt"):
            time.sleep(0.3)

        for cmd in cmds:
            if time.time() - started > args.total_timeout:
                sess.banner("\n===== [SCRIPT] total timeout reached =====\n")
                rc = 4
                break
            sess.mark()
            sess.banner("\n===== [SCRIPT] SENT: %s =====\n" % cmd)
            sess.send(cmd)
            # The guest echoes the typed line before it executes it.  Wait
            # for the echo first, then for the prompt that comes AFTER it:
            # that ordering is what makes the next command safe to send.
            if not sess.wait_for(re.escape(cmd), args.cmd_timeout,
                                 "echo of '%s'" % cmd):
                sess.banner("\n===== [SCRIPT] (no echo of '%s') =====\n" % cmd)
                rc = 5
            if not sess.wait_for(prompt, args.cmd_timeout, "prompt after '%s'" % cmd):
                sess.banner("\n===== [SCRIPT] (no prompt after '%s') =====\n" % cmd)
                rc = 5

        sess.mark()
        sess.banner("\n===== [SCRIPT] session complete =====\n")
    finally:
        sess.close()

    print("\n==================== cleaned session ====================")
    sys.stdout.write(sess.text)
    print("==========================================================")
    if sess.warnings:
        print("\nWARNINGS:")
        for w in sess.warnings:
            print("  - %s" % w)
    print("\nraw log: %s" % args.raw_log)
    print("log    : %s" % args.log)
    print("snapshot (this run only, cannot be truncated by a later run): %s"
          % sess.snap_path)
    return rc


if __name__ == "__main__":
    sys.exit(main())
