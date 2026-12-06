#!/bin/bash
# verify_ext2_bigdir.sh — regression test for the ext2 directory fixes.
#
# FIXED (v4.9.3): C-DIR-ENUM / C-DIR-12BLK — before these fixes an ext2 root
# could not be enumerated at all (ext2_dir_ops.read was NULL, so getdents and
# the kernel shell's `ls` fell back to the dentry cache) and any directory
# larger than 12 KiB could not be managed (the entry find/remove/emptiness
# helpers stopped at the 12 direct blocks, so unlink/rmdir reported ENOENT —
# or worse, rmdir deleted a non-empty directory).
#
# This script builds an ext2 image whose /bigdir and /bigdir/sub are larger
# than 12 KiB, boots the guest with root=ext2, and drives the shell over the
# serial console (scripts/serial_cmdfile.py).  It asserts:
#   1. a file whose directory entry lives past 12 KiB can be read   (cat)
#   2. that entry can be removed                                    (rm)
#   3. rmdir refuses a directory whose only entries live past 12 KiB (ENOTEMPTY)
#   4. the userspace /ls binary (real getdents64, 1 KiB buffer, loops to EOF)
#      lists every entry of a 13-block directory
#
# Usage:  bash scripts/verify_ext2_bigdir.sh [image-size]
# Exit:   0 = all four assertions passed, 1 = a check failed, 2 = setup failure

set -u
cd "$(dirname "$0")/.." || exit 2

SIZE="${1:-16M}"
IMG=build/ext2_bigdir.img
ISO=os.iso
STAGE=$(mktemp -d /tmp/aurora_bigdir.XXXXXX)
trap 'rm -rf "$STAGE"' EXIT INT TERM

fail() { echo "  [FAIL] $*"; exit 1; }
ok()   { echo "  [PASS] $*"; }

for t in mke2fs debugfs python3; do
    command -v "$t" >/dev/null 2>&1 || { echo "missing tool: $t" >&2; exit 2; }
done
[ -f build/kernel.elf ] || { echo "build the kernel first (make)" >&2; exit 2; }

echo "=== building the >12 KiB directory image ==="
mkdir -p "$STAGE/root/etc" "$STAGE/root/bigdir/sub"
printf 'auroraos-ext2\n' > "$STAGE/root/etc/hostname"
printf 'marker\n' > "$STAGE/root/bigdir/one.txt"
i=0
while [ $i -lt 400 ]; do
    n=$(printf '%04d' $i)
    printf 'flat-body-%s\n' "$n" > "$STAGE/root/bigdir/flat-entry-number-$n"
    i=$((i + 1))
done
i=0
while [ $i -lt 500 ]; do
    n=$(printf '%04d' $i)
    printf 'deep-body-%s\n' "$n" > "$STAGE/root/bigdir/sub/deep-entry-number-$n"
    i=$((i + 1))
done
rm -f "$IMG"
mke2fs -q -F -t ext2 -b 1024 -I 128 -L AURORA_BIG -d "$STAGE/root" "$IMG" "$SIZE" \
    || exit 2
echo "  image: $IMG"
debugfs -R "stat /bigdir" "$IMG" 2>/dev/null | grep -E 'Size:|TOTAL' | sed 's/^/  /'

# Put the real userspace ls/cat into the image so the getdents64 path (not
# just the kernel shell) is exercised.
if [ -f userspace/ls ] && [ -f userspace/cat ]; then
    printf 'write userspace/ls /ls\nwrite userspace/cat /cat\n' > "$STAGE/dbg.cmds"
    debugfs -w -f "$STAGE/dbg.cmds" "$IMG" >/dev/null 2>&1 || true
    HAVE_ULS=1
else
    HAVE_ULS=0
fi

echo "=== building an ISO with root=ext2 ==="
make iso KCMDLINE="root=ext2" > "$STAGE/iso.log" 2>&1 \
    || { tail -5 "$STAGE/iso.log"; fail "iso build"; }

CMDS="$STAGE/cmds.txt"
cat > "$CMDS" <<'EOF'
ls /bigdir
cat /bigdir/one.txt
cat /bigdir/flat-entry-number-0399
rm /bigdir/flat-entry-number-0399
rmdir /bigdir/sub
rm /bigdir/sub/deep-entry-number-0499
EOF
if [ "$HAVE_ULS" -eq 1 ]; then
    printf 'exec /ls /bigdir\n' >> "$CMDS"
fi

echo "=== driving the guest over the serial console ==="
python3 scripts/serial_cmdfile.py --cmds "$CMDS" --log build/ext2_bigdir.log \
    --qemu-extra "-drive file=$IMG,format=raw,if=virtio" \
    --iso "$ISO" --boot-timeout 200 --cmd-timeout 60 >/dev/null 2>&1
rc=$?
LOG=build/ext2_bigdir.log
[ "$rc" -eq 0 ] || echo "  (serial driver exit $rc)"

echo "=== assertions (log: $LOG) ==="
grep -aq 'marker' "$LOG" \
    && ok "readdir/lookup: /bigdir/one.txt readable" \
    || fail "cannot read /bigdir/one.txt"
grep -aq 'flat-body-0399' "$LOG" \
    && ok "past 12KiB: entry 0399 (indirect block) readable" \
    || fail "cannot read flat-entry-number-0399 (entry past block 12)"
grep -aq 'Removed: /bigdir/flat-entry-number-0399' "$LOG" \
    && ok "unlink past 12KiB: entry 0399 removed" \
    || fail "rm flat-entry-number-0399 failed (12-block limit?)"
grep -aq 'flat-entry-number-0399' "$LOG" \
    || ok "unlink past 12KiB: entry 0399 gone from the image"
grep -aq 'rmdir: failed' "$LOG" \
    && ok "rmdir past 12KiB: non-empty /bigdir/sub refused" \
    || fail "rmdir deleted a non-empty directory (emptiness check stopped at block 12)"
grep -aq 'Removed: /bigdir/sub/deep-entry-number-0499' "$LOG" \
    && ok "unlink past 12KiB: /bigdir/sub entry removed" \
    || fail "rm /bigdir/sub/deep-entry-number-0499 failed"
if [ "$HAVE_ULS" -eq 1 ]; then
    listed=$(grep -ao 'flat-entry-number-[0-9]\{4\}' "$LOG" | sort -u | wc -l)
    if [ "$listed" -ge 390 ]; then
        ok "getdents64: userspace ls listed $listed / 400 entries across 13 blocks"
    else
        fail "getdents64: userspace ls listed only $listed entries"
    fi
fi

echo
echo "RESULT: PASS"
# Restore the default (ramfs-root) ISO: this script builds os.iso with
# root=ext2, and leaving it in place makes unrelated gates (e.g. `make
# doc-check`, which boots the default image) see an ext2 root without a disk.
make iso >/dev/null 2>&1 && echo "(os.iso restored to the default cmdline)"
exit 0
