#!/bin/sh
# verify_s9_proc_efi.sh — S9 acceptance: /proc/efi exposes the UEFI Runtime
# Services handoff state to user space.
#
# Acceptance (docs/ROADMAP.md（1.0 差距清单） S9):
#   - /proc/efi prints mode=virtual|physical|off, the runtime region count and
#     the SetVirtualAddressMap status (plus table address/revision);
#   - a user-space program can read it (`exec cat /proc/efi`);
#   - BIOS/Multiboot boot  => mode=off;
#   - UEFI boot (v3 loader handoff) => mode=virtual, regions>0, set-virtual
#     status 0x0.
#
# The script boots QEMU over a pty serial line (scripts/serial_shell_driver.py),
# logs in to the kernel shell, reads /proc/efi and greps the cleaned transcript.
# The kernel self-test runs during the same boot, so its [PASS] lines and the
# "All Tests Passed" verdict are part of the evidence too.
#
# Exit: 0 only on full acceptance evidence; prints a final RESULT: PASS/FAIL.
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

BIOS_LOG="/tmp/s9_proc_efi_bios.log"
UEFI_LOG="/tmp/s9_proc_efi_uefi.log"
BIOS_DRV="/tmp/s9_proc_efi_bios_driver.log"
UEFI_DRV="/tmp/s9_proc_efi_uefi_driver.log"
FAILS=0
fail() { echo "  S9 FAIL: $*"; FAILS=$((FAILS + 1)); }
ok()   { echo "  S9 ok  : $*"; }

if [ ! -f build/kernel.elf ] || [ ! -f os.iso ] || [ ! -f build/BOOTX64.EFI ]; then
    echo "  S9: built tree incomplete — running 'make -j WERROR=1 iso' + 'make uefi'"
    if ! { make -j"$(nproc)" WERROR=1 iso >/tmp/s9_build.log 2>&1 \
           && make uefi >>/tmp/s9_build.log 2>&1; }; then
        echo "RESULT: FAIL (build failed; see /tmp/s9_build.log)"
        exit 1
    fi
fi

# ------------------------------------------------------------------ BIOS path
echo "=== S9 BIOS boot (Multiboot2): expect mode=off ==="
timeout 900 python3 scripts/serial_shell_driver.py --log "$BIOS_LOG" \
    --boot-timeout 300 --cmd "cat /proc/efi" --cmd "exec cat /proc/efi" \
    --qemu "$QEMU" -- -m 256M -no-reboot -accel "$AURORA_ACCEL" -cpu max \
       -smp 1 -cdrom os.iso >"$BIOS_DRV" 2>&1
BIOS_RC=$?
if [ "$BIOS_RC" -ne 0 ]; then
    fail "BIOS serial session did not complete (driver rc=$BIOS_RC; see $BIOS_DRV)"
fi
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
PROC_EFI_PASS=$(grep -ac '\[PASS\] proc-efi:' "$BIOS_LOG" 2>/dev/null || true)
PROC_EFI_PASS=${PROC_EFI_PASS:-0}
if [ "$PROC_EFI_PASS" -ge 5 ]; then
    ok "BIOS: $PROC_EFI_PASS proc-efi self-test checks PASSed"
else
    fail "BIOS: expected >=5 '[PASS] proc-efi:' lines, got $PROC_EFI_PASS"
fi
grep -aq '^mode=off$' "$BIOS_LOG" 2>/dev/null \
    && ok "BIOS: cat /proc/efi reports mode=off" \
    || fail "BIOS: /proc/efi does not report mode=off"
grep -aq '^regions=0$' "$BIOS_LOG" 2>/dev/null \
    && ok "BIOS: regions=0 (no runtime regions without UEFI)" \
    || fail "BIOS: /proc/efi does not report regions=0"
grep -aq '^set_virtual=0x0$' "$BIOS_LOG" 2>/dev/null \
    && ok "BIOS: set_virtual=0x0 (no SetVirtualAddressMap call)" \
    || fail "BIOS: /proc/efi does not report set_virtual=0x0"
# Proof the userspace /cat program executed: the shell prints "Loading /cat..."
# before spawning it; the /proc/efi content right after it was read in ring 3.
grep -aq 'Loading /cat' "$BIOS_LOG" 2>/dev/null \
    && ok "BIOS: user-space reader /cat was executed (exec cat /proc/efi)" \
    || fail "BIOS: user-space /cat execution marker missing"
BIOS_MODES=$(grep -ac '^mode=off$' "$BIOS_LOG" 2>/dev/null || true)
BIOS_MODES=${BIOS_MODES:-0}
if [ "$BIOS_MODES" -ge 2 ]; then
    ok "BIOS: /proc/efi read twice (kernel cat + user-space cat)"
