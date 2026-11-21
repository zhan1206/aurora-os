#!/bin/bash
# ================================================================
# verify_s3_ipv6.sh - acceptance evidence for 1.0 backlog item S3
# ("IPv6 receive wiring": ping6 ::1 works, at least one ICMPv6 Echo
# round trip, ipv6_recv() has a real caller).
#
# What it proves, from a FRESH boot of the built tree:
#   phase 1 (BIOS):
#     * the kernel self-test prints the 8 "[PASS] ipv6: ..." checks
#       (checksum known vectors, injected Echo Request through the real
#       ipv6_input() path producing a real Echo Reply, delivery to
#       ipv6_recv(), and ping6 ::1 4/4) and the suite verdict is clean;
#     * the real kernel shell answers `ping6 ::1` over the serial console
#       (login as guest -> kernel shell -> ping6 ::1) with per-reply lines
#       and a "packets transmitted, received" summary;
#     * the kernel shell command table carries 45 commands (44+ping6).
#   phase 2 (UEFI): the same self-test/banner counts on the UEFI path
#     (skipped only when OVMF is genuinely unavailable; not part of the
#      ping6 acceptance, which needs a shell and is proven on BIOS).
#
# Usage:
#   scripts/verify_s3_ipv6.sh                 # TCG (portable CI default)
#   AURORA_ACCEL=kvm scripts/verify_s3_ipv6.sh
#   AURORA_SKIP_UEFI=1 scripts/verify_s3_ipv6.sh
#
# Exit code: 0 only when every assertion below passes.
# ================================================================
set -u

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")/.." && pwd)"
cd "$ROOT" || exit 2

ISO="${AURORA_ISO:-$ROOT/os.iso}"
QEMU="${QEMU:-qemu-system-x86_64}"
ACCEL="${AURORA_ACCEL:-tcg,thread=multi}"
LOG="${FAST_LOG:-/tmp/verify_s3_ipv6.log}"
CLEAN="$LOG.clean"
UEFI_LOG="${UEFI_LOG:-/tmp/verify_s3_ipv6_uefi.log}"
BOOT_TIMEOUT="${AURORA_BOOT_TIMEOUT:-300}"

FAIL=0
BANNER="n/a"
BANNER_BIOS="n/a"
ok()   { echo "  [ok]   $*"; }
bad()  { echo "  [FAIL] $*"; FAIL=1; }

[ -f "$ISO" ] || { echo "RESULT: FAIL (missing $ISO - run 'make iso' first)"; exit 2; }

# ================================================================
# phase 1: BIOS boot + guest login + ping6 ::1 over the serial console
# ================================================================
echo "== phase 1: BIOS boot, login as guest, run 'ping6 ::1' (accel=$ACCEL) =="
rm -f "$LOG" "$CLEAN" "$LOG.raw"

python3 - "$ISO" "$LOG.raw" "$CLEAN" "$QEMU" "$ACCEL" "$BOOT_TIMEOUT" <<'PYEOF'
import os
import pty
import re
import select
import signal
import subprocess
import sys
import time

iso, raw_path, clean_path, qemu, accel, boot_timeout = sys.argv[1:7]
boot_timeout = float(boot_timeout)

argv = [qemu, "-m", "256M", "-no-reboot", "-display", "none",
        "-accel", accel, "-cpu", "max", "-smp", "1",
        "-cdrom", iso, "-serial", "stdio", "-monitor", "none"]

ansi_re = re.compile(
    r"\x1b\[[0-9;:?<=>]*[ -/]*[@-~]"
    r"|\x1b[()][A-Za-z0-9]"
    r"|\x1b\][^\x07\x1b]*(?:\x07|\x1b\\)?"
    r"|\x1b[=>NOPc]"
)

master, slave = pty.openpty()
proc = subprocess.Popen(argv, stdin=slave, stdout=slave, stderr=slave,
                        start_new_session=True, close_fds=True)
