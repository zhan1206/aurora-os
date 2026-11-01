#!/bin/bash
# FIXED (v4.7.9): end-to-end proof that the GOP framebuffer CONSOLE renders.
#
# The kernel used to write the UEFI GOP framebuffer as fixed 32bpp BGRA:
# on a 24bpp/16bpp GOP mode every row drifted, so the console was unusable on
# such hardware (v4.7.5 report §6.6).  This script:
#   1. packs build/BOOTX64.EFI + build/kernel.elf into an ESP image,
#   2. boots it under OVMF/QEMU with a display device but no window
#      (-display none is still a real emulated VGA/GPU scanout),
#   3. waits for the kernel's selftest verdict on the serial log,
#   4. asks QEMU (QMP "screendump") for the actual framebuffer contents,
#   5. runs scripts/verify_fb_ppm_analyze.py on the PPM + serial log.
#
# The output files (all under scripts/logs/):
#   fb_uefi_console.ppm   raw framebuffer capture
#   fb_uefi_console.png   same capture converted to PNG (human review)
#   fb_uefi_console.log   serial log (loader + kernel + selftest verdict)
#   fb_esp.img            ESP image used for the boot
#
# usage: bash scripts/verify_fb_uefi.sh [timeout-seconds]
set -u
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" && pwd)"
WS="$(dirname "$SCRIPT_DIR")"
cd "$WS" || exit 1
LOG="$WS/scripts/logs"
mkdir -p "$LOG" 2>/dev/null || true
T="${1:-180}"
# Optional override so a diagnostic can boot a candidate loader without
# touching boot/ (e.g. scripts/verify_fb_loader_va_probe.sh).
LOADER_EFI="${FB_LOADER:-build/BOOTX64.EFI}"
KERNEL_ELF="${FB_KERNEL:-build/kernel.elf}"

SERIAL="$LOG/fb_uefi_console.log"
PPM="$LOG/fb_uefi_console.ppm"
PNG="$LOG/fb_uefi_console.png"
ESP="$LOG/fb_esp.img"
VARS="$LOG/fb_efi_vars.fd"
QMP="/tmp/fb_qmp.sock"
FAT="/tmp/fb_esp_fat.img"

if [ ! -f "$LOADER_EFI" ] || [ ! -f "$KERNEL_ELF" ]; then
  echo "RESULT: FAIL (build missing; run: bash scripts/verify_fb_build.sh)"
  exit 2
fi

CODE=""
VARS_SRC=""
for c in /usr/share/OVMF/OVMF_CODE_4M.fd /usr/share/OVMF/OVMF_CODE.fd; do
  [ -f "$c" ] && CODE="$c" && break
done
for v in /usr/share/OVMF/OVMF_VARS_4M.fd /usr/share/OVMF/OVMF_VARS.fd; do
  [ -f "$v" ] && VARS_SRC="$v" && break
done
if [ -z "$CODE" ] || [ -z "$VARS_SRC" ]; then
  echo "RESULT: FAIL (no OVMF firmware in WSL)"
  exit 3
fi

echo "=== [1/4] building ESP ($ESP) ==="
rm -f "$ESP" "$FAT" "$SERIAL" "$PPM" "$PNG" "$QMP"
PART_OFFSET=$((2048 * 512))
IMG_MB=64
dd if=/dev/zero of="$ESP" bs=1M count=$IMG_MB status=none || exit 4
printf 'label: dos\nstart=2048, size=%d, type=ef\n' $((IMG_MB * 2048 - 2048)) |
  sfdisk --quiet "$ESP" >/dev/null 2>&1 || { echo "RESULT: FAIL (sfdisk)"; exit 4; }
mformat -i "$FAT" -C -F -h 64 -s 32 -t 63 :: >/dev/null 2>&1 || { echo "RESULT: FAIL (mformat)"; exit 4; }
mmd -i "$FAT" ::/EFI >/dev/null 2>&1
mmd -i "$FAT" ::/EFI/BOOT >/dev/null 2>&1
mmd -i "$FAT" ::/boot >/dev/null 2>&1
mcopy -o -i "$FAT" "$LOADER_EFI" ::/EFI/BOOT/BOOTX64.EFI || { echo "RESULT: FAIL (mcopy loader)"; exit 4; }
mcopy -o -i "$FAT" "$KERNEL_ELF" ::/boot/kernel.elf || { echo "RESULT: FAIL (mcopy kernel)"; exit 4; }
dd if="$FAT" of="$ESP" bs=512 seek=$((PART_OFFSET / 512)) conv=notrunc status=none || exit 4
cp "$VARS_SRC" "$VARS" || exit 4
echo "ESP ready: $(stat -c%s "$ESP" 2>/dev/null || echo 0) bytes, OVMF=$CODE"

echo "=== [2/4] booting OVMF (display present, window hidden), timeout ${T}s ==="
qemu-system-x86_64 -m 256M -smp 1 -no-reboot -display none -vga std \
  -drive if=pflash,format=raw,readonly=on,file="$CODE" \
  -drive if=pflash,format=raw,file="$VARS" \
  -drive format=raw,file="$ESP" \
  -serial "file:$SERIAL" \
  -qmp "unix:$QMP,server=on,wait=off" >/dev/null 2>&1 &
QPID=$!
trap 'kill "$QPID" 2>/dev/null; wait "$QPID" 2>/dev/null' EXIT

marker=""
i=0
while [ "$i" -lt $((T * 2)) ]; do
  if grep -qaE "All Tests Passed|Selftest FAILED|Selftest record INCOMPLETE|KERNEL PANIC" "$SERIAL" 2>/dev/null; then
    marker="verdict"
    break
  fi
  if ! kill -0 "$QPID" 2>/dev/null; then
    marker="qemu-exited"
    break
  fi
  sleep 0.5
  i=$((i + 1))
done
sleep 1.5  # let the last console line reach the scanout

echo "=== [3/4] capturing framebuffer via QMP screendump ==="
if [ ! -S "$QMP" ]; then
  echo "RESULT: FAIL (QMP socket $QMP never appeared)"
  exit 5
fi
if ! python3 scripts/qmp_screenshot.py "$QMP" "$PPM"; then
  echo "RESULT: FAIL (QMP screendump failed)"
  exit 5
fi
if [ ! -s "$PPM" ]; then
  echo "RESULT: FAIL (screendump file empty)"
  exit 5
fi
ls -l "$PPM"

kill "$QPID" 2>/dev/null
wait "$QPID" 2>/dev/null
trap - EXIT

echo "=== [4/4] evidence ==="
echo "--- loader/kernel framebuffer markers (serial) ---"
grep -aE "GOP framebuffer|console: framebuffer|drm: GOP framebuffer|drm: compositor|Kernel: loaded from own ESP" "$SERIAL" | head -20
echo "--- selftest / failure markers (serial) ---"
grep -aE "All Tests Passed|Selftest FAILED|Selftest record INCOMPLETE|KERNEL PANIC|\[FAIL\]" "$SERIAL" | head -20
if [ -z "$marker" ]; then
  echo "WARNING: selftest verdict marker not seen within ${T}s (boot may still be running)"
fi

python3 scripts/verify_fb_ppm_analyze.py "$PPM" \
  --serial="$SERIAL" --png="$PNG"
rc=$?
echo "=== screenshot: $PPM (PNG: $PNG), serial: $SERIAL ==="
exit "$rc"
