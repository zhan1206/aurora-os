#!/usr/bin/env python3
"""regression_test.py - AuroraOS automated regression test framework.

FIXED (v4.6.0): RPT-§16.2 — the old "framework" only searched the boot log
for substrings that self-test names already contained and never sent a
command despite claiming to; --report-only always read an empty buffer.
This version boots, logs in as root, strips the echoed command line and
asserts on real responses.

Boots the OS in QEMU with the serial console on stdio, waits for the
kernel's own self-test verdict, logs in as `root`, then runs real shell
commands and asserts on the *response* text (with the echoed command line
removed, so an echo can never satisfy an assertion).

Usage:
    python3 scripts/regression_test.py [--verbose] [--timeout SECONDS]
    python3 scripts/regression_test.py --report-only --log serial.log

Exit codes:
    0 - all tests passed
    1 - one or more tests failed
    2 - test setup error
"""

import os
import re
import sys
import json
import time
import signal
import shutil
import argparse
import threading
import subprocess
from datetime import datetime, timezone

# --- Configuration ---
ISO_PATH = os.environ.get("ISO_PATH", "os.iso")
QEMU_BIN = os.environ.get("QEMU", "qemu-system-x86_64")
QEMU_MEM = os.environ.get("QEMU_MEM", "256M")
REPORT_FILE = os.environ.get("REPORT_FILE", "test_report.json")

ANSI_RE = re.compile(r"\x1b\[[0-9;]*[A-Za-z]")
PROMPT = "guest@aurora:/$"   # FIXED (v4.7.3): real cwd, not the old "~" stub
VERDICT_RE = re.compile(
    r"All Tests Passed \((\d+) executed, (\d+) recorded, 0 failed\)")

# --- Test registry ---
pass_count = 0
fail_count = 0
skip_count = 0
test_results = []

# Output accumulator for QEMU serial output
output_chunks = []
output_lock = threading.Lock()
qemu_process = None


def strip_ansi(text):
    return ANSI_RE.sub("", text)


def strip_echo(segment, cmd):
    """Drop the echoed command line so assertions cannot be satisfied by it."""
    lines = segment.splitlines(keepends=True)
    for index, line in enumerate(lines):
        if cmd in line:
            return "".join(lines[index + 1:])
    return segment


class TestResult:
    def __init__(self, name, suite, status, message=""):
        self.name = name
        self.suite = suite
        self.status = status  # "pass", "fail", "skip"
        self.message = message
        self.timestamp = datetime.now(timezone.utc).isoformat().replace("+00:00", "Z")


def record(name, suite, status, msg=""):
    global pass_count, fail_count, skip_count
    if status == "pass":
        pass_count += 1
        print(f"  [PASS] {name} {msg}")
    elif status == "fail":
        fail_count += 1
        print(f"  [FAIL] {name} {msg}")
    else:
        skip_count += 1
        print(f"  [SKIP] {name} {msg}")
    test_results.append(TestResult(name, suite, status, msg))


def check(desc, suite, condition, detail=""):
    record(desc, suite, "pass" if condition else "fail", detail if not condition else "")


def skip(desc, suite, detail=""):
    record(desc, suite, "skip", detail)


def get_output():
    """Get accumulated serial output as a single string."""
    with output_lock:
        return "".join(output_chunks)


def wait_for(regex, timeout_sec):
    """Wait for a regex to appear in the cleaned accumulated output."""
    deadline = time.time() + timeout_sec
    while time.time() < deadline:
        if regex.search(strip_ansi(get_output())):
            return True
        time.sleep(0.1)
    return False


def send_command(cmd):
    """Send a command string to QEMU via stdin (serial input)."""
    if qemu_process is None or qemu_process.poll() is not None:
        return False
    try:
        qemu_process.stdin.write((cmd + "\n").encode("utf-8"))
        qemu_process.stdin.flush()
        return True
    except (IOError, BrokenPipeError, OSError):
        return False


def run_command(cmd, timeout=10):
    """Send `cmd`; return the response with the echoed command removed."""
    before = len(get_output())
    if not send_command(cmd):
        return ""
    deadline = time.time() + timeout
    while time.time() < deadline:
        segment = strip_ansi(get_output()[before:])
        if segment.count(PROMPT) >= 1:
            break
        time.sleep(0.1)
    return strip_echo(strip_ansi(get_output()[before:]), cmd)


def reader_thread(pipe):
    """Read output from QEMU stdout in a background thread."""
    global output_chunks
    try:
        while True:
            chunk = pipe.read(4096)
            if not chunk:
                break
            with output_lock:
                output_chunks.append(chunk.decode("utf-8", errors="replace"))
    except (ValueError, IOError, OSError):
        pass


