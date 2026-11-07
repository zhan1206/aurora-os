#!/bin/sh
# verify_s7_timezone.sh — S7 acceptance: local time vs UTC, /etc/localtime,
# TZ marker in the output.
#
# Acceptance (docs/RELEASE-1.0-BACKLOG.md S7):
#   - `date` and `date -u` differ correctly (local vs UTC);
#   - the timezone comes from a real /etc/localtime file in the image;
#   - the output carries a TZ marker ("CST (UTC+08:00)" / "UTC");
#   - both wall-clock sources flow through the same conversion: the BIOS boot
#     uses the CMOS RTC, the UEFI boot uses EFI GetTime().
#
# Evidence collected:
#   1. host-side TZif conformance check: the generated build/localtime.tzif is
#      parsed by an independent reader (python3 stdlib `zoneinfo`, when
#      available) and must describe Asia/Shanghai UTC+08:00 / CST;
#   2. BIOS serial-shell session: date, date -u, cat /etc/localtime + the
#      kernel self-test's 5 tz checks and the CMOS time-source log line;
#   3. UEFI serial-shell session: the same, with the EFI GetTime time source.
#
# The timestamp difference is computed from the two printed strings; the two
# commands run back-to-back, so a 0..10 s execution skew is allowed on top of
# the exact +08:00 offset.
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

TZIF="build/localtime.tzif"
BIOS_LOG="/tmp/s7_timezone_bios.log"
UEFI_LOG="/tmp/s7_timezone_uefi.log"
BIOS_DRV="/tmp/s7_timezone_bios_driver.log"
UEFI_DRV="/tmp/s7_timezone_uefi_driver.log"
FAILS=0
fail() { echo "  S7 FAIL: $*"; FAILS=$((FAILS + 1)); }
ok()   { echo "  S7 ok  : $*"; }

if [ ! -f build/kernel.elf ] || [ ! -f os.iso ] || [ ! -f build/BOOTX64.EFI ]; then
    echo "  S7: built tree incomplete — running 'make -j WERROR=1 iso' + 'make uefi'"
    if ! { make -j"$(nproc)" WERROR=1 iso >/tmp/s7_build.log 2>&1 \
           && make uefi >>/tmp/s7_build.log 2>&1; }; then
        echo "RESULT: FAIL (build failed; see /tmp/s7_build.log)"
        exit 1
    fi
fi
# The TZif image is generated as a kernel build input; make sure the check
# below never runs against a stale/missing file.
if [ ! -s "$TZIF" ] || [ scripts/gen_localtime.py -nt "$TZIF" ]; then
    python3 scripts/gen_localtime.py --binary "$TZIF" --header build/localtime_tzif.h \
        >/tmp/s7_tzif_gen.log 2>&1 || { echo "RESULT: FAIL (gen_localtime.py failed)"; exit 1; }
fi

# Extract "YYYY-MM-DD HH:MM:SS" from a formatted date line; empty on miss.
extract_ts() {   # $1 = transcript, $2 = "local" | "utc"
    if [ "$2" = "local" ]; then
        sed -n 's/^\([0-9][0-9][0-9][0-9]-[0-9][0-9]-[0-9][0-9]\)  [A-Z][a-z][a-z]  \([0-9][0-9]:[0-9][0-9]:[0-9][0-9]\) CST (UTC+08:00)$/\1 \2/p' "$1"
    else
        sed -n 's/^\([0-9][0-9][0-9][0-9]-[0-9][0-9]-[0-9][0-9]\)  [A-Z][a-z][a-z]  \([0-9][0-9]:[0-9][0-9]:[0-9][0-9]\) UTC$/\1 \2/p' "$1"
    fi
}

