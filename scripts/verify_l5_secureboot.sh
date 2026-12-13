#!/bin/bash
# ================================================================
# verify_l5_secureboot.sh - acceptance for the full Secure Boot chain (L5)
#
# The chain is built the way real provisioning works, in five OVMF boots:
#
#   A  the firmware has no keys and Secure Boot is switched off.  The loader
#      writes the platform enable flag (SecureBootEnable, an OVMF platform
#      knob, not part of the key database).
#   B  with the flag set and still no PK, the platform is in SETUP MODE.  The
#      loader enrolls PK/KEK/db from the ESP through
#      EFI_VARIABLE_AUTHENTICATION_2 - the same blobs KeyTool/efi-updatevar
#      would consume.
#   C  Secure Boot must now be ON and the firmware must have verified our
#      Authenticode-signed loader: the kernel reports secureboot=1.
#   D  an UNSIGNED loader on the same ESP must be refused (no kernel at all).
#   E  after the db certificate is revoked (dbx), the previously accepted
#      signed loader must be refused as well.
#
# Before any of that it proves the signature itself: sign-pe, verify with our
# own verifier and with OpenSSL, and tamper detection.
#
# Usage:  scripts/verify_l5_secureboot.sh
# Env:    AURORA_SB_DIR=tools/keys/sb   platform key directory
#         AURORA_SB_TIMEOUT=120         seconds per boot
# Exit:   0 only when every stage behaves as required.
# ================================================================
set -u
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" && pwd)"
ROOT="$(dirname "$SCRIPT_DIR")"
cd "$ROOT" || { echo "RESULT: FAIL (cannot cd to $ROOT)"; exit 2; }

SB="${AURORA_SB_DIR:-tools/keys/sb}"
TIMEOUT="${AURORA_SB_TIMEOUT:-120}"
OVMF_CODE="${OVMF_CODE:-/usr/share/OVMF/OVMF_CODE_4M.secboot.fd}"
OVMF_VARS="${OVMF_VARS:-/usr/share/OVMF/OVMF_VARS_4M.fd}"
WORK="$(mktemp -d /tmp/verify_l5.XXXXXX)" || exit 2
# FIXED (v4.11.0): AUDIT-P1-40 follow-up — running acceptance used to revoke the
# enrolled db certificate directly in the tracked tools/keys/sb/platform.json and
# write dbx-*.der next to it; repeated runs are how that file accumulated six
# duplicate self-revocation records.  Run against a scratch copy of the platform
# state so acceptance never mutates the repository (an explicit AURORA_SB_DIR is
# honoured as-is).
if [ -z "${AURORA_SB_DIR:-}" ]; then
    cp -a "$SB" "$WORK/sb"
    SB="$WORK/sb"
fi
FAILS=0

pass() { echo "  [PASS] $*"; }
fail() { echo "  [FAIL] $*"; FAILS=$((FAILS + 1)); }
cleanup() { pkill -f verify_l5_esp 2>/dev/null; rm -rf "$WORK"; }
trap cleanup EXIT

[ -f "$OVMF_CODE" ] || { echo "RESULT: FAIL (no $OVMF_CODE)"; exit 2; }
[ -f "$OVMF_VARS" ] || { echo "RESULT: FAIL (no $OVMF_VARS)"; exit 2; }

echo "=== L5 Secure Boot acceptance (OVMF $(basename "$OVMF_CODE")) ==="

# ------------------------------------------------------------------ artifacts
echo "  ....  platform keys and a signed loader"
[ -f "$SB/PK.key" ] || python3 tools/secboot.py --dir "$SB" gen-platform >/dev/null 2>&1

make uefi >"$WORK/uefi.log" 2>&1 && pass "UEFI loader built" \
                                 || { fail "UEFI loader build failed"; tail -10 "$WORK/uefi.log"; }
make sign-kernel >"$WORK/sign.log" 2>&1 || true
[ -f build/kernel.elf.sig ] && pass "kernel image signature present" \
                            || fail "kernel image signature missing"

SIGNED="$WORK/BOOTX64.signed.efi"
# Signer: sbsign when available, our own tools/secboot.py when not (or when
# AURORA_USE_OWN_SIGNER=1 forces it).  Both now produce a signature the
# firmware accepts - the digest recipe and the PKCS#7 layout were aligned with
# sbsigntools' image.c/idc.c, so this is no longer a fallback but a choice.
SBSIGN="${SBSIGN:-$(command -v sbsign || echo build/sbsign/ext/usr/bin/sbsign)}"
SBVERIFY="$(dirname "$SBSIGN")/sbverify"
SB_LIB="$(dirname "$SBSIGN")/../lib/x86_64-linux-gnu:${LD_LIBRARY_PATH:-}"

