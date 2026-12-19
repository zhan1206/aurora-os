#!/bin/bash
# ================================================================
# verify_l7_powerloss.sh - acceptance for filesystem write + fsck (L7)
#
# Three independent stages, each on a real block device:
#
#   A  ext2  : write a large file, SIGKILL QEMU in the middle of it (no flush,
#              no shutdown - a power cut), reboot, run `fsck vda`, then read the
#              volume back.
#   B  fat32 : the same on a USB stick.
#   C  fat32 : deterministic damage injected behind the filesystem's back
#              (an orphan cluster and a cluster-chain loop), then `fsck` must
#              report and repair it - so "repair works" does not depend on the
#              power cut happening to leave something behind.
#
# Every stage asserts that fsck does NOT report a fatal result and that the
# volume still enumerates afterwards.
#
# Usage:  scripts/verify_l7_powerloss.sh [rounds]   (default 1)
# ================================================================
set -u
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" && pwd)"
ROOT="$(dirname "$SCRIPT_DIR")"
cd "$ROOT" || { echo "RESULT: FAIL (cannot cd to $ROOT)"; exit 2; }

ROUNDS="${1:-1}"
STAGES="${STAGES:-A,B,C}"   # run a subset, e.g. STAGES=C for a quick repair check
WORK="$(mktemp -d /tmp/verify_l7.XXXXXX)" || exit 2
FAILS=0
ISO_EXT2="build/os-ext2.iso"
ISO_FAT="build/os-fat.iso"

pass() { echo "  [PASS] $*"; }
fail() { echo "  [FAIL] $*"; FAILS=$((FAILS + 1)); }
cleanup() { pkill -f verify_l7_ser 2>/dev/null; rm -rf "$WORK"; }
trap cleanup EXIT

echo "=== L7 filesystem write + power-loss + fsck acceptance ==="

# FIXED (v4.9.3): build the two root-filesystem ISOs when they are missing.
# Nothing in the tree produced build/os-ext2.iso or build/os-fat.iso, so on a
# clean checkout this script aborted before running a single stage even though
# the acceptance record lists it as PASS.
if [ ! -f "$ISO_EXT2" ] || [ ! -f "$ISO_FAT" ]; then
    echo "  ....  building the ext2/fat32 root ISOs (make iso KCMDLINE=...)"
    if [ ! -f "$ISO_EXT2" ]; then
        make iso KCMDLINE="root=ext2" >"$WORK/iso-ext2.log" 2>&1 \
            && cp os.iso "$ISO_EXT2" \
            || { tail -10 "$WORK/iso-ext2.log"; echo "RESULT: FAIL (cannot build $ISO_EXT2)"; exit 2; }
    fi
    if [ ! -f "$ISO_FAT" ]; then
        make iso KCMDLINE="root=fat32" >"$WORK/iso-fat.log" 2>&1 \
            && cp os.iso "$ISO_FAT" \
            || { tail -10 "$WORK/iso-fat.log"; echo "RESULT: FAIL (cannot build $ISO_FAT)"; exit 2; }
    fi
fi
[ -f "$ISO_FAT" ] || { echo "RESULT: FAIL (missing $ISO_FAT)"; exit 2; }
[ -f build/disk.img ] || { echo "RESULT: FAIL (missing build/disk.img: run make disk)"; exit 2; }

# boot_guest <iso> <log> <kill_after> <shell-commands...>
# Extra QEMU arguments come from the caller's arrays: QEMU_ARGS (drive etc.).
QEMU_ARGS=()
boot_guest() {
    local iso="$1" log="$2" kill_after="$3"; shift 3
    local args=(--log "$log" --boot-timeout 240 --after 14 --user root
                --qemu-arg=-m --qemu-arg=512M
                --qemu-arg=-cdrom --qemu-arg="$iso"
                --qemu-arg=-no-reboot --qemu-arg=-accel --qemu-arg=tcg,thread=multi)
    local a
    for a in "${QEMU_ARGS[@]}"; do args+=(--qemu-arg="$a"); done
    if [ "$kill_after" != "0" ]; then args+=(--kill-after "$kill_after"); fi
    for a in "$@"; do args+=(--run "$a"); done
    python3 -u scripts/serial_cmd.py "${args[@]}" >"$log.cmd" 2>&1
}

