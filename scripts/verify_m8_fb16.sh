#!/bin/bash
# ================================================================
# verify_m8_fb16.sh - acceptance for M8: REAL 16bpp scanout
#
# The 1.0 acceptance report listed 16bpp as "not achieved end to end": GRUB's
# `set gfxpayload=...x16` always comes back 24bpp on QEMU, so the kernel's
# RGB565 pixel path only ever ran against synthetic descriptors in
# fb_format_selftest().
#
# The pixel format belongs to the display controller, not to the loader: the
# kernel now programs a real 1024x768 RGB565 mode itself through the Bochs VBE
# DISPI registers (`vbe16` on the kernel command line) and renders the console
# into it.  This script proves that end to end:
#
#   1. boot log: DISPI mode programmed + `fb: console on 1024x768 16bpp` +
#      `console: framebuffer 1024x768 16bpp ... R5@11 G6@5 B5@0`
#   2. the full self-test suite passes on that boot
#   3. QMP screendump is 1024x768 and NOT blank
#   4. the scanout carries the exact 5-6-5 quantisation of the VGA palette
#      (light grey 0xAAAAAA -> 0xADAAAD, dark grey 0x555555 -> 0x525552,
#      yellow 0xFFFF55 -> 0xFFFF52, brown 0xAA5500 -> 0xAD5500).  Those
#      values can only be produced by a real RGB565 surface converted back by
#      the display: an 8-bit path would show 0xAAAAAA/0xFFFF55 verbatim, and
#      swapped channels would show 0x00A5AA instead of 0xAD5500.
#   5. the text grid is intact: glyph bands are 16 pixels apart (a wrong
#      pitch/stride in 16bpp would shear them)
#
# Usage:  scripts/verify_m8_fb16.sh [kvm|tcg]
# Exit:   0 only when every criterion passed; prints RESULT: PASS/FAIL.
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
WORK="$(mktemp -d /tmp/verify_m8_fb16.XXXXXX)" || exit 2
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

echo "=== M8 16bpp acceptance (accel=$ACCEL, timeout=${TIMEOUT}s) ==="

info "building kernel + ISO: vbe16 cmdline, GRUB asked for 800x600x24"
make -j"$(nproc)" WERROR=1 >"$WORK/build.log" 2>&1 || {
    tail -20 "$WORK/build.log"; echo "RESULT: FAIL (build)"; exit 1
}
make iso GFXPAYLOAD=800x600x24 KCMDLINE=vbe16 >"$WORK/iso.log" 2>&1 || {
    tail -10 "$WORK/iso.log"; echo "RESULT: FAIL (iso)"; exit 1
}
grep -aq "set gfxpayload=800x600x24" iso/boot/grub/grub.cfg \
    && pass "GRUB config requests a 24bpp VBE mode (the kernel overrides it)" \
    || fail "GRUB config has no gfxpayload"
grep -aq "multiboot2 /boot/kernel.elf vbe16" iso/boot/grub/grub.cfg \
    && pass "kernel cmdline carries the vbe16 request" \
    || fail "kernel cmdline has no vbe16"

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
# Let the login screen paint before the screendump.
sleep 2

VBE_LINE=$(grep -a "vbe: DISPI mode" "$LOG" | tail -1)
CONS_LINE=$(grep -a "console: framebuffer" "$LOG" | tail -1)
echo "       $VBE_LINE"
echo "       $CONS_LINE"
case "$VBE_LINE" in
    *"1024x768x16"*) pass "kernel programmed a real 1024x768 RGB565 DISPI mode" ;;
    *)               fail "DISPI 16bpp mode was not programmed ($VBE_LINE)" ;;
esac
case "$CONS_LINE" in
    *"1024x768 16bpp"*"R5@11 G6@5 B5@0"*)
        pass "console attached to the 16bpp framebuffer with RGB565 masks" ;;
    *)  fail "console did not attach to the 16bpp framebuffer ($CONS_LINE)" ;;
esac
grep -aqE "KERNEL PANIC|Selftest FAILED" "$LOG" \
    && fail "panic/selftest failure on the 16bpp boot" \
    || pass "no panic and no selftest failure on the 16bpp boot"
grep -aq "All Tests Passed" "$LOG" \
    && pass "self-test suite passed on the 16bpp boot ($(grep -a -o 'All Tests Passed ([0-9]* executed' "$LOG" | tail -1))" \
    || fail "self-test did not pass on the 16bpp boot"

info "capturing the scanout through QMP"
if ! python3 scripts/qmp_screenshot.py "$QMP" "$PPM" >/dev/null 2>&1 || [ ! -s "$PPM" ]; then
    fail "screendump failed"
