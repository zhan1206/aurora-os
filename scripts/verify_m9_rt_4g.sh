#!/bin/bash
# ================================================================
# verify_m9_rt_4g.sh - acceptance for M9 (runtime services with 4 GiB RAM)
#
# With -m 4G OVMF places RuntimeServicesCode/Data near the top of RAM, far
# above the 1 GiB identity map.  Before this series the loader detected that
# and disabled runtime services entirely ("honest degradation").  Now:
#
#   * the kernel keeps a 0..4 GiB high window at 0xFFFF808000000000
#     (PML4[257], built by kernel/entry.S before the first C instruction),
#     shared by every task address space;
#   * the loader publishes SetVirtualAddressMap() entries as window+phys and
#     hands the runtime table over through the same window.
#
# Criteria:
#   1. boot log shows the runtime window mapping
#   2. efi-rt reports mode=virtual with a table inside the window
#   3. GetTime / GetVariable succeed against real firmware
#   4. /proc/efi says virtual, and the self-test suite passes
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
WORK="$(mktemp -d /tmp/verify_m9.XXXXXX)" || exit 2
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

echo "=== M9 1-4 GiB runtime services (accel=$ACCEL, timeout=${TIMEOUT}s) ==="

info "building kernel + UEFI loader"
make -j1 WERROR=1 >"$WORK/build.log" 2>&1 || {
    tail -20 "$WORK/build.log"; echo "RESULT: FAIL (build)"; exit 1
}
make uefi >"$WORK/uefi.log" 2>&1
[ -f build/BOOTX64.EFI ] || { echo "RESULT: FAIL (no BOOTX64.EFI)"; exit 1; }

CODE=""
for c in /usr/share/OVMF/OVMF_CODE_4M.fd /usr/share/OVMF/OVMF_CODE.fd; do
    [ -f "$c" ] && CODE="$c" && break
done
VARS_SRC=""
for v in /usr/share/OVMF/OVMF_VARS_4M.fd /usr/share/OVMF/OVMF_VARS.fd; do
    [ -f "$v" ] && VARS_SRC="$v" && break
done
[ -n "$CODE" ] && [ -n "$VARS_SRC" ] || { echo "RESULT: FAIL (no OVMF)"; exit 1; }

info "packing an ESP image (FAT) with BOOTX64.EFI + kernel.elf"
ESP="$WORK/esp.img"; FAT="$WORK/efi.fat"
PART_OFFSET=$((2048 * 512)); IMG_MB=64
dd if=/dev/zero of="$ESP" bs=1M count=$IMG_MB status=none
printf 'label: dos\nstart=2048, size=%d, type=ef\n' $((IMG_MB * 2048 - 2048)) |
    sfdisk --quiet "$ESP" >/dev/null 2>&1
mformat -i "$FAT" -C -F -h 64 -s 32 -t 63 :: >/dev/null 2>&1
mmd -i "$FAT" ::/EFI >/dev/null 2>&1
mmd -i "$FAT" ::/EFI/BOOT >/dev/null 2>&1
mmd -i "$FAT" ::/boot >/dev/null 2>&1
mcopy -o -i "$FAT" build/BOOTX64.EFI ::/EFI/BOOT/BOOTX64.EFI
mcopy -o -i "$FAT" build/kernel.elf ::/boot/kernel.elf
dd if="$FAT" of="$ESP" bs=512 seek=$((PART_OFFSET / 512)) conv=notrunc status=none
cp "$VARS_SRC" "$WORK/vars.fd"

LOG="$WORK/serial.log"
info "booting OVMF with -m 4G (runtime ranges land above 1 GiB)"
qemu-system-x86_64 -m 4G -smp 1 -no-reboot -display none -vga std \
    "${QEMU_ACCEL[@]}" \
    -drive if=pflash,format=raw,readonly=on,file="$CODE" \
    -drive if=pflash,format=raw,file="$WORK/vars.fd" \
    -drive format=raw,file="$ESP" \
    -serial "file:$LOG" >/dev/null 2>&1 &
QEMU_PID=$!

deadline=$(( $(date +%s) + TIMEOUT ))
while [ "$(date +%s)" -lt "$deadline" ]; do
    if grep -aqE "All Tests Passed|Selftest FAILED|KERNEL PANIC" "$LOG" 2>/dev/null; then
        break
    fi
    kill -0 "$QEMU_PID" 2>/dev/null || break
    sleep 0.3
done

show() { grep -a "$1" "$LOG" | tail -1 | sed 's/^/       /'; }
info "relevant boot lines:"
show "efi-rt: runtime services virtual"
show "efi-rt: GetTime success"
show "pagetable: runtime window"

grep -aq "runtime window 0xffff808000000000" "$LOG" \
    && pass "kernel mapped the 0..4GiB runtime window" \
    || fail "runtime window mapping missing"
grep -aq "efi-rt: runtime services virtual at 0xffff8080" "$LOG" \
    && pass "runtime table published through the high window" \
    || fail "runtime table not in the high window"
grep -aq "efi-rt: GetTime success" "$LOG" \
    && pass "GetTime works against firmware placed above 1 GiB" \
    || fail "GetTime failed"
grep -aq "efi-rt: GetVariable(\"PlatformLang\") success" "$LOG" \
    && pass "GetVariable works against firmware placed above 1 GiB" \
    || fail "GetVariable failed"
grep -aq "\[PASS\] proc-efi: mode matches the boot path" "$LOG" \
    && pass "/proc/efi reports the runtime mode" || fail "/proc/efi check missing"
grep -aq "All Tests Passed" "$LOG" \
    && pass "self-test suite passed with -m 4G" || fail "self-test failed"

echo
if [ "$FAILS" -eq 0 ]; then
    echo "RESULT: PASS (M9 runtime services usable with a 1-4 GiB region)"
    exit 0
fi
echo "RESULT: FAIL ($FAILS criterion(s) failed)"
exit 1
