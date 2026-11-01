#!/bin/bash
# FIXED (v4.7.9): compact build gate for the framebuffer/pixel-format work.
#
# Builds the kernel with WERROR=1 (no warnings allowed) and then the
# self-written UEFI loader image, printing a single verdict line plus the
# failing log excerpt.  Used by the WSL build daemon so the command line stays
# short (the daemon only accepts one quoted bash command).
#
# usage: bash scripts/verify_fb_build.sh
set -u
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" && pwd)"
WS="$(dirname "$SCRIPT_DIR")"
cd "$WS" || exit 1
LOG="$WS/scripts/logs/fb_build.log"
mkdir -p "$WS/scripts/logs" 2>/dev/null || true

if ! make -j"$(nproc)" WERROR=1 > "$LOG" 2>&1; then
  echo "FB_BUILD: FAIL (kernel make -j$(nproc) WERROR=1)"
  grep -aE "error:|warning:" "$LOG" | head -40
  tail -25 "$LOG"
  exit 1
fi

if ! make uefi >> "$LOG" 2>&1; then
  echo "FB_BUILD: FAIL (make uefi)"
  tail -25 "$LOG"
  exit 1
fi

echo "FB_BUILD: OK (kernel WERROR=1 + uefi loader)"
ls -l build/kernel.elf build/BOOTX64.EFI