else
    pass "screendump captured ($(stat -c%s "$PPM") bytes)"
    python3 - "$PPM" <<'PY'
import sys

EXPECT = {
    (0xAD, 0xAA, 0xAD): "light grey 0xAAAAAA (R5=B5=0xAD, G6=0xAA)",
    (0x52, 0x55, 0x52): "dark grey 0x555555 (R5=B5=0x52, G6=0x55)",
    (0xFF, 0xFF, 0x52): "yellow 0xFFFF55 (B5=0x52)",
    (0xAD, 0x55, 0x00): "brown 0xAA5500 (R5=0xAD, G6=0x55)",
}
FORBIDDEN = {
    (0xAA, 0xAA, 0xAA): "unquantised 0xAAAAAA (would mean an 8-bit scanout)",
    (0xFF, 0xFF, 0x55): "unquantised 0xFFFF55 (would mean an 8-bit scanout)",
    (0x00, 0x55, 0xAD): "channel-swapped brown (B/R order wrong)",
    (0x52, 0xAA, 0x52): "channel-swapped light grey",
}

d = open(sys.argv[1], "rb").read()
parts = d.split(b"\n", 3)
w, h = [int(x) for x in parts[1].split()]
px = parts[3]
fails = 0

print("       scanout %dx%d" % (w, h))
if (w, h) == (1024, 768):
    print("  [PASS] scanout is 1024x768 (the DISPI mode really took effect)")
else:
    print("  [FAIL] scanout is %dx%d, expected 1024x768" % (w, h))
    fails += 1

hist = {}
for i in range(0, len(px), 3):
    hist[px[i:i + 3]] = hist.get(px[i:i + 3], 0) + 1

non_black = sum(n for c, n in hist.items() if c != b"\x00\x00\x00")
if non_black > 0:
    print("  [PASS] scanout is not blank (%d lit pixels, %d colours)"
          % (non_black, len(hist)))
else:
    print("  [FAIL] scanout is blank")
    fails += 1

for want, what in EXPECT.items():
    c = bytes(want)
    if hist.get(c, 0) > 0:
        print("  [PASS] 16bpp quantisation present: %s -> #%02x%02x%02x (%d px)"
              % (what, want[0], want[1], want[2], hist[c]))
    else:
        print("  [FAIL] missing 16bpp quantisation: %s -> #%02x%02x%02x"
              % (what, want[0], want[1], want[2]))
        fails += 1

for bad, what in FORBIDDEN.items():
    c = bytes(bad)
    if hist.get(c, 0) == 0:
        print("  [PASS] absent: %s" % what)
    else:
        print("  [FAIL] present (%d px): %s" % (hist[c], what))
        fails += 1

# Text grid: locate scanlines that contain glyph pixels and check that the
# bands start every 16 pixels (FB_FONT_H) — a wrong stride in 16bpp shears or
# stretches the text.
lit = []
for y in range(h):
    row = px[y * w * 3:(y + 1) * w * 3]
    n = sum(1 for i in range(0, len(row), 3) if row[i:i + 3] != b"\x00\x00\x00")
    lit.append(n)
starts = [y for y in range(1, h) if lit[y] > 0 and lit[y - 1] == 0]
if len(starts) >= 4:
    deltas = [starts[i + 1] - starts[i] for i in range(len(starts) - 1)]
    ok = all(d % 16 == 0 for d in deltas[:8])
    print("  [%s] %d text bands, first deltas %s (glyph cell is 16 px)"
          % ("PASS" if ok else "FAIL", len(starts), deltas[:8]))
    if not ok:
        fails += 1
else:
    print("  [FAIL] could not find the 16-px text grid (%d bands)" % len(starts))
    fails += 1

sys.exit(0 if fails == 0 else 1)
PY
    [ $? -eq 0 ] && pass "every scanout criterion passed" \
                  || fail "scanout criteria failed"
fi

# Keep the tree in its default (canonical) boot configuration: every other
# acceptance script boots os.iso as `make iso` builds it.
info "restoring the default ISO (no vbe16 / gfxpayload)"
make iso >"$WORK/iso-restore.log" 2>&1 \
    && pass "default ISO restored" \
    || fail "could not restore the default ISO"

echo
if [ "$FAILS" -eq 0 ]; then
    echo "RESULT: PASS (M8 16bpp: real RGB565 DISPI scanout 1024x768, exact 5-6-5 scanout evidence, glyph grid intact)"
    exit 0
fi
echo "RESULT: FAIL ($FAILS criterion(s) failed)"
exit 1
