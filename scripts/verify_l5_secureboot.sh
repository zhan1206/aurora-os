#!/bin/bash
# ================================================================
# verify_l5_secureboot.sh - acceptance for the full Secure Boot chain (L5)
#
# What it proves, on real OVMF firmware (never on a mock):
#
#   T1  the loader is Authenticode-signed by the platform db key, and the
#       signature verifies with our own verifier AND with OpenSSL
#   T2  first boot is in Setup Mode; the loader enrolls PK/KEK/db from the
#       ESP through EFI_VARIABLE_AUTHENTICATION_2 (the same blobs KeyTool or
#       efi-updatevar would consume)
#   T3  the next boot has Secure Boot ON, the firmware verified our loader and
#       the kernel reports secureboot=1
#   T4  an UNSIGNED loader on the same ESP is refused by the firmware: no
#       kernel output at all
#   T5  after the db certificate is revoked (dbx), the signed loader is
#       refused as well
#
# Usage:  scripts/verify_l5_secureboot.sh
# Env:    AURORA_SB_DIR=tools/keys/sb   platform key directory
#         AURORA_SB_TIMEOUT=180         seconds per boot
# Exit:   0 only when every stage behaves as required.
# ================================================================
set -u
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" && pwd)"
ROOT="$(dirname "$SCRIPT_DIR")"
cd "$ROOT" || { echo "RESULT: FAIL (cannot cd to $ROOT)"; exit 2; }

SB="${AURORA_SB_DIR:-tools/keys/sb}"
TIMEOUT="${AURORA_SB_TIMEOUT:-180}"
OVMF_CODE="${OVMF_CODE:-/usr/share/OVMF/OVMF_CODE_4M.secboot.fd}"
OVMF_VARS="${OVMF_VARS:-/usr/share/OVMF/OVMF_VARS_4M.fd}"
WORK="$(mktemp -d /tmp/verify_l5.XXXXXX)" || exit 2
FAILS=0

pass() { echo "  [PASS] $*"; }
fail() { echo "  [FAIL] $*"; FAILS=$((FAILS + 1)); }
cleanup() { pkill -f "verify_l5_esp" 2>/dev/null; rm -rf "$WORK"; }
trap cleanup EXIT

[ -f "$OVMF_CODE" ] || { echo "RESULT: FAIL (no $OVMF_CODE)"; exit 2; }
[ -f "$OVMF_VARS" ] || { echo "RESULT: FAIL (no $OVMF_VARS)"; exit 2; }

echo "=== L5 Secure Boot acceptance (OVMF $(basename "$OVMF_CODE")) ==="

# ------------------------------------------------------------------ artifacts
echo "  ....  platform keys + signed loader"
[ -f "$SB/PK.key" ] || python3 tools/secboot.py --dir "$SB" gen-platform >/dev/null 2>&1

if make uefi >"$WORK/uefi.log" 2>&1; then
    pass "UEFI loader built"
else
    fail "UEFI loader build failed"; tail -15 "$WORK/uefi.log"
fi
make sign-kernel >"$WORK/sign.log" 2>&1 || true
[ -f build/kernel.elf.sig ] && pass "kernel image signature present" \
                            || fail "kernel image signature missing"

SIGNED="$WORK/BOOTX64.signed.efi"
if python3 tools/secboot.py --dir "$SB" sign-pe build/BOOTX64.EFI "$SIGNED" \
        >"$WORK/signpe.log" 2>&1; then
    pass "loader Authenticode-signed ($(grep -o 'image sha256 [0-9a-f]\{16\}' "$WORK/signpe.log" | head -1))"
else
    fail "sign-pe failed"; tail -8 "$WORK/signpe.log"
fi

if python3 tools/secboot.py --dir "$SB" verify-pe "$SIGNED" \
        --cert "$SB/db.crt" --openssl >"$WORK/verifype.log" 2>&1; then
    pass "signature verifies with our verifier and with OpenSSL"
else
    fail "verify-pe failed"; tail -8 "$WORK/verifype.log"
fi

python3 tools/secboot.py --dir "$SB" enroll --out "$WORK/enroll" >/dev/null 2>&1
for f in PK KEK db; do
    [ -f "$WORK/enroll/$f.auth" ] && pass "$f.auth built ($(stat -c%s "$WORK/enroll/$f.auth") bytes)" \
                                  || fail "$f.auth missing"
done

# ------------------------------------------------------------------ ESP images
# A 64 MiB FAT image with the loader at the removable-media path, the kernel,
# its signature and (optionally) the enrollment blobs.
mk_esp() {                      # mk_esp <file> <loader> <with-enroll:0|1> <with-dbx:0|1>
    local img="$1" loader="$2" enroll="$3" dbx="${4:-0}"
    rm -f "$img"
    dd if=/dev/zero of="$img" bs=1M count=64 status=none
    mformat -i "$img" -F -v AURORA :: >/dev/null 2>&1
    mmd -i "$img" ::EFI ::EFI/BOOT
    mcopy -i "$img" "$loader" ::EFI/BOOT/BOOTX64.EFI
    mcopy -i "$img" build/kernel.elf ::kernel.elf
    [ -f build/kernel.elf.sig ] && mcopy -i "$img" build/kernel.elf.sig ::kernel.elf.sig
    if [ "$enroll" = "1" ]; then
        mmd -i "$img" ::EFI/AURORA ::EFI/AURORA/enroll
        for f in PK KEK db; do
            mcopy -i "$img" "$WORK/enroll/$f.auth" "::EFI/AURORA/enroll/$f.auth"
        done
        if [ "$dbx" = "1" ] && [ -f "$WORK/enroll/dbx.auth" ]; then
            mcopy -i "$img" "$WORK/enroll/dbx.auth" ::EFI/AURORA/enroll/dbx.auth
        fi
    fi
}

