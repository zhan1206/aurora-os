#!/bin/bash
# ================================================================
# verify_m6_fat32.sh - acceptance for M6 (FAT32 write path, 200 MiB)
#
#   1. fresh 512 MiB FAT32 volume (mformat, no host OS writes after that)
#   2. ISO built with root=fat32 -> the volume IS the root filesystem
#   3. `bigwrite /BIG.BIN 200` writes 200 MiB through VFS -> FAT32
#   4. QEMU is SIGKILLed (power loss, no unmount, no fsync)
#   5. host-side tools/fat32_check.py runs the project's own fsck:
#        BPB, both FAT copies, chains, cross-links, LFN checksums,
#        FSInfo free count, and a byte-exact 200 MiB content comparison
#   6. reboot the same image and `bigread /BIG.BIN 200` verifies it again
#      from inside the guest
#
# Exit: 0 only when every criterion passed; prints RESULT: PASS/FAIL.
# ================================================================
set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" && pwd)"
ROOT="$(dirname "$SCRIPT_DIR")"
cd "$ROOT" || { echo "RESULT: FAIL (cannot cd to $ROOT)"; exit 2; }

ACCEL="${1:-${AURORA_ACCEL:-kvm}}"
case "$ACCEL" in
    kvm) QEMU_ACCEL=(-accel kvm -cpu max);              SHELL_ACCEL="kvm" ;;
    tcg) QEMU_ACCEL=(-accel tcg,thread=multi -cpu max); SHELL_ACCEL="tcg,thread=multi" ;;
    *)   QEMU_ACCEL=(-accel "$ACCEL" -cpu max);         SHELL_ACCEL="$ACCEL" ;;
esac
TIMEOUT="${AURORA_VERIFY_TIMEOUT:-900}"
IMG="build/m6_fat32.img"
WORK="$(mktemp -d /tmp/verify_m6.XXXXXX)" || exit 2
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

echo "=== M6 FAT32 200 MiB acceptance (accel=$ACCEL, timeout=${TIMEOUT}s) ==="

info "building kernel + ISO with root=fat32"
make -j1 WERROR=1 >"$WORK/build.log" 2>&1 || {
    tail -20 "$WORK/build.log"; echo "RESULT: FAIL (build)"; exit 1
}
make iso KCMDLINE="root=fat32" >"$WORK/iso.log" 2>&1 || {
    tail -10 "$WORK/iso.log"; echo "RESULT: FAIL (iso)"; exit 1
}
grep -aq "root=fat32" iso/boot/grub/grub.cfg \
    && pass "GRUB entry carries root=fat32" \
    || fail "GRUB entry does not carry root=fat32"

info "creating a fresh 512 MiB FAT32 volume"
rm -f "$IMG"
mformat -F -C -i "$IMG" -T 1048576 -c 64 :: >"$WORK/mformat.log" 2>&1 || {
    echo "RESULT: FAIL (mformat)"; exit 1
}
[ -f "$IMG" ] && pass "volume created ($(stat -c%s "$IMG") bytes)" \
               || fail "volume not created"

# ------------------------------------------------------- write + power loss
# The guest is never shut down: the harness terminates QEMU right after the
# command returns, with no unmount and no fsync, which is the on-disk state a
# power cut would leave behind.  cache=none makes every guest write an
# O_DIRECT write to the image, so nothing is hiding in the host page cache.
info "booting and writing 200 MiB, then killing QEMU (power loss)"
python3 scripts/interactive_shell_test.py \
    --accel "$SHELL_ACCEL" --boot-timeout "$TIMEOUT" --cmd-timeout "$TIMEOUT" \
    --total-timeout "$TIMEOUT" --user root --password aurora \
    --qemu-arg=-boot --qemu-arg=order=d \
    --drive "file=$IMG,format=raw,if=virtio,cache=none" \
    --cmd "bigwrite /BIG.BIN 200" \
    --log "$WORK/write.log" --raw-log "$WORK/write_raw.log" \
    >"$WORK/write.out" 2>&1
grep -aq "bigwrite: OK bytes=209715200 blocks=3200 bad=0" "$WORK/write.log" \
    && pass "guest wrote 200 MiB through VFS -> FAT32" \
    || { fail "200 MiB write did not complete"; tail -5 "$WORK/write.log"; }

# The driver terminates QEMU; the image was never unmounted or fsynced, so
# the on-disk state is exactly what a power cut would leave behind.
info "host-side fsck + content verification (power-loss state)"
python3 tools/fat32_check.py --image "$IMG" --verify /BIG.BIN --mib 200 \
    >"$WORK/fsck.log" 2>&1
FSCK_RC=$?
cat "$WORK/fsck.log" | sed 's/^/       /'
[ "$FSCK_RC" -eq 0 ] && pass "fat32_check: no inconsistencies" \
                     || fail "fat32_check reported problems (rc=$FSCK_RC)"
grep -aq "matches the bigwrite pattern" "$WORK/fsck.log" \
    && pass "200 MiB content is byte-exact on the medium" \
    || fail "content mismatch"

# ------------------------------------------------------------- reboot read
info "rebooting the image and reading the file back inside the guest"
python3 scripts/interactive_shell_test.py \
    --accel "$SHELL_ACCEL" --boot-timeout "$TIMEOUT" --cmd-timeout "$TIMEOUT" \
    --total-timeout "$TIMEOUT" --user root --password aurora \
    --qemu-arg=-boot --qemu-arg=order=d \
    --drive "file=$IMG,format=raw,if=virtio,cache=none" \
    --cmd "bigread /BIG.BIN 200" \
    --log "$WORK/read.log" --raw-log "$WORK/read_raw.log" \
    >"$WORK/read.out" 2>&1
grep -aq "bigread: OK bytes=209715200 blocks=3200 bad=0" "$WORK/read.log" \
    && pass "after reboot the guest re-read all 200 MiB correctly" \
    || { fail "post-reboot read did not verify"; tail -5 "$WORK/read.log"; }

echo
if [ "$FAILS" -eq 0 ]; then
    echo "RESULT: PASS (M6 FAT32 200 MiB write + power-loss fsck + reboot read)"
    exit 0
fi
echo "RESULT: FAIL ($FAILS criterion(s) failed)"
exit 1
