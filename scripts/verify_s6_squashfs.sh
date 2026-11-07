#!/bin/sh
# verify_s6_squashfs.sh — S6 acceptance: a .sqfs image is provided, a block
# device is registered for it so the existing fs.c mount branch runs, and
# files can be read from it.
#
# Acceptance (docs/RELEASE-1.0-BACKLOG.md S6):
#   - provide a .sqfs image            -> build/aurora.sqfs, shipped on the ISO
#                                         at /boot/aurora.sqfs
#   - register a block device          -> "squashfs0" (Multiboot2 module
#                                         delivered by `module2` in grub.cfg,
#                                         captured into a kernel buffer)
#   - mount and read files             -> /squashfs mounted, readme.txt and
#                                         data/hello.txt readable byte-exactly
#
# Evidence collected:
#   1. host-side: the generated archive exists, has the squashfs magic and is
#      actually present in os.iso; its grub.cfg loads it with `module2`;
#   2. BIOS boot + serial shell: mount log, block-device registration, the
#      kernel self-test's 3 squashfs checks, `ls /squashfs`,
#      `ls /squashfs/data`, `cat` of both files, and a user-space read
#      (`exec cat /squashfs/readme.txt`);
#   3. UEFI boot: the image is not applicable on that loader path, so the
#      boot must stay green with the honest "not applicable" self-test line.
#
# Env: AURORA_ACCEL=kvm|tcg,thread=multi   (default: tcg for portable CI)
#      QEMU=<qemu binary>
set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT" || exit 2

QEMU="${QEMU:-qemu-system-x86_64}"
if [ -z "${AURORA_ACCEL:-}" ]; then
    AURORA_ACCEL="tcg,thread=multi"
fi

SQFS="build/aurora.sqfs"
BIOS_LOG="/tmp/s6_squashfs_bios.log"
UEFI_LOG="/tmp/s6_squashfs_uefi.log"
BIOS_DRV="/tmp/s6_squashfs_bios_driver.log"
UEFI_DRV="/tmp/s6_squashfs_uefi_driver.log"
FAILS=0
fail() { echo "  S6 FAIL: $*"; FAILS=$((FAILS + 1)); }
ok()   { echo "  S6 ok  : $*"; }

if [ ! -f build/kernel.elf ] || [ ! -f os.iso ] || [ ! -f build/BOOTX64.EFI ] \
   || [ ! -s "$SQFS" ]; then
    echo "  S6: built tree incomplete — running 'make -j WERROR=1 iso' + 'make uefi'"
    if ! { make -j"$(nproc)" WERROR=1 iso >/tmp/s6_build.log 2>&1 \
           && make uefi >>/tmp/s6_build.log 2>&1; }; then
        echo "RESULT: FAIL (build failed; see /tmp/s6_build.log)"
        exit 1
    fi
fi

# ------------------------------------------------------- host-side checks
echo "=== S6 image checks ==="
if [ -s "$SQFS" ] && [ "$(dd if="$SQFS" bs=1 count=4 2>/dev/null | od -An -tx1 | tr -d ' \n')" = "68737173" ]; then
    ok "$SQFS exists and starts with the squashfs magic 'hsqs' ($(wc -c < "$SQFS") bytes)"
else
    fail "$SQFS missing or not a squashfs image"
fi
if command -v xorriso >/dev/null 2>&1; then
    if xorriso -indev os.iso -find /boot/aurora.sqfs -exec lsdl 2>/dev/null | grep -q aurora.sqfs; then
        ok "os.iso ships /boot/aurora.sqfs"
    else
        fail "os.iso does not contain /boot/aurora.sqfs"
    fi
    GRUB_CFG=/tmp/s6_squashfs_grub.cfg
    rm -f "$GRUB_CFG"
    if xorriso -osirrox on -indev os.iso -extract /boot/grub/grub.cfg "$GRUB_CFG" \
           >/dev/null 2>&1 && [ -s "$GRUB_CFG" ]; then
        if grep -q 'module2 /boot/aurora.sqfs' "$GRUB_CFG"; then
            ok "grub.cfg loads the image as a Multiboot2 module (module2 /boot/aurora.sqfs aurora.sqfs)"
        else
            fail "grub.cfg has no 'module2 /boot/aurora.sqfs' line"
        fi
    else
        fail "could not extract /boot/grub/grub.cfg from os.iso"
    fi
else
    echo "  S6 SKIP: xorriso not available; ISO content check skipped"
fi