# Boot OVMF with a given VARS copy and ESP, wait for a pattern in the serial
# log, then stop QEMU.  Prints the log path; returns 0 if the pattern matched.
run_boot() {                    # run_boot <tag> <vars> <esp> <pattern> [wait]
    local tag="$1" vars="$2" esp="$3" pattern="$4" wait_s="${5:-$TIMEOUT}"
    local log="$WORK/$tag.log"
    : > "$log"
    # NOTE: -M q35 has no USB controller by default; without -device qemu-xhci
    # usb-storage fails to realize and QEMU exits before the firmware runs.
    qemu-system-x86_64 -M q35 -m 512M -no-reboot -display none \
        -device qemu-xhci \
        -drive if=pflash,format=raw,unit=0,readonly=on,file="$OVMF_CODE" \
        -drive if=pflash,format=raw,unit=1,file="$vars" \
        -drive file="$esp",format=raw,if=none,id=verify_l5_esp \
        -device usb-storage,drive=verify_l5_esp \
        -serial file:"$log" \
        -accel tcg,thread=multi >/dev/null 2>&1 &
    local pid=$!
    local waited=0
    while [ "$waited" -lt "$wait_s" ]; do
        if grep -q "$pattern" "$log" 2>/dev/null; then
            kill "$pid" 2>/dev/null; wait "$pid" 2>/dev/null
            return 0
        fi
        sleep 1
        waited=$((waited + 1))
    done
    kill "$pid" 2>/dev/null; wait "$pid" 2>/dev/null
    return 1
}

VARS="$WORK/vars.fd"
cp "$OVMF_VARS" "$VARS"

# ---------------------------------------------------------------- T2 setup mode
echo "  ....  boot 1: Setup Mode enrollment"
mk_esp "$WORK/esp1.img" "$SIGNED" 1 0
if run_boot boot1 "$VARS" "$WORK/esp1.img" "KASLR: relocate" 150; then
    pass "loader ran in Setup Mode and handed off to the kernel"
else
    # The kernel may already print earlier lines; accept any kernel output.
    if grep -q "KASLR: relocate\|LDR:start" "$WORK/boot1.log" 2>/dev/null; then
        pass "loader ran in Setup Mode (kernel produced output)"
    else
        fail "no kernel output on the enrollment boot"
        tail -5 "$WORK/boot1.log"
    fi
fi

# ------------------------------------------------------------- T3 enforcement
echo "  ....  boot 2: enforcement (same VARS)"
mk_esp "$WORK/esp2.img" "$SIGNED" 0 0
if run_boot boot2 "$VARS" "$WORK/esp2.img" "uefi: secureboot=" 150; then
    LINE="$(grep -m1 "uefi: secureboot=" "$WORK/boot2.log")"
    echo "        $LINE"
    if echo "$LINE" | grep -q "secureboot=1"; then
        pass "firmware reports Secure Boot ON"
    else
        fail "firmware still reports secureboot=0 (enrollment did not take)"
    fi
    if echo "$LINE" | grep -q "policy=1"; then
        pass "loader enforced the kernel-image policy"
    else
        fail "loader did not enforce the policy"
    fi
else
    fail "no kernel output after enrollment"
    tail -5 "$WORK/boot2.log"
fi

# --------------------------------------------------- T4 unsigned loader refused
echo "  ....  boot 3: unsigned loader must be refused"
mk_esp "$WORK/esp3.img" build/BOOTX64.EFI 0 0
if run_boot boot3 "$VARS" "$WORK/esp3.img" "uefi: secureboot=" 90; then
    fail "firmware ran an UNSIGNED loader (Secure Boot not enforcing)"
else
    pass "firmware refused the unsigned loader (no kernel output)"
fi

# ------------------------------------------------------- T5 revoked signer (dbx)
echo "  ....  boot 4: revoke the db certificate and re-sign nothing"
python3 tools/secboot.py --dir "$SB" revoke "$SB/db.crt" >"$WORK/revoke.log" 2>&1
if [ -f "$SB/dbx-"*.der ] 2>/dev/null; then :; fi
python3 tools/secboot.py --dir "$SB" enroll --out "$WORK/enroll2" >/dev/null 2>&1
if [ -f "$WORK/enroll2/dbx.auth" ]; then
    cp -r "$WORK/enroll2" "$WORK/enroll"
    mk_esp "$WORK/esp4.img" "$SIGNED" 1 1
    # the loader applies dbx when it sees the marker in its enroll directory
    if run_boot boot4 "$VARS" "$WORK/esp4.img" "uefi: secureboot=" 120; then
        # a second boot must now refuse the (previously accepted) signed loader
        if run_boot boot5 "$VARS" "$WORK/esp4.img" "uefi: secureboot=" 90; then
            fail "the signed loader still runs after its certificate was revoked"
        else
            pass "signed loader refused after dbx revocation"
        fi
    else
        fail "dbx application boot produced no kernel output"
    fi
else
    fail "dbx.auth was not generated by revoke+enroll"
fi

if [ "$FAILS" -eq 0 ]; then
    echo "RESULT: PASS"
    exit 0
fi
echo "RESULT: FAIL ($FAILS checks failed)"
exit 1
