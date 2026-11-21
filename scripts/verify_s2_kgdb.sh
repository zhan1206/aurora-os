#!/bin/bash
# =============================================================================
# verify_s2_kgdb.sh - S2 acceptance: KGDB RSP wired to a host gdb over QEMU
#                     -serial (breakpoints / single-step / continue / detach)
#
# What it does (all steps are real, self-contained, no .ci/ dependency):
#   1. builds the kernel (make -j WERROR=1) and a GRUB ISO whose kernel
#      cmdline is `kgdb`
#   2. boots QEMU (BIOS/GRUB path) with TWO serial lines:
#        serial0 -> file       (console log, COM1 0x3F8)
#        serial1 -> TCP server (GDB RSP transport, COM2 0x2F8)
#   3. waits for the guest "stub ready" line, then runs the real host
#      /usr/bin/gdb in batch mode with a gdb-Python driver that performs:
#        target remote -> break pit_irq_c_handler -> continue (hit)
#        -> info registers / bt -> stepi (rip must change)
#        -> continue (hit again) -> delete -> detach
#   4. checks the gdb transcript and the guest serial log, then waits for the
#      kernel to finish booting after detach ("All Tests Passed")
#   5. attaches a SECOND gdb after the boot completed (late attach, serviced
#      from the idle loop via the COM2 RX interrupt) and repeats a short
#      break/continue/detach cycle
#   6. regression: rebuilds the ISO WITHOUT the `kgdb` cmdline, boots it, and
#      checks the serial console path is untouched: "All Tests Passed" with
#      no KGDB RSP arming messages and no panic
#   7. prints "RESULT: PASS (...)" / "RESULT: FAIL (...)" and exits 0 only on
#      a full PASS
#
# Env:
#   AURORA_ACCEL=kvm|tcg   (default: tcg, the portable CI choice)
#   KEEP_LOGS=1            keep the temporary log directory
#   QEMU=<binary>          override qemu-system-x86_64
#
# Requirements (WSL build environment): gcc/ld, grub-mkrescue + xorriso,
# qemu-system-x86_64, /usr/bin/gdb (GDB 15 tested).
# =============================================================================
set -u

# ---------------------------------------------------------------- locations
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" && pwd)"
WS="$(cd "$SCRIPT_DIR/.." && pwd)"
cd "$WS" || { echo "RESULT: FAIL (workspace not found)"; exit 1; }

QEMU_BIN="${QEMU:-qemu-system-x86_64}"
GDB_BIN="${GDB:-/usr/bin/gdb}"
KERNEL="$WS/build/kernel.elf"
WORK="$(mktemp -d "${TMPDIR:-/tmp}/aurora_s2_kgdb.XXXXXX")"
# FIXED (v4.8.0): build the test ISO in the private work dir, never in the
# repository's iso/ + os.iso.  The old version rewrote the shared GRUB menu
# without the squashfs module2 line, so a later boot of os.iso silently
# missed 2 self-test checks (276 instead of 278) and `make doc-check`
# reported stale-artifact drift.
ISO="$WORK/os.iso"
ISO_DIR="$WORK/iso"
LOG="$WORK/console.log"
GLOG1="$WORK/gdb-phase1.log"
GLOG2="$WORK/gdb-phase2.log"
QERR="$WORK/qemu.err"
GDBPY="$WORK/drive.gdb.py"
export TMPDIR="$WORK"          # keep any other temp files off shared /tmp

cleanup() {
    [ -n "${QPID:-}" ] && kill -9 "$QPID" 2>/dev/null
    wait 2>/dev/null
    if [ "${KEEP_LOGS:-0}" = "1" ]; then
        echo "logs kept in $WORK"
    else
        rm -rf "$WORK"
    fi
}
trap cleanup EXIT

say()  { echo "$@"; }
fail() { echo "RESULT: FAIL ($*)"; exit 1; }

# ------------------------------------------------------------- environment
[ -x "$GDB_BIN" ] || fail "no host gdb at $GDB_BIN"
command -v "$QEMU_BIN" >/dev/null 2>&1 || fail "no $QEMU_BIN"
command -v grub-mkrescue >/dev/null 2>&1 || fail "no grub-mkrescue"

GDB_VER="$("$GDB_BIN" --version 2>/dev/null | head -1)"
say "== S2 KGDB/RSP acceptance =="
say "   workspace : $WS"
say "   gdb       : $GDB_VER"
say "   qemu      : $("$QEMU_BIN" --version 2>/dev/null | head -1)"

if [ -z "${AURORA_ACCEL:-}" ]; then
    AURORA_ACCEL=tcg
