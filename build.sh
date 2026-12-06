#!/usr/bin/env bash
# =============================================================================
#  AuroraOS Convenience Build Script
#  ─────────────────────────────────────────────────────────────────────────────
#  Inspired by CoolPotOS build.sh, provides one-command build & run.
#
#  Usage:
#    ./build.sh              - Release build ISO + run in QEMU
#    ./build.sh debug        - Debug build ISO + run in QEMU
#    ./build.sh iso          - Build ISO only
#    ./build.sh clean        - Clean build artifacts
#    ./build.sh format       - Format source code
#    ./build.sh test         - Build and run self-tests in QEMU (fail-closed)
#    ./build.sh docker       - Build using Docker
# =============================================================================

set -euo pipefail

# ── Configuration ────────────────────────────────────────────────────────────
QEMU_MEM="${QEMU_MEM:-256M}"
QEMU_EXTRA="${QEMU_EXTRA:--no-reboot -nographic}"
ISO_FILE="${ISO_FILE:-os.iso}"
PROJECT_ROOT="$(cd "$(dirname "$0")" && pwd)"
# Seconds to wait for the kernel's own self-test verdict before failing.
TEST_TIMEOUT="${TEST_TIMEOUT:-180}"

# ── Color helpers ────────────────────────────────────────────────────────────
RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
BLUE='\033[0;34m'
NC='\033[0m' # No Color

info()  { echo -e "${BLUE}[INFO]${NC}  $*"; }
ok()    { echo -e "${GREEN}[OK]${NC}    $*"; }
warn()  { echo -e "${YELLOW}[WARN]${NC}  $*"; }
err()   { echo -e "${RED}[ERROR]${NC} $*"; }

