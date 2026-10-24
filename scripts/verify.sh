#!/bin/bash
# AuroraOS verification harness v2 — supports KVM or TCG, matching the
# audit environment (TCG) as well as accelerated local runs.
set -u
# FIXED (v4.6.0): RPT-§16.2 — derive the repository root from this script
# instead of hardcoding the author's WSL path (build_all.sh already did
# this correctly; the other harnesses did not).
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" && pwd)"
WS="$(dirname "$SCRIPT_DIR")"
cd "$WS" || exit 1
LOG="$WS/scripts/logs"
mkdir -p "$LOG" 2>/dev/null || true

ACCEL="${AURORA_ACCEL:-tcg}"
case "$ACCEL" in
  tcg) ACCEL_ARGS=(-accel tcg,thread=multi) ;;
  kvm) ACCEL_ARGS=(-accel kvm) ;;
  *)   ACCEL_ARGS=() ;;
esac
# CPU model: "max" exposes SMEP/SMAP/NX/PCID etc.  The default QEMU CPU
# hides SMAP/SMEP, which silently skips those code paths — including the
# one the v3 audit found spinning forever.  Override with AURORA_CPU=qemu64.
CPU="${AURORA_CPU:-max}"
COMMON=(-m 256M -no-reboot -display none "${ACCEL_ARGS[@]}" -cpu "$CPU")

case "${1:-help}" in
  bios)  # $2=smp $3=secs
    SMP="${2:-1}"; T="${3:-120}"
    OUT="$LOG/v4_bios_smp$SMP.log"
    rm -f "$OUT"
    timeout "$((T+20))" qemu-system-x86_64 "${COMMON[@]}" -smp "$SMP" \
      -cdrom os.iso -serial "file:$OUT" >/dev/null 2>&1
    echo "=== bios smp=$SMP accel=$ACCEL lines=$(wc -l < "$OUT" 2>/dev/null || echo 0)"
    grep -aE 'All Tests Passed|KERNEL PANIC|Assertion failed|System halted' "$OUT" | head -3
    ;;

  net)   # $2=secs
    T="${2:-120}"
    OUT="$LOG/v4_net.log"; PCAP="$LOG/v4_net.pcap"
    rm -f "$OUT" "$PCAP"
    qemu-system-x86_64 "${COMMON[@]}" -smp 1 -cdrom os.iso \
      -serial "file:$OUT" \
      -device virtio-net-pci,netdev=n0,mac=52:54:00:12:34:56 \
      -netdev user,id=n0,hostfwd=tcp:127.0.0.1:5555-:7,hostfwd=udp:127.0.0.1:5556-:7 \
      -object filter-dump,id=f1,netdev=n0,file="$PCAP" >/dev/null 2>&1 &
    QPID=$!
    trap 'kill $QPID 2>/dev/null' EXIT
    for i in $(seq 1 $((T*2))); do
      grep -aq "echo: server starting" "$OUT" 2>/dev/null && break
      grep -aq "KERNEL PANIC" "$OUT" 2>/dev/null && break
      sleep 0.5
    done
    sleep 4
    python3 - <<'PY'
import socket
for name, port, payload, kind in (
    ("TCP", 5555, b"AURORA-TCP-ECHO-TEST\n", socket.SOCK_STREAM),
    ("UDP", 5556, b"AURORA-UDP-ECHO-TEST\n", socket.SOCK_DGRAM),
):
    try:
        if kind == socket.SOCK_STREAM:
            s = socket.create_connection(("127.0.0.1", port), timeout=15)
            s.settimeout(15); s.sendall(payload); print("%s_RECV: %r" % (name, s.recv(2048)))
        else:
            s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); s.settimeout(15)
            s.sendto(payload, ("127.0.0.1", port))
            d, _ = s.recvfrom(2048); print("%s_RECV: %r" % (name, d))
    except Exception as e:
        print("%s_FAIL: %s %s" % (name, type(e).__name__, e))
PY
    echo "=== net accel=$ACCEL log=$(wc -l < "$OUT") pcap=$(stat -c%s "$PCAP" 2>/dev/null || echo 0)"
    grep -aE 'tx timeout|buffer leaked|dhcp:|echo: TCP|echo: UDP' "$OUT" | tail -12
    kill $QPID 2>/dev/null
    ;;

  uefi)  # $2=secs
    T="${2:-120}"
    CODE=""; VARS=""
    for c in /usr/share/OVMF/OVMF_CODE_4M.fd /usr/share/OVMF/OVMF_CODE.fd; do [ -f "$c" ] && CODE="$c" && break; done
    for v in /usr/share/OVMF/OVMF_VARS_4M.fd /usr/share/OVMF/OVMF_VARS.fd; do [ -f "$v" ] && VARS="$v" && break; done
    [ -z "$CODE" ] && { echo "NO OVMF"; exit 3; }
    OUT="$LOG/v4_uefi.log"; VARSCOPY="$LOG/v4_ovmf_vars.fd"
    cp "$VARS" "$VARSCOPY" 2>/dev/null
    rm -f "$OUT"
    timeout "$((T+20))" qemu-system-x86_64 -m 256M -no-reboot -display none \
      "${ACCEL_ARGS[@]}" -smp 1 \
      -drive if=pflash,format=raw,readonly=on,file="$CODE" \
      -drive if=pflash,format=raw,file="$VARSCOPY" \
      -cdrom os.iso -serial "file:$OUT" >/dev/null 2>&1
    echo "=== uefi accel=$ACCEL lines=$(wc -l < "$OUT" 2>/dev/null || echo 0)"
    grep -aE 'KERNEL PANIC|Assertion failed|System halted|System Ready|All Tests Passed' "$OUT" | head -5
    ;;

  *) echo "usage: AURORA_ACCEL=tcg|kvm $0 bios [smp] [secs]|net [secs]|uefi [secs]" >&2; exit 2;;
esac