# Check one serial-shell transcript: format markers, tz self-tests, and the
# exact UTC/local offset from the two printed timestamps.
check_transcript() {   # $1 = label, $2 = transcript, $3 = expected time-source log text
    LABEL="$1"
    LOG="$2"
    SRCLINE="$3"

    if [ ! -s "$LOG" ]; then
        fail "$LABEL: transcript $LOG is empty"
        return
    fi
    if grep -aq 'All Tests Passed' "$LOG"; then
        ok "$LABEL: $(grep -a 'All Tests Passed' "$LOG" | tail -1 | sed 's/^==* //; s/ ==*$//')"
    else
        fail "$LABEL: selftest verdict 'All Tests Passed' missing"
    fi
    if grep -aq '\[FAIL\]' "$LOG"; then
        fail "$LABEL: [FAIL] line(s) in the boot log"
    fi
    TZ_PASS=$(grep -ac '\[PASS\] tz:' "$LOG" 2>/dev/null || true)
    TZ_PASS=${TZ_PASS:-0}
    if [ "$TZ_PASS" -ge 5 ]; then
        ok "$LABEL: $TZ_PASS timezone self-test checks PASSed"
    else
        fail "$LABEL: expected >=5 '[PASS] tz:' lines, got $TZ_PASS"
    fi
    if grep -aq "$SRCLINE" "$LOG"; then
        ok "$LABEL: wall clock source is $(grep -a "$SRCLINE" "$LOG" | head -1)"
    else
        fail "$LABEL: expected time-source log line '$SRCLINE' missing"
    fi
    if grep -aq 'tz: installed /etc/localtime (115-byte TZif v2, Asia/Shanghai, POSIX "CST-8")' "$LOG"; then
        ok "$LABEL: /etc/localtime image installed (real TZif v2, Asia/Shanghai, POSIX CST-8)"
    else
        fail "$LABEL: '/etc/localtime installed' log line missing"
    fi
    if grep -aq 'tz: loaded /etc/localtime (TZif v2, 1 type(s), 0 transition(s), abbr CST, UTC+08:00)' "$LOG"; then
        ok "$LABEL: /etc/localtime parsed through the VFS: CST, UTC+08:00, TZif v2"
    else
        fail "$LABEL: TZif parse log line missing"
    fi

    LOCAL_TS=$(extract_ts "$LOG" local | head -1)
    UTC_TS=$(extract_ts "$LOG" utc | head -1)
    if [ -n "$LOCAL_TS" ]; then
        ok "$LABEL: date prints local time with TZ marker and offset: '$LOCAL_TS CST (UTC+08:00)'"
    else
        fail "$LABEL: no 'date' output with 'CST (UTC+08:00)' marker"
    fi
    if [ -n "$UTC_TS" ]; then
        ok "$LABEL: date -u prints UTC marked UTC: '$UTC_TS UTC'"
    else
        fail "$LABEL: no 'date -u' output ending in UTC"
    fi
    if [ -n "$LOCAL_TS" ] && [ -n "$UTC_TS" ]; then
        L_EPOCH=$(date -u -d "$LOCAL_TS" +%s 2>/dev/null || echo "")
        U_EPOCH=$(date -u -d "$UTC_TS" +%s 2>/dev/null || echo "")
        if [ -n "$L_EPOCH" ] && [ -n "$U_EPOCH" ]; then
            DIFF=$((L_EPOCH - U_EPOCH))
            if [ "$DIFF" -ge 28800 ] && [ "$DIFF" -le 28810 ]; then
                ok "$LABEL: date - date -u = ${DIFF}s = UTC+08:00 (+ execution skew)"
            else
                fail "$LABEL: local/UTC difference ${DIFF}s, expected +08:00 (28800..28810)"
            fi
        else
            fail "$LABEL: could not convert printed timestamps to epochs"
        fi
    fi

    if grep -aq 'TZif' "$LOG" && grep -aq 'CST-8' "$LOG"; then
        ok "$LABEL: cat /etc/localtime shows the TZif header and the POSIX 'CST-8' footer"
    else
        fail "$LABEL: cat /etc/localtime evidence (TZif + CST-8) missing"
    fi
}

# ---------------------------------------------------------------- TZif check
echo "=== S7 host-side TZif conformance check ($TZIF) ==="
if python3 - >/tmp/s7_tzif_check.txt 2>&1 <<'PY'
import datetime
import sys
import zoneinfo

zone = zoneinfo.ZoneInfo.from_file(open("build/localtime.tzif", "rb"),
                                   key="Asia/Shanghai")