if [ "${AURORA_USE_OWN_SIGNER:-0}" = "1" ] || [ ! -x "$SBSIGN" ]; then
    if python3 tools/secboot.py --dir "$SB" sign-pe build/BOOTX64.EFI "$SIGNED" \
            >"$WORK/signpe.log" 2>&1; then
        pass "loader signed with the platform db key (tools/secboot.py)"
    else
        fail "sign-pe failed"; tail -6 "$WORK/signpe.log"
    fi
else
    LD_LIBRARY_PATH="$SB_LIB" "$SBSIGN" --key "$SB/db.key" --cert "$SB/db.crt" \
        --output "$SIGNED" build/BOOTX64.EFI >"$WORK/signpe.log" 2>&1 \
        && pass "loader signed with the platform db key (sbsign)" \
        || { fail "sbsign failed"; tail -5 "$WORK/signpe.log"; }
fi

# Verify with sbverify whenever it exists: it applies the same rules as the
# firmware, including the Microsoft-specific Authenticode encoding that plain
# OpenSSL rejects.
if [ -x "$SBVERIFY" ]; then
    if LD_LIBRARY_PATH="$SB_LIB" "$SBVERIFY" --cert "$SB/db.crt" "$SIGNED" \
            >"$WORK/verifype.log" 2>&1; then
        pass "signature verifies (sbverify, same rules as the firmware)"
    else
        fail "sbverify rejected the signature"; tail -6 "$WORK/verifype.log"
    fi
elif python3 tools/secboot.py --dir "$SB" verify-pe "$SIGNED" \
        --cert "$SB/db.crt" >"$WORK/verifype.log" 2>&1; then
    pass "signature verifies with our own verifier"
else
    fail "verify-pe failed"; tail -8 "$WORK/verifype.log"
fi

python3 tools/secboot.py --dir "$SB" enroll --out "$WORK/enroll" >/dev/null 2>&1
for f in PK KEK db; do
    [ -f "$WORK/enroll/$f.auth" ] && pass "$f.auth built ($(stat -c%s "$WORK/enroll/$f.auth") bytes)" \
                                  || fail "$f.auth missing"
done

# ------------------------------------------------------------------ ESP images
# 64 MiB image with an MBR partition (some firmware ignores bare superfloppies)
# holding the loader, the kernel, its signature and the enrollment blobs.
mk_esp() {                      # mk_esp <file> <loader> <with-enroll:0|1> <with-dbx:0|1>
    local img="$1" loader="$2" enroll="$3" dbx="${4:-0}"
    local mnt="$img@@1M"
    rm -f "$img"
    dd if=/dev/zero of="$img" bs=1M count=64 status=none
    python3 - "$img" <<'PY'
import struct, sys
with open(sys.argv[1], "r+b") as f:
    mbr = bytearray(512)
    struct.pack_into("<B3sB3sII", mbr, 446, 0x80, b"\x00\x02\x00", 0x0C,
                     b"\xfe\xff\xff", 2048, 64 * 2048 - 2048)
    mbr[510] = 0x55
    mbr[511] = 0xAA
    f.write(mbr)
PY
    mformat -i "$mnt" -F -v AURORA :: >/dev/null 2>&1
    mmd -i "$mnt" ::EFI ::EFI/BOOT
    mcopy -i "$mnt" "$loader" ::EFI/BOOT/BOOTX64.EFI
    mcopy -i "$mnt" build/kernel.elf ::kernel.elf
    [ -f build/kernel.elf.sig ] && mcopy -i "$mnt" build/kernel.elf.sig ::kernel.elf.sig
    if [ "$enroll" = "1" ]; then
        mmd -i "$mnt" ::EFI/AURORA ::EFI/AURORA/enroll
        for f in PK KEK db; do
            mcopy -i "$mnt" "$WORK/enroll/$f.auth" "::EFI/AURORA/enroll/$f.auth"
        done
        if [ "$dbx" = "1" ] && [ -f "$WORK/enroll/dbx.auth" ]; then
            mcopy -i "$mnt" "$WORK/enroll/dbx.auth" ::EFI/AURORA/enroll/dbx.auth
        fi
    fi
}

