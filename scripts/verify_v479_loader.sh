#!/bin/bash
# ================================================================
# verify_v479_loader.sh — acceptance tests for the v4.7.9 loader work:
#   1. multi-ESP fallback: kernel on a second ESP boots;
#   2. multi-path fallback: kernel at \kernel.elf, \EFI\BOOT\kernel.elf and
#      the loader-relative directory all boot;
#   3. honest failure: no kernel on any volume -> loader refuses instead of
#      jumping into garbage.
#
# Usage: bash scripts/verify_v479_loader.sh [timeout_secs]
# Exit: 0 = every case behaved as required, 1 = a case failed.
# ================================================================
set -u
# Never let a tool prompt (mtools asks "overwrite?" when a destination exists
# and would block the serialized build daemon forever).
exec </dev/null
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" && pwd)"
WS="$(dirname "$SCRIPT_DIR")"
cd "$WS" || exit 1
LOG="$WS/scripts/logs"
mkdir -p "$LOG" 2>/dev/null || true
# FIXED (v4.7.9): build the 64 MiB ESP images in /tmp, not under /mnt/d.
# WSL's DrvFs/9p backend occasionally hangs a large dd write in D state
# (p9_client_rpc), which blocked the serialized build daemon forever; /tmp
# is a real ext4 filesystem and QEMU reads the images from there just fine.
IMG_DIR="$(mktemp -d /tmp/v479_esp.XXXXXX)"
trap 'rm -rf "$IMG_DIR"' EXIT
T="${1:-150}"

IMG_MB=64
PART_SECTORS=2048
FAT=""

find_ovmf() {
    for c in /usr/share/OVMF/OVMF_CODE_4M.fd /usr/share/OVMF/OVMF_CODE.fd; do
        [ -f "$c" ] && CODE="$c" && break
    done
    for v in /usr/share/OVMF/OVMF_VARS_4M.fd /usr/share/OVMF/OVMF_VARS.fd; do
        [ -f "$v" ] && VARS="$v" && break
    done
    [ -n "${CODE:-}" ] && [ -n "${VARS:-}" ]
}

echo "==> building kernel + loader"
make -j16 >/dev/null 2>&1 || { echo "FAIL: kernel build failed"; exit 2; }
make uefi >/dev/null 2>&1 || { echo "FAIL: loader build failed"; exit 2; }
[ -f build/kernel.elf ] && [ -f build/BOOTX64.EFI ] || { echo "FAIL: missing build outputs"; exit 2; }
find_ovmf || { echo "FAIL: OVMF firmware not found"; exit 3; }
echo "==> OVMF=$CODE"

NEW_ESP() {  # $1 = output image
    local img="$1"
    rm -f "$img"
    dd if=/dev/zero of="$img" bs=1M count=$IMG_MB status=none
    printf 'label: dos\nstart=%d, size=%d, type=ef\n' \
        "$PART_SECTORS" "$((IMG_MB * 2048 - PART_SECTORS))" \
        | sfdisk --quiet "$img" >/dev/null 2>&1
    FAT=$(mktemp /tmp/v479_fat.XXXXXX.img)
    rm -f "$FAT"
    mformat -i "$FAT" -C -F -h 64 -s 32 -t 63 :: >/dev/null 2>&1
}
ESP_MKDIR() { for d in "$@"; do mmd -i "$FAT" "::$d" >/dev/null 2>&1 || true; done; }
ESP_PUT() { mcopy -o -i "$FAT" "$1" "::$2" >/dev/null 2>&1 || echo "WARN: copy $1 -> $2 failed"; }
FINISH_ESP() {
    dd if="$FAT" of="$1" bs=512 seek="$PART_SECTORS" conv=notrunc status=none
    rm -f "$FAT"
}

PASS=0
FAIL=0