# --- QEMU management ---
def start_qemu(timeout=90):
    """Start QEMU with serial on stdio and wait for boot to complete."""
    global qemu_process, output_chunks

    if not os.path.exists(ISO_PATH):
        print(f"ERROR: ISO not found at {ISO_PATH}")
        sys.exit(2)

    if shutil.which(QEMU_BIN) is None:
        print(f"ERROR: QEMU not found: {QEMU_BIN}")
        sys.exit(2)

    output_chunks = []

    qemu = subprocess.Popen(
        [QEMU_BIN, "-m", QEMU_MEM, "-cpu", "max", "-cdrom", ISO_PATH,
         "-nographic", "-no-reboot",
         "-monitor", "none", "-display", "none"],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        bufsize=0,
    )
    qemu_process = qemu
    print(f"QEMU started (PID={qemu.pid})")

    reader = threading.Thread(target=reader_thread, args=(qemu.stdout,), daemon=True)
    reader.start()

    if wait_for(VERDICT_RE, timeout):
        print("Boot complete (self-test verdict received).")
    elif wait_for(re.compile(r"KERNEL PANIC|Selftest FAILED"), 5):
        print("Kernel panic or failed self-test detected during boot.")
    else:
        print(f"WARNING: Boot timeout after {timeout}s.")
    return qemu


def stop_qemu(qemu):
    """Stop QEMU gracefully."""
    if qemu is None:
        return
    if qemu.poll() is None:
        qemu.send_signal(signal.SIGTERM)
        try:
            qemu.wait(timeout=5)
        except subprocess.TimeoutExpired:
            qemu.kill()
            qemu.wait()


def login_shell(timeout=15):
    """Log in as the password-less `guest` account and await the prompt.

    FIXED (v4.7.2): v4.7.0 gave root a password but this helper still sent
    only the user name, so it hung at "Password:" and every shell assertion
    in this suite silently never ran (audit S-D2).  `guest` needs no
    password.  Set AURORA_ROOT_PASSWORD to exercise the authenticated path.
    """
    if wait_for(re.compile(r"Username:"), timeout):
        root_pw = os.environ.get("AURORA_ROOT_PASSWORD")
        if root_pw:
            send_command("root")
            if wait_for(re.compile(r"Password:"), timeout):
                send_command(root_pw)
        else:
            send_command("guest")
        if not wait_for(re.compile(r"Welcome,"), timeout):
            return False
    elif not wait_for(re.compile(re.escape(PROMPT)), timeout):
        return False
    return wait_for(re.compile(re.escape(PROMPT)), timeout)


# --- Test suites ---
def boot_suite(timeout):
    """Assertions over the boot log (no shell interaction)."""
    print("\n--- Boot / Self-Test ---")
    suite = "boot"
    clean = strip_ansi(get_output())

    verdict = VERDICT_RE.search(clean)
    check("self-test verdict printed", suite, verdict is not None,
          "no 'All Tests Passed (N executed, M recorded, 0 failed)' line")
    check("no kernel panic", suite,
          "KERNEL PANIC" not in clean and "Selftest FAILED" not in clean)
    check("no incomplete selftest record", suite,
          "Selftest record INCOMPLETE" not in clean)

    markers = [
        ("serial console initialised", r"Serial port \(COM1 115200 8N1\)"),
        ("slab allocator initialised", r"Slab allocator \(8 size classes\)"),
        ("paging + NX enabled", r"Page tables \(4-level, NX enabled\)"),
        ("scheduler initialised", r"Scheduler \(vruntime RB \+ idle task \+ PID bitmap\)"),
        ("VFS + RamFS mounted", r"VFS \+ RamFS mounted"),
        ("network stack initialised", r"TCP/IP network stack"),
        ("KASLR not claimed", r"KASLR: not applied"),
    ]
    for desc, pattern in markers:
        check(desc, suite, re.search(pattern, clean) is not None,
              f"pattern {pattern!r} not found")


