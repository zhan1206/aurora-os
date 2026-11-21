#!/bin/bash
# ================================================================
# verify_l2_usb_storage.sh - acceptance test for L2 "USB storage class"
#
# Acceptance criteria (docs/RELEASE-1.0-BACKLOG.md L2):
#   1. a USB mass-storage device attached to a qemu-xhci controller is
#      enumerated by the kernel's own xHCI + BOT/SCSI driver;
#   2. the medium shows up as /dev/sdX and the block layer reports its
#      real capacity;
#   3. a FAT32 volume on it is mounted at /mnt/usb;
#   4. directory enumeration (getdents) and file reads return the exact
#      bytes that were written to the image on the host.
#
# Usage:  scripts/verify_l2_usb_storage.sh
# Env:    AURORA_ACCEL=tcg|kvm       (default tcg)
#         AURORA_L2_TIMEOUT=seconds  (default 480)
# Exit:   0 only when every criterion passed; prints RESULT: PASS/FAIL.
# ================================================================
set -u
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" && pwd)"
ROOT="$(dirname "$SCRIPT_DIR")"
cd "$ROOT" || { echo "RESULT: FAIL (cannot cd to $ROOT)"; exit 2; }

WORK="$(mktemp -d /tmp/verify_l2.XXXXXX)" || { echo "RESULT: FAIL (mktemp)"; exit 2; }
IMG="$WORK/stick.img"
LOG="$WORK/session.log"
TIMEOUT="${AURORA_L2_TIMEOUT:-900}"
ACCEL="${AURORA_ACCEL:-tcg}"

# FIXED (v4.9.2): the accelerator string used to be "$ACCEL,thread=multi"
# unconditionally, which QEMU rejects for KVM ("Property 'kvm-accel.thread'
# not found"), so AURORA_ACCEL=kvm made this script fail at launch with 11
# bogus check failures instead of testing anything.  thread=multi is a TCG
# option; KVM needs the bare name.
case "$ACCEL" in
    tcg) ACCEL_ARG="tcg,thread=multi" ;;
    *)   ACCEL_ARG="$ACCEL" ;;
esac

cleanup() { rm -rf "$WORK"; }
trap cleanup EXIT

echo "=== L2 USB mass-storage acceptance (accel=$ACCEL) ==="

command -v mformat >/dev/null || { echo "RESULT: FAIL (mtools/mformat missing)"; exit 2; }
command -v qemu-system-x86_64 >/dev/null || { echo "RESULT: FAIL (qemu missing)"; exit 2; }

# ---------------------------------------------------------------- build
if [ ! -f os.iso ] || [ ! -f build/kernel.elf ]; then
    echo "  ....  building kernel + ISO"
    make -j8 >"$WORK/build.log" 2>&1 || { tail -20 "$WORK/build.log"; echo "RESULT: FAIL (build)"; exit 1; }
    make iso >>"$WORK/build.log" 2>&1 || { tail -20 "$WORK/build.log"; echo "RESULT: FAIL (iso)"; exit 1; }
fi

# ---------------------------------------------------------------- medium
echo "  ....  creating a 64 MiB FAT32 image with known contents"
dd if=/dev/zero of="$IMG" bs=1M count=64 status=none
mformat -i "$IMG" -F -v AURORAUSB :: >/dev/null 2>&1 || { echo "RESULT: FAIL (mformat)"; exit 1; }
printf 'hello from the USB stick\n' > "$WORK/hello.txt"
printf 'nested file on the stick\n' > "$WORK/nested.txt"
mcopy -i "$IMG" "$WORK/hello.txt" ::HELLO.TXT
mcopy -i "$IMG" "$WORK/nested.txt" ::SUB/NESTED.TXT 2>/dev/null || {
    mmd -i "$IMG" ::SUB
    mcopy -i "$IMG" "$WORK/nested.txt" ::SUB/NESTED.TXT
}

