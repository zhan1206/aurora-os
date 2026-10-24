#!/bin/bash
# ci_regression.sh - AuroraOS CI Regression Pipeline
#
# Runs on every commit: build -> smoke test -> regression test -> report
#
# FIXED (v4.5.2): N-01 — the pipeline is now fail-closed on the kernel
# self-test:
#   * The self-test gate boots the ISO once, captures the serial console and
#     requires ALL of:
#       (a) the kernel prints "All Tests Passed (E executed, R recorded, ...)";
#       (b) the log contains no "KERNEL PANIC" / "Assertion failed" (and no
#           "Selftest record INCOMPLETE" / "Selftest FAILED" marker);
#       (c) the parsed executed count equals the recorded count, failed == 0.
#   * The old code passed `-append "self_test"` while booting via `-cdrom`
#     (the kernel command line is irrelevant to a GRUB/multiboot ISO boot;
#     the self-test always runs from the bootstrap task), and wrapped the
#     QEMU run in `|| true`, so a panic or a missing summary line could not
#     fail the job.  Both are gone.
#   * Stage 4 runs scripts/check_nested_comments.sh (N-03) and
#     scripts/check_header_includes.sh as hard gates.
#
# Usage:
#   ./scripts/ci_regression.sh              # full pipeline
#   ./scripts/ci_regression.sh --quick      # build + smoke only
#   ./scripts/ci_regression.sh --report     # generate report from last run
#
# Environment:
#   SELFTEST_TIMEOUT    seconds to wait for the kernel self-test (default 120)
#   SMOKE_TIMEOUT       seconds to wait for the boot banner/shell (default 60)
#   CI_REGRESSION_GATE  set to 1 to also fail the job on failures reported by
#                       the scripts/regression_test.py boot-log pattern suite
#                       (default 0: that suite is a diagnostic; its current
#                       pattern list still has known gaps, e.g. it expects an
#                       "RR" scheduler log marker the kernel does not print)
#
# Exit: 0 = all passed, 1 = test failure, 2 = build/setup failure

set -euo pipefail

CI_START=$(date +%s)
PASSED=0
FAILED=0
SKIPPED=0
BUILD_OK=0
SMOKE_OK=0
REGRESSION_OK=0

SELFTEST_TIMEOUT="${SELFTEST_TIMEOUT:-120}"
SMOKE_TIMEOUT="${SMOKE_TIMEOUT:-60}"
QEMU_BIN="${QEMU:-qemu-system-x86_64}"
CI_QEMU_PID=""

cleanup_ci() {
    if [ -n "${CI_QEMU_PID:-}" ]; then
        kill "$CI_QEMU_PID" 2>/dev/null || true
        wait "$CI_QEMU_PID" 2>/dev/null || true
        CI_QEMU_PID=""
    fi
}
trap cleanup_ci EXIT

# Colors
RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
CYAN='\033[0;36m'
NC='\033[0m'

log_header()  { echo -e "${CYAN}=== $1 ===${NC}"; }
log_pass()    { echo -e "  ${GREEN}[PASS]${NC} $1"; ((PASSED++)) || true; }
log_fail()    { echo -e "  ${RED}[FAIL]${NC} $1"; ((FAILED++)) || true; }
log_skip()    { echo -e "  ${YELLOW}[SKIP]${NC} $1"; ((SKIPPED++)) || true; }
log_info()    { echo -e "  [INFO] $1"; }

# --- Stage 1: Build ---
stage_build() {
    log_header "Stage 1: Build"
    log_info "Cleaning..."
    make clean > /dev/null 2>&1 || true

    log_info "Building release ISO..."
    if make iso > build.log 2>&1; then
        log_pass "ISO build succeeded"
        BUILD_OK=1
    else
        log_fail "ISO build failed (see build.log)"
        tail -20 build.log
        return 2
    fi

    if [ -f os.iso ]; then
        log_info "ISO size: $(du -h os.iso | cut -f1)"
    else
        log_fail "os.iso not found"
        return 2
    fi
}

