#!/bin/bash
# R-09 acceptance: a pristine source tree (no build/, no generated
# embedded_files.c, no prebuilt userspace binaries) must produce a COMPLETE
# system image with ONE command, and that image must boot with all embedded
# programs present.
set -u
# FIXED (v4.6.0): RPT-§16.2 — derive the root from the script location.
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" && pwd)"
WS="$(dirname "$SCRIPT_DIR")"
CLONE="${AURORA_CLEAN_CLONE:-/tmp/aurora_clean}"
LOG="$WS/scripts/logs"
mkdir -p "$LOG" 2>/dev/null || true

rm -rf "$CLONE"; mkdir -p "$CLONE"
cd "$WS" || exit 1
# Copy the working tree, excluding everything the build is supposed to create.
tar -c \
  --exclude='./build' --exclude='./os.iso' --exclude='./iso' \
  --exclude='./.git' --exclude='./scripts/logs' \
  --exclude='./kernel/embedded_files.c' \
  --exclude='./userspace/hello' --exclude='./userspace/shell' \
  --exclude='./userspace/syscall_test' --exclude='./userspace/dynhello' \
  --exclude='./userspace/libdyn.so' --exclude='./userspace/ld-so/ld.so' \
  --exclude='./userspace/ld-so/ld-so.o' \
  . | tar -x -C "$CLONE" || { echo "COPY FAILED"; exit 1; }

echo "=== precondition: generated artifacts absent? ==="
for f in kernel/embedded_files.c userspace/hello userspace/dynhello userspace/ld-so/ld.so; do
  if [ -e "$CLONE/$f" ]; then echo "UNEXPECTED PRESENT: $f"; else echo "absent: $f"; fi
done

cd "$CLONE" || exit 1
echo "=== one-command build ==="
make -j"$(nproc)" 2>&1 | grep -E 'error|warning|Wrote|LD ' | head -10
if [ ! -f build/kernel.elf ]; then echo "CLEAN_BUILD: FAILED"; exit 1; fi
echo "CLEAN_BUILD: OK ($(stat -c%s build/kernel.elf) bytes)"

echo "=== build embedded set ==="
grep -c 'ramfs_add_file_data' kernel/embedded_files.c

echo "=== build ISO ==="
make iso >/dev/null 2>&1
[ -f os.iso ] || { echo "CLEAN_ISO: FAILED"; exit 1; }
echo "CLEAN_ISO: OK ($(stat -c%s os.iso) bytes)"

echo "=== boot the clean-tree ISO ==="
rm -f "$LOG/v4_clean_boot.log"
timeout 400 qemu-system-x86_64 -m 256M -display none -no-reboot \
  -accel tcg,thread=multi -cpu max -smp 1 \
  -cdrom os.iso -serial "file:$LOG/v4_clean_boot.log" >/dev/null 2>&1
echo "--- embedded files claimed at boot ---"
grep -ac 'Embedded file' "$LOG/v4_clean_boot.log"
grep -a 'Embedded file' "$LOG/v4_clean_boot.log" | head -8
echo "--- auto-exec + selftest ---"
grep -aE 'Hello from userspace|All Tests Passed|KERNEL PANIC' "$LOG/v4_clean_boot.log" | head -4
