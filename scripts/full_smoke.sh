#!/bin/bash
# Full smoke test: boot, complete selftest, reach shell
# FIXED (v4.5.1): P2-17 — derive the repo root from the script location.
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT" || exit 1
make iso > build/iso9.log 2>&1
ISO_EXIT=$?
echo "ISO_EXIT=$ISO_EXIT"
# FIXED (v4.13.0): AUDIT-P1-23 — fail closed when the ISO build fails; the
# old script ignored the exit status and could report PASS on a stale os.iso.
if [ "$ISO_EXIT" -ne 0 ]; then
    echo "RESULT: FAIL (ISO build failed, exit=$ISO_EXIT)"
    exit 1
fi
timeout 240 qemu-system-x86_64 -m 256M -cdrom os.iso -nographic -no-reboot > build/qemu_full.log 2>&1
echo "QEMU done"
echo "--- 关键标记 ---"
grep -cE "Page fault|panic|PANIC" build/qemu_full.log || true
grep -E "All Tests Passed|Kernel Self-Test|\[FAIL\]" build/qemu_full.log | head -20
echo "--- 尾部 ---"
tail -15 build/qemu_full.log


# FIXED (v4.7.6): this script used to print the panic count and the verdict
# and then exit 0 unconditionally — a kernel that panicked end-to-end was
# still "green" (audit v4.7.5 P1).  Now it fails closed.
FAIL=0
if ! grep -q "All Tests Passed" build/qemu_full.log 2>/dev/null; then
    echo "RESULT: FAIL (no selftest verdict in the log)"
    FAIL=1
fi
if grep -qE "KERNEL PANIC|Selftest FAILED|Selftest record INCOMPLETE" build/qemu_full.log 2>/dev/null; then
    echo "RESULT: FAIL (panic or failed selftest)"
    FAIL=1
fi
if [ "$FAIL" -ne 0 ]; then exit 1; fi
echo "RESULT: PASS (booted, selftest verdict present, no panic)"
exit 0