# --- Stage 2: Smoke Test ---
stage_smoke() {
    local log="smoke_output.log"
    local pid=""
    local i=0
    local have_boot=0
    local have_shell=0

    log_header "Stage 2: Smoke Test (boot + basic shell)"

    if [ ! -f os.iso ]; then
        log_fail "os.iso missing, rebuild first"
        return 2
    fi
    if ! command -v "$QEMU_BIN" > /dev/null 2>&1; then
        log_fail "QEMU not found: $QEMU_BIN"
        return 2
    fi

    # Boot the ISO with the serial console captured in a file (same plumbing as
    # scripts/verify.sh) and poll for the boot banner + shell markers instead of
    # sleeping a fixed amount: on TCG the boot can be slower than 15 s.
    rm -f "$log"
    "$QEMU_BIN" -m 256M -cdrom os.iso -display none -no-reboot \
        -serial "file:${log}" > /dev/null 2>&1 &
    pid=$!
    CI_QEMU_PID="$pid"

    for ((i = 0; i < SMOKE_TIMEOUT; i++)); do
        if grep -q "AuroraOS" "$log" 2>/dev/null; then
            have_boot=1
        fi
        if grep -q "shell" "$log" 2>/dev/null; then
            have_shell=1
        fi
        if [ "$have_boot" -eq 1 ] && [ "$have_shell" -eq 1 ]; then
            break
        fi
        if grep -qE "KERNEL PANIC|Assertion failed" "$log" 2>/dev/null; then
            break
        fi
        if ! kill -0 "$pid" 2>/dev/null; then
            break
        fi
        sleep 1
    done

    sleep 1
    kill "$pid" 2>/dev/null || true
    wait "$pid" 2>/dev/null || true
    CI_QEMU_PID=""

    if grep -q "AuroraOS" "$log" 2>/dev/null; then
        log_pass "Kernel boot detected"
    else
        log_fail "Kernel boot not detected (see ${log})"
        return 1
    fi

    if grep -q "shell" "$log" 2>/dev/null; then
        log_pass "Shell started"
    else
        log_fail "Shell not detected (see ${log})"
        return 1
    fi

    SMOKE_OK=1
}

# --- Kernel self-test gate (N-01) -------------------------------------------
# Boot the ISO once, capture the serial console in $1 and return 0 only when
# the kernel's own self-test summary proves a complete, panic-free run.
run_kernel_selftest() {
    local log="$1"
    local pid=""
    local i=0
    local summary=""
    local executed=""
    local recorded=""
    local failed=""

    rm -f "$log"

    "$QEMU_BIN" -m 256M -cdrom os.iso -display none -no-reboot \
        -serial "file:${log}" > /dev/null 2>&1 &
    pid=$!
    CI_QEMU_PID="$pid"

    # Poll instead of sleeping a fixed amount: boot+self-test can take a while
    # (the in-kernel selftest has its own 5 s watchdog), but normally the
    # summary shows up well before the timeout.
    for ((i = 0; i < SELFTEST_TIMEOUT; i++)); do
        if grep -q "All Tests Passed" "$log" 2>/dev/null; then
            break
        fi
        if grep -qE "KERNEL PANIC|Assertion failed|Selftest record INCOMPLETE|Selftest FAILED" "$log" 2>/dev/null; then
            break
        fi
        if ! kill -0 "$pid" 2>/dev/null; then
            log_fail "QEMU exited before the kernel self-test finished (see ${log})"
            CI_QEMU_PID=""
            return 1
        fi
        sleep 1
    done

    # Let the serial file catch the tail of the output, then stop QEMU.
    sleep 1
    kill "$pid" 2>/dev/null || true
    wait "$pid" 2>/dev/null || true
    CI_QEMU_PID=""

    if grep -q "KERNEL PANIC" "$log" 2>/dev/null; then
        log_fail "Kernel self-test: KERNEL PANIC in boot log (see ${log})"
        grep -m3 "KERNEL PANIC" "$log" || true
        return 1
    fi
    if grep -q "Assertion failed" "$log" 2>/dev/null; then
        log_fail "Kernel self-test: assertion failure in boot log (see ${log})"
        grep -m3 "Assertion failed" "$log" || true
        return 1
    fi
    if grep -qE "Selftest record INCOMPLETE|Selftest FAILED" "$log" 2>/dev/null; then
        log_fail "Kernel self-test reported an incomplete/failed record (see ${log})"
        grep -m3 -E "Selftest record INCOMPLETE|Selftest FAILED" "$log" || true
        return 1
    fi

    summary=$(grep -m1 -oE "All Tests Passed \([0-9]+ executed, [0-9]+ recorded, [0-9]+ failed\)" "$log" 2>/dev/null || true)
    if [ -z "$summary" ]; then
        log_fail "Kernel self-test: no 'All Tests Passed (...)' line within ${SELFTEST_TIMEOUT}s (see ${log})"
        tail -5 "$log" 2>/dev/null || true
        return 1
    fi

    executed=$(printf '%s\n' "$summary" | sed -E 's/.*\(([0-9]+) executed.*/\1/')
    recorded=$(printf '%s\n' "$summary" | sed -E 's/.*, ([0-9]+) recorded.*/\1/')
    failed=$(printf '%s\n' "$summary" | sed -E 's/.*, ([0-9]+) failed\).*/\1/')

    if [ "$executed" != "$recorded" ]; then
        log_fail "Kernel self-test: executed (${executed}) != recorded (${recorded}) — result record is incomplete"
        return 1
    fi
    if [ "$failed" -ne 0 ]; then
        log_fail "Kernel self-test: ${failed} failed test(s)"
        return 1
    fi

    log_pass "Kernel self-test: ${summary}"
    return 0
}

