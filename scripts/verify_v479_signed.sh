#!/bin/bash
# ================================================================
# verify_v479_signed.sh — acceptance for the v4.7.9 signed-kernel path:
#   A. loader with SB enforcement forced + valid .sig  -> boots, verified=yes
#   B. loader with SB enforcement forced + no .sig     -> loader refuses
#   C. loader with SB enforcement forced + tampered ELF -> loader refuses
#   D. normal loader (no forced policy) + unsigned kernel -> boots, policy off
#
# The loader is built with SB_FORCE=1 for A-C.  This simulates a firmware
# with Secure Boot enabled (OVMF's non-secboot firmware reports SecureBoot=0
# and would not run our unsigned loader anyway).  The signing key is the
# committed development TEST key (see boot/sb_pubkey.h).
# ================================================================
set -u
exec </dev/null
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" && pwd)"
WS="$(dirname "$SCRIPT_DIR")"
cd "$WS" || exit 1
LOG="$WS/scripts/logs"
mkdir -p "$LOG" 2>/dev/null || true
# Build the 64 MiB ESP images in /tmp: WSL DrvFs (9p) occasionally
# hangs a large dd write in D state, which blocked the serialized
# build daemon forever.
IMG_DIR="$(mktemp -d /tmp/v479s_esp.XXXXXX)"
trap 'rm -rf "$IMG_DIR"' EXIT
T="${1:-150}"
IMG_MB=64
PART_SECTORS=2048
FAT=""

for c in /usr/share/OVMF/OVMF_CODE_4M.fd /usr/share/OVMF/OVMF_CODE.fd; do
    [ -f "$c" ] && CODE="$c" && break
done
for v in /usr/share/OVMF/OVMF_VARS_4M.fd /usr/share/OVMF/OVMF_VARS.fd; do
    [ -f "$v" ] && VARS="$v" && break
done
[ -n "${CODE:-}" ] && [ -n "${VARS:-}" ] || { echo "FAIL: OVMF not found"; exit 3; }

echo "==> building kernel / loader / signature"
make -j16 >/dev/null 2>&1 || { echo "FAIL: kernel build"; exit 2; }
make sign-kernel >/tmp/v479_sign.log 2>&1 || { echo "FAIL: sign-kernel"; tail -20 /tmp/v479_sign.log; exit 2; }
tail -2 /tmp/v479_sign.log
[ -f build/kernel.elf ] && [ -f build/kernel.elf.sig ] || { echo "FAIL: missing kernel or .sig"; exit 2; }

NEW_ESP() {
    local img="$1"
    rm -f "$img"
    dd if=/dev/zero of="$img" bs=1M count=$IMG_MB status=none
    printf 'label: dos\nstart=%d, size=%d, type=ef\n' \
        "$PART_SECTORS" "$((IMG_MB * 2048 - PART_SECTORS))" | sfdisk --quiet "$img" >/dev/null 2>&1
    FAT=$(mktemp /tmp/v479s_fat.XXXXXX.img)
    rm -f "$FAT"
    mformat -i "$FAT" -C -F -h 64 -s 32 -t 63 :: >/dev/null 2>&1
}
ESP_MKDIR() { for d in "$@"; do mmd -i "$FAT" "::$d" >/dev/null 2>&1 || true; done; }
ESP_PUT() { mcopy -o -i "$FAT" "$1" "::$2" >/dev/null 2>&1 || echo "WARN: copy $1 -> $2 failed"; }
FINISH_ESP() {
    dd if="$FAT" of="$1" bs=512 seek="$PART_SECTORS" conv=notrunc status=none
    rm -f "$FAT"
}
make_esp() {  # $1=img $2=loader path $3=loader 4=kernel file (may be empty) 5=sig (may be empty)
    local img="$1" loader="$2" kernel="$4" sig="$5"
    NEW_ESP "$img"
    ESP_MKDIR /EFI /EFI/BOOT /boot
    ESP_PUT "$loader" /EFI/BOOT/BOOTX64.EFI
    [ -n "$kernel" ] && ESP_PUT "$kernel" /boot/kernel.elf
    [ -n "$sig" ] && ESP_PUT "$sig" /boot/kernel.elf.sig
    FINISH_ESP "$img"
}

