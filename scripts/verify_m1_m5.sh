#!/bin/bash
# ================================================================
# verify_m1_m5.sh - acceptance for M1..M5 (docs/RELEASE-1.0-BACKLOG.md)
#
#   M1 epoll socket readiness : single-threaded epoll client, 3 TCP conns
#   M2 RFC 5961 RST check     : forged out-of-window RST ignored, in-window resets
#   M3 AF_UNIX close lock order: 100k socketpair+close, contended closes
#   M4 futex lost wakeup      : kernel wait protocol + 2-process ping-pong
#   M5 pipe ring lifetime     : 100k pipe create/destroy
#
# Two layers per item: the kernel self-test (boot log) and a user-space
# program (mstress) that drives the same paths through the syscall ABI.
#
# Usage: scripts/verify_m1_m5.sh [kvm|tcg]     (default kvm)
# Exit:  0 only when every criterion passed; prints RESULT: PASS/FAIL.
# ================================================================
set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" && pwd)"
ROOT="$(dirname "$SCRIPT_DIR")"
cd "$ROOT" || { echo "RESULT: FAIL (cannot cd to $ROOT)"; exit 2; }

ACCEL="${1:-${AURORA_ACCEL:-kvm}}"
case "$ACCEL" in
    kvm) QEMU_ACCEL=(-accel kvm -cpu max);              SHELL_ACCEL="kvm" ;;
    tcg) QEMU_ACCEL=(-accel tcg,thread=multi -cpu max); SHELL_ACCEL="tcg,thread=multi" ;;
    *)   QEMU_ACCEL=(-accel "$ACCEL" -cpu max);         SHELL_ACCEL="$ACCEL" ;;
esac
TIMEOUT="${AURORA_VERIFY_TIMEOUT:-600}"
WORK="$(mktemp -d /tmp/verify_m15.XXXXXX)" || exit 2
FAILS=0

fail() { echo "  [FAIL] $*"; FAILS=$((FAILS + 1)); }
pass() { echo "  [PASS] $*"; }
info() { echo "  ....  $*"; }
cleanup() { rm -rf "$WORK"; }
trap cleanup EXIT

echo "=== M1..M5 acceptance (accel=$ACCEL, timeout=${TIMEOUT}s) ==="

info "building kernel + user-space programs + ISO"
make -j1 WERROR=1 >"$WORK/build.log" 2>&1 || {
    tail -25 "$WORK/build.log"; echo "RESULT: FAIL (build)"; exit 1
}
make iso >"$WORK/iso.log" 2>&1 || {
    tail -15 "$WORK/iso.log"; echo "RESULT: FAIL (iso)"; exit 1
}

# ---------------------------------------------------------------- kernel
BOOT_LOG="$WORK/boot.log"
info "booting for the kernel self-test (verdict-based, no fixed sleep)"
AURORA_BOOT_TIMEOUT="$TIMEOUT" AURORA_QEMU_LOG="$BOOT_LOG" \
    python3 scripts/run_qemu_test.py >"$WORK/selftest.out" 2>&1
rc=$?
[ "$rc" -eq 0 ] && pass "kernel self-test verdict: all passed" \
                || fail "kernel self-test failed (rc=$rc)"
tail -4 "$WORK/selftest.out" | sed 's/^/       /'

check_boot() {
    local name="$1"
    if grep -aqF "$name" "$BOOT_LOG"; then pass "$name"; else fail "$name (missing)"; fi
}
check_boot "[PASS] M1: install established test TCP socket"
check_boot "[PASS] M1: epoll_ctl ADD on TCP fd"
check_boot "[PASS] M1: idle TCP socket not reported ready"
check_boot "[PASS] M1: epoll_wait(timeout) sleeps instead of spinning"
check_boot "[PASS] M1: TCP data makes epoll report POLLIN"
check_boot "[PASS] M2: out-of-window RST does not reset the connection"
check_boot "[PASS] M2: in-window RST still resets the connection"
check_boot "[PASS] M3: 100000 AF_UNIX socketpair create/close cycles"
check_boot "[PASS] M4: FUTEX_WAIT with mismatched value -> EAGAIN"
check_boot "[PASS] M4: FUTEX_WAIT enqueues and times out"
check_boot "[PASS] M4: FUTEX_WAKE with no waiter returns 0"
check_boot "[PASS] M5: 100000 pipe create/destroy cycles"
check_boot "[PASS] M5: data intact after pipe churn"

# ------------------------------------------------------------- user space
# M1 needs a TCP peer that is not the guest's own loopback (in-guest
# loopback TCP is a separate, documented limitation).  QEMU user-mode
# networking maps the host loopback to 10.0.2.2, so a host-side echo
# server is a real remote peer from the guest's point of view.
ECHO_PORT=5555
python3 tools/tcp_echo_server.py "$ECHO_PORT" >"$WORK/echo.out" 2>&1 &
ECHO_PID=$!
trap 'kill $ECHO_PID 2>/dev/null; cleanup' EXIT
sleep 0.5

info "running /mstress all (peer 10.0.2.2:$ECHO_PORT) over the serial shell"
python3 scripts/interactive_shell_test.py \
    --accel "$SHELL_ACCEL" \
    --boot-timeout "$TIMEOUT" --total-timeout "$TIMEOUT" \
    --qemu-arg=-netdev --qemu-arg=user,id=net0 \
    --qemu-arg=-device --qemu-arg=virtio-net-pci,netdev=net0 \
    --cmd "exec /mstress all 500 10.0.2.2 $ECHO_PORT" \
    --log "$WORK/mstress.log" --raw-log "$WORK/mstress_raw.log" \
    >"$WORK/mstress.out" 2>&1
[ $? -eq 0 ] && pass "interactive shell session completed" \
             || fail "interactive shell session failed"

M="$WORK/mstress.log"
check_m() {
    local name="$1"
    if grep -aqF "$name" "$M"; then pass "$name"; else fail "$name (missing)"; fi
}
check_m "mstress: M1 3/3 connections established"
check_m "MSTRESS: epoll OK"
check_m "MSTRESS: unix OK (500/500 socketpair+close cycles, dgram)"
check_m "MSTRESS: unix-stream OK (300/300 socketpair+close cycles)"
check_m "MSTRESS: unix-contended OK"
check_m "MSTRESS: futex OK (eagain=1 timeout=1 wake=1)"
check_m "MSTRESS: pipe OK (500/500 create+close cycles)"
check_m "MSTRESS: ALL OK"

echo
if [ "$FAILS" -eq 0 ]; then
    echo "RESULT: PASS (M1..M5, kernel + user space)"
    exit 0
fi
echo "RESULT: FAIL ($FAILS criterion(s) failed)"
exit 1
