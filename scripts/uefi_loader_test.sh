#!/bin/bash
# OVMF boot test for the experimental EFI loader (make uefi).
#
# Builds a GPT/MBR-partitioned ESP containing /EFI/BOOT/BOOTX64.EFI (our
# loader) and /boot/kernel.elf, then boots it under OVMF and captures the
# serial log.
#
# Why a partitioned image: OVMF's BdsDxe reports "ERROR: Cannot open
# filesystem" for a bare FAT "superfloppy" image created by mformat, so the
# FAT filesystem is placed inside an MBR partition of type 0xEF (EFI
# System) and mtools is pointed at it with the img@@offset syntax.
set -u
# FIXED (v4.7.9): never let a tool prompt for input.  mcopy asks
# "overwrite?" when the destination file already exists; with stdin attached
# to the daemon's terminal that blocked a previous run for 14+ minutes.
exec </dev/null
# FIXED (v4.6.0): RPT-§16.2 — derive the root from the script location.
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" && pwd)"
WS="$(dirname "$SCRIPT_DIR")"
cd "$WS" || exit 1
LOG="$WS/scripts/logs"
mkdir -p "$LOG" 2>/dev/null || true
# FIXED (v4.7.11): the self-test grew from 208 to 240+ assertions after the
# runtime-services / fb-format / signing work, and on TCG a 90 s budget became
# marginal (a loaded host produced false FAILs).  180 s leaves ~2x headroom.
T="${1:-180}"

if [ ! -f build/BOOTX64.EFI ]; then echo "no build/BOOTX64.EFI (run make uefi)"; exit 2; fi

CODE=""; VARS=""
for c in /usr/share/OVMF/OVMF_CODE_4M.fd /usr/share/OVMF/OVMF_CODE.fd; do [ -f "$c" ] && CODE="$c" && break; done
for v in /usr/share/OVMF/OVMF_VARS_4M.fd /usr/share/OVMF/OVMF_VARS.fd; do [ -f "$v" ] && VARS="$v" && break; done
[ -z "$CODE" ] && { echo "NO OVMF firmware"; exit 3; }

ESP="$LOG/v4_esp.img"
OUT="$LOG/v4_efi_loader.log"
PART_OFFSET=$((2048 * 512))          # 1 MiB
IMG_MB=64
rm -f "$ESP" "$OUT"

# 1. Raw image + MBR partition table with one EFI System partition.
dd if=/dev/zero of="$ESP" bs=1M count=$IMG_MB status=none
printf 'label: dos\nstart=2048, size=%d, type=ef\n' $((IMG_MB * 2048 - 2048)) | sfdisk --quiet "$ESP" >/dev/null 2>&1

# 2. Build the FAT32 filesystem as a standalone image (mtools' @@offset
#    syntax is unreliable with recent versions), populate it, then splice
#    it into the partition.
FAT="/tmp/v4_esp_fat.img"
rm -f "$FAT"
mformat -i "$FAT" -C -F -h 64 -s 32 -t 63 :: >/dev/null 2>&1
mmd -i "$FAT" ::/EFI >/dev/null 2>&1
mmd -i "$FAT" ::/EFI/BOOT >/dev/null 2>&1
mmd -i "$FAT" ::/boot >/dev/null 2>&1
mcopy -i "$FAT" build/BOOTX64.EFI ::/EFI/BOOT/BOOTX64.EFI
mcopy -i "$FAT" build/kernel.elf ::/boot/kernel.elf
dd if="$FAT" of="$ESP" bs=512 seek=2048 conv=notrunc status=none

echo "=== ESP contents ==="
# FIXED (v4.7.9): mtools' "image@@offset" syntax hung indefinitely on WSL's
# DrvFs mount when reading the partition back out of the image (observed:
# mcopy blocked for 14+ minutes with no progress).  Extract the partition to
# a plain /tmp file with dd first; mtools never has to handle an offset.
PART_IMG="/tmp/v4_esp_part.img"
rm -f "$PART_IMG" /tmp/esp_check.efi
dd if="$ESP" of="$PART_IMG" bs=512 skip=$((PART_OFFSET / 512)) status=none
mcopy -o -i "$PART_IMG" ::/EFI/BOOT/BOOTX64.EFI /tmp/esp_check.efi 2>/dev/null \
  && echo "BOOTX64.EFI readable from partition ($(stat -c%s /tmp/esp_check.efi) bytes)" \
  || echo "WARNING: cannot read BOOTX64.EFI back from partition"

cp "$VARS" "$LOG/v4_efi_vars.fd" 2>/dev/null

# FIXED (v4.7.9): stop the VM as soon as the selftest verdict appears.
# The kernel idles at the login prompt after the tests, so a foreground
# `timeout` always burned the full 3+ minutes (and hung the serialized build
# daemon on the rare occasion QEMU ignored the timeout).
qemu-system-x86_64 -m 256M -display none -no-reboot \
  -accel tcg,thread=multi \
  -drive if=pflash,format=raw,readonly=on,file="$CODE" \
  -drive if=pflash,format=raw,file="$LOG/v4_efi_vars.fd" \
  -drive format=raw,file="$ESP" \
  -serial "file:$OUT" >/dev/null 2>&1 &
QEMU_PID=$!
for _ in $(seq 1 $((T * 2))); do
  if grep -aqE 'All Tests Passed|KERNEL PANIC|MCS LOCK PANIC|SECURITY VIOLATION' "$OUT" 2>/dev/null; then
    sleep 1
    break
  fi
  kill -0 "$QEMU_PID" 2>/dev/null || break
  sleep 0.5
done
kill -9 "$QEMU_PID" 2>/dev/null || true
wait "$QEMU_PID" 2>/dev/null || true

echo "=== serial lines: $(wc -l < "$OUT" 2>/dev/null || echo 0) ==="
echo "--- first 20 ---"
head -20 "$OUT" 2>/dev/null
echo "--- markers ---"
grep -aiE 'aurora|efi_main|loader|kernel handoff|panic|error|failed|System Ready|All Tests|BdsDxe' "$OUT" 2>/dev/null | head -20

# FIXED (v4.7.3): this script used to end here with no verdict — every run
# was "green" no matter what the log said (audit B-06).  Require the kernel's
# own banner, and fail on panic / empty log.
if [ ! -s "$OUT" ]; then
    echo "RESULT: FAIL (no serial output; OVMF could not boot the ESP)"
    exit 1
fi
if grep -aqE 'KERNEL PANIC|Selftest FAILED' "$OUT"; then
    echo "RESULT: FAIL (kernel panic / failed selftest)"
    exit 1
fi
if grep -aq "All Tests Passed" "$OUT"; then
    echo "RESULT: PASS (EFI loader booted the kernel to the selftest verdict)"
    exit 0
fi
if grep -aq "Username:" "$OUT"; then
    echo "RESULT: PASS (EFI loader booted the kernel to the login prompt)"
    exit 0
fi
echo "RESULT: FAIL (loader did not hand off to the kernel)"
exit 1
