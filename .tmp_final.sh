#!/bin/bash
# Temporary: final S2 verification bundle (not committed).
set -u
cd /mnt/d/自制操作系统/.wt/kgdb || exit 1
FASTBOOT=/mnt/d/自制操作系统/.ci/fastboot.sh
WS=/mnt/d/自制操作系统/.wt/kgdb

echo "########## 1. pre-build: bash -n verify script ##########"
bash -n scripts/verify_s2_kgdb.sh && echo "verify_s2_kgdb.sh syntax OK"
chmod +x scripts/verify_s2_kgdb.sh

echo "########## 2. committed verify script (KVM) ##########"
AURORA_ACCEL=kvm KEEP_LOGS=1 bash scripts/verify_s2_kgdb.sh 2>&1 | tail -45
VRC=${PIPESTATUS[0]}
echo "VERIFY_SCRIPT_RC=$VRC"

echo "########## 3. build UEFI loader ##########"
make -j"$(nproc)" WERROR=1 uefi >/tmp/s2_uefi_build.log 2>&1; echo "uefi_build_rc=$?"
grep -E -e warning: -e error: /tmp/s2_uefi_build.log | head -5
ls -la build/BOOTX64.EFI build/kernel.elf 2>&1

echo "########## 4. BIOS regression (fastboot, no kgdb cmdline) ##########"
FAST_WS=$WS AURORA_ACCEL=kvm FAST_LOG=/tmp/s2_fb_bios.log \
    bash "$FASTBOOT" bios 1 180 2>&1 | tail -12

echo "########## 5. UEFI regression (fastboot, no kgdb cmdline) ##########"
FAST_WS=$WS AURORA_ACCEL=kvm FAST_LOG=/tmp/s2_fb_uefi.log \
    bash "$FASTBOOT" uefi 180 2>&1 | tail -12

echo "########## 6. make check-eol ##########"
make check-eol 2>&1 | tail -3

echo "########## 7. evidence excerpts (final verify logs) ##########"
DIR=$(ls -dt /tmp/aurora_s2_kgdb.* 2>/dev/null | head -1)
echo "EVIDENCE_DIR=$DIR"
P1="$DIR/console-phase1.log"
P2="$DIR/console-phase2.log"
T1="$DIR/gdb-phase1.log"
T2="$DIR/gdb-phase2.log"
echo "----- 7a. kgdb self-test PASS lines (phase1 boot) -----"
grep -a 'kgdb:' "$P1" | head -12
echo "----- 7b. guest KGDB/S2 console lines (phase1) -----"
grep -a -e 'KGDB' -e 'All Tests Passed' -e 'System Ready' "$P1" | head -25
echo "----- 7c. guest late-attach console lines (phase2) -----"
grep -a -e 'debugger traffic' -e 'breakpoint stop' -e 'All Tests Passed' "$P2" | head -20
echo "----- 7d. gdb phase-1 transcript: session -----"
grep -a -e 'Breakpoint 1' -e '(gdb) continue' -e '(gdb) bt' -e '(gdb) stepi' -e 'ri[p|sp] ' -e '^#0' -e '^#1' -e 'detached' -e 'PY:' -e 'Remote debugging' "$T1" | head -40
echo "----- 7e. gdb phase-1 wire protocol highlights -----"
grep -a -e 'Packet received: S05' -e 'Packet received: OK' -e 'Sending packet: \$Z0' -e 'Sending packet: \$z0' -e 'Sending packet: \$g' -e 'Sending packet: \$D' -e 'Packet received: PacketSize' "$T1" | head -14
echo "----- 7f. gdb phase-2 (late attach) transcript -----"
grep -a -e 'PY:' -e 'info registers rip' -e 'ri[p] ' "$T2" | head -10
echo "----- 7g. BIOS regression banner -----"
grep -a -e 'All Tests Passed' -e 'KGDB RSP stub armed' -e 'Kernel debugger initialized' /tmp/s2_fb_bios.log | head -5
echo "----- 7h. UEFI regression banner -----"
grep -a -e 'All Tests Passed' -e 'KGDB RSP stub armed' -e 'Kernel debugger initialized' /tmp/s2_fb_uefi.log | head -5
echo "########## DONE ##########"