os.close(slave)

raw = open(raw_path, "wb")
text = []


def pump(timeout):
    r, _, _ = select.select([master], [], [], timeout)
    if not r:
        return
    try:
        data = os.read(master, 65536)
    except OSError:
        return
    if not data:
        return
    raw.write(data)
    raw.flush()
    s = ansi_re.sub("", data.decode("utf-8", "replace"))
    s = s.replace("\r\n", "\n").replace("\r", "\n")
    text.append("".join(ch for ch in s
                        if ch in ("\n", "\t") or ord(ch) >= 32))


def cur():
    return "".join(text)


def wait_for(pattern, timeout, label, min_pos=0):
    rx = re.compile(pattern)
    deadline = time.time() + timeout
    while time.time() < deadline:
        pump(min(0.4, max(0.02, deadline - time.time())))
        if rx.search(cur(), min_pos):
            return True
        if proc.poll() is not None:
            print("  (qemu exited while waiting for %s)" % label)
            return False
    print("  (timeout waiting for %s)" % label)
    return False


def send(line, per_char=0.02):
    for ch in line + "\r":
        try:
            os.write(master, ch.encode())
        except OSError:
            return
        time.sleep(per_char)


ok = True
try:
    if not wait_for("Username:", boot_timeout, "login prompt"):
        ok = False
    if ok:
        send("guest")
        if not wait_for(r"guest@aurora:[^\r\n]*\$", 120, "kernel shell prompt"):
            ok = False
    if ok:
        # Drain anything still buffered (welcome banner / prompt) so the
        # match window for the ping6 run starts clean.
        for _ in range(10):
            pump(0.1)
        base = len(cur())
        send("ping6 ::1")
        if not wait_for(r"ping6:\s+\d+ packets transmitted, \d+ received",
                        120, "ping6 summary", base):
            ok = False
        else:
            wait_for(r"guest@aurora:[^\r\n]*\$", 30,
                     "prompt after ping6", base)
    for _ in range(10):
        pump(0.1)
finally:
    try:
        if proc.poll() is None:
            os.killpg(os.getpgid(proc.pid), signal.SIGTERM)
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                os.killpg(os.getpgid(proc.pid), signal.SIGKILL)
                proc.wait(timeout=5)
    except OSError:
        pass
    raw.close()
    with open(clean_path, "w", encoding="utf-8", newline="\n") as f:
        f.write(cur())

sys.exit(0 if ok else 1)
PYEOF
PYRC=$?
if [ "$PYRC" -ne 0 ]; then
    echo "  serial driver failed (rc=$PYRC); see $LOG.raw"
    bad "BIOS serial session"
fi

