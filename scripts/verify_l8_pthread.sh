#!/bin/bash
# ================================================================
# verify_l8_pthread.sh - acceptance for L8 (self-developed pthread)
#
#   docs/ROADMAP.md（1.0 差距清单） 的 L8 要求"能直接跑真实 pthread 程序"。
#   这一项在本仓库里的落地形态是**自研**的 pthread 层（userspace/pthread.c，
#   不依赖任何第三方库），内核侧补齐了 clone 的 tid/tls 参数与线程退出语义。
#
#   验收内容（全部来自 guest 串口输出，逐行断言）：
#     - 4 个线程 create + join，join 返回值正确
#     - futex 互斥量保护下的计数精确（4 x 2000）
#     - 线程私有数据（pthread_getspecific/setspecific）互不串线
#     - **线程退出后进程级资源仍然完好**（mmap 页、malloc 块、创建于线程之前的
#       管道）—— 这一条正是"线程退出误拆进程"那个缺陷的回归测试
#     - 延迟取消在取消点生效（retval == PTHREAD_CANCELED）
#     - detached 线程能正常完成并被回收
#
# Usage: scripts/verify_l8_pthread.sh [kvm|tcg]     (default kvm)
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
WORK="$(mktemp -d /tmp/verify_l8.XXXXXX)" || exit 2
FAILS=0

fail() { echo "  [FAIL] $*"; FAILS=$((FAILS + 1)); }
pass() { echo "  [PASS] $*"; }
info() { echo "  ....  $*"; }
cleanup() { rm -rf "$WORK"; }
trap cleanup EXIT

echo "=== L8 pthread acceptance (accel=$ACCEL, timeout=${TIMEOUT}s) ==="

info "building kernel + user-space programs + ISO"
make -j1 WERROR=1 >"$WORK/build.log" 2>&1 || {
    tail -25 "$WORK/build.log"; echo "RESULT: FAIL (build)"; exit 1
}
make iso >"$WORK/iso.log" 2>&1 || {
    tail -15 "$WORK/iso.log"; echo "RESULT: FAIL (iso)"; exit 1
}

info "running /pthread_test over the serial shell"
python3 scripts/interactive_shell_test.py \
    --accel "$SHELL_ACCEL" \
    --boot-timeout "$TIMEOUT" --total-timeout "$TIMEOUT" \
    --cmd "exec /pthread_test" \
    --log "$WORK/pthread.log" --raw-log "$WORK/pthread_raw.log" \
    >"$WORK/shell.out" 2>&1
if [ $? -eq 0 ]; then
    pass "interactive shell session completed"
else
    fail "interactive shell session failed"
    tail -12 "$WORK/shell.out" | sed 's/^/       /'
fi

M="$WORK/pthread.log"
check_m() {
    local name="$1"
    if grep -aqF "$name" "$M"; then pass "$name"; else fail "$name (missing)"; fi
}

check_m "PTHREAD: mmap page ready"
check_m "PTHREAD: pipe created"
check_m "PTHREAD: created 4/4 workers"
check_m "PTHREAD: joined 4/4, retvals_ok=1, counter=8000 (want 8000)"
check_m "PTHREAD: tls isolated across 4 threads"
check_m "PTHREAD: process state intact after thread exit (mmap+heap+pipe)"
check_m "PTHREAD: cancel delivered at cancellation point"
check_m "PTHREAD: detached worker completed"

# FIXED (1.0): the 1.0 pthread layer added cond/rwlock/once/barrier/shared-fd/
# cleanup/pthread_kill, and pthread_test.c exercises all of them -- but this
# script only asserted the pre-1.0 lines, and its negative check greps
# "PTHREAD: FAIL", which does not match the new lines' "FAILED" suffix.  A
# broken condition variable would therefore still have printed RESULT: PASS.
check_m "PTHREAD: cond wait/signal delivered"
check_m "PTHREAD: rwlock consistent (torn=0)"
check_m "PTHREAD: once ran 1 time(s) across 4 threads"
check_m "PTHREAD: barrier released 4/4"
check_m "PTHREAD: shared fd across threads works"
check_m "PTHREAD: cleanup handler ran on cancel"
check_m "PTHREAD: pthread_kill rc=0"
check_m "PTHREAD: join self -> EDEADLK"
check_m "PTHREAD: equal ok"
check_m "PTHREAD: ALL OK"

# 负向检查：不允许出现任何 PTHREAD: FAIL 行（含新接口的 "FAILED" 形式）
if grep -aqE "PTHREAD: .*FAIL" "$M"; then
    fail "PTHREAD: FAIL line present"
    grep -aF "PTHREAD: FAIL" "$M" | head -5 | sed 's/^/       /'
else
    pass "no PTHREAD: FAIL line"
fi

echo
if [ "$FAILS" -eq 0 ]; then
    echo "RESULT: PASS (L8 pthread: create/join/TLS/mutex/cancel + thread-exit isolation)"
    exit 0
fi
echo "RESULT: FAIL ($FAILS criterion(s) failed)"
exit 1
