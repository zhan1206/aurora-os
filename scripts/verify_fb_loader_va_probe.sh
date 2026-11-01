#!/bin/bash
# FIXED (v4.7.9) DIAGNOSTIC ONLY — prove the loader framebuffer-VA constant.
#
# Symptom this script investigates (scripts/logs/fb_uefi_console.log):
#   FB: mapped physical 0x80000000 -> kernel VA 0xffffff8000000000
#   !!!! X64 Exception Type - 0E(#PF ...) W:1 P:0
#   RIP=fb_fill_rect  CR2=0xFFFFFF8000000000
# (VA >> 39) & 0x1FF for 0xFFFFFF8000000000 is 511, but the loader installs
# the mapping at pml4[256] (VA base 0xFFFF800000000000) -> the kernel is told
# to draw through the wrong PML4 slot and page-faults on the first pixel.
#
# It patches a COPY of boot/efi_main.c in /tmp (the repository file is never
# modified), rebuilds the EFI application with the same flags as `make uefi`,
# converts it with scripts/elf2efi.py, and boots it with the real kernel via
# scripts/verify_fb_uefi.sh.  A green result proves the one-constant fix that
# the boot/ owner must land; afterwards this script is obsolete.
#
# usage: bash scripts/verify_fb_loader_va_probe.sh [timeout-seconds]
set -u
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" && pwd)"
WS="$(dirname "$SCRIPT_DIR")"
cd "$WS" || exit 1

T="${1:-180}"
SRC=/tmp/efi_fbva_test.c
OBJ=/tmp/efi_fbva_test.o
APP=/tmp/efi_fbva_app.elf
EFI=/tmp/BOOTX64_fbva.EFI

if [ ! -f build/efi_sb_rsa.o ] || [ ! -f build/kernel.elf ]; then
  echo "RESULT: FAIL (run: bash scripts/verify_fb_build.sh first)"
  exit 2
fi

echo "=== patching a /tmp copy: FB_VA_BASE -> 0xFFFF800000000000 (PML4[256]) ==="
sed -e 's/0xFFFFFF8000000000ULL/0xFFFF800000000000ULL/g' \
    -e 's/0xFFFFFF8000000000/0xFFFF800000000000/g' \
    boot/efi_main.c > "$SRC" || exit 3
if ! grep -q 'define FB_VA_BASE             0xFFFF800000000000ULL' "$SRC"; then
  echo "RESULT: FAIL (could not patch FB_VA_BASE — boot/efi_main.c layout changed)"
  grep -n 'FB_VA_BASE' "$SRC" | head -5
  exit 3
fi
if diff -q boot/efi_main.c "$SRC" >/dev/null 2>&1; then
  echo "RESULT: FAIL (sed made no change — loader may already be fixed)"
  exit 3
fi

echo "=== rebuilding the diagnostic loader ==="
x86_64-elf-gcc -std=gnu17 -O2 -Wall -Wextra -Iboot -ffreestanding -fno-builtin \
  -fshort-wchar -fpic -m64 -mno-red-zone -mno-sse -mno-mmx -mno-80387 \
  -mgeneral-regs-only -fno-stack-protector -fno-stack-check \
  -fno-asynchronous-unwind-tables -fno-unwind-tables -fcf-protection=none \
  -fno-tree-loop-distribute-patterns -c "$SRC" -o "$OBJ" || {
  echo "RESULT: FAIL (diagnostic loader compile)"; exit 4; }
x86_64-elf-ld -shared -Bsymbolic -z defs -m elf_x86_64 --emit-relocs \
  -T boot/uefi.lds -o "$APP" "$OBJ" \
  build/efi_sb_rsa.o build/efi_sb_sha256.o build/efi_sb_verify.o || {
  echo "RESULT: FAIL (diagnostic loader link)"; exit 4; }
python3 scripts/elf2efi.py "$APP" "$EFI" || {
  echo "RESULT: FAIL (elf2efi)"; exit 4; }

echo "=== booting the diagnostic loader with the real kernel ==="
FB_LOADER="$EFI" bash scripts/verify_fb_uefi.sh "$T"