checks = [
    (0,          datetime.datetime(1970, 1, 1, 8, 0, 0)),
    (946684800,  datetime.datetime(2000, 1, 1, 8, 0, 0)),
    (1234567890, datetime.datetime(2009, 2, 14, 7, 31, 30)),
]
for epoch, want in checks:
    got = datetime.datetime.fromtimestamp(epoch, datetime.timezone.utc).astimezone(zone)
    naive = got.replace(tzinfo=None)
    off = got.utcoffset()
    assert naive == want, "epoch %d: %s != %s" % (epoch, naive, want)
    assert off == datetime.timedelta(hours=8), "epoch %d offset %s" % (epoch, off)
    assert got.tzname() == "CST", "epoch %d tzname %s" % (epoch, got.tzname())
print("TZif v2 parsed by python zoneinfo: Asia/Shanghai CST UTC+08:00 at 3 anchors")
PY
then
    ok "$(cat /tmp/s7_tzif_check.txt)"
else
    if grep -q 'zoneinfo' /tmp/s7_tzif_check.txt 2>/dev/null; then
        echo "  S7 SKIP: python3 zoneinfo not available; relying on the in-kernel TZif parser"
    else
        fail "generated /etc/localtime fails independent TZif conformance check: $(tail -1 /tmp/s7_tzif_check.txt)"
    fi
fi

# ------------------------------------------------------------------ BIOS path
echo "=== S7 BIOS boot + shell (CMOS RTC wall clock): date / date -u / cat /etc/localtime ==="
timeout 900 python3 scripts/serial_shell_driver.py --log "$BIOS_LOG" \
    --boot-timeout 300 --cmd "date -u" --cmd "date" --cmd "cat /etc/localtime" \
    --qemu "$QEMU" -- -m 256M -no-reboot -accel "$AURORA_ACCEL" -cpu max \
       -smp 1 -cdrom os.iso >"$BIOS_DRV" 2>&1
BIOS_RC=$?
[ "$BIOS_RC" -eq 0 ] || fail "BIOS serial session did not complete (driver rc=$BIOS_RC; see $BIOS_DRV)"
check_transcript "BIOS" "$BIOS_LOG" "rtc: time source = CMOS RTC"

# ------------------------------------------------------------------ UEFI path
echo "=== S7 UEFI boot + shell (EFI GetTime wall clock): date / date -u / cat /etc/localtime ==="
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
    ESP="/tmp/s7_timezone_esp.img"
    FAT="/tmp/s7_timezone_esp_fat.img"
    UEFI_VARS="/tmp/s7_timezone_vars.fd"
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
        --boot-timeout 300 --cmd "date -u" --cmd "date" --cmd "cat /etc/localtime" \
        --qemu "$QEMU" -- -m 256M -no-reboot -accel "$AURORA_ACCEL" -cpu max \
           -drive if=pflash,format=raw,readonly=on,file="$OVMF_CODE" \
           -drive if=pflash,format=raw,file="$UEFI_VARS" \
           -drive format=raw,file="$ESP" >"$UEFI_DRV" 2>&1
    UEFI_RC=$?
    [ "$UEFI_RC" -eq 0 ] || fail "UEFI serial session did not complete (driver rc=$UEFI_RC; see $UEFI_DRV)"
    check_transcript "UEFI" "$UEFI_LOG" "rtc: time source = UEFI runtime services"
    if grep -aq 'efi-rt: runtime services virtual' "$UEFI_LOG"; then
        ok "UEFI: GetTime() came from the adopted virtual-mode EFI runtime table"
    else
        fail "UEFI: 'efi-rt: runtime services virtual' banner missing"
    fi
fi

echo
if [ "$FAILS" -eq 0 ]; then
    echo "RESULT: PASS (S7 timezone: self-written TZif /etc/localtime, date='$(extract_ts "$BIOS_LOG" local | head -1) CST (UTC+08:00)', date -u='$(extract_ts "$BIOS_LOG" utc | head -1) UTC', CMOS+GetTime paths)"
    exit 0
fi
echo "RESULT: FAIL ($FAILS S7 check(s) failed; BIOS log $BIOS_LOG, UEFI log $UEFI_LOG)"
exit 1
