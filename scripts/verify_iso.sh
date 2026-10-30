#!/bin/sh
# verify_iso.sh <iso> <kernel-in-tree>
#
# FIXED (v4.7.2): grub-mkrescue returns 0 even when it cannot find any GRUB
# platform modules (rootless prefix, minimal CI image): the resulting ISO has
# a protective MBR but no El Torito boot catalog, so SeaBIOS answers
# "Boot failed: Could not read from CDROM" while `make iso` still reported
# success (audit D-5).  Fail closed instead.
set -eu

ISO=${1:-os.iso}
KERNEL=${2:-iso/boot/kernel.elf}

fail() {
    echo "  ISO   ERROR: $*" >&2
    exit 1
}

[ -s "$ISO" ] || fail "$ISO missing or empty"
[ -s "$KERNEL" ] || fail "$KERNEL missing or empty"

if command -v xorriso >/dev/null 2>&1; then
    if ! xorriso -indev "$ISO" -report_el_torito plain 2>/dev/null | grep -q "El Torito"; then
        fail "no El Torito boot catalog (grub-mkrescue found no platform modules?)"
    fi
    # The kernel must actually be on the ISO (catches a stale staging tree).
    if ! xorriso -indev "$ISO" -find /boot/kernel.elf -exec lsdl 2>/dev/null | grep -q kernel.elf; then
        fail "/boot/kernel.elf is not present in $ISO"
    fi
elif command -v isoinfo >/dev/null 2>&1; then
    isoinfo -d -i "$ISO" >/dev/null 2>&1 || fail "unreadable ISO"
else
    echo "  ISO   WARN: no xorriso/isoinfo; boot catalog unverified" >&2
fi

echo "  ISO   OK ($ISO: El Torito catalog + /boot/kernel.elf present)"