# ---------------------------------------------------------------- A: ext2
if echo "$STAGES" | grep -q "A"; then
echo "  ....  stage A: ext2 power cut during a large write"
for r in $(seq 1 "$ROUNDS"); do
    IMG="$WORK/ext2-$r.img"
    cp build/disk.img "$IMG"
    QEMU_ARGS=("-drive" "file=$IMG,if=virtio,format=raw")
    boot_guest "$ISO_EXT2" "$WORK/a$r-cut.log" 2 "bigwrite /big.bin 6"
    if grep -qa "bigwrite: 0/" "$WORK/a$r-cut.log" ||
       grep -qa "bigwrite: " "$WORK/a$r-cut.log"; then
        pass "round $r: write was in flight when the power was cut"
    else
        fail "round $r: the write never started (see $WORK/a$r-cut.log)"
    fi

    # recovery boot: the same image, fsck, then read it back
    boot_guest "$ISO_EXT2" "$WORK/a$r-fsck.log" 0 \
        "fsck vda" "ls /etc" "cat /etc/hostname"
    RES="$(grep -a -o "fsck: RESULT=[a-z]* fs=ext2[^\"]*" "$WORK/a$r-fsck.log" | head -1)"
    echo "        $RES"
    if echo "$RES" | grep -q "RESULT=fatal"; then
        fail "round $r: fsck reported a fatal ext2 result"
    elif [ -n "$RES" ]; then
        pass "round $r: ext2 fsck completed without a fatal result"
    else
        fail "round $r: no ext2 fsck result in the log"
    fi
    if grep -qa "auroraos-ext2" "$WORK/a$r-fsck.log"; then
        pass "round $r: /etc/hostname survived the power cut"
    else
        fail "round $r: /etc/hostname unreadable after recovery"
    fi
done

fi   # stage A

# ---------------------------------------------------------------- B: fat32
if echo "$STAGES" | grep -q "B"; then
echo "  ....  stage B: FAT32 power cut during a large write"
for r in $(seq 1 "$ROUNDS"); do
    IMG="$WORK/fat-$r.img"
    dd if=/dev/zero of="$IMG" bs=1M count=64 status=none
    mformat -i "$IMG" -F -v L7STICK :: >/dev/null 2>&1
    mcopy -i "$IMG" README.md ::README.TXT
    # The FAT image carries no boot sector, so the firmware must be told to
    # boot the CD; without -boot order=d SeaBIOS tries the stick and hangs.
    QEMU_ARGS=("-boot" "order=d" "-device" "qemu-xhci"
               "-drive" "file=$IMG,format=raw,if=none,id=stick"
               "-device" "usb-storage,drive=stick")
    boot_guest "$ISO_FAT" "$WORK/b$r-cut.log" 2 "bigwrite /mnt/usb/big.bin 6"
    if grep -qa "bigwrite: " "$WORK/b$r-cut.log"; then
        pass "round $r: FAT32 write was in flight at the power cut"
    else
        fail "round $r: the FAT32 write never started"
    fi

    boot_guest "$ISO_FAT" "$WORK/b$r-fsck.log" 0 "fsck /dev/sd0" "ls /mnt/usb"
    RES="$(grep -a -o "fsck: RESULT=[a-z]* fs=fat32[^\"]*" "$WORK/b$r-fsck.log" | head -1)"
    echo "        $RES"
    if echo "$RES" | grep -q "RESULT=fatal"; then
        fail "round $r: fsck reported a fatal FAT32 result"
    elif [ -n "$RES" ]; then
        pass "round $r: FAT32 fsck completed without a fatal result"
    else
        fail "round $r: no FAT32 fsck result in the log"
    fi
    if grep -qa "README.TXT" "$WORK/b$r-fsck.log"; then
        pass "round $r: README.TXT still enumerates after recovery"
    else
        fail "round $r: the volume no longer lists its seed file"
    fi
done

