#!/usr/bin/env python3
"""Run AuroraOS in QEMU and decide pass/fail from the kernel's own verdict.

FIXED (v4.7.2): the previous version slept a fixed 10 seconds, killed QEMU
and counted the substrings "PASS"/"FAIL".  Under TCG the self-tests take
30-90 s, so a kernel that panicked at test #3 could still leave plenty of
[PASS] lines in the log and no "FAIL" text at all -> exit 0 (audit S-D1).
This version waits for the real verdict line and fails on panic/timeout.

Exit codes: 0 = verdict line with 0 failed; 1 = failure/panic; 2 = timeout
or missing log (infrastructure problem).
"""
import os
import re
import subprocess
import sys
import time

LOG = os.environ.get("AURORA_QEMU_LOG", "/tmp/qemu_serial.log")
ISO = os.environ.get("AURORA_ISO", "os.iso")
TIMEOUT = int(os.environ.get("AURORA_BOOT_TIMEOUT", "360"))  # M10: 2x the old 180 s

VERDICT = re.compile(r"All Tests Passed \((\d+) executed, (\d+) recorded, 0 failed\)")
BAD = re.compile(r"KERNEL PANIC|Selftest FAILED|\[FAIL\]|MCS LOCK PANIC")

if os.path.exists(LOG):
    os.remove(LOG)

proc = subprocess.Popen(
    ["qemu-system-x86_64", "-m", "256M", "-cdrom", ISO,
     "-nographic", "-no-reboot", "-serial", "file:" + LOG, "-display", "none"],
    stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
)

text = ""
executed = None
bad = None
for _ in range(TIMEOUT * 10):
    if proc.poll() is not None:
        break
    try:
        with open(LOG, errors="replace") as f:
            text = f.read()
    except FileNotFoundError:
        text = ""
    m = VERDICT.search(text)
    if m:
        executed = int(m.group(1))
        break
    b = BAD.search(text)
    if b:
        bad = b.group(0)
        break
    time.sleep(0.1)

if proc.poll() is None:
    proc.terminate()
    try:
        proc.wait(timeout=5)
    except subprocess.TimeoutExpired:
        proc.kill()

print(text[-4000:])

if bad:
    print("\n=== RESULT: FAIL (%s) ===" % bad)
    sys.exit(1)
if executed is None:
    print("\n=== RESULT: TIMEOUT (no verdict within %ds) ===" % TIMEOUT)
    sys.exit(2)

print("\n=== RESULT: PASS (%d assertions) ===" % executed)
sys.exit(0)