run_case() {  # name must mustnot
    local name="$1" must="$2" mustnot="${3:-}"
    local out="$LOG/v479s_${name}.log" vars="$IMG_DIR/v479s_${name}_vars.fd"
    rm -f "$out"
    cp "$VARS" "$vars" 2>/dev/null || true

    # Stop the VM as soon as the outcome is knowable instead of waiting out
    # the full timeout at the login prompt.
    qemu-system-x86_64 -m 256M -display none -no-reboot \
        -accel tcg,thread=multi \
        -drive if=pflash,format=raw,readonly=on,file="$CODE" \
        -drive if=pflash,format=raw,file="$vars" \
        -drive format=raw,file="$IMG" -serial "file:$out" >/dev/null 2>&1 &
    local qpid=$!
    # FIXED (v4.7.9): do NOT stop on "SECBOOT:" — the loader prints that line
    # before booting the kernel, so stopping there killed QEMU during early
    # kernel boot and made the two positive cases look like failures.  Wait
    # for the kernel's own verdict (or an explicit refusal/panic) instead.
    for _ in $(seq 1 $((T * 2))); do
        if grep -aqE 'All Tests Passed|MCS LOCK PANIC|KERNEL PANIC|SECURITY VIOLATION' "$out" 2>/dev/null; then
            sleep 1
            break
        fi
        kill -0 "$qpid" 2>/dev/null || break
        sleep 0.5
    done
    kill -9 "$qpid" 2>/dev/null || true
    wait "$qpid" 2>/dev/null || true

    local ok=1 why=""
    grep -aqE "$must" "$out" || { ok=0; why="missing: $must"; }
    if [ -n "$mustnot" ] && grep -aqE "$mustnot" "$out"; then ok=0; why="${why:+$why; }forbidden: $mustnot"; fi
    if [ "$ok" = 1 ]; then echo "[PASS] $name"; PASS=$((PASS + 1));
    else echo "[FAIL] $name ($why)"; FAIL=$((FAIL + 1)); fi
    grep -aE 'SECBOOT:|SECURITY VIOLATION|Kernel: loaded|efi-rt:|All Tests Passed|KERNEL PANIC' "$out" \
        2>/dev/null | head -6 | sed 's/^/   | /'
}

PASS=0
FAIL=0

# --- A: signed kernel + forced enforcement -> boots and is verified --------
make uefi >/dev/null 2>&1
cp build/BOOTX64.EFI /tmp/v479_loader_normal.efi
make uefi SB_FORCE=1 >/dev/null 2>&1 || { echo "FAIL: forced-SB loader build"; exit 2; }
cp build/BOOTX64.EFI "$LOG/v479_loader_force_sb.efi"
cp build/kernel.elf /tmp/v479_kernel_signed.elf
cp build/kernel.elf.sig /tmp/v479_kernel_signed.elf.sig

make_esp "$IMG_DIR/v479s_signed.img" "$LOG/v479_loader_force_sb.efi" "" \
         /tmp/v479_kernel_signed.elf /tmp/v479_kernel_signed.elf.sig
IMG="$IMG_DIR/v479s_signed.img"
run_case signed_kernel "SECBOOT: firmware secure boot=.*enforcement=on.*signature=present.*verified=yes" "SECURITY VIOLATION"
grep -aq "All Tests Passed" "$LOG/v479s_signed_kernel.log" && echo "[PASS] signed kernel reached selftest verdict" && PASS=$((PASS + 1)) || { echo "[FAIL] signed kernel did not reach selftest"; FAIL=$((FAIL + 1)); }

# --- B: unsigned kernel + forced enforcement -> refused --------------------
make_esp "$IMG_DIR/v479s_unsigned.img" "$LOG/v479_loader_force_sb.efi" "" \
         /tmp/v479_kernel_signed.elf ""
IMG="$IMG_DIR/v479s_unsigned.img"
run_case unsigned_kernel "SECURITY VIOLATION" "All Tests Passed"

# --- C: tampered kernel (byte flipped after signing) + forced ---------------
cp /tmp/v479_kernel_signed.elf /tmp/v479_kernel_tampered.elf
printf '\xff' | dd of=/tmp/v479_kernel_tampered.elf bs=1 seek=4096 conv=notrunc status=none
make_esp "$IMG_DIR/v479s_tampered.img" "$LOG/v479_loader_force_sb.efi" "" \
         /tmp/v479_kernel_tampered.elf /tmp/v479_kernel_signed.elf.sig
IMG="$IMG_DIR/v479s_tampered.img"
run_case tampered_kernel "SECURITY VIOLATION" "All Tests Passed"

# --- D: normal loader, unsigned kernel -> boots with policy off ------------
make_esp "$IMG_DIR/v479s_nopolicy.img" /tmp/v479_loader_normal.efi "" \
         /tmp/v479_kernel_signed.elf ""
IMG="$IMG_DIR/v479s_nopolicy.img"
run_case no_policy "SECBOOT: firmware secure boot=0, enforcement=off" "SECURITY VIOLATION"
grep -aq "All Tests Passed" "$LOG/v479s_no_policy.log" && echo "[PASS] unsigned kernel still boots when policy is off" && PASS=$((PASS + 1)) || { echo "[FAIL] normal boot regressed"; FAIL=$((FAIL + 1)); }

# Restore the normal loader in build/ so later tests start from a sane state.
make uefi >/dev/null 2>&1 || true

echo "=================================================="
echo "v4.7.9 signed kernel: $PASS passed, $FAIL failed"
if [ "$FAIL" -ne 0 ]; then
    echo "RESULT: FAIL ($FAIL case(s)); logs under scripts/logs/v479s_*.log"
    exit 1
fi
echo "RESULT: PASS (signed kernel accepted; unsigned and tampered kernels refused under enforcement)"
exit 0