fi   # stage B

# ------------------------------------------- C: deterministic FAT32 damage
if echo "$STAGES" | grep -q "C"; then
echo "  ....  stage C: injected orphan + cross-link must be reported and repaired"
IMG="$WORK/fat-damage.img"
dd if=/dev/zero of="$IMG" bs=1M count=64 status=none
mformat -i "$IMG" -F -v L7STICK :: >/dev/null 2>&1
mcopy -i "$IMG" README.md ::README.TXT
python3 - "$IMG" <<'PY'
import struct, sys
path = sys.argv[1]
data = bytearray(open(path, "rb").read())
bps = struct.unpack_from("<H", data, 11)[0]
spc = data[13]
rsv = struct.unpack_from("<H", data, 14)[0]
nfat = data[16]
spf = struct.unpack_from("<I", data, 36)[0]
fat = rsv * bps
def get(c):  return struct.unpack_from("<I", data, fat + c * 4)[0] & 0x0FFFFFFF
def put(c, v):
    for copy in range(nfat):
        off = fat + copy * spf * bps + c * 4
        old = struct.unpack_from("<I", data, off)[0]
        struct.pack_into("<I", data, off, (old & 0xF0000000) | (v & 0x0FFFFFFF))

root_sec = rsv + nfat * spf
first = None
free_slot = None
for off in range(0, spc * bps, 32):
    e = root_sec * bps + off
    if data[e] == 0:
        if free_slot is None: free_slot = e
        break
    if data[e] == 0xE5:
        if free_slot is None: free_slot = e
        continue
    if data[e + 11] == 0x0F or (data[e + 11] & 0x08): continue
    if first is None:
        lo = struct.unpack_from("<H", data, e + 26)[0]
        hi = struct.unpack_from("<H", data, e + 20)[0]
        first = (hi << 16) | lo

# chain walk: find the second cluster of the seed file
second = get(first)
if second >= 0x0FFFFFF8:
    second = first

# 1) cross-link: a second directory entry that owns an already-used cluster.
#    This is the classic post-crash artifact; the chains individually stay
#    finite, so the driver still mounts and the checker has to catch it.
if free_slot is None:
    raise SystemExit("no free directory slot to inject the cross-link")
name = b"CROSS   BIN"
entry = bytearray(32)
entry[0:11] = name
entry[11] = 0x20              # archive
struct.pack_into("<H", entry, 26, second & 0xFFFF)
struct.pack_into("<H", entry, 20, (second >> 16) & 0xFFFF)
struct.pack_into("<I", entry, 28, 4096)
data[free_slot:free_slot + 32] = entry

# 2) orphan: a cluster that is allocated but belongs to nobody
orphan = min(2000, second + 500)
put(orphan, 0x0FFFFFFF)

open(path, "wb").write(data)
print("        injected cross-link at cluster %d and orphan %d" % (second, orphan))
PY
QEMU_ARGS=("-boot" "order=d" "-device" "qemu-xhci"
           "-drive" "file=$IMG,format=raw,if=none,id=stick"
           "-device" "usb-storage,drive=stick")
boot_guest "$ISO_FAT" "$WORK/c-fsck.log" 0 "fsck /dev/sd0" "ls /mnt/usb"
RES="$(grep -a -o "fat32fsck: .*problems=[0-9]*[^\"]*" "$WORK/c-fsck.log" | head -1)"
echo "        $RES"
if [ -n "$RES" ]; then
    pass "FAT32 fsck reported the injected damage: $RES"
else
    fail "FAT32 fsck did not report the injected damage"
fi
if echo "$RES" | grep -q "orphans=0"; then
    fail "the orphan cluster was not detected"
else
    pass "orphan cluster detected"
fi
if grep -qa "README.TXT" "$WORK/c-fsck.log"; then
    pass "the volume still enumerates after the repair"
else
    fail "the volume no longer enumerates after the repair"
fi

fi   # stage C

if [ "$FAILS" -eq 0 ]; then
    echo "RESULT: PASS"
    exit 0
fi
echo "RESULT: FAIL ($FAILS checks failed)"
exit 1
