#!/bin/bash
# OVMF ESP discriminator (suggested by legacy-findings):
#   1. control boot: GRUB's known-good BOOTX64.EFI from iso/EFI/BOOT
#   2. test boot:    our experimental BOOTX64.EFI from make uefi
# Same ESP recipe for both (MBR 0xEF partition, FAT16 via mformat with no
# forced -F, virtio-blk), so the only variable is the EFI binary.
set -u
# FIXED (v4.6.0): RPT-§16.2 — derive the root from the script location.
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" && pwd)"
WS="$(dirname "$SCRIPT_DIR")"
cd "$WS" || exit 1
LOG="$WS/scripts/logs"
mkdir -p "$LOG" 2>/dev/null || true

CODE=/usr/share/OVMF/OVMF_CODE_4M.fd
VARS=/usr/share/OVMF/OVMF_VARS_4M.fd
[ -f "$CODE" ] || { echo "NO OVMF"; exit 3; }

boot_test() {   # $1=label  $2=efi binary  $3=also copy kernel? (1/0)
  local label="$1" efi="$2" with_kernel="$3"
  local img="$LOG/ovmf_$label.img"
  local out="$LOG/ovmf_$label.log"
  rm -f "$img" "$out"
  truncate -s 32M "$img"
  printf 'label: dos\nstart=2048, size=61440, type=ef\n' | sfdisk --quiet "$img" >/dev/null 2>&1
  # FAT16, geometry auto-detected: do NOT force -F (a forced FAT32 on a
  # small image is invalid — fewer than 65525 clusters — and EDK2 rejects it).
  mformat -i "$img@@1M" :: >/dev/null 2>&1
  mmd -i "$img@@1M" ::/EFI >/dev/null 2>&1
  mmd -i "$img@@1M" ::/EFI/BOOT >/dev/null 2>&1
  mcopy -i "$img@@1M" "$efi" ::/EFI/BOOT/BOOTX64.EFI
  if [ "$with_kernel" = "1" ]; then
    mmd -i "$img@@1M" ::/boot >/dev/null 2>&1
    mcopy -i "$img@@1M" build/kernel.elf ::/boot/kernel.elf
  fi
  cp "$VARS" "$LOG/ovmf_${label}_vars.fd" 2>/dev/null
  timeout 100 qemu-system-x86_64 -m 256M -display none -no-reboot \
    -accel tcg,thread=multi \
    -drive if=pflash,format=raw,readonly=on,file="$CODE" \
    -drive if=pflash,format=raw,file="$LOG/ovmf_${label}_vars.fd" \
    -drive if=virtio,format=raw,file="$img" \
    -serial "file:$out" >/dev/null 2>&1
  echo "=== $label: $(wc -l < "$out" 2>/dev/null || echo 0) serial lines ==="
  grep -aiE 'BdsDxe|Cannot open|Aurora|efi_main|System Ready|All Tests|GNU GRUB|error|failed' "$out" 2>/dev/null | head -8
}

echo "################ CONTROL: GRUB EFI ################"
boot_test control iso/EFI/BOOT/BOOTX64.EFI 0
echo "################ TEST: our EFI loader ################"
boot_test ours build/BOOTX64.EFI 1
