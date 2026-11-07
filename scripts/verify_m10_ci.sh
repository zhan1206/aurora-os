#!/bin/bash
# ================================================================
# verify_m10_ci.sh - acceptance for M10 (no more timeout flakes)
#
#   1. every harness default timeout is at least 2x the old value
#   2. the self-test harness exits on the kernel's own verdict (not a sleep)
#   3. 10 consecutive boots all pass, with no false FAIL
#
# Usage: scripts/verify_m10_ci.sh [runs] [kvm|tcg]
# Exit:  0 only when every run passed; prints RESULT: PASS/FAIL.
# ================================================================
set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" && pwd)"
ROOT="$(dirname "$SCRIPT_DIR")"
cd "$ROOT" || { echo "RESULT: FAIL (cannot cd to $ROOT)"; exit 2; }

RUNS="${1:-10}"
ACCEL="${2:-${AURORA_ACCEL:-kvm}}"
WORK="$(mktemp -d /tmp/verify_m10.XXXXXX)" || exit 2
FAILS=0

fail() { echo "  [FAIL] $*"; FAILS=$((FAILS + 1)); }
pass() { echo "  [PASS] $*"; }
info() { echo "  ....  $*"; }
cleanup() { rm -rf "$WORK"; }
trap cleanup EXIT

echo "=== M10 CI stability (runs=$RUNS, accel=$ACCEL) ==="

# ---- 1. timeout defaults doubled ------------------------------------------
check_default() {
    local file="$1" pat="$2" want="$3" what="$4"
    if grep -aqE "$pat" "$file"; then
        pass "$what (>= ${want}s)"
    else
        fail "$what (expected $pat in $file)"
    fi
}
check_default scripts/run_qemu_test.py 'AURORA_BOOT_TIMEOUT", "360"' 360 \
    "self-test harness timeout"
check_default scripts/interactive_shell_test.py 'boot-timeout", type=float, default=360' 360 \
    "interactive shell boot timeout"
check_default scripts/interactive_shell_test.py 'total-timeout", type=float, default=840' 840 \
    "interactive shell total timeout"

# ---- 2. verdict-based exit -----------------------------------------------
grep -aq 'All Tests Passed' scripts/run_qemu_test.py \
    && pass "self-test harness keys on the verdict line" \
    || fail "self-test harness does not parse the verdict"
grep -aq 'RESULT: TIMEOUT' scripts/run_qemu_test.py \
    && pass "a missing verdict is reported as a timeout, not a pass" \
    || fail "harness cannot distinguish timeout from pass"

# ---- 3. ten consecutive green runs ---------------------------------------
info "building kernel + ISO once"
make -j8 WERROR=1 >"$WORK/build.log" 2>&1 || {
    tail -20 "$WORK/build.log"; echo "RESULT: FAIL (build)"; exit 1
}
make iso >"$WORK/iso.log" 2>&1 || {
    tail -10 "$WORK/iso.log"; echo "RESULT: FAIL (iso)"; exit 1
}

green=0
for i in $(seq 1 "$RUNS"); do
    LOG="$WORK/run$i.log"
    AURORA_BOOT_TIMEOUT=360 AURORA_QEMU_LOG="$LOG" \
        python3 scripts/run_qemu_test.py >"$WORK/run$i.out" 2>&1
    rc=$?
    n=$(grep -aoE "PASS \([0-9]+ assertions\)" "$WORK/run$i.out" | tail -1)
    if [ "$rc" -eq 0 ]; then
        green=$((green + 1))
        echo "       run $i/$RUNS: PASS $n"
    else
        echo "       run $i/$RUNS: FAIL (rc=$rc)"
        grep -a "FAIL" "$WORK/run$i.out" | head -3 | sed 's/^/         /'
    fi
done

[ "$green" -eq "$RUNS" ] \
    && pass "$RUNS/$RUNS consecutive green self-test runs" \
    || fail "$green/$RUNS green runs"

echo
if [ "$FAILS" -eq 0 ]; then
    echo "RESULT: PASS (M10 timeouts doubled + $RUNS/$RUNS green)"
    exit 0
fi
echo "RESULT: FAIL ($FAILS criterion(s) failed)"
exit 1