def shell_suite():
    """Interactive shell assertions; every check looks at command output."""
    print("\n--- Interactive Shell ---")
    suite = "shell"

    if not login_shell():
        record("interactive shell login", suite, "fail",
               "no root login prompt / no shell prompt")
        return
    record("interactive shell login", suite, "pass")

    out = run_command("uname -a")
    check("uname -a reports version and machine", suite,
          re.search(r"AuroraOS aurora \d+\.\d+\.\d+ #1 SMP .* x86_64", out) is not None,
          repr(out[-200:]))

    out = run_command("cat /proc/version")
    check("cat /proc/version returns the version", suite,
          re.search(r"AuroraOS v\d+\.\d+\.\d+", out) is not None, repr(out[-200:]))

    out = run_command("cat /proc/meminfo")
    check("/proc/meminfo exposes MemTotal/MemFree", suite,
          re.search(r"MemTotal:\s+\d+", out) is not None and
          re.search(r"MemFree:\s+\d+", out) is not None, repr(out[-300:]))

    out = run_command("free")
    check("free prints a memory table", suite,
          re.search(r"total\s+used\s+free", out) is not None and
          re.search(r"Mem:\s+\d+ KiB", out) is not None, repr(out[-300:]))

    out = run_command("date")
    check("date prints an RTC date", suite,
          re.search(r"\d{4}-\d{2}-\d{2}", out) is not None, repr(out[-200:]))

    out = run_command("help")
    check("help prints the command reference", suite,
          "Available Commands" in out and "Process Management" in out, repr(out[:200]))

    out = run_command("ps")
    check("ps prints a process table", suite,
          re.search(r"\d+ process\(es\) running", out) is not None and
          re.search(r"\bPID\b.*\bSTATE\b.*\bNAME\b", out) is not None, repr(out[-300:]))

    out = run_command("echo AURORA_REGRESSION_PROBE")
    check("echo prints its argument", suite, "AURORA_REGRESSION_PROBE" in out, repr(out[-200:]))

    out = run_command("cat /no_such_file_aurora")
    check("cat of a missing file reports an error", suite,
          re.search(r"No such file|not found|cannot open|open failed", out, re.I) is not None,
          repr(out[-200:]))

    out = run_command("pwd")
    check("pwd prints the working directory", suite, "/" in out, repr(out[-200:]))

    out = run_command("uptime")
    check("uptime reports elapsed time", suite, re.search(r"up\b", out) is not None,
          repr(out[-200:]))

    out = run_command("df")
    check("df reports the RAM filesystem", suite,
          "Filesystem" in out and "ramfs" in out, repr(out[-300:]))

    out = run_command("which ls")
    check("which resolves a shell builtin", suite,
          "shell built-in command" in out, repr(out[-200:]))

    out = run_command("env")
    check("env lists HOME and PATH", suite,
          re.search(r"\bHOME\b", out) is not None and re.search(r"\bPATH\b", out) is not None,
          repr(out[-400:]))


def report_only_suite(log_path):
    """Parse an existing serial log without starting QEMU."""
    print("\n--- Boot / Self-Test (from log) ---")
    if not os.path.exists(log_path):
        print(f"ERROR: log not found: {log_path}")
        sys.exit(2)
    with open(log_path, "r", encoding="utf-8", errors="replace") as handle:
        text = strip_ansi(handle.read())
    global output_chunks
    output_chunks = [text]
    boot_suite(0)
    skip("interactive shell suite", "shell", "--report-only cannot drive stdin")


def generate_report():
    """Generate a JSON test report."""
    report = {
        "title": "AuroraOS Regression Test Report",
        "timestamp": datetime.now(timezone.utc).isoformat().replace("+00:00", "Z"),
        "iso": ISO_PATH,
        "summary": {
            "total": pass_count + fail_count + skip_count,
            "passed": pass_count,
            "failed": fail_count,
            "skipped": skip_count,
        },
        "results": [
            {
                "name": r.name,
                "suite": r.suite,
                "status": r.status,
                "message": r.message,
                "timestamp": r.timestamp,
            }
            for r in test_results
        ],
    }

    with open(REPORT_FILE, "w", encoding="utf-8") as handle:
        json.dump(report, handle, indent=2)
    print(f"\nReport saved to {REPORT_FILE}")


# --- Main ---
def main():
    parser = argparse.ArgumentParser(description="AuroraOS Regression Tests")
    parser.add_argument("--verbose", "-v", action="store_true",
                        help="Verbose output")
    parser.add_argument("--timeout", "-t", type=int, default=90,
                        help="Boot timeout in seconds (default: 90)")
    parser.add_argument("--report-only", action="store_true",
                        help="Only analyse an existing serial log (requires --log)")
    parser.add_argument("--log", default="",
                        help="Serial log to analyse together with --report-only")
    args = parser.parse_args()

    print("=== AuroraOS Regression Tests ===")
    print(f"Time: {datetime.now(timezone.utc).isoformat().replace('+00:00', 'Z')}")
    print("")

    qemu = None
    try:
        if args.report_only:
            if not args.log:
                print("ERROR: --report-only requires --log <serial.log>")
                sys.exit(2)
            report_only_suite(args.log)
        else:
            qemu = start_qemu(timeout=args.timeout)
            boot_suite(args.timeout)
            shell_suite()
    finally:
        if qemu is not None:
            stop_qemu(qemu)

    generate_report()

    total = pass_count + fail_count + skip_count
    print("\n=== Regression Test Summary ===")
    print(f"  Total:   {total}")
    print(f"  Passed:  {pass_count}")
    print(f"  Failed:  {fail_count}")
    print(f"  Skipped: {skip_count}")

    if fail_count > 0:
        sys.exit(1)
    sys.exit(0)


if __name__ == "__main__":
    main()