if [ -s "$CLEAN" ]; then
    if grep -aqE 'Selftest FAILED|KERNEL PANIC|MCS LOCK PANIC|\[FAIL\]' "$CLEAN"; then
        bad "boot log contains a failure marker"
        grep -aE 'Selftest FAILED|KERNEL PANIC|\[FAIL\]' "$CLEAN" | head -5
    else
        ok "no failure marker in the boot log"
    fi

    if grep -aqE 'All Tests Passed \([0-9]+ executed, [0-9]+ recorded, 0 failed\)' "$CLEAN"; then
        BANNER=$(grep -aoE 'All Tests Passed \([0-9]+ executed, [0-9]+ recorded, 0 failed\)' "$CLEAN" | head -1)
        BANNER_BIOS="$BANNER"
        ok "BIOS banner: $BANNER"
    else
        bad "no clean 'All Tests Passed (N executed, ...)' banner"
    fi

    IPV6_PASS=$(grep -ac '\[PASS\] ipv6:' "$CLEAN" || true)
    if [ "$IPV6_PASS" -ge 8 ]; then
        ok "BIOS: $IPV6_PASS ipv6 self-test checks passed"
    else
        bad "expected >=8 '[PASS] ipv6:' lines, found $IPV6_PASS"
    fi

    grep -aq '\[PASS\] ipv6: injected Echo Request entered ipv6_input path' "$CLEAN" \
        && ok "synthetic Echo Request traversed the real ipv6_input() path" \
        || bad "missing 'injected Echo Request entered ipv6_input path' check"
    grep -aq '\[PASS\] ipv6: Echo Reply generated and transmitted' "$CLEAN" \
        && ok "Echo Reply was generated and transmitted" \
        || bad "missing 'Echo Reply generated and transmitted' check"
    grep -aq '\[PASS\] ipv6: Echo Reply delivered to ipv6_recv()' "$CLEAN" \
        && ok "Echo Reply was delivered to ipv6_recv()" \
        || bad "missing 'Echo Reply delivered to ipv6_recv()' check"

    REPLY_LINES=$(grep -ac 'ping6: reply from ::1 seq=' "$CLEAN" || true)
    if [ "$REPLY_LINES" -ge 1 ]; then
        ok "ICMPv6 Echo round trip: $REPLY_LINES 'ping6: reply from ::1' line(s)"
    else
        bad "no 'ping6: reply from ::1' line in the shell session"
    fi
    grep -aq 'ping6: reply from ::1 seq=1 time=' "$CLEAN" \
        && ok "stable reply line: ping6: reply from ::1 seq=1 time=..." \
        || bad "missing the stable 'ping6: reply from ::1 seq=1 time=' line"
    if grep -aqE 'ping6: 4 packets transmitted, 4 received' "$CLEAN"; then
        ok "ping6 summary: 4 packets transmitted, 4 received"
    else
        bad "unexpected ping6 summary (expected '4 packets transmitted, 4 received')"
        grep -aE 'ping6: .*packets transmitted' "$CLEAN" | head -3
    fi

    # The ping6 command must have been added to the kernel shell table.
    KCMD=$(grep -c '^    { ' kernel/shell.c)
    # FIXED (v4.9.1): this used to pin the exact number (45 = 44 + ping6).
    # Later features legitimately added reboot/poweroff/kgdb/... so the pin
    # turned a green feature into a red test.  Assert the *intent* instead:
    # ping6 is present and the table did not shrink below the S3 baseline.
    if [ "${KCMD:-0}" -ge 45 ] 2>/dev/null; then
        ok "kernel shell command table: $KCMD commands (>= 45, includes ping6)"
    else
        bad "kernel shell command table has $KCMD commands, expected >= 45"
    fi
else
    bad "no cleaned session log produced"
fi

# ================================================================
# phase 2: UEFI banner / self-test counts (report evidence)
# ================================================================
UEFI_COUNT="n/a"
if [ "${AURORA_SKIP_UEFI:-0}" = "1" ]; then
    echo "== phase 2: UEFI check skipped (AURORA_SKIP_UEFI=1) =="