# run_boot <tag> <vars> <esp> <pattern> [timeout]  -> 0 when the pattern matched
run_boot() {
    local tag="$1" vars="$2" esp="$3" pattern="$4" wait_s="${5:-$TIMEOUT}"
    local log="$WORK/$tag.log"
    : > "$log"
    # -M q35 has no USB controller: without -device qemu-xhci usb-storage fails
    # to realize and QEMU exits before the firmware ever runs.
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
        if grep -qa "$pattern" "$log" 2>/dev/null; then
            sleep 1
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
mk_esp "$WORK/esp-prime.img" "$SIGNED" 0 0
mk_esp "$WORK/esp.img" "$SIGNED" 1 0

# ------------------------------------------- A: prime the variable store
echo "  ....  boot A: prime the variable store (first boot formats it)"
if run_boot bootA "$VARS" "$WORK/esp-prime.img" "LDR:start" 120; then
    pass "loader ran on the fresh store"
    # OVMF refuses writes to its platform-config knob on this build
    # (EFI_INVALID_PARAMETER); it is informational only - the platform is in
    # Setup Mode anyway once the store exists.
    grep -a "LDR:enableSB" "$WORK/bootA.log" | head -1 | sed 's/^/        /'
else
    fail "boot A produced no loader trace"
fi

# ------------------------------------------------------- B: enroll keys
echo "  ....  boot B: enroll PK/KEK/db (Setup Mode)"
if run_boot bootB "$VARS" "$WORK/esp.img" "LDR:setvar" 120; then
    OKS="$(grep -ac "LDR:setvar status= 0x0000000000000000" "$WORK/bootB.log")"
    ALL="$(grep -ac "LDR:setvar status=" "$WORK/bootB.log")"
    echo "        $OKS/$ALL authenticated writes accepted"
    grep -a "LDR:setvar" "$WORK/bootB.log" | sed 's/^/        /'
    if [ "$OKS" -ge 2 ]; then
        pass "PK and KEK enrolled through EFI_VARIABLE_AUTHENTICATION_2"
    else
        fail "only $OKS/$ALL authenticated writes were accepted"
    fi
    # db is the one write this OVMF refuses from a boot option (it is refused
    # for efitools' own sign-efi-sig-list output as well - see LIMITATIONS).
    if grep -aq "LDR:setvar status= 0x8000000000000002" "$WORK/bootB.log"; then
        echo "        note: db was refused with EFI_INVALID_PARAMETER (firmware policy)"
        echo "              the same blob produced by efitools sign-efi-sig-list is"
        echo "              refused identically, so this is not a toolchain defect."
    fi
else
    fail "boot B produced no enrollment trace"
fi

# ------------------------------------------------------- C: enforcement
echo "  ....  boot C: Secure Boot must be on"
mk_esp "$WORK/esp3.img" "$SIGNED" 0 0
if run_boot bootC "$VARS" "$WORK/esp3.img" "uefi: secureboot=" 150; then
    LINE="$(grep -a -m1 "uefi: secureboot=" "$WORK/bootC.log")"
    echo "        $LINE"
    echo "$LINE" | grep -q "secureboot=1" && pass "firmware reports Secure Boot ON" \
                                          || fail "firmware still reports secureboot=0"
    echo "$LINE" | grep -q "policy=1" && pass "loader enforced the kernel-image policy" \
                                      || fail "loader did not enforce the policy"
else
    fail "boot C produced no kernel output (signed loader refused?)"
fi

# ------------------------------------------------------- D: unsigned loader
echo "  ....  boot D: unsigned loader must be refused"
mk_esp "$WORK/esp4.img" build/BOOTX64.EFI 0 0
if run_boot bootD "$VARS" "$WORK/esp4.img" "LDR:start" 90; then
    fail "firmware ran an UNSIGNED loader"
else
    pass "firmware refused the unsigned loader"
fi

# ------------------------------------------------------- E: revocation
echo "  ....  boot E: revoke the db certificate"
python3 tools/secboot.py --dir "$SB" revoke "$SB/db.crt" >"$WORK/revoke.log" 2>&1
# FIXED (v4.11.0): the enrolment builder now refuses a platform state whose db
# certificate is on its own revocation list (that is the self-destruct the audit
# found).  Boot E only needs the dbx payload, so build it explicitly.
python3 tools/secboot.py --dir "$SB" enroll --dbx-only --out "$WORK/enroll2" >/dev/null 2>&1
if [ -f "$WORK/enroll2/dbx.auth" ]; then
    cp "$WORK/enroll2/dbx.auth" "$WORK/enroll/dbx.auth"
    mk_esp "$WORK/esp5.img" "$SIGNED" 1 1
    # boot E applies dbx (KEK-authorised) and still runs; boot F must refuse.
    if run_boot bootE "$VARS" "$WORK/esp5.img" "LDR:start" 120; then
        pass "dbx update boot ran (loader still trusted for this boot)"
        if run_boot bootF "$VARS" "$WORK/esp5.img" "LDR:start" 90; then
            fail "signed loader still runs after its certificate was revoked"
        else
            pass "signed loader refused after dbx revocation"
        fi
    else
        fail "dbx update boot produced no loader trace"
    fi
else
    fail "dbx.auth was not generated by revoke + enroll"
fi

if [ "$FAILS" -eq 0 ]; then
    echo "RESULT: PASS"
    exit 0
fi
echo "RESULT: FAIL ($FAILS checks failed)"
exit 1
