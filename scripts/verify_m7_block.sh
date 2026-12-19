#!/bin/bash
# ================================================================
# verify_m7_block.sh - acceptance for M7 (virtio-blk + NVMe write paths)
#
# For each controller:
#   1. attach a blank scratch disk
#   2. `blktest <dev>` writes a deterministic 4 KiB pattern to two scratch
#      sector ranges, reads it back through the driver and compares CRCs
#   3. reboot with the same image and `blkverify <dev>` re-reads the pattern,
#      proving the write reached the medium (not a RAM buffer)
#
# Usage: scripts/verify_m7_block.sh [kvm|tcg]
# Exit:  0 only when every criterion passed; prints RESULT: PASS/FAIL.
# ================================================================
set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" && pwd)"
ROOT="$(dirname "$SCRIPT_DIR")"
cd "$ROOT" || { echo "RESULT: FAIL (cannot cd to $ROOT)"; exit 2; }

ACCEL="${1:-${AURORA_ACCEL:-kvm}}"
case "$ACCEL" in
    kvm) SHELL_ACCEL="kvm" ;;
    tcg) SHELL_ACCEL="tcg,thread=multi" ;;
    *)   SHELL_ACCEL="$ACCEL" ;;
esac
TIMEOUT="${AURORA_VERIFY_TIMEOUT:-420}"
WORK="$(mktemp -d /tmp/verify_m7.XXXXXX)" || exit 2
FAILS=0

fail() { echo "  [FAIL] $*"; FAILS=$((FAILS + 1)); }
pass() { echo "  [PASS] $*"; }
info() { echo "  ....  $*"; }
cleanup() { rm -rf "$WORK"; }
trap cleanup EXIT

run_shell() {   # run_shell <log> <cmd> <extra qemu args...>
    local log="$1"; local cmd="$2"; shift 2
    python3 scripts/interactive_shell_test.py --user root \
        --accel "$SHELL_ACCEL" --boot-timeout "$TIMEOUT" --total-timeout "$TIMEOUT" \
        --cmd "$cmd" --log "$log" --raw-log "$log.raw" "$@" \
        >"$log.out" 2>&1
}

echo "=== M7 block-device acceptance (accel=$ACCEL, timeout=${TIMEOUT}s) ==="

info "building kernel + ISO"
make -j1 WERROR=1 >"$WORK/build.log" 2>&1 || {
    tail -20 "$WORK/build.log"; echo "RESULT: FAIL (build)"; exit 1
}
make iso >"$WORK/iso.log" 2>&1 || {
    tail -10 "$WORK/iso.log"; echo "RESULT: FAIL (iso)"; exit 1
}

# ------------------------------------------------------------- virtio-blk
VDA="$WORK/virtio.img"
dd if=/dev/zero of="$VDA" bs=1M count=16 status=none
info "virtio-blk: blktest on a blank 16 MiB disk"
run_shell "$WORK/vda_write.log" "blktest vda" \
    --drive "file=$VDA,format=raw,if=virtio,cache=none"
grep -aq "blktest: vda write+readback OK" "$WORK/vda_write.log" \
    && pass "virtio-blk write+read-back" \
    || { fail "virtio-blk write+read-back"; tail -4 "$WORK/vda_write.log"; }

info "virtio-blk: reboot and verify persistence"
run_shell "$WORK/vda_read.log" "blkverify vda" \
    --drive "file=$VDA,format=raw,if=virtio,cache=none"
grep -aq "blkverify: vda persisted pattern OK" "$WORK/vda_read.log" \
    && pass "virtio-blk pattern survived reboot" \
    || { fail "virtio-blk pattern missing after reboot"; tail -4 "$WORK/vda_read.log"; }

# ------------------------------------------------------------------ NVMe
NVME="$WORK/nvme.img"
dd if=/dev/zero of="$NVME" bs=1M count=32 status=none
info "NVMe: blktest on a blank 32 MiB namespace"
run_shell "$WORK/nvme_write.log" "blktest nvme0" \
    --drive "file=$NVME,format=raw,if=none,id=nvm0" \
    --qemu-arg=-device --qemu-arg=nvme,serial=aurora01,drive=nvm0
grep -aq "blktest: nvme0 write+readback OK" "$WORK/nvme_write.log" \
    && pass "NVMe write+read-back" \
    || { fail "NVMe write+read-back"; tail -4 "$WORK/nvme_write.log"; }

info "NVMe: reboot and verify persistence"
run_shell "$WORK/nvme_read.log" "blkverify nvme0" \
    --drive "file=$NVME,format=raw,if=none,id=nvm0" \
    --qemu-arg=-device --qemu-arg=nvme,serial=aurora01,drive=nvm0
grep -aq "blkverify: nvme0 persisted pattern OK" "$WORK/nvme_read.log" \
    && pass "NVMe pattern survived reboot" \
    || { fail "NVMe pattern missing after reboot"; tail -4 "$WORK/nvme_read.log"; }

echo
if [ "$FAILS" -eq 0 ]; then
    echo "RESULT: PASS (virtio-blk + NVMe write/read-back, both persistent)"
    exit 0
fi
echo "RESULT: FAIL ($FAILS criterion(s) failed)"
exit 1