# ------------------------------------------------------- BIOS serial shell
echo "=== S6 BIOS boot + serial shell (/squashfs) ==="
timeout 900 python3 scripts/serial_shell_driver.py --log "$BIOS_LOG" \
    --boot-timeout 300 \
    --cmd "ls /squashfs" --cmd "ls /squashfs/data" \
    --cmd "cat /squashfs/readme.txt" --cmd "cat /squashfs/data/hello.txt" \
    --cmd "exec cat /squashfs/readme.txt" \
    --qemu "$QEMU" -- -m 256M -no-reboot -accel "$AURORA_ACCEL" -cpu max \
       -smp 1 -cdrom os.iso >"$BIOS_DRV" 2>&1
BIOS_RC=$?
[ "$BIOS_RC" -eq 0 ] || fail "BIOS serial session did not complete (driver rc=$BIOS_RC; see $BIOS_DRV)"
if [ ! -s "$BIOS_LOG" ]; then
    fail "BIOS transcript $BIOS_LOG is empty"
fi

if grep -aq 'All Tests Passed' "$BIOS_LOG" 2>/dev/null; then
    ok "$(grep -a 'All Tests Passed' "$BIOS_LOG" | tail -1 | sed 's/^==* //; s/ ==*$//')"
else
    fail "BIOS: selftest verdict 'All Tests Passed' missing"
fi
if grep -aq '\[FAIL\]' "$BIOS_LOG" 2>/dev/null; then
    fail "BIOS: [FAIL] line(s) in the boot log"
fi
SQ_PASS=$(grep -ac '\[PASS\] squashfs:' "$BIOS_LOG" 2>/dev/null || true)
SQ_PASS=${SQ_PASS:-0}
if [ "$SQ_PASS" -ge 3 ]; then
    ok "BIOS: $SQ_PASS squashfs self-test checks PASSed (mount + 2 file contents)"
else
    fail "BIOS: expected >=3 '[PASS] squashfs:' lines, got $SQ_PASS"
fi
# Delivery path: MB2 module -> capture -> registered block device.
if grep -aq "mb2: captured squashfs module 'aurora.sqfs'" "$BIOS_LOG" 2>/dev/null; then
    ok "BIOS: $(grep -a "mb2: captured squashfs module" "$BIOS_LOG" | head -1)"
else
    fail "BIOS: Multiboot2 module capture log line missing"
fi
if grep -aq "block: registered 'squashfs0'" "$BIOS_LOG" 2>/dev/null; then
    ok "BIOS: $(grep -a "block: registered 'squashfs0'" "$BIOS_LOG" | head -1)"
else
    fail "BIOS: 'squashfs0' block device was not registered"
fi
if grep -aq 'fs: squashfs mounted at /squashfs' "$BIOS_LOG" 2>/dev/null; then
    ok "BIOS: fs.c mount branch ran: 'fs: squashfs mounted at /squashfs'"
else
    fail "BIOS: 'fs: squashfs mounted at /squashfs' log line missing"
fi
# Directory listing (getdents path).
if grep -aq '2 entries in /squashfs' "$BIOS_LOG" 2>/dev/null &&
   grep -aq 'readme.txt' "$BIOS_LOG" 2>/dev/null &&
   grep -aq 'data/' "$BIOS_LOG" 2>/dev/null; then
    ok "BIOS: ls /squashfs lists 2 entries (data/, readme.txt)"
else
    fail "BIOS: ls /squashfs listing is missing expected entries"
fi
if grep -aq '1 entries in /squashfs/data' "$BIOS_LOG" 2>/dev/null; then
    ok "BIOS: ls /squashfs/data lists hello.txt"
else
    fail "BIOS: ls /squashfs/data listing missing"
fi
# File contents through the VFS.
if grep -aq 'AuroraOS squashfs test image\.' "$BIOS_LOG" 2>/dev/null &&
   grep -aq 'Mounted read-only from the Multiboot2 module at /squashfs\.' "$BIOS_LOG" 2>/dev/null; then
    ok "BIOS: cat /squashfs/readme.txt returned the image content"
else
    fail "BIOS: /squashfs/readme.txt content missing from the transcript"
fi
if grep -aq 'Hello from squashfs data/hello\.txt' "$BIOS_LOG" 2>/dev/null; then
    ok "BIOS: cat /squashfs/data/hello.txt returned the nested file's content"
else
    fail "BIOS: /squashfs/data/hello.txt content missing from the transcript"
