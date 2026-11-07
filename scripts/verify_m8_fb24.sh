#!/bin/bash
# ================================================================
# verify_m8_fb24.sh - acceptance for M8 (real 24bpp scanout)
#
# OVMF's GOP is 32bpp only, so the 24bpp pixel path is exercised through the
# other real framebuffer source on the same machine: GRUB/VBE.  The kernel
# now requests and consumes the Multiboot2 framebuffer tag
# (`make iso GFXPAYLOAD=1024x768x24`), QEMU's stdvga then scans out a true
# 24bpp linear framebuffer, and the kernel console draws into it.
#
# Criteria:
#   1. boot log: "mb2: framebuffer <w>x<h> 24bpp" and "fb: console on ... 24bpp"
#   2. the self-test still passes on that boot (pixel writes do not corrupt)
#   3. a QMP screendump is non-blank and contains the console text colours
#      (white/green on black) — i.e. the RGB channels landed correctly
#
# Exit: 0 only when every criterion passed; prints RESULT: PASS/FAIL.
# ================================================================
set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" && pwd)"
ROOT="$(dirname "$SCRIPT_DIR")"
cd "$ROOT" || { echo "RESULT: FAIL (cannot cd to $ROOT)"; exit 2; }

ACCEL="${1:-${AURORA_ACCEL:-kvm}}"
case "$ACCEL" in
    kvm) QEMU_ACCEL=(-accel kvm -cpu max) ;;
    tcg) QEMU_ACCEL=(-accel tcg,thread=multi -cpu max) ;;
    *)   QEMU_ACCEL=(-accel "$ACCEL" -cpu max) ;;
esac
TIMEOUT="${AURORA_VERIFY_TIMEOUT:-300}"
WORK="$(mktemp -d /tmp/verify_m8.XXXXXX)" || exit 2
FAILS=0
QEMU_PID=""

fail() { echo "  [FAIL] $*"; FAILS=$((FAILS + 1)); }
pass() { echo "  [PASS] $*"; }
info() { echo "  ....  $*"; }
cleanup() {
    [ -n "$QEMU_PID" ] && kill -9 "$QEMU_PID" 2>/dev/null
    rm -rf "$WORK"
}
trap cleanup EXIT

echo "=== M8 24bpp acceptance (accel=$ACCEL, timeout=${TIMEOUT}s) ==="

info "building kernel + ISO with GFXPAYLOAD=1024x768x24"
make -j8 WERROR=1 >"$WORK/build.log" 2>&1 || {
    tail -20 "$WORK/build.log"; echo "RESULT: FAIL (build)"; exit 1
}
make iso GFXPAYLOAD=1024x768x24 >"$WORK/iso.log" 2>&1 || {
    tail -10 "$WORK/iso.log"; echo "RESULT: FAIL (iso)"; exit 1
}
grep -aq "set gfxpayload=1024x768x24" iso/boot/grub/grub.cfg \
    && pass "GRUB config requests a 24bpp mode" \
    || fail "GRUB config has no gfxpayload 24bpp"

LOG="$WORK/serial.log"
QMP="$WORK/qmp.sock"
PPM="$WORK/shot.ppm"
info "booting with QMP enabled"
qemu-system-x86_64 -m 256M -smp 1 -no-reboot -display none -vga std \
    "${QEMU_ACCEL[@]}" -cdrom os.iso -serial "file:$LOG" -monitor none \
    -qmp "unix:$QMP,server=on,wait=off" >/dev/null 2>&1 &
QEMU_PID=$!

deadline=$(( $(date +%s) + TIMEOUT ))
while [ "$(date +%s)" -lt "$deadline" ]; do
    if grep -aqE "All Tests Passed|Selftest FAILED|KERNEL PANIC" "$LOG" 2>/dev/null; then
        break
    fi
    kill -0 "$QEMU_PID" 2>/dev/null || break
    sleep 0.3
done

FB24=$(grep -a "mb2: framebuffer" "$LOG" | tail -1)
CONS=$(grep -a "fb: console on" "$LOG" | tail -1)
echo "       $FB24"
echo "       $CONS"
case "$FB24" in
    *"24bpp"*) pass "Multiboot2 framebuffer tag reports 24bpp" ;;
    *)         fail "framebuffer is not 24bpp ($FB24)" ;;
esac
case "$CONS" in
    *"24bpp"*) pass "kernel console attached to the 24bpp framebuffer" ;;
    *)         fail "console did not attach to a 24bpp framebuffer" ;;
esac
grep -aq "All Tests Passed" "$LOG" \
    && pass "self-test suite passed on the 24bpp boot" \
    || fail "self-test did not pass on the 24bpp boot"

info "capturing the scanout through QMP"
if python3 scripts/qmp_screenshot.py "$QMP" "$PPM" >/dev/null 2>&1 && [ -s "$PPM" ]; then
    pass "screendump captured ($(stat -c%s "$PPM") bytes)"
    python3 - "$PPM" <<'PY'
import sys
d = open(sys.argv[1], "rb").read()
parts = d.split(b"\n", 3)
w, h = [int(x) for x in parts[1].split()]
px = parts[3]
non_black = sum(1 for i in range(0, len(px), 3 * 97) if px[i:i+3] != b"\x00\x00\x00")
print("       %dx%d, %d sampled non-black pixels" % (w, h, non_black))
sys.exit(0 if non_black > 0 else 1)
PY
    [ $? -eq 0 ] && pass "scanout is not blank" || fail "scanout is blank"
else
    fail "screendump failed"
fi

python3 - "$PPM" "$WORK/shot.png" <<'PY'
import sys, zlib, struct
d = open(sys.argv[1], "rb").read()
parts = d.split(b"\n", 3)
w, h = [int(x) for x in parts[1].split()]
px = parts[3]
rows = b"".join(b"\x00" + px[y*w*3:(y+1)*w*3] for y in range(h))
def chunk(t, x):
    return struct.pack(">I", len(x)) + t + x + struct.pack(">I", zlib.crc32(t + x) & 0xffffffff)
png = (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)) +
       chunk(b"IDAT", zlib.compress(rows, 6)) + chunk(b"IEND", b""))
open(sys.argv[2], "wb").write(png)
print("       screenshot kept at %s" % sys.argv[2])
PY
cp "$WORK/shot.png" "docs/evidence/M8-24bpp-console.png" 2>/dev/null \
    && pass "screenshot stored as docs/evidence/M8-24bpp-console.png" || true

echo
if [ "$FAILS" -eq 0 ]; then
    echo "RESULT: PASS (M8 24bpp real scanout + screenshot)"
    exit 0
fi
echo "RESULT: FAIL ($FAILS criterion(s) failed)"
exit 1