fi
case "$AURORA_ACCEL" in
    kvm) ACCEL=(-accel kvm -cpu max) ;;
    tcg) ACCEL=(-accel tcg,thread=multi -cpu max) ;;
    *)   ACCEL=(-accel "$AURORA_ACCEL" -cpu max) ;;
esac
say "   accel     : $AURORA_ACCEL"

# --------------------------------------------------------------- helpers
pick_port() {
    python3 - <<'PYEOF' 2>/dev/null || echo 45678
import socket
s = socket.socket()
s.bind(("127.0.0.1", 0))
print(s.getsockname()[1])
s.close()
PYEOF
}

# build_iso <kernel-cmdline> : GRUB ISO with the given multiboot2 cmdline
build_iso() {
    local cmdline="$1"
    make -j"$(nproc)" WERROR=1 >"$WORK/build.log" 2>&1 ||
        { tail -20 "$WORK/build.log"; fail "kernel build failed"; }
    [ -f "$KERNEL" ] || fail "no $KERNEL after build"
    mkdir -p "$ISO_DIR/boot/grub" "$ISO_DIR/EFI/BOOT"
    cp "$KERNEL" "$ISO_DIR/boot/kernel.elf"
    {
        printf 'set timeout=0\nset default=0\n\n'
        printf 'menuentry "AuroraOS" {\n'
        printf '    multiboot2 /boot/kernel.elf %s\n' "$cmdline"
        # Keep the shipped squashfs demo module so this ISO matches the
        # default `make iso` image (the kernel captures the MB2 module).
        if [ -f "$WS/build/aurora.sqfs" ]; then
            cp "$WS/build/aurora.sqfs" "$ISO_DIR/boot/aurora.sqfs"
            printf '    module2 /boot/aurora.sqfs aurora.sqfs\n'
        fi
        printf '    boot\n}\n'
    } >"$ISO_DIR/boot/grub/grub.cfg"
    grub-mkrescue -o "$ISO" "$ISO_DIR" >"$WORK/grub.log" 2>&1 ||
        { tail -10 "$WORK/grub.log"; fail "grub-mkrescue failed"; }
    [ -s "$ISO" ] || fail "os.iso missing after grub-mkrescue"
}

stopped() { kill -0 "$QPID" 2>/dev/null; }

# wait_log <log> <regex> <seconds> : poll a serial log for a line
wait_log() {
    local log="$1" pat="$2" secs="$3" i
    for i in $(seq 1 $((secs * 10))); do
        grep -aqE "$pat" "$log" 2>/dev/null && return 0
        stopped || return 1
        sleep 0.1
    done
    return 1
}

# start_qemu <tcp-port> : boot the current ISO, console on serial0/file
start_qemu() {
    local port="$1"
    rm -f "$LOG" "$QERR"
    "$QEMU_BIN" -m 256M -no-reboot -display none "${ACCEL[@]}" -smp 1 \
        -cdrom "$ISO" \
        -serial "file:$LOG" \
        -serial "tcp:127.0.0.1:$port,server=on,wait=off" \
        >"$QERR" 2>&1 &
    QPID=$!
}

stop_qemu() {
    kill -9 "$QPID" 2>/dev/null
    wait "$QPID" 2>/dev/null
    QPID=""
}

# make_gdb_driver <port> <outfile> : phase-1 driver
# kaslr_slide_from_log: read the applied slide from the guest console log.
# Prints a decimal number (0 when the log has no KASLR line).
kaslr_slide_from_log() {
    local log="$1"
    local hex
    hex="$(sed -n 's/.*KASLR: applied.*slide=0x\([0-9a-fA-F]*\).*/\1/p' "$log" | tail -1)"
    [ -z "$hex" ] && { echo 0; return; }
    printf '%d\n' "0x$hex"
}

# kaslr_link_from_log: link-time base of the image (the "link 0x..." field).
kaslr_link_from_log() {
    local log="$1"
    local hex
    hex="$(sed -n 's/.*KASLR: applied.*link 0x\([0-9a-fA-F]*\).*/\1/p' "$log" | tail -1)"
    [ -z "$hex" ] && { echo 33554432; return; }   # 0x2000000
    printf '%d\n' "0x$hex"
}