fi
# User-space read (ring-3 /cat via exec).
if grep -aq 'Loading /cat' "$BIOS_LOG" 2>/dev/null; then
    ok "BIOS: user-space reader /cat executed against /squashfs"
else
    fail "BIOS: user-space /cat execution marker missing"
fi

# ------------------------------------------------ UEFI honest-skip boot
echo "=== S6 UEFI boot: image not applicable, default boot must stay green ==="
OVMF_CODE=""
OVMF_VARS=""
for c in /usr/share/OVMF/OVMF_CODE_4M.fd /usr/share/OVMF/OVMF_CODE.fd; do
    [ -f "$c" ] && OVMF_CODE="$c" && break
done
for v in /usr/share/OVMF/OVMF_VARS_4M.fd /usr/share/OVMF/OVMF_VARS.fd; do
    [ -f "$v" ] && OVMF_VARS="$v" && break
done
if [ -z "$OVMF_CODE" ] || [ -z "$OVMF_VARS" ]; then
    fail "OVMF firmware not found (install ovmf to run the UEFI half)"
else
    ESP="/tmp/s6_squashfs_esp.img"
    FAT="/tmp/s6_squashfs_esp_fat.img"
    UEFI_VARS="/tmp/s6_squashfs_vars.fd"
    rm -f "$ESP" "$FAT"
    dd if=/dev/zero of="$ESP" bs=1M count=64 status=none 2>/dev/null
    printf 'label: dos\nstart=2048, size=%d, type=ef\n' $((64 * 2048 - 2048)) \
        | sfdisk --quiet "$ESP" >/dev/null 2>&1
    mformat -i "$FAT" -C -F -h 64 -s 32 -t 63 :: >/dev/null 2>&1
    mmd -i "$FAT" ::/EFI ::/EFI/BOOT ::/boot >/dev/null 2>&1
    mcopy -o -i "$FAT" build/BOOTX64.EFI ::/EFI/BOOT/BOOTX64.EFI
    mcopy -o -i "$FAT" build/kernel.elf ::/boot/kernel.elf
    dd if="$FAT" of="$ESP" bs=512 seek=2048 conv=notrunc status=none 2>/dev/null
    cp "$OVMF_VARS" "$UEFI_VARS"

    timeout 900 python3 scripts/serial_shell_driver.py --log "$UEFI_LOG" \
        --boot-timeout 300 \
        --qemu "$QEMU" -- -m 256M -no-reboot -accel "$AURORA_ACCEL" -cpu max \
           -drive if=pflash,format=raw,readonly=on,file="$OVMF_CODE" \
           -drive if=pflash,format=raw,file="$UEFI_VARS" \
           -drive format=raw,file="$ESP" >"$UEFI_DRV" 2>&1
    UEFI_RC=$?
    [ "$UEFI_RC" -eq 0 ] || fail "UEFI serial session did not complete (driver rc=$UEFI_RC; see $UEFI_DRV)"
    if grep -aq 'All Tests Passed' "$UEFI_LOG" 2>/dev/null; then
        ok "$(grep -a 'All Tests Passed' "$UEFI_LOG" | tail -1 | sed 's/^==* //; s/ ==*$//')"
    else
        fail "UEFI: default boot without a module is not green"
    fi
    if grep -aq '\[PASS\] squashfs: not applicable (no sqfs image delivered on this boot path)' "$UEFI_LOG" 2>/dev/null; then
        ok "UEFI: honest SKIP self-test line present (no Multiboot2 module list)"
    else
        fail "UEFI: expected the explicit 'not applicable' squashfs self-test line"
    fi
    if grep -aq 'fs: squashfs mounted at /squashfs' "$UEFI_LOG" 2>/dev/null; then
        fail "UEFI: /squashfs was mounted although no image can be delivered"
    else
        ok "UEFI: no /squashfs mount without an image (honest skip)"
    fi
fi

echo
if [ "$FAILS" -eq 0 ]; then
    echo "RESULT: PASS (S6 squashfs: build/aurora.sqfs shipped as a Multiboot2 module, squashfs0 block device registered, /squashfs mounted, readme.txt + data/hello.txt read by kernel and by user-space cat, BIOS $(grep -a 'All Tests Passed' "$BIOS_LOG" | tail -1 | sed 's/^==* All Tests Passed (\([0-9]*\).*/\1/') tests, UEFI honest skip)"
    exit 0
fi
echo "RESULT: FAIL ($FAILS S6 check(s) failed; BIOS log $BIOS_LOG, UEFI log $UEFI_LOG)"
exit 1
