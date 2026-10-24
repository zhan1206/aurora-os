#!/bin/bash
# AuroraOS WSL harness: build / iso / run variants (BIOS, SMP, NET, UEFI) with logs.
set -u
# FIXED (v4.6.0): RPT-§16.2 — derive the root from the script location.
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" && pwd)"
WS="$(dirname "$SCRIPT_DIR")"
cd "$WS" || exit 1
LOG="$WS/scripts/logs"
mkdir -p "$LOG" 2>/dev/null || true

QEMU_ARGS_COMMON=(-m 256M -no-reboot -display none)

wait_ready() {  # $1 = logfile, $2 = timeout secs
  local f="$1" t="${2:-90}" i=0
  while [ "$i" -lt "$((t*2))" ]; do
    if grep -qE "All Tests Passed|KERNEL PANIC|System halted|\[ System Ready \]" "$f" 2>/dev/null; then return 0; fi
    sleep 0.5; i=$((i+1))
  done
  return 1
}

case "${1:-help}" in
  build)
    make -j"$(nproc)" 2>&1 | grep -Ev '^/usr/local/bin|^mkdir' | tail -30
    echo "BUILD_EXIT=${PIPESTATUS[0]}"
    ls -l build/kernel.elf
    ;;

  iso)
    make iso >/dev/null 2>&1
    if [ -f os.iso ]; then ls -l os.iso; else echo "ISO FAILED"; exit 1; fi
    ;;

  bios)   # $2 = smp count, $3 = timeout secs
    SMP="${2:-1}"; T="${3:-90}"
    rm -f "$LOG/bios_smp$SMP.log"
    timeout "$((T+15))" qemu-system-x86_64 "${QEMU_ARGS_COMMON[@]}" -smp "$SMP" \
      -cdrom os.iso -serial "file:$LOG/bios_smp$SMP.log" >/dev/null 2>&1
    echo "=== bios smp=$SMP  lines=$(wc -l < "$LOG/bios_smp$SMP.log")"
    grep -cE '^\s*\[ *PASS|PASS ' "$LOG/bios_smp$SMP.log" 2>/dev/null | sed 's/^/PASS_lines=/'
    grep -E 'All Tests Passed|KERNEL PANIC|Assertion|System halted' "$LOG/bios_smp$SMP.log" | head -5
    ;;

  net)    # $2 = timeout secs
    T="${2:-90}"
    rm -f "$LOG/net_e2e.log" "$LOG/net.pcap"
    timeout "$((T+15))" qemu-system-x86_64 "${QEMU_ARGS_COMMON[@]}" -smp 1 \
      -cdrom os.iso -serial "file:$LOG/net_e2e.log" \
      -device virtio-net-pci,netdev=n0,mac=52:54:00:12:34:56 \
      -netdev user,id=n0,hostfwd=tcp:127.0.0.1:5555-:7,hostfwd=udp:127.0.0.1:5556-:7 \
      -object filter-dump,id=f1,netdev=n0,file="$LOG/net.pcap" >/dev/null 2>&1
    echo "=== net lines=$(wc -l < "$LOG/net_e2e.log") pcap=$(stat -c%s "$LOG/net.pcap" 2>/dev/null || echo 0)"
    grep -E 'tx timeout|buffer leaked|dhcp:|Echo|echo:|net: interface|eth0' "$LOG/net_e2e.log" | head -25
    ;;

  uefi)   # $2 = timeout secs
    T="${2:-90}"
    OVMF_CODE=""
    for c in /usr/share/OVMF/OVMF_CODE_4M.fd /usr/share/OVMF/OVMF_CODE.fd /usr/share/ovmf/OVMF.fd; do
      [ -f "$c" ] && OVMF_CODE="$c" && break
    done
    OVMF_VARS=""
    for v in /usr/share/OVMF/OVMF_VARS_4M.fd /usr/share/OVMF/OVMF_VARS.fd; do
      [ -f "$v" ] && OVMF_VARS="$v" && break
    done
    if [ -z "$OVMF_CODE" ]; then echo "NO OVMF FIRMWARE in WSL"; exit 3; fi
    echo "OVMF=$OVMF_CODE VARS=$OVMF_VARS"
    cp "$OVMF_VARS" "$LOG/ovmf_vars_test.fd" 2>/dev/null || true
    rm -f "$LOG/uefi.log"
    timeout "$((T+15))" qemu-system-x86_64 -m 256M -no-reboot -display none -smp 1 \
      -drive if=pflash,format=raw,readonly=on,file="$OVMF_CODE" \
      -drive if=pflash,format=raw,file="$LOG/ovmf_vars_test.fd" \
      -cdrom os.iso -serial "file:$LOG/uefi.log" >/dev/null 2>&1
    echo "=== uefi lines=$(wc -l < "$LOG/uefi.log")"
    grep -E 'no RSDP|KERNEL PANIC|Assertion|out of memory|\[\s*OK\s*\] ACPI' "$LOG/uefi.log" | head -10
    ;;

  *) echo "usage: $0 build|iso|bios [smp] [secs]|net [secs]|uefi [secs]" >&2; exit 2;;
esac