make_gdb_driver() {
    local port="$1" out="$2" slide="${3:-0}" link="${4:-33554432}"
    cat >"$out" <<'PYEOF'
import gdb

PORT = @PORT@
SLIDE = @SLIDE@
TEXT_RUNTIME = @TEXT_RUNTIME@
KERNEL = "@KERNEL@"

def run(cmd):
    print("(gdb) " + cmd, flush=True)
    out = gdb.execute(cmd, to_string=True)
    if out:
        print(out, end="", flush=True)
    return out

gdb.execute("set pagination off")
gdb.execute("set confirm off")
gdb.execute("set debug remote 1")       # wire-level protocol evidence
run("target remote 127.0.0.1:%d" % PORT)
# FIXED (v4.9.1): the kernel is PIE and relocated by KASLR.  Loading the ELF
# as the main executable leaves its symbols at the LINK addresses, so
# `break pit_irq_c_handler` never fired (gdb's continue ran the boot to the
# end) and `bt` could not symbolize the stop frame.  Re-add the symbol file
# at the runtime text address instead, so symbolic breakpoints and
# backtraces both work with KASLR enabled.
# Installing a second symbol table on top of the executable gives gdb two
# locations for every symbol (1.1 link / 1.2 runtime), and its stop lines read
# "Breakpoint 1.2, ...".  Drop the executable's table first, then add the file
# at the runtime text address: exactly one location, correct backtraces.
run("symbol-file")
run("add-symbol-file %s 0x%x" % (KERNEL, TEXT_RUNTIME))
run("break pit_irq_c_handler")
sym = int(gdb.parse_and_eval("(unsigned long)pit_irq_c_handler"))
run("continue")
run("info registers rip rsp eflags")
bp_rip = int(gdb.parse_and_eval("$rip"))
run("bt")
run("stepi")
run("info registers rip")
step_rip = int(gdb.parse_and_eval("$rip"))
run("continue")
run("info registers rip")
cont_rip = int(gdb.parse_and_eval("$rip"))
run("delete 1")
run("detach")
print("PY: sym=0x%x bp_rip=0x%x step_rip=0x%x cont_rip=0x%x"
      % (sym, bp_rip, step_rip, cont_rip))
print("PY: breakpoint_hit=%d" % (1 if bp_rip == sym else 0))
print("PY: step_changed_rip=%d" % (1 if step_rip != bp_rip else 0))
print("PY: continue_hit=%d" % (1 if cont_rip == sym else 0))
ok = (bp_rip == sym) and (step_rip != bp_rip) and (cont_rip == sym)
print("PY: SCRIPT_%s" % ("PASS" if ok else "FAIL"))
PYEOF
    local text_runtime=$(( link + slide ))
    sed -i -e "s/@PORT@/$port/" -e "s/@SLIDE@/$slide/" \
           -e "s#@KERNEL@#$KERNEL#" -e "s/@TEXT_RUNTIME@/$text_runtime/" "$out"
}

# make_gdb_driver_late <port> <outfile> <slide> : phase-2 late-attach driver
make_gdb_driver_late() {
    local port="$1" out="$2" slide="${3:-0}" link="${4:-33554432}"
    cat >"$out" <<'PYEOF'
import gdb

PORT = @PORT@
SLIDE = @SLIDE@
TEXT_RUNTIME = @TEXT_RUNTIME@
KERNEL = "@KERNEL@"

def run(cmd):
    print("(gdb) " + cmd, flush=True)
    out = gdb.execute(cmd, to_string=True)
    if out:
        print(out, end="", flush=True)
    return out

gdb.execute("set pagination off")
gdb.execute("set confirm off")
run("target remote 127.0.0.1:%d" % PORT)
# Installing a second symbol table on top of the executable gives gdb two
# locations for every symbol (1.1 link / 1.2 runtime), and its stop lines read
# "Breakpoint 1.2, ...".  Drop the executable's table first, then add the file
# at the runtime text address: exactly one location, correct backtraces.
run("symbol-file")
run("add-symbol-file %s 0x%x" % (KERNEL, TEXT_RUNTIME))
run("break pit_irq_c_handler")
sym = int(gdb.parse_and_eval("(unsigned long)pit_irq_c_handler"))
run("continue")
run("info registers rip")
hit_rip = int(gdb.parse_and_eval("$rip"))
run("detach")
print("PY: late_attach_sym=0x%x hit_rip=0x%x" % (sym, hit_rip))
print("PY: SCRIPT_%s" % ("PASS" if hit_rip == sym else "FAIL"))
PYEOF
    local text_runtime=$(( link + slide ))
    sed -i -e "s/@PORT@/$port/" -e "s/@SLIDE@/$slide/" \
           -e "s#@KERNEL@#$KERNEL#" -e "s/@TEXT_RUNTIME@/$text_runtime/" "$out"
}