# --- Stage 3: Regression Tests ---
stage_regression() {
    local rc=0
    log_header "Stage 3: Regression Tests"

    if [ -f scripts/regression_test.py ]; then
        log_info "Running regression boot-log pattern suite..."
        if python3 scripts/regression_test.py --timeout 60 2>&1 | tee regression_output.log; then
            log_pass "Regression pattern suite passed"
            REGRESSION_OK=1
        else
            if [ "${CI_REGRESSION_GATE:-0}" = "1" ]; then
                log_fail "Regression pattern suite reported failures (gated: CI_REGRESSION_GATE=1)"
                rc=1
            else
                log_info "Regression pattern suite reported failures — DIAGNOSTIC ONLY (see regression_output.log); set CI_REGRESSION_GATE=1 to make it gate the job"
            fi
        fi
    else
        log_skip "regression_test.py not found"
    fi

    # Kernel self-test: authoritative, fail-closed gate (see N-01 above).
    log_info "Running kernel self-test gate (timeout ${SELFTEST_TIMEOUT}s)..."
    if ! run_kernel_selftest self_test_output.log; then
        rc=1
    fi

    return $rc
}

# --- Stage 4: Code Quality ---
stage_quality() {
    local rc=0
    log_header "Stage 4: Code Quality"

    # N-03: malformed C comments (nested / stray / unterminated terminators).
    if bash scripts/check_nested_comments.sh; then
        log_pass "Comment structure check passed"
    else
        log_fail "Comment structure check failed (see output above)"
        rc=1
    fi

    # CI-008: own-header include hygiene (see script for the exact gate rule).
    if bash scripts/check_header_includes.sh; then
        log_pass "Header include check passed"
    else
        log_fail "Header include check failed (see output above)"
        rc=1
    fi

    # Check for common issues (reporting only; the count is not a gate).
    # `|| true` keeps `set -o pipefail` from aborting the script when grep
    # finds nothing (exit status 1).
    local todo_count
    todo_count=$(grep -rn "TODO\|FIXME\|HACK" kernel/ --include="*.c" --include="*.h" 2>/dev/null | wc -l || true)
    if [ "$todo_count" -lt 50 ]; then
        log_pass "TODO/FIXME count within limits (${todo_count})"
    else
        log_info "TODO/FIXME count: ${todo_count}"
    fi

    # Verify no direct user pointer dereferences (should use copy_from_user).
    local direct_user
    direct_user=$(grep -rn "memcpy.*user\|strcpy.*user" kernel/ --include="*.c" 2>/dev/null | wc -l || true)
    if [ "$direct_user" -eq 0 ]; then
        log_pass "No direct user pointer dereferences detected"
    else
        log_info "Direct user pointer dereferences: ${direct_user} (review needed)"
    fi

    return $rc
}

# --- Generate Report ---
generate_report() {
    log_header "CI Report"

    local CI_END
    local DURATION
    CI_END=$(date +%s)
    DURATION=$((CI_END - CI_START))

    echo ""
    echo "============================================"
    echo "  AuroraOS CI Regression Report"
    echo "  Date: $(date -u +'%Y-%m-%d %H:%M UTC')"
    echo "  Duration: ${DURATION}s"
    echo "============================================"
    echo ""
    echo "  Build:     $([ "$BUILD_OK" -eq 1 ] && echo 'PASS' || echo 'FAIL')"
    echo "  Smoke:     $([ "$SMOKE_OK" -eq 1 ] && echo 'PASS' || echo 'FAIL')"
    echo "  Regression:$([ "$REGRESSION_OK" -eq 1 ] && echo 'PASS' || echo 'DIAG (not gated)')"
    echo ""
    echo "  Passed:  ${PASSED}"
    echo "  Failed:  ${FAILED}"
    echo "  Skipped: ${SKIPPED}"
    echo "============================================"

    if [ "$FAILED" -gt 0 ]; then
        echo ""
        echo "  FAILURES DETECTED. Please review logs:"
        echo "    - build.log"
        echo "    - smoke_output.log"
        echo "    - regression_output.log"
        echo "    - self_test_output.log"
        return 1
    fi

    echo ""
    echo "  All checks passed."
    return 0
}

# --- Main ---
main() {
    cd "$(dirname "$0")/.." || exit 2

    log_header "AuroraOS CI Pipeline v4.5.2"

    local rc=0
    case "${1:-full}" in
        --quick)
            stage_build || exit 2
            stage_smoke || exit 1
            ;;
        --report)
            generate_report
            exit $?
            ;;
        full|*)
            if ! stage_build; then
                generate_report || true
                exit 2
            fi
            stage_smoke || rc=1
            stage_regression || rc=1
            stage_quality || rc=1
            generate_report || rc=1
            exit "$rc"
            ;;
    esac
}

main "$@"
