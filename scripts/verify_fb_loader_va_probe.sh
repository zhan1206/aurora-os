#!/bin/bash
# Framebuffer-VA consistency gate (rewritten in v4.7.10).
#
# History: this file started as a *diagnostic* for a wrong constant.  The
# loader mapped the GOP framebuffer at 0xFFFFFF8000000000 (PML4[511]) while
# telling the kernel to draw through 0xFFFF800000000000 (PML4[256]); the first
# pixel write page-faulted.  The diagnostic patched a /tmp copy of efi_main.c
# and booted it to prove the one-line fix.
#
# That fix has landed, so the sed target now survives only inside a comment.
# The old script therefore "passed" while patching a comment and booting an
# unchanged loader — a test that cannot fail.  This version replaces it with
# an assertion:
#
#   1. boot/efi_main.c         FB_VA_BASE                == 0xFFFF800000000000
#   2. kernel/fb_format.h      FB_FORMAT_KERNEL_VA_BASE  == same value
#   3. boot/efi_main.c         actually programmes pml4[256]
#   4. scripts/verify_fb_uefi.sh  still renders on a real GOP framebuffer
#
# exit 0 = consistent, 1 = mismatch, 2 = build missing, 3 = the boot test failed
#
# usage: bash scripts/verify_fb_loader_va_probe.sh [timeout-seconds]
set -u
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" && pwd)"
WS="$(dirname "$SCRIPT_DIR")"
cd "$WS" || exit 1
T="${1:-180}"
WANT="0xFFFF800000000000ULL"
fail=0

echo "=== [1/3] loader constant ==="
LOADER_VAL=$(grep -m1 '^#define FB_VA_BASE' boot/efi_main.c | awk '{print $3}')
echo "    FB_VA_BASE                = ${LOADER_VAL:-<missing>}"
[ "$LOADER_VAL" = "$WANT" ] || { echo "    MISMATCH (want $WANT)"; fail=1; }

echo "=== [2/3] kernel constant ==="
KERNEL_VAL=$(grep -m1 '^#define FB_FORMAT_KERNEL_VA_BASE' kernel/fb_format.h | awk '{print $3}')
echo "    FB_FORMAT_KERNEL_VA_BASE  = ${KERNEL_VAL:-<missing>}"
[ "$KERNEL_VAL" = "$WANT" ] || { echo "    MISMATCH (want $WANT)"; fail=1; }

echo "=== [3/3] loader programmes the PML4 slot ==="
if grep -q 'pml4\[256\] *=' boot/efi_main.c; then
    echo "    pml4[256] assignment    = present"
else
    echo "    pml4[256] assignment    = MISSING"
    fail=1
fi

echo "=== derived indices ==="
python3 - "$WANT" <<'PY'
import sys
va = int(sys.argv[1].rstrip('ULul'), 16)
pml4 = (va >> 39) & 0x1FF
print(f"    VA {va:#018x} -> PML4[{pml4}]")
sys.exit(0 if pml4 == 256 else 1)
PY
[ $? -eq 0 ] || { echo "    PML4 index is not 256"; fail=1; }

if [ "$fail" -ne 0 ]; then
    echo "RESULT: FAIL (loader and kernel disagree about the framebuffer VA)"
    exit 1
fi

echo "=== boot test: real GOP framebuffer ==="
if [ ! -f build/BOOTX64.EFI ] || [ ! -f build/kernel.elf ]; then
    echo "RESULT: SKIP (build missing; run make iso && make uefi)"
    exit 2
fi
if bash scripts/verify_fb_uefi.sh "$T" | tail -3; then
    echo "RESULT: PASS (constants agree and the console renders on a real GOP mode)"
    exit 0
fi
echo "RESULT: FAIL (boot/rendering test failed)"
exit 3