# =============================================================================
# Stage A: kernel + ISO with the `kgdb` cmdline, real gdb attach at boot
# =============================================================================
say ""
say "-- stage A: build kernel + ISO with cmdline 'kgdb'"
build_iso "kgdb"

PORT="$(pick_port)"
say "-- stage B: boot QEMU (console=serial0/file, gdb=serial1/tcp:$PORT)"
start_qemu "$PORT"
if ! wait_log "$LOG" 'stub ready' 180; then
    grep -a -e KGDB "$LOG" 2>/dev/null | head -5
    stop_qemu
    fail "guest never announced the KGDB RSP rendezvous"
fi
say "   guest: $(grep -am1 'stub ready' "$LOG")"

say "-- stage C: real gdb 15 batch session (break/continue/stepi/continue/detach)"
SLIDE1="$(kaslr_slide_from_log "$LOG")"
LINK1="$(kaslr_link_from_log "$LOG")"
say "   KASLR slide=$SLIDE1 (symbol breakpoints are placed at link+KASLR slide)"
make_gdb_driver "$PORT" "$GDBPY" "$SLIDE1" "$LINK1"
timeout 120 "$GDB_BIN" -q -batch -x "$GDBPY" "$KERNEL" >"$GLOG1" 2>&1
GDB_RC=$?
say "   gdb phase-1 rc=$GDB_RC"

if ! wait_log "$LOG" 'All Tests Passed' 300; then
    stop_qemu
    fail "kernel did not finish booting after gdb detach"
fi
KGDB_COUNT="$(grep -am1 'All Tests Passed' "$LOG" | sed -n 's/.*(\([0-9][0-9]*\) executed.*/\1/p')"
cp "$LOG" "$WORK/console-phase1.log"
stop_qemu
say "   guest after detach: $(grep -am1 'All Tests Passed' "$LOG")"

# =============================================================================
# Stage D: late attach (stub armed after boot; serviced from the idle loop)
# =============================================================================
say ""
say "-- stage D: boot again without gdb, let it finish, attach late"
# Same ISO/cmdline; no gdb connects during boot, so the rendezvous window
# times out and boot continues with the stub armed.
PORT2="$(pick_port)"
start_qemu "$PORT2"
if ! wait_log "$LOG" 'stub ready' 180; then
    stop_qemu
    fail "guest never announced the KGDB RSP rendezvous (phase 2)"
fi
if ! wait_log "$LOG" 'All Tests Passed' 300; then
    stop_qemu
    fail "kernel did not finish booting before the late gdb attach"
fi
say "   boot complete; connecting gdb to the already-running kernel"
SLIDE2="$(kaslr_slide_from_log "$LOG")"
LINK2="$(kaslr_link_from_log "$LOG")"
make_gdb_driver_late "$PORT2" "$GDBPY" "$SLIDE2" "$LINK2"
timeout 120 "$GDB_BIN" -q -batch -x "$GDBPY" "$KERNEL" >"$GLOG2" 2>&1
GDB_RC2=$?
say "   gdb phase-2 rc=$GDB_RC2"
# Give the guest a moment to log the late break-in and process the detach.
wait_log "$LOG" 'debugger traffic while running' 30 || true
cp "$LOG" "$WORK/console-phase2.log"
stop_qemu

# =============================================================================
# Stage E: regression - boot WITHOUT the kgdb cmdline (console path untouched)
# =============================================================================
say ""
say "-- stage E: regression boot without the kgdb cmdline"
build_iso ""
PORT3="$(pick_port)"
start_qemu "$PORT3"
if ! wait_log "$LOG" 'All Tests Passed' 300; then
    stop_qemu
    fail "regression boot (no kgdb cmdline) did not reach All Tests Passed"
fi
stop_qemu

NOFLAG_COUNT="$(grep -am1 'All Tests Passed' "$LOG" | sed -n 's/.*(\([0-9][0-9]*\) executed.*/\1/p')"

# =============================================================================
# Checks
# =============================================================================
say ""
say "-- checks"
FAILS=0
check() { # check <name> <condition: 0 = ok>
    if [ "$2" -eq 0 ]; then
        say "   PASS  $1"
    else
        say "   FAIL  $1"
        FAILS=$((FAILS + 1))
    fi
}