else
    fail "BIOS: expected two /proc/efi reads (kernel cat + exec cat), got $BIOS_MODES"
fi

# ------------------------------------------------------------------ UEFI path
echo "=== S9 UEFI boot (v3 runtime handoff): expect mode=virtual ==="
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
    ESP="/tmp/s9_proc_efi_esp.img"
    FAT="/tmp/s9_proc_efi_esp_fat.img"
    UEFI_VARS="/tmp/s9_proc_efi_vars.fd"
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
        --boot-timeout 300 --cmd "exec cat /proc/efi" \
        --qemu "$QEMU" -- -m 256M -no-reboot -accel "$AURORA_ACCEL" -cpu max \
           -drive if=pflash,format=raw,readonly=on,file="$OVMF_CODE" \
           -drive if=pflash,format=raw,file="$UEFI_VARS" \
           -drive format=raw,file="$ESP" >"$UEFI_DRV" 2>&1
    UEFI_RC=$?
    if [ "$UEFI_RC" -ne 0 ]; then
        fail "UEFI serial session did not complete (driver rc=$UEFI_RC; see $UEFI_DRV)"
    fi

    if grep -aq 'All Tests Passed' "$UEFI_LOG" 2>/dev/null; then
        ok "$(grep -a 'All Tests Passed' "$UEFI_LOG" | tail -1 | sed 's/^==* //; s/ ==*$//')"
    else
        fail "UEFI: selftest verdict 'All Tests Passed' missing"
    fi
    if grep -aq '\[FAIL\]' "$UEFI_LOG" 2>/dev/null; then
        fail "UEFI: [FAIL] line(s) in the boot log"
    fi
    PROC_EFI_PASS=$(grep -ac '\[PASS\] proc-efi:' "$UEFI_LOG" 2>/dev/null || true)
    PROC_EFI_PASS=${PROC_EFI_PASS:-0}
    if [ "$PROC_EFI_PASS" -ge 5 ]; then
        ok "UEFI: $PROC_EFI_PASS proc-efi self-test checks PASSed"
    else
        fail "UEFI: expected >=5 '[PASS] proc-efi:' lines, got $PROC_EFI_PASS"
    fi
    grep -aq 'efi-rt: runtime services virtual' "$UEFI_LOG" 2>/dev/null \
        && ok "UEFI: loader handed over runtime services in virtual mode" \
        || fail "UEFI: 'efi-rt: runtime services virtual' banner missing"
    grep -aq '^mode=virtual$' "$UEFI_LOG" 2>/dev/null \
        && ok "UEFI: user-space read of /proc/efi reports mode=virtual" \
        || fail "UEFI: /proc/efi does not report mode=virtual"
    UEFI_REGIONS=$(grep -a '^regions=' "$UEFI_LOG" 2>/dev/null | head -1 | sed 's/regions=//')
    if [ -n "$UEFI_REGIONS" ] && [ "$UEFI_REGIONS" -gt 0 ] 2>/dev/null; then
        ok "UEFI: regions=$UEFI_REGIONS (>0 runtime code/data ranges)"
    else
        fail "UEFI: /proc/efi regions=$UEFI_REGIONS (expected >0)"
    fi
    if grep -aq '^set_virtual=0x0$' "$UEFI_LOG" 2>/dev/null; then
        ok "UEFI: set_virtual=0x0 (SetVirtualAddressMap succeeded)"
    else
        fail "UEFI: /proc/efi does not report set_virtual=0x0"
    fi
    # FIXED (v4.15.1): P3-6 — /proc/efi redacts the runtime-services table
    # physical pointer for non-root readers (the serial driver logs in as
    # guest).  The guest-visible line must therefore be table=0x0 while the
    # kernel selftest (5 [PASS] proc-efi lines above) validates the real
    # value internally.
    if grep -aq '^table=0x0 ' "$UEFI_LOG" 2>/dev/null; then
        ok "UEFI: non-root /proc/efi redacts table= to 0x0 (pointer not exposed)"
    else
        fail "UEFI: non-root /proc/efi should report table=0x0 (redacted)"
    fi
    grep -aq 'Loading /cat' "$UEFI_LOG" 2>/dev/null \
        && ok "UEFI: user-space reader /cat was executed (exec cat /proc/efi)" \
        || fail "UEFI: user-space /cat execution marker missing"
fi

echo
if [ "$FAILS" -eq 0 ]; then
    echo "RESULT: PASS (S9 /proc/efi: BIOS mode=off, UEFI mode=virtual $(grep -a '^regions=' "$UEFI_LOG" 2>/dev/null | head -1), user-space read via exec cat)"
    exit 0
fi
echo "RESULT: FAIL ($FAILS S9 check(s) failed; BIOS log $BIOS_LOG, UEFI log $UEFI_LOG)"
exit 1