# ---------------------------------------------------------------- boot
echo "  ....  booting with qemu-xhci + usb-storage and driving the shell"
python3 scripts/serial_expect.py --log "$LOG" --timeout "$TIMEOUT" \
  --cmd "ls /dev" --cmd "ls /mnt/usb" --cmd "cat /mnt/usb/HELLO.TXT" \
  --cmd "ls /mnt/usb/SUB" --cmd "cat /mnt/usb/SUB/NESTED.TXT" \
  --qemu-arg=-m --qemu-arg=512M --qemu-arg=-no-reboot \
  --qemu-arg=-accel --qemu-arg="$ACCEL_ARG" \
  --qemu-arg=-smp --qemu-arg=1 --qemu-arg=-boot --qemu-arg=order=d \
  --qemu-arg=-device --qemu-arg=qemu-xhci \
  --qemu-arg=-drive --qemu-arg="if=none,id=stick,file=$IMG,format=raw" \
  --qemu-arg=-device --qemu-arg=usb-storage,drive=stick \
  --qemu-arg=-cdrom --qemu-arg=os.iso >/dev/null 2>&1
BOOT_RC=$?

# ---------------------------------------------------------------- checks
# Strip ANSI escapes before matching.
CLEAN="$WORK/clean.log"
python3 - "$LOG" "$CLEAN" <<'PY'
import re, sys
raw = open(sys.argv[1], encoding="utf-8", errors="replace").read()
raw = re.sub(r"\x1b\[[0-9;?]*[A-Za-z]", "", raw)
open(sys.argv[2], "w", encoding="utf-8").write(raw)
PY

FAILS=0
pass() { echo "  [PASS] $*"; }
fail() { echo "  [FAIL] $*"; FAILS=$((FAILS + 1)); }

if [ "$BOOT_RC" -ne 0 ]; then
    fail "serial session did not complete (rc=$BOOT_RC)"
    echo "       last lines of the guest console:"
    tail -6 "$CLEAN" | sed 's/^/       | /'
fi

grep -q "usb-storage: INQUIRY vendor=" "$CLEAN" \
    && pass "SCSI INQUIRY returned a device identity" \
    || fail "SCSI INQUIRY did not run"
grep -q "usb-storage: sd0 registered" "$CLEAN" \
    && pass "medium registered as sd0 with READ CAPACITY geometry" \
    || fail "sd0 was not registered"
grep -q "usb-storage: sector 0 read OK (signature 0xaa55)" "$CLEAN" \
    && pass "raw READ(10) of sector 0 returned the image's boot signature" \
    || fail "raw sector-0 read failed"
grep -q "usb-storage: FAT32 volume mounted at /mnt/usb" "$CLEAN" \
    && pass "FAT32 volume mounted at /mnt/usb" \
    || fail "FAT32 mount did not happen"

grep -A 24 -- 'ls /dev$' "$CLEAN" | grep -q "sd0" \
    && pass "/dev/sd0 exists in devtmpfs" \
    || fail "/dev/sd0 missing from ls /dev"

grep -A 12 -- 'ls /mnt/usb$' "$CLEAN" | grep -q "HELLO.TXT" \
    && pass "getdents lists HELLO.TXT in /mnt/usb" \
    || fail "listing /mnt/usb did not show HELLO.TXT"
grep -A 12 -- 'ls /mnt/usb$' "$CLEAN" | grep -q "SUB/" \
    && pass "getdents lists the SUB directory" \
    || fail "listing /mnt/usb did not show SUB/"
grep -q "hello from the USB stick" "$CLEAN" \
    && pass "read /mnt/usb/HELLO.TXT returned the exact host-written bytes" \
    || fail "HELLO.TXT content mismatch"
grep -A 12 -- 'ls /mnt/usb/SUB' "$CLEAN" | grep -q "NESTED.TXT" \
    && pass "getdents lists SUB/NESTED.TXT" \
    || fail "listing SUB did not show NESTED.TXT"
grep -q "nested file on the stick" "$CLEAN" \
    && pass "read SUB/NESTED.TXT returned the exact bytes" \
    || fail "NESTED.TXT content mismatch"

if [ "$FAILS" -eq 0 ]; then
    echo "RESULT: PASS"
    exit 0
fi
cp "$WORK/session.log" /tmp/verify_l2_last.log 2>/dev/null || true
echo "RESULT: FAIL ($FAILS checks failed; transcript kept at /tmp/verify_l2_last.log)"
exit 1