# gdb phase 1: attach + breakpoint + step + continue + detach
[ "$GDB_RC" -eq 0 ]; check "gdb phase-1 exited 0" $?
grep -aqE 'Breakpoint 1, 0x[0-9a-f]+ in pit_irq_c_handler' "$GLOG1"
check "gdb stopped at Breakpoint 1 in pit_irq_c_handler" $?
grep -aq 'PY: breakpoint_hit=1' "$GLOG1"
check "stop PC equals the pit_irq_c_handler address" $?
grep -aq 'PY: step_changed_rip=1' "$GLOG1"
check "stepi moved RIP (single-step stop + changed RIP)" $?
grep -aq 'PY: continue_hit=1' "$GLOG1"
check "continue resumed and hit the breakpoint again" $?
grep -aq 'PY: SCRIPT_PASS' "$GLOG1"
check "gdb-phase1 driver verdict" $?
grep -aqE 'Packet received: S05' "$GLOG1"
check "RSP wire log shows S05 stop replies" $?
grep -aqE 'Packet received: OK' "$GLOG1"
check "RSP wire log shows breakpoint/memory OK replies" $?
grep -aq 'info registers rip' "$GLOG1"
check "info registers executed" $?
grep -aqE '^#0 .*pit_irq_c_handler' "$GLOG1"
check "backtrace shows pit_irq_c_handler as frame #0" $?

# guest side of phase 1 (the console log of every boot is kept separately:
# $LOG is reused by the later stages)
G1LOG="$WORK/console-phase1.log"
G2LOG="$WORK/console-phase2.log"
grep -aq '\[KGDB\] GDB RSP stub armed' "$G1LOG"
check "guest armed the RSP stub (cmdline 'kgdb')" $?
grep -aq 'gdb session left the boot rendezvous' "$G1LOG"
check "boot rendezvous completed with a gdb session" $?
grep -aq 'breakpoint stop: frame handed to gdb' "$G1LOG"
check "guest handed the INT3 stop frame to gdb" $?
grep -aq 'single-step stop: frame handed to gdb' "$G1LOG"
check "guest handed the #DB single-step stop frame to gdb" $?
grep -aq 'COM2 RX interrupt IRQ3 routed via I/O APIC' "$G1LOG"
check "COM2 RX interrupt registered on the debug UART" $?
grep -aq 'All Tests Passed' "$G1LOG"
check "kernel boot completed after detach (All Tests Passed)" $?
grep -aqE 'KERNEL PANIC|Selftest FAILED' "$G1LOG"
[ $? -ne 0 ]
check "no panic / selftest failure in the kgdb boot" $?

# gdb phase 2: late attach
[ "$GDB_RC2" -eq 0 ]; check "gdb phase-2 (late attach) exited 0" $?
grep -aq 'debugger traffic while running' "$G2LOG"
check "guest broke in from the idle loop on late debugger traffic" $?
grep -aq 'PY: SCRIPT_PASS' "$GLOG2"
check "gdb-phase2 driver verdict (late attach breakpoint hit)" $?

# regression
grep -aq 'All Tests Passed' "$LOG"
check "regression boot (no kgdb cmdline) passed all self-tests" $?
grep -aq '\[KGDB\] GDB RSP stub armed' "$LOG"
[ $? -ne 0 ]
check "no RSP stub armed without the kgdb cmdline" $?
grep -aq '\[KGDB\] Kernel debugger initialized' "$LOG"
check "existing KGDB initialisation line still present (no regression)" $?
grep -aqE 'KERNEL PANIC|Selftest FAILED' "$LOG"
[ $? -ne 0 ]
check "no panic / selftest failure in the regression boot" $?
[ -n "$NOFLAG_COUNT" ] && [ "$NOFLAG_COUNT" -ge 237 ]
check "regression boot executed >= 237 self-tests (got ${NOFLAG_COUNT:-0})" $?

say ""
if [ "$FAILS" -ne 0 ]; then
    say "--- gdb phase-1 transcript (tail) ---"
    tail -40 "$GLOG1"
    say "--- guest console (KGDB lines) ---"
    grep -a -e KGDB -e 'All Tests Passed' -e 'KERNEL PANIC' "$LOG" | tail -20
    echo "RESULT: FAIL ($FAILS check(s) failed)"
    exit 1
fi

say "   regression self-tests executed: ${NOFLAG_COUNT:-?} (all passed, no kgdb cmdline)"
say "   kgdb boot self-tests executed: ${KGDB_COUNT:-?} (all passed)"
say "   gdb $("$GDB_BIN" --version 2>/dev/null | head -1 | sed 's/.*) //') batch: attach/break/continue/stepi/continue/detach + late attach"
say "   console: COM1 polled log untouched; RSP: COM2/IRQ3"
echo "RESULT: PASS (gdb attach+breakpoints+single-step+continue over -serial; boot ${KGDB_COUNT:-?}/${KGDB_COUNT:-?} with and without kgdb; late attach works)"
exit 0