# ── Check dependencies ───────────────────────────────────────────────────────
# FIXED (v4.6.0): RPT-§16.2 — the old check always required QEMU (even for
# `./build.sh iso`/`clean`/`format`) and never checked the tools the ISO
# target actually needs (grub-mkrescue, xorriso, mtools, python3), so a
# machine following the docs could fail halfway through the build.
# FIXED (v4.9.3): SQFS-DEP — the ISO target also hard-depends on mksquashfs
# (scripts/build_squashfs_image.sh exits 1 when it is absent), so a missing
# squashfs-tools is now reported up front by the same check.
check_build_deps() {
    local missing=()
    for cmd in make grub-mkrescue xorriso mcopy mksquashfs python3; do
        if ! command -v "$cmd" &>/dev/null; then
            missing+=("$cmd")
        fi
    done
    if [ ${#missing[@]} -gt 0 ]; then
        err "Missing build dependencies: ${missing[*]}"
        echo "Install with: sudo apt install build-essential xorriso grub-pc-bin mtools squashfs-tools python3"
        exit 1
    fi
    ok "Build dependencies satisfied"
}

check_run_deps() {
    if ! command -v qemu-system-x86_64 &>/dev/null; then
        err "qemu-system-x86_64 not found"
        echo "Install with: sudo apt install qemu-system-x86"
        exit 1
    fi
}

# ── QEMU invocation (kept in sync with the Makefile `run` target) ────────────
# FIXED (v4.6.0): RPT-§16.2 — `-cpu max` is required (SMEP/SMAP/RDRAND/TSC
# probing) and the echo-test port is bound to loopback only.
qemu_run() {
    check_run_deps
    local extra=()
    if [ -n "$QEMU_EXTRA" ]; then
        # shellcheck disable=SC2206  # intentional word splitting of user args
        extra=($QEMU_EXTRA)
    fi
    qemu-system-x86_64 -m "${QEMU_MEM}" -cpu max -cdrom "${ISO_FILE}" \
        "${extra[@]}" \
        -netdev user,id=net0,hostfwd=tcp:127.0.0.1:8080-:7 \
        -device virtio-net-pci,netdev=net0
}

# ── Build commands ───────────────────────────────────────────────────────────
do_build_release() {
    info "Building Release..."
    make clean 2>/dev/null || true
    make BUILD_TYPE=release iso
    ok "Release build complete: ${ISO_FILE}"
}

do_build_debug() {
    info "Building Debug..."
    make clean 2>/dev/null || true
    # FIXED (v4.6.0): RPT-§16.2 — `make debug iso` built the debug kernel
    # into build/debug and then created the ISO from the *release* kernel.
    # BUILD_TYPE=debug makes the iso target consume the debug kernel.
    make BUILD_TYPE=debug iso
    ok "Debug build complete: ${ISO_FILE}"
}

do_iso() {
    info "Building ISO..."
    make iso
    ok "ISO build complete: ${ISO_FILE}"
}

do_clean() {
    info "Cleaning build artifacts..."
    make distclean
    ok "Clean complete"
}

do_format() {
    info "Formatting source code..."
    if [ -f "${PROJECT_ROOT}/format.sh" ]; then
        bash "${PROJECT_ROOT}/format.sh"
    else
        warn "format.sh not found, skipping"
    fi
}

do_run() {
    if [ ! -f "${ISO_FILE}" ]; then
        do_build_release
    fi
    info "Starting QEMU (${QEMU_MEM} RAM)..."
    qemu_run
}

# FIXED (v4.6.0): RPT-§16.2 — `./build.sh test` could not fail: a missing
# self-test banner only produced a warning and the script returned 0, so a
# panic or an entirely absent self-test run still looked like success.  The
# test now boots with a file-backed serial port, waits for the kernel's own
# verdict line, and exits non-zero on panic / FAIL / timeout.
do_test() {
    check_run_deps
    info "Building and running self-tests (timeout ${TEST_TIMEOUT}s)..."
    make clean 2>/dev/null || true
    make BUILD_TYPE=debug iso
    rm -f qemu_test.log

    qemu-system-x86_64 -m "${QEMU_MEM}" -cpu max -cdrom "${ISO_FILE}" \
        -display none -no-reboot -serial file:qemu_test.log &
    local qemu_pid=$!
    local booted=0
    local i
    for i in $(seq 1 "${TEST_TIMEOUT}"); do
        if grep -qE 'All Tests Passed \([0-9]+ executed, [0-9]+ recorded, 0 failed\)' \
                qemu_test.log 2>/dev/null; then
            booted=1
            break
        fi
        if grep -qE 'KERNEL PANIC|Selftest FAILED|Selftest record INCOMPLETE' \
                qemu_test.log 2>/dev/null; then
            break
        fi
        if ! kill -0 "$qemu_pid" 2>/dev/null; then
            break
        fi
        sleep 1
    done
    kill "$qemu_pid" 2>/dev/null || true
    wait "$qemu_pid" 2>/dev/null || true

    if [ "$booted" -eq 1 ]; then
        grep -E 'All Tests Passed \(' qemu_test.log | tail -1
        ok "All self-tests passed (${i}s)."
    else
        err "Self-tests did not pass (waited ${TEST_TIMEOUT}s)."
        echo "--- last 40 serial lines ---"
        tail -40 qemu_test.log 2>/dev/null || echo "(no serial log)"
        exit 1
    fi
}

do_docker() {
    info "Building with Docker..."
    if ! command -v docker &>/dev/null; then
        err "Docker not found. Install Docker first."
        exit 1
    fi
    docker build -t aurora-os .
    mkdir -p output
    docker run --rm -v "$(pwd)/output:/output" aurora-os
    ok "Docker build complete (check output/ directory)"
}

# ── Main ─────────────────────────────────────────────────────────────────────
case "${1:-}" in
    debug)
        check_build_deps
        do_build_debug
        do_run
        ;;
    iso)
        check_build_deps
        do_iso
        ;;
    clean)
        do_clean
        ;;
    format)
        check_build_deps
        do_format
        ;;
    test)
        check_build_deps
        do_test
        ;;
    docker)
        do_docker
        ;;
    help|--help|-h)
        echo "AuroraOS Build Script"
        echo ""
        echo "Usage: $0 [command]"
        echo ""
        echo "Commands:"
        echo "  (none)        Release build + run in QEMU"
        echo "  debug         Debug build + run in QEMU"
        echo "  iso           Build ISO only"
        echo "  clean         Clean build artifacts (make distclean)"
        echo "  format        Format source code"
        echo "  test          Build and run self-tests (fails on panic/timeout)"
        echo "  docker        Build using Docker"
        echo "  help          Show this help"
        ;;
    *)
        check_build_deps
        do_build_release
        do_run
        ;;
esac