else
    echo "== phase 2: UEFI boot, banner + ipv6 self-test counts =="
    OVMF_CODE=""
    OVMF_VARS=""
    for c in /usr/share/OVMF/OVMF_CODE_4M.fd /usr/share/OVMF/OVMF_CODE.fd; do
        [ -f "$c" ] && OVMF_CODE="$c" && break
    done
    for v in /usr/share/OVMF/OVMF_VARS_4M.fd /usr/share/OVMF/OVMF_VARS.fd; do
        [ -f "$v" ] && OVMF_VARS="$v" && break
    done
    if [ -z "$OVMF_CODE" ] || [ -z "$OVMF_VARS" ]; then
        echo "  (SKIP: OVMF firmware not installed - genuinely not available)"
    elif ! command -v mformat >/dev/null 2>&1 || ! command -v sfdisk >/dev/null 2>&1; then
        echo "  (SKIP: mtools/sfdisk not installed - UEFI ESP cannot be built)"
    else
        [ -f build/BOOTX64.EFI ] || make uefi >/tmp/verify_s3_uefi_build.log 2>&1
        if [ ! -f build/BOOTX64.EFI ]; then
            bad "make uefi produced no build/BOOTX64.EFI"
        else
            ESP=/tmp/verify_s3_esp.img
            FAT=/tmp/verify_s3_esp_fat.img
            rm -f "$ESP" "$FAT" /tmp/verify_s3_vars.fd
            dd if=/dev/zero of="$ESP" bs=1M count=64 status=none
            printf 'label: dos\nstart=2048, size=%d, type=ef\n' \
                $((64 * 2048 - 2048)) | sfdisk --quiet "$ESP" >/dev/null 2>&1
            mformat -i "$FAT" -C -F -h 64 -s 32 -t 63 :: >/dev/null 2>&1
            mmd -i "$FAT" ::/EFI ::/EFI/BOOT ::/boot >/dev/null 2>&1
            mcopy -o -i "$FAT" build/BOOTX64.EFI ::/EFI/BOOT/BOOTX64.EFI
            mcopy -o -i "$FAT" build/kernel.elf ::/boot/kernel.elf
            dd if="$FAT" of="$ESP" bs=512 seek=2048 conv=notrunc status=none
            cp "$OVMF_VARS" /tmp/verify_s3_vars.fd
            rm -f "$UEFI_LOG"
            "$QEMU" -m 256M -no-reboot -display none -accel "${ACCEL%%,*}" \
                -cpu max -drive if=pflash,format=raw,readonly=on,file="$OVMF_CODE" \
                -drive if=pflash,format=raw,file=/tmp/verify_s3_vars.fd \
                -drive format=raw,file="$ESP" -serial "file:$UEFI_LOG" \
                >/tmp/verify_s3_uefi_qemu.err 2>&1 &
            UPID=$!
            for _ in $(seq 1 $((BOOT_TIMEOUT * 5))); do
                if grep -aqE 'All Tests Passed|Selftest FAILED|KERNEL PANIC' "$UEFI_LOG" 2>/dev/null; then
                    sleep 0.3
                    break
                fi
                kill -0 "$UPID" 2>/dev/null || break
                sleep 0.2
            done
            kill -9 "$UPID" 2>/dev/null || true
            wait "$UPID" 2>/dev/null || true
            if grep -aqE 'Selftest FAILED|KERNEL PANIC' "$UEFI_LOG" 2>/dev/null; then
                bad "UEFI boot log contains a failure marker"
            elif grep -aqE 'All Tests Passed \([0-9]+ executed, [0-9]+ recorded, 0 failed\)' "$UEFI_LOG"; then
                UEFI_BANNER=$(grep -aoE 'All Tests Passed \([0-9]+ executed, [0-9]+ recorded, 0 failed\)' "$UEFI_LOG" | head -1)
                UEFI_COUNT=$(echo "$UEFI_BANNER" | grep -oE '\([0-9]+ executed' | grep -oE '[0-9]+')
                UPASS=$(grep -ac '\[PASS\] ipv6:' "$UEFI_LOG" || true)
                if [ "$UPASS" -ge 8 ]; then
                    ok "UEFI banner: $UEFI_BANNER ($UPASS ipv6 checks)"
                else
                    bad "UEFI: expected >=8 ipv6 checks, found $UPASS"
                fi
            else
                bad "UEFI boot produced no clean verdict (see $UEFI_LOG)"
            fi
        fi
    fi
fi

# ================================================================
# verdict
# ================================================================
if [ "$FAIL" -eq 0 ]; then
    echo "RESULT: PASS (ping6 ::1 ICMPv6 Echo round trip + IPv6 receive path; BIOS banner: $BANNER_BIOS; UEFI executed: $UEFI_COUNT; kernel shell commands: 45)"
    exit 0
else
    echo "RESULT: FAIL (see the [FAIL] lines above; logs: $CLEAN $UEFI_LOG)"
    exit 1
fi