run_case() {  # name must1 must2 mustnot [qemu args...]
    local name="$1" must1="$2" must2="$3" mustnot="$4"
    shift 4
    local out="$LOG/v479_${name}.log"
    local vars="$LOG/v479_${name}_vars.fd"
    rm -f "$out"
    cp "$VARS" "$vars" 2>/dev/null || true

    # Boot in the background and stop it as soon as a decisive marker shows
    # up: the kernel idles at the login prompt after the selftest, so waiting
    # for the full timeout would waste 2-3 minutes per case.
    qemu-system-x86_64 -m 256M -display none -no-reboot \
        -accel tcg,thread=multi \
        -drive if=pflash,format=raw,readonly=on,file="$CODE" \
        -drive if=pflash,format=raw,file="$vars" \
        "$@" -serial "file:$out" >/dev/null 2>&1 &
    local qpid=$!
    for _ in $(seq 1 $((T * 2))); do
        if grep -aqE 'All Tests Passed|MCS LOCK PANIC|KERNEL PANIC|kernel image not found|SECURITY VIOLATION' "$out" 2>/dev/null; then
            sleep 1
            break
        fi
        kill -0 "$qpid" 2>/dev/null || break
        sleep 0.5
    done
    kill -9 "$qpid" 2>/dev/null || true
    wait "$qpid" 2>/dev/null || true

    local ok=1 why=""
    if ! grep -aqE "$must1" "$out"; then ok=0; why="missing: $must1"; fi
    if [ -n "$must2" ] && ! grep -aqE "$must2" "$out"; then ok=0; why="${why:+$why; }missing: $must2"; fi
    if [ -n "$mustnot" ] && grep -aqE "$mustnot" "$out"; then ok=0; why="${why:+$why; }forbidden: $mustnot"; fi

    if [ "$ok" = 1 ]; then
        PASS=$((PASS + 1))
        echo "[PASS] $name"
    else
        FAIL=$((FAIL + 1))
        echo "[FAIL] $name ($why)"
    fi
    grep -aE 'Kernel: loaded from|kernel image not found|RT: runtime|efi-rt:|All Tests Passed|KERNEL PANIC' \
        "$out" 2>/dev/null | head -8 | sed 's/^/   | /'
}

# ---------------- case 1: baseline single ESP, \boot\kernel.elf ----------
NEW_ESP "$IMG_DIR/v479_own.img"
ESP_MKDIR /EFI /EFI/BOOT /boot
ESP_PUT build/BOOTX64.EFI /EFI/BOOT/BOOTX64.EFI
ESP_PUT build/kernel.elf /boot/kernel.elf
FINISH_ESP "$IMG_DIR/v479_own.img"
run_case own "Kernel: loaded from own ESP" "All Tests Passed" "kernel image not found" \
    -drive format=raw,file="$IMG_DIR/v479_own.img"

# ---------------- case 2: kernel on a second ESP --------------------------
NEW_ESP "$IMG_DIR/v479_loader_only.img"
ESP_MKDIR /EFI /EFI/BOOT
ESP_PUT build/BOOTX64.EFI /EFI/BOOT/BOOTX64.EFI
FINISH_ESP "$IMG_DIR/v479_loader_only.img"

NEW_ESP "$IMG_DIR/v479_kernel_only.img"
ESP_MKDIR /boot
ESP_PUT build/kernel.elf /boot/kernel.elf
FINISH_ESP "$IMG_DIR/v479_kernel_only.img"
run_case alternate_esp "Kernel: loaded from alternate ESP" "All Tests Passed" "kernel image not found" \
    -drive format=raw,file="$IMG_DIR/v479_loader_only.img" \
    -drive format=raw,file="$IMG_DIR/v479_kernel_only.img"

# ---------------- case 3: kernel at volume root ---------------------------
NEW_ESP "$IMG_DIR/v479_root.img"
ESP_MKDIR /EFI /EFI/BOOT
ESP_PUT build/BOOTX64.EFI /EFI/BOOT/BOOTX64.EFI
ESP_PUT build/kernel.elf /kernel.elf
FINISH_ESP "$IMG_DIR/v479_root.img"
run_case root_path "Kernel: loaded from own ESP" "All Tests Passed" "kernel image not found" \
    -drive format=raw,file="$IMG_DIR/v479_root.img"

# ---------------- case 4: loader-relative directory -----------------------
NEW_ESP "$IMG_DIR/v479_relative.img"
ESP_MKDIR /EFI /EFI/BOOT
ESP_PUT build/BOOTX64.EFI /EFI/BOOT/BOOTX64.EFI
ESP_PUT build/kernel.elf /EFI/BOOT/kernel.elf
FINISH_ESP "$IMG_DIR/v479_relative.img"
run_case loader_relative "Kernel: loaded from own ESP" "All Tests Passed" "kernel image not found" \
    -drive format=raw,file="$IMG_DIR/v479_relative.img"

# ---------------- case 5: no kernel anywhere -> honest refusal ------------
NEW_ESP "$IMG_DIR/v479_other.img"
ESP_MKDIR /EFI /EFI/BOOT
printf 'not a kernel\n' > /tmp/v479_readme.txt
ESP_PUT /tmp/v479_readme.txt /EFI/BOOT/readme.txt
FINISH_ESP "$IMG_DIR/v479_other.img"
run_case missing_kernel "kernel image not found on any SimpleFileSystem volume" "" "All Tests Passed" \
    -drive format=raw,file="$IMG_DIR/v479_loader_only.img" \
    -drive format=raw,file="$IMG_DIR/v479_other.img"

echo "=================================================="
echo "v4.7.9 loader fallback: $PASS passed, $FAIL failed"
if [ "$FAIL" -ne 0 ]; then
    echo "RESULT: FAIL ($FAIL case(s) failed; logs under scripts/logs/v479_*.log)"
    exit 1
fi
echo "RESULT: PASS (multi-ESP, multi-path and honest-failure cases)"
exit 0